#!/usr/bin/env bash
# Start the stream to the goggles, or stop it if it is already running.
# Status goes to desktop notifications, the full output to work/logs/launcher.log.
# Usage: goggles-bridge-toggle.sh [--choose-source]
set -u
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)"
PY="$ROOT/.venv/bin/python"
RUN="${XDG_RUNTIME_DIR:-/tmp}/goggles-bridge.pid"
LOG="$ROOT/work/logs/launcher.log"
ICON="$ROOT/goggles_bridge/app/ui/icon.svg"
NOTIFY_ID="${XDG_RUNTIME_DIR:-/tmp}/goggles-bridge.notify"

notify() {
    # replace the previous notification instead of stacking them
    local id
    id=$(cat "$NOTIFY_ID" 2>/dev/null || echo 0)
    notify-send --app-name="Goggles Bridge" --icon="$ICON" --print-id --replace-id="$id" "Goggles Bridge" "$1" \
        > "$NOTIFY_ID" 2>/dev/null || true
}

if [ -f "$RUN" ] && kill -0 "$(cat "$RUN")" 2>/dev/null; then
    # SIGINT makes stream_desktop stop the encoder and close the USB session cleanly
    kill -INT "$(cat "$RUN")"
    notify "Arrêt du flux demandé."
    exit 0
fi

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
rm -f "$RUN"
