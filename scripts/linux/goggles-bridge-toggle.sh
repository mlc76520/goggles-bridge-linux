#!/usr/bin/env bash
# Start the stream to the goggles, or stop it if it is already running.
# Status goes to desktop notifications, the full output to launcher.log (work/logs, or
# ~/.local/state/goggles-bridge/logs when installed).
# Usage: goggles-bridge-toggle.sh [stream_desktop.py options] (default: --capture kms, the goggles' own output)
set -u
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)"
# from a checkout: its .venv and work/logs; installed (read-only): system Python and the state directory
PY="$ROOT/.venv/bin/python"
[ -x "$PY" ] || PY=/usr/bin/python3
RUN="${XDG_RUNTIME_DIR:-/tmp}/goggles-bridge.pid"
if [ -w "$ROOT" ]; then
    LOG="$ROOT/work/logs/launcher.log"
else
    LOG="${XDG_STATE_HOME:-$HOME/.local/state}/goggles-bridge/logs/launcher.log"
fi
ICON="$ROOT/goggles_bridge/app/ui/icon.svg"
NOTIFY_ID="${XDG_RUNTIME_DIR:-/tmp}/goggles-bridge.notify"

notify() {
    # replace the previous notification instead of stacking them
    local id
    id=$(cat "$NOTIFY_ID" 2>/dev/null || echo 0)
    notify-send --app-name="Goggles Bridge" --icon="$ICON" --print-id --replace-id="$id" "Goggles Bridge" "$1" \
        > "$NOTIFY_ID" 2>/dev/null || true
}

# The lock is held from here until the stream ends (Python inherits fd 9), so a second click while
# the first instance is still starting cannot launch a second stream fighting for the USB device
exec 9>"$RUN.lock"
if ! flock -n 9; then
    # started by goggles-bridge.service at plug-in: leave a stream started by hand alone
    [ -n "${GOGGLES_BRIDGE_SERVICE:-}" ] && exit 0
    if [ -f "$RUN" ] && kill -0 "$(cat "$RUN")" 2>/dev/null; then
        # SIGINT makes stream_desktop stop the encoder and close the USB session cleanly
        kill -INT "$(cat "$RUN")"
        notify "Arrêt du flux demandé."
    else
        notify "Démarrage en cours, relancer dans un instant pour arrêter."
    fi
    exit 0
fi

# default to the direct capture of the goggles' monitor; the default lives here because GNOME Shell
# may keep running a cached .desktop entry
case " $* " in
    *" --capture "*|*" --source "*|*" --choose-source "*) ;;
    *) set -- --capture kms "$@" ;;
esac

mkdir -p "$(dirname "$LOG")"
: > "$LOG"
# keep the desktop awake while streaming: the screen is idle from GNOME's point of view.
# The inner shell writes its PID and becomes Python, so the stop path signals Python itself
# (systemd-inhibit does not forward SIGINT)
systemd-inhibit --what=idle:sleep --who="Goggles Bridge" --why="Flux vers les lunettes" \
    bash -c 'echo $$ > "$0"; exec "$@"' "$RUN" "$PY" -u "$ROOT/scripts/stream_desktop.py" "$@" > >(
    while IFS= read -r line; do
        printf '%s\n' "$line" >> "$LOG"
        case "$line" in
            "Checking screen capture"*) notify "Vérification de la capture… (choix de l'écran au premier lancement)" ;;
            "Power the goggles"*) notify "Allume les lunettes et ouvre More > DJI Virtual Flight." ;;
            "Found "*) notify "${line#Found }" ;;
            "Streaming "*) notify "Flux en cours. Relancer le raccourci pour arrêter." ;;
            "Waiting / reconnecting"*) notify "En attente des lunettes (Virtual Flight ouvert ?)" ;;
            "Skipped "*) notify "Image trop grosse écartée : baisser le débit si ça se répète." ;;
            "Stopped") notify "Flux arrêté." ;;
        esac
    done
) 2> >(tee -a "$LOG" | while IFS= read -r line; do
    case "$line" in
        *"Bridge stopped"*|*"failed"*|*"error:"*|*"Error"*) notify "Erreur : $line" ;;
    esac
done)
status=$?  # the bridge's: 0 when stopped, 1 on an error (goggles-bridge.service restarts then)
rm -f "$RUN"
exit $status
