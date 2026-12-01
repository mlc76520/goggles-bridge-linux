<p align="center">
  <img src="goggles_bridge/app/ui/icon.svg" width="96" alt="">
</p>

<h1 align="center">Goggles Bridge</h1>

<p align="center">Your screen, in your DJI goggles.</p>

<p align="center">
  <a href="https://github.com/Ammaar-Alam/goggles-bridge/releases/latest">Download</a> ·
  <a href="docs/LATENCY.md">Latency</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

https://github.com/user-attachments/assets/273c06b9-3275-4446-9f38-1e03a633cfc1

Goggles Bridge streams a Windows or Mac display to DJI Goggles 2 or DJI Goggles Integra over a USB cable. The goggles keep their stock firmware and show the stream in Virtual Flight mode. Your simulator and controller run on the computer.

The desktop app for Windows and Mac includes a setup guide and installs updates from its window.

At 1080p100, the median monitor-to-lens delay is about 12 ms on Windows and about 10 ms on macOS. For more information, see [Measure video delay](docs/LATENCY.md).

## Supported goggles

The bridge detects the model when it connects:

| Goggles | Identity | Tested firmware |
| --- | --- | --- |
| DJI Goggles 2 | `E3T ZV900` | 01.11.00.00, 01.12.00.00, 01.14.00.00 (latest) |
| DJI Goggles Integra | `E3T ZV901` | 01.09.00.00 |

## Requirements

On Windows, you need the following hardware and software:

- 64-bit Windows and Python 3.10 or later.
- An NVIDIA GPU with NVENC support, or an AMD GPU with AMF support.
- FFmpeg with `gfxcapture` and `h264_nvenc`, or `ddagrab` and `h264_amf` for AMD. To install it, run `winget install Gyan.FFmpeg`.
- [DJI Assistant 2 (Consumer Drones Series)](https://www.dji.com/downloads/softwares/dji-assistant-2-consumer-drones-series), which installs the DJI USB driver 5.0.0.7. See [USB and driver requirements](docs/PROTOCOL.md#usb-and-session).

Tests used FFmpeg build `2026-11-05-git-0893feba65`, NVIDIA driver 610.74, and AMD driver 32.0.21045.16010 on a Radeon RX 6700 XT.

If only the AMD driver is installed, the bridge uses AMF with Desktop Duplication (`ddagrab`). Otherwise, it uses NVENC with Graphics Capture (`gfxcapture`). To choose a different encoder or capture method, pass `--encoder` or `--capture`.

On macOS, you need the following:

- macOS and Python 3.10 or later.
- Apple's command-line developer tools, which build the screen capture helper on the first run.
- [Homebrew](https://brew.sh), for libusb. Before macOS 12.3, the bridge also needs FFmpeg.
- A USB-A-to-USB-C cable. If the Mac has only USB-C ports, add a USB-C-to-USB-A adapter. Over a USB-C-to-USB-C cable, the goggles take the USB host role and the Mac can't detect them.

The stream script offers to install whatever is missing. Tests used an M2 Pro MacBook Pro with macOS 27.0, Swift 6.4.2, and Homebrew FFmpeg 8.1.1.

## Use the desktop app

To stream from Windows without installing Python or FFmpeg, use the Goggles Bridge app:

1. Install [DJI Assistant 2 (Consumer Drones Series)](https://www.dji.com/downloads/softwares/dji-assistant-2-consumer-drones-series) for its USB driver.
2. Download `GogglesBridge-VERSION-Setup.exe` from [Releases](https://github.com/Ammaar-Alam/goggles-bridge/releases), and then run it. The installer isn't signed, so Windows might show a SmartScreen warning.
3. Open Goggles Bridge, and then follow the setup guide.

The app requires 64-bit Windows 10 or 11, an NVIDIA or AMD GPU, and the Microsoft Edge WebView2 Runtime, which Windows 11 includes.

If FFmpeg says your NVIDIA driver is too old, install the newest driver available for your GPU and retry. GTX 1060 and 1080 users whose drivers couldn't run the bundled FFmpeg reported success with `ffmpeg-8.1-full_build.zip` from [Gyan's FFmpeg 8.1 release](https://github.com/GyanD/codexffmpeg/releases/tag/8.1).

Extract the ZIP and use its `bin\ffmpeg.exe`:

- **App 0.3.0:** Quit Goggles Bridge, replace `ffmpeg\ffmpeg.exe` in the app's installation folder with the extracted executable, and reopen the app.
- **App built from this source:** In Windows **Environment Variables**, set the user variable `GOGGLES_FFMPEG` to the full path to the extracted executable and restart the app.
- **Command line:** Pass the full path to the extracted executable with `--ffmpeg`.

For an optional separate desktop on Windows, install [Virtual Display Driver (VDD)](https://github.com/VirtualDrivers/Virtual-Display-Driver/releases) and follow [Virtual display setup](docs/VIRTUAL-DISPLAY.md).

On a Mac with Apple silicon and macOS 12.3 or later, download `GogglesBridge-VERSION.dmg` from [Releases](https://github.com/Ammaar-Alam/goggles-bridge/releases), and then drag Goggles Bridge to Applications. The setup guide asks for screen recording permission. Connect the goggles with a USB-A-to-USB-C cable.

![The Goggles Bridge window on a Mac, asking for screen recording permission. The numbers are simulated.](docs/images/app-window-mac.png)

To update the app, select **Update to VERSION** at the bottom of the window.

![The Goggles Bridge window while streaming. A drawing shows a computer connected to goggles, next to the stream settings. The numbers are simulated.](docs/images/app-window.png)

To run the app from the repository, install its dependencies and start it:

```powershell
python -m pip install -r requirements-app.txt
python scripts/goggles_bridge_app.py
```

To build the installer or the Mac app, see the [packaging notes](packaging/README.md).

## Start streaming from the command line

1. Power on the goggles, connect a USB data cable, and open **More > DJI Virtual Flight**. On a Mac, when macOS asks whether the accessory can connect, select **Allow**.
2. From the repository root, install the Python dependencies.

   On Windows, run:

   ```powershell
   python -m pip install -r requirements.txt
   ```

   On macOS, run:

   ```bash
   python3 -m venv .venv
   .venv/bin/python -m pip install -r requirements.txt
   ```

3. Start the stream.

   On Windows, run:

   ```powershell
   python scripts/stream_desktop.py
   ```

   On macOS, run:

   ```bash
   .venv/bin/python scripts/stream_desktop.py
   ```

   On Windows, the script finds the DJI driver and FFmpeg automatically. If either is installed somewhere else, pass `--dll` or `--ffmpeg` with the file path.

   On a Mac, the script offers to install anything that's missing, and it builds the screen capture helper on the first run. If the screen can't be captured, go to **System Settings > Privacy & Security** and allow screen recording for your terminal.

The default output is **1920x1080** at a **100 fps encoder target**. Windows uses **32 Mbps**, or automatically selects **24 Mbps at 60 fps** and **30 Mbps at 75 fps**. macOS uses **20 Mbps**. To stop streaming, press **Ctrl+C**. The bridge writes logs to `work/logs/`.

Use these options to adjust the stream:

| Option | Values |
| --- | --- |
| `--fps` | `60`, `75`, `90`, `100` |
| `--bitrate-mbps` | `8`, `10`, `12`, `16`, `20`, `24`. On Windows, also `30`, `32`, and `40` |
| `--display` | Monitor index, starting at `0` |
| `--hide-cursor` | Hide the mouse pointer |
| `--capture` | Windows: `gfxcapture` or `ddagrab`. macOS: `screencapturekit` or `avfoundation` |
| `--encoder` | Windows: `nvenc` or `amf`. The default depends on the installed GPU driver |

Run `python scripts/stream_desktop.py --help` for all options.

For example, use `python scripts/stream_desktop.py --fps 90` to target 90 fps.
These values set the stream rate, not the goggles' panel refresh rate. Lower
rates provide more bits per frame at the same bitrate, but increase the time
between frames. The 100 fps target has the shortest frame interval.

Windows encoding uses gradual refresh to reduce periodic compression blur. It
also sends a keyframe every three seconds, and more often in the first three,
so the goggles can start decoding at any point. To change the interval, use
`--keyframe-seconds`.
For details, see the [quality measurements and reproduction steps](docs/research/WINDOWS_QUALITY.md).

FFmpeg 9.0 and earlier capture a frame only when the screen changes. On a still
desktop, the bridge then reports only a few frames per second. Motion restores
the full rate.

## Stream from Linux

### Fedora package

`packaging/linux/build-rpm.sh` builds an RPM from the working tree (needs `rpm-build`, `libdrm-devel`,
`libglvnd-devel`, `nv-codec-headers` and RPM Fusion's `ffmpeg-devel`). It installs the launcher entries,
the udev rule, the 1920x1080 at 100 Hz EDID, the direct capture helpers in `/usr/libexec/goggles-bridge`
(`gb-kms-fd` with `cap_sys_admin`, so local users can read the screen through it) and
`goggles-output.service`, which is not enabled by default:

```bash
packaging/linux/build-rpm.sh
sudo dnf install work/rpm/RPMS/x86_64/goggles-bridge-*.rpm   # version 0.3.2+linux2 = upstream 0.3.2 + port revision 2
sudo systemctl enable goggles-output.service   # HDMI-A-1 becomes "DJI Goggles" while the goggles are plugged in
```

Pick another empty output with `GOGGLES_CONNECTOR` in `/etc/sysconfig/goggles-output` (and `--connector`
for the bridge). To stream as soon as the goggles are plugged in, and stop when they are unplugged, enable the user
service `systemctl --user enable goggles-bridge.service` (bridge options such as `--capture kms --primary`
go in `~/.config/goggles-bridge/autostart.env` as `GOGGLES_BRIDGE_ARGS=...`). `goggles-bridge` toggles the stream like the launcher, `goggles-bridge-stream` is
`scripts/stream_desktop.py`. Logs go to `~/.local/state/goggles-bridge/logs`. The steps below are for
running from a checkout instead.

Tested on Fedora with GNOME 51 (Wayland), PipeWire 1.6, FFmpeg 9.0 and an NVIDIA RTX 4080, with DJI Goggles Integra.
On GNOME, the bridge records the primary monitor through Mutter's ScreenCast API, with no dialog.
GNOME ends screencasts when some fullscreen games exit or restart, and the bridge then reopens the
capture by itself within about a second while the goggles keep the last picture. To share a single
window, or on other desktops, `--source portal` uses the desktop's sharing dialog instead.

1. Install the udev rule, then reconnect the goggles:

   ```bash
   sudo cp scripts/linux/60-dji-goggles.rules /etc/udev/rules.d/
   sudo udevadm control --reload && sudo udevadm trigger
   ```

2. Create a virtual environment that can see the system's GStreamer Python bindings (`python3-gobject`,
   GStreamer with `pipewiresrc`), and install PyUSB. You also need `pw-dump` (pipewire-utils) and an FFmpeg with `h264_nvenc`.

   ```bash
   python3 -m venv --system-site-packages .venv
   .venv/bin/pip install -r requirements.txt
   ```

3. Open **More > DJI Virtual Flight** on the goggles, then run `.venv/bin/python scripts/stream_desktop.py`.
   With `--source portal`, choose a screen or a window in the sharing dialog on the first run; the choice
   is remembered. To choose again, pass `--choose-source`. A window share that GNOME ends can bring the
   dialog back, so for games prefer the default monitor source.

   After the goggles reconnect or restart, open Virtual Flight again: the USB handshake succeeds without
   it, but the goggles show nothing.

The picture is scaled to 1920x1080 with borders and paced at the stream rate, repeating the last picture
on a still screen. Encoding uses NVENC with the Windows settings, including the frame size cap.

To start and stop the stream from the application menu, install the launcher:

```bash
for f in goggles-bridge goggles-bridge-games; do
    sed "s|@ROOT@|$PWD|g" scripts/linux/$f.desktop > ~/.local/share/applications/$f.desktop
done
```

Selecting it starts the stream, and selecting it again stops it. Notifications show the status, and the full output goes to `work/logs/launcher.log`.
### Direct capture of a goggles monitor (`--capture kms`, the launcher's default)

The goggles get a monitor of their own: an empty HDMI output of the GPU, forced connected with a 1920x1080 at 100 Hz EDID. GNOME and games treat it as a plugged-in screen. `tools/linux/gb-kms-capture` takes each picture the GPU scans out on that output, imports it with EGL, and encodes it with NVENC through libavcodec with the same settings, without copying it to system memory or going through the desktop's screen sharing. On an RTX 4080 with GNOME 51, a 100 fps animation reached the encoder output 8 ms after it was shown, with 0.1 % repeated frames; capture and encoding took 1.8 ms per frame.

Set it up once (NVIDIA driver with `nvidia-drm.modeset=1`):

```bash
sudo dnf install libdrm-devel ffmpeg-devel nv-codec-headers   # Fedora with RPM Fusion
make -C tools/linux/gb-kms-capture
sudo setcap cap_sys_admin+ep tools/linux/gb-kms-capture/gb-kms-fd   # only this small helper is privileged
sudo tools/linux/goggles-output.sh on                              # HDMI-A-1 becomes "DJI Goggles"
sudo install -m 755 tools/linux/goggles-output.sh /usr/local/sbin/goggles-output
sudo install -m 644 tools/linux/goggles-output.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable goggles-output.service   # while the goggles are plugged in (needs the udev rule)
```

Then set the new monitor to 1920x1080 at 100 Hz in Settings > Displays. The EDID goes in through the kernel's `edid_firmware` parameter, because Secure Boot's lockdown refuses the debugfs override. `--primary` (**Goggles Bridge (jeux)**) makes the goggles' monitor the primary one while streaming, so Proton games open on it, and restores the previous primary monitor afterwards. The mouse pointer, which the GPU shows on a separate cursor plane, is drawn into the picture.

### Experimental virtual monitor

`--source virtual` (experimental) adds a 1920x1080 virtual monitor for the goggles instead of recording the primary monitor, and `--primary` makes it the primary one so that Proton games open on it. GNOME 51 with an NVIDIA GPU delivered that monitor unreliably: a game reached the capture at about 55 fps, and some sessions lagged by several hundred milliseconds. The stream log reports new pictures per second every 5 seconds (`smoothness:` lines in `work/logs/*.encoder-*.log`).

## Run tests

Run the tests from the repository root:

```powershell
python -m unittest discover -s tests -v
```

See the [video-delay measurement guide](docs/LATENCY.md), [PC protocol](docs/PROTOCOL.md), and [reverse-engineering data and tools](docs/research/README.md).

## Contributing

See the [contribution guide](CONTRIBUTING.md) to report bugs, submit changes, or share protocol research.

## License

Copyright (C) 2026 Goggles Bridge contributors.

The original code and documentation are licensed under the [GNU General Public License v3.0 only](LICENSE) (`GPL-3.0-only`). Third-party materials retain their own licenses.
