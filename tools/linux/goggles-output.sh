#!/usr/bin/env bash
# Turn an empty GPU output into the goggles' monitor, or back off. Needs root.
# Usage: sudo goggles-output.sh on|off [CONNECTOR]   (default: $GOGGLES_CONNECTOR, else HDMI-A-1)
# "on" installs the EDID made by make_edid.py (1920x1080 at 100 Hz) as firmware, points the DRM
# edid_firmware parameter at it for this connector and forces the connector connected; GNOME then
# lists a new monitor. "off" restores normal detection. Nothing survives a reboot.
# The firmware route works with Secure Boot: kernel lockdown refuses debugfs edid_override writes.
# goggles-output.service runs "on" at boot from /usr/local/sbin/goggles-output, before GNOME starts;
# the EDID is then already in /usr/lib/firmware/edid.
set -eu
ACTION=${1:-}
CONN=${2:-${GOGGLES_CONNECTOR:-HDMI-A-1}}
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)"
EDID="$ROOT/work/goggles-1080p100.bin"
FW=edid/goggles-1080p100.bin
PARAM=/sys/module/drm/parameters/edid_firmware
# at boot, wait for the NVIDIA DRM driver to create the connector
for _ in $(seq 60); do
    SYS=$(ls -d /sys/class/drm/card*-"$CONN" 2>/dev/null | head -1)
    [ -n "$SYS" ] && break
    sleep 0.5
done
[ -n "$SYS" ] || { echo "connector $CONN not found"; exit 1; }
case "$ACTION" in
    on)
        if [ -f "$ROOT/tools/linux/make_edid.py" ]; then  # run from the repository: refresh the EDID
            [ -f "$EDID" ] || python3 "$ROOT/tools/linux/make_edid.py" "$EDID"
            install -D -m 644 "$EDID" "/usr/lib/firmware/$FW"
        fi
        [ -f "/usr/lib/firmware/$FW" ] || { echo "/usr/lib/firmware/$FW missing: run this once from the repository"; exit 1; }
        echo "$CONN:$FW" > "$PARAM"
        echo on > "$SYS/status"
        ;;
    off)
        echo detect > "$SYS/status"
        echo "" > "$PARAM"
        ;;
    *) echo "usage: $0 on|off [CONNECTOR]"; exit 2 ;;
esac
sleep 1
echo "$CONN: $(cat "$SYS/status"), enabled: $(cat "$SYS/enabled"), edid_firmware: '$(cat "$PARAM")'"
echo "modes: $(tr '\n' ' ' < "$SYS/modes")"
