"""Capture a Linux desktop as a PipeWire screencast and feed FFmpeg.

Run as a separate process by the engine:

    python linux_capture.py --fps 100 [--hide-cursor] [--source monitor|virtual|portal] -- ffmpeg ARGS...

Three sources hand out a PipeWire stream:
- monitor (default on GNOME): Mutter's own ScreenCast D-Bus API records the primary monitor,
  with no dialog and nothing to remember, so a lost stream reopens unattended.
- virtual (GNOME): the same API creates a 1920x1080 virtual monitor at the goggles' frame rate.
  GNOME lists it in Settings > Displays like a plugged-in screen, so windows and fullscreen
  games go on it while the real monitors stay free. It exists only while the capture runs.
- portal: the xdg-desktop-portal ScreenCast dialog, to share a window or on other desktops.
  The restore token saved in ~/.config/goggles-bridge keeps the choice (delete it to choose again).
GStreamer scales the stream with borders to 1920x1080 NV12 and the pacer writes raw frames to
FFmpeg's stdin; FFmpeg's stdout is this process's stdout, so the engine reads its output directly.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time

import gi
gi.require_version('Gst', '1.0')
gi.require_version('GstApp', '1.0')
from gi.repository import Gio, GLib, Gst, GstApp  # noqa: E402,F401 (GstApp adds AppSink methods)

WIDTH, HEIGHT = 1920, 1080
PORTAL = 'org.freedesktop.portal.Desktop'
PORTAL_PATH = '/org/freedesktop/portal/desktop'
SCREENCAST = 'org.freedesktop.portal.ScreenCast'
TOKEN_FILE = Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / 'goggles-bridge' / 'screencast-token'
MONITOR, WINDOW = 1, 2
CURSOR_HIDDEN, CURSOR_EMBEDDED = 1, 2
PERSIST_UNTIL_REVOKED = 2


def log(message):
    print(f'linux_capture: {message}', file=sys.stderr, flush=True)


class PortalError(RuntimeError):
    pass


MUTTER = 'org.gnome.Mutter.ScreenCast'
MUTTER_PATH = '/org/gnome/Mutter/ScreenCast'
MUTTER_CURSOR_HIDDEN, MUTTER_CURSOR_EMBEDDED = 0, 1


def mutter_available():
    try:
        bus = Gio.bus_get_sync(Gio.BusType.SESSION)
        reply = bus.call_sync('org.freedesktop.DBus', '/org/freedesktop/DBus', 'org.freedesktop.DBus',
                              'NameHasOwner', GLib.Variant('(s)', (MUTTER,)), None, 0, 2000, None)
        return reply.unpack()[0]
    except GLib.Error:
        return False


class MutterScreenCast:
    """Record the primary monitor through Mutter's ScreenCast API (GNOME), with no dialog.

    Unlike the portal, nothing is remembered between sessions, so reopening after GNOME ends
    a screencast never waits on a dialog the wearer of the goggles cannot see.
    """

    def __init__(self, on_closed=None, virtual=False):
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION)
        self.on_closed = on_closed
        self.virtual = virtual
        self.session = None
        self.subscriptions = []

    def call(self, path, iface, method, args=None, signature=None):
        params = GLib.Variant(signature, args) if signature else None
        return self.bus.call_sync(MUTTER, path, iface, method, params, None, 0, 5000, None).unpack()

    def start(self, show_cursor):
        self.stop()
        (self.session,) = self.call(MUTTER_PATH, MUTTER, 'CreateSession', ({},), '(a{sv})')
        cursor = MUTTER_CURSOR_EMBEDDED if show_cursor else MUTTER_CURSOR_HIDDEN
        options = {'cursor-mode': GLib.Variant('u', cursor)}
        if self.virtual:
            # the virtual monitor takes the size and refresh rate the PipeWire consumer asks for
            (stream,) = self.call(self.session, f'{MUTTER}.Session', 'RecordVirtual', (options,), '(a{sv})')
        else:
            # an empty connector names the primary monitor
            (stream,) = self.call(self.session, f'{MUTTER}.Session', 'RecordMonitor', ('', options), '(sa{sv})')
        loop = GLib.MainLoop()
        added = {}

        def on_added(_bus, _sender, _path, _iface, _signal, params):
            added['node'] = params.unpack()[0]
            loop.quit()

        def on_closed(*_):
            if self.on_closed:
                self.on_closed('GNOME closed the screencast session')

        self.subscriptions = [
            self.bus.signal_subscribe(MUTTER, f'{MUTTER}.Stream', 'PipeWireStreamAdded', stream, None,
                                      Gio.DBusSignalFlags.NONE, on_added),
            self.bus.signal_subscribe(MUTTER, f'{MUTTER}.Session', 'Closed', self.session, None,
                                      Gio.DBusSignalFlags.NONE, on_closed)]
        self.call(self.session, f'{MUTTER}.Session', 'Start')
        timeout = GLib.timeout_add(5000, loop.quit)
        loop.run()
        if 'node' not in added:
            self.stop()
            raise PortalError('Mutter did not create the screencast stream')
        GLib.source_remove(timeout)
        what = 'virtual monitor' if self.virtual else 'primary monitor'
        log(f'Mutter screencast of the {what}: PipeWire node {added["node"]}')
        return None, added['node']

    def stop(self):
        for sub in self.subscriptions:
            self.bus.signal_unsubscribe(sub)
        self.subscriptions = []
        if self.session:
            try:
                self.call(self.session, f'{MUTTER}.Session', 'Stop')
            except GLib.Error:
                pass  # already closed by GNOME
            self.session = None


class ScreenCast:
    """Minimal synchronous client for the xdg-desktop-portal ScreenCast interface."""

    def __init__(self):
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION)
        self.sender = self.bus.get_unique_name()[1:].replace('.', '_')
        self.counter = 0
        self.session = None

    def property(self, name):
        reply = self.bus.call_sync(PORTAL, PORTAL_PATH, 'org.freedesktop.DBus.Properties', 'Get',
                                   GLib.Variant('(ss)', (SCREENCAST, name)), None, 0, -1, None)
        return reply.unpack()[0]

    def request(self, method, args, options):
        """Call a portal method that answers through a Request object, and return its results."""
        self.counter += 1
        token = f'gb{os.getpid()}_{self.counter}'
        path = f'/org/freedesktop/portal/desktop/request/{self.sender}/{token}'
        loop = GLib.MainLoop()
        answer = {}

        def on_response(_bus, _sender, _path, _iface, _signal, params):
            answer['code'], answer['results'] = params.unpack()
            loop.quit()

        # subscribe before the call so a fast reply is not missed
        sub = self.bus.signal_subscribe(PORTAL, 'org.freedesktop.portal.Request', 'Response', path,
                                        None, Gio.DBusSignalFlags.NO_MATCH_RULE, on_response)
        try:
            options = dict(options, handle_token=GLib.Variant('s', token))
            signature = '(' + 'o' * len(args) + 'a{sv})' if method != 'Start' else '(osa{sv})'
            self.bus.call_sync(PORTAL, PORTAL_PATH, SCREENCAST, method,
                               GLib.Variant(signature, (*args, options)), None, 0, -1, None)
            loop.run()
        finally:
            self.bus.signal_unsubscribe(sub)
        if answer['code'] == 1:
            raise PortalError('Screen sharing was cancelled')
        if answer['code'] != 0:
            raise PortalError(f'Portal {method} failed (code {answer["code"]})')
        return answer['results']

    def start(self, show_cursor):
        if self.property('version') < 4:
            raise PortalError('The ScreenCast portal is too old (version 4 or later needed)')
        session_token = f'gbsession{os.getpid()}'
        results = self.request('CreateSession', (), {'session_handle_token': GLib.Variant('s', session_token)})
        self.session = results['session_handle']
        cursor = CURSOR_EMBEDDED if show_cursor else CURSOR_HIDDEN
        if not self.property('AvailableCursorModes') & cursor:
            cursor = CURSOR_HIDDEN
        options = {'types': GLib.Variant('u', MONITOR | WINDOW), 'multiple': GLib.Variant('b', False),
                   'cursor_mode': GLib.Variant('u', cursor),
                   'persist_mode': GLib.Variant('u', PERSIST_UNTIL_REVOKED)}
        try:
            options['restore_token'] = GLib.Variant('s', TOKEN_FILE.read_text().strip())
        except OSError:
            log('choose the screen or window to send to the goggles in the sharing dialog')
        self.request('SelectSources', (self.session,), options)
        results = self.request('Start', (self.session, ''), {})
        if results.get('restore_token'):
            TOKEN_FILE.parent.mkdir(parents=True, exist_ok=True)
            TOKEN_FILE.write_text(results['restore_token'])
        streams = results.get('streams') or []
        if not streams:
            raise PortalError('The portal returned no stream')
        node, props = streams[0]
        reply, fds = self.bus.call_with_unix_fd_list_sync(
            PORTAL, PORTAL_PATH, SCREENCAST, 'OpenPipeWireRemote',
            GLib.Variant('(oa{sv})', (self.session, {})), None, 0, -1, None, None)
        fd = fds.get(reply.unpack()[0])
        log(f'portal stream: PipeWire node {node}, source size {props.get("size")}')
        return fd, node


def node_serial(node):
    """Return the object.serial of a PipeWire node id, which pipewiresrc's target-object expects.

    A numeric target-object (or the deprecated path) names a serial, not the node id the portal
    returns. An unknown serial does not fail: PipeWire links the default video source instead,
    which here was a Rift sensor camera. Returns None if the node cannot be found.
    """
    try:
        dump = json.loads(subprocess.run(['pw-dump', str(node)], capture_output=True, text=True, timeout=5).stdout)
    except (OSError, ValueError, subprocess.TimeoutExpired):
        return None
    for obj in dump:
        if obj.get('id') == node and obj.get('type') == 'PipeWire:Interface:Node':
            return (obj.get('info', {}).get('props') or {}).get('object.serial')
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--fps', type=int, required=True)
    parser.add_argument('--hide-cursor', action='store_true')
    parser.add_argument('--source', choices=('monitor', 'virtual', 'portal'), default='monitor',
                        help='monitor: primary monitor through Mutter (GNOME), no dialog; virtual: a new '
                             '1080p virtual monitor at --fps (GNOME); portal: sharing dialog')
    parser.add_argument('ffmpeg', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.ffmpeg[1:] if args.ffmpeg[:1] == ['--'] else args.ffmpeg
    if not command:
        parser.error('FFmpeg command missing after --')

    Gst.init(None)
    # keep the portal client referenced for the whole capture: GLib holds the shared session bus
    # only weakly, and when it closes the portal ends the screencast within a fraction of a second
    state = {'pipeline': None, 'sink': None, 'retrying': False}
    if args.source in ('monitor', 'virtual') and not mutter_available():
        log('Mutter ScreenCast is not available (not GNOME); using the sharing dialog')
        args.source = 'portal'
    portal = (MutterScreenCast(on_closed=lambda reason: GLib.idle_add(lost, reason),
                               virtual=args.source == 'virtual')
              if args.source in ('monitor', 'virtual') else ScreenCast())

    def open_capture():
        """Open a portal session and its pipeline; raise PortalError or GLib.Error on failure."""
        fd, node = portal.start(not args.hide_cursor)
        serial = node_serial(node)
        if serial is None:
            raise PortalError(f'PipeWire node {node} not found with pw-dump (install pipewire-utils)')
        # PipeWire sends a picture only when the screen changes, up to the monitor's refresh (240 Hz here),
        # and GStreamer's videorate either breaks the PipeWire format negotiation or drops unevenly.
        # The pacer writes the newest picture every 1/fps, repeating it on a still screen: a new picture
        # waits at most one frame interval, like the Windows select-based pacing
        # Mutter's own API needs no restricted remote: the default PipeWire connection sees the node
        remote = f'fd={fd} ' if fd is not None else ''
        # a virtual monitor is created at the goggles' size and rate, so the scaler passes it through.
        # Mutter offers framerate=0/1 (pictures on damage only) with a max-framerate, which sets the
        # monitor's refresh rate (60 Hz when left out); a fixed framerate fails to negotiate
        size = f',width={WIDTH},height={HEIGHT},max-framerate={args.fps}/1' if args.source == 'virtual' else ''
        pipeline = Gst.parse_launch(
            f'pipewiresrc {remote}target-object={serial} always-copy=true '
            # unconstrained, pipewiresrc fixates the pixel aspect ratio to 1/2147483647 and
            # videoconvertscale then stretches the screen to 16:9 instead of adding borders.
            # (capssetter instead broke the PipeWire link: "target not found")
            f'! video/x-raw,pixel-aspect-ratio=1/1{size} '
            f'! videoconvertscale add-borders=true method=bilinear n-threads=4 '
            f'! video/x-raw,format=NV12,width={WIDTH},height={HEIGHT},pixel-aspect-ratio=1/1 '
            f'! appsink name=sink max-buffers=1 drop=true sync=false emit-signals=false')
        bus = pipeline.get_bus()
        bus.add_signal_watch()
        bus.connect('message', on_message)
        pipeline.set_state(Gst.State.PLAYING)
        state['pipeline'], state['sink'] = pipeline, pipeline.get_by_name('sink')

    def close_capture():
        pipeline, state['pipeline'], state['sink'] = state['pipeline'], None, None
        if pipeline is not None:
            pipeline.get_bus().remove_signal_watch()
            pipeline.set_state(Gst.State.NULL)

    def reopen():
        """Retry until the screencast is back; the pacer repeats the last picture meanwhile."""
        try:
            open_capture()
        except (PortalError, GLib.Error) as exc:
            log(f'screencast not back yet ({exc}); retrying')
            return GLib.SOURCE_CONTINUE
        log('screencast restored')
        state['retrying'] = False
        return GLib.SOURCE_REMOVE

    def lost(reason):
        # GNOME ends the screencast when some fullscreen games exit or restart, even for a whole
        # monitor. Keep FFmpeg and the goggles' stream alive and open a new session (the restore
        # token avoids the dialog) instead of ending the capture
        if state['retrying']:
            return GLib.SOURCE_REMOVE
        log(f'{reason}; reopening the screencast')
        state['retrying'] = True
        close_capture()
        GLib.timeout_add(1000, reopen)
        return GLib.SOURCE_REMOVE

    def on_message(_bus, message):
        if message.type == Gst.MessageType.ERROR:
            error, debug = message.parse_error()
            lost(f'GStreamer: {error.message} ({debug})')
        elif message.type == Gst.MessageType.EOS:
            lost('the shared screen or window went away')

    try:
        open_capture()
    except (PortalError, GLib.Error) as exc:
        log(str(exc))
        return 2
    ffmpeg = subprocess.Popen(command, stdin=subprocess.PIPE, bufsize=0)
    loop = GLib.MainLoop()
    status = {'code': 0}
    running = threading.Event()
    running.set()

    def stop(code):
        status['code'] = code
        running.clear()
        loop.quit()
        return GLib.SOURCE_REMOVE

    def pace():
        latest = None
        interval = 1 / args.fps
        deadline = None
        try:
            while running.is_set():
                sink = state['sink']
                sample = None
                if sink is not None:
                    # block for the first picture, then poll without waiting
                    sample = sink.try_pull_sample(0 if latest else Gst.SECOND // 10)
                if sample is not None:
                    buffer = sample.get_buffer()
                    latest = buffer.extract_dup(0, buffer.get_size())
                if latest is None:
                    if sink is None:
                        time.sleep(.01)
                    continue
                now = time.monotonic()
                if deadline is None:
                    deadline = now
                if now < deadline:
                    # wake a little early to pick up a picture that lands just before the slot
                    time.sleep(min(deadline - now, .001))
                    continue
                os.write(ffmpeg.stdin.fileno(), latest)
                # after a stall, restart the clock instead of bursting to catch up
                deadline = max(deadline + interval, time.monotonic() - interval)
        except (BrokenPipeError, OSError):
            pass
        finally:
            GLib.idle_add(stop, ffmpeg.poll() if ffmpeg.poll() is not None else 0)

    def watch_ffmpeg():
        if ffmpeg.poll() is not None:
            return stop(ffmpeg.returncode)
        return GLib.SOURCE_CONTINUE

    try:
        gi.require_version('GLibUnix', '2.0')
        from gi.repository import GLibUnix
        signal_add = GLibUnix.signal_add
    except (ValueError, ImportError):
        signal_add = GLib.unix_signal_add
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal_add(GLib.PRIORITY_HIGH, sig, stop, 0)
    # testing aid: SIGUSR1 drops the screencast as GNOME does when a fullscreen game exits
    signal_add(GLib.PRIORITY_DEFAULT, signal.SIGUSR1, lambda: (lost('SIGUSR1 test'), GLib.SOURCE_CONTINUE)[1])
    GLib.timeout_add(50, watch_ffmpeg)
    pacer = threading.Thread(target=pace, daemon=True)
    pacer.start()
    try:
        loop.run()
    finally:
        running.clear()
        pacer.join(timeout=1)
        close_capture()
        if isinstance(portal, MutterScreenCast):
            portal.stop()
        if ffmpeg.poll() is None:
            ffmpeg.stdin.close()
            try:
                ffmpeg.wait(timeout=2)
            except subprocess.TimeoutExpired:
                ffmpeg.terminate()
                ffmpeg.wait(timeout=3)
    # with --frames, FFmpeg ends on its own and its status is the result
    return ffmpeg.returncode if ffmpeg.returncode is not None else status['code']


if __name__ == '__main__':
    raise SystemExit(main())
