#!/bin/sh
# Steam Frame launcher for God Hand: Rearmed. Steam runs it inside Steam Linux Runtime 4 (arm64). The play folder
# (GHR.ini, saves, caches, logs) is $XDG_DATA_HOME/<title>, outside the install folder, so a reinstall keeps it.
# The disc image: [Game] in GHR.ini, or a disc.iso link in the play folder (tools/steam_frame/frame.sh disc).
here=$(cd "$(dirname "$0")" && pwd)
: "${XDG_DATA_HOME:=$HOME/.local/share}"
export XDG_DATA_HOME
state="$XDG_DATA_HOME/$(basename "$here")"
mkdir -p "$state/logs"
[ -f "$state/logs/run.log" ] && mv -f "$state/logs/run.log" "$state/logs/run.previous.log"
export KAMITE_HOME="$state"
# One-shot diagnostics armed by tools/steam_frame/frame.sh: read, then deleted.
if [ -f "$state/diag.env" ]; then
    . "$state/diag.env"
    rm -f "$state/diag.env"
fi
# The VR title (GodHandFrameVR, the same package): stereo on unless diag.env said otherwise.
case "$(basename "$here")" in
*VR) : "${PS2X_VR_STEREO:=1}"; export PS2X_VR_STEREO ;;
esac
set --
[ -e "$state/disc.iso" ] && set -- --iso "$state/disc.iso"
cd "$here" || exit 1
# An unattended run (diag.env) stops on its own even if its driver goes away.
if [ -n "${GHR_RUN_SECONDS:-}" ]; then
    exec timeout -k 10 "$GHR_RUN_SECONDS" "$here/GHR" "$@" >"$state/logs/run.log" 2>&1
fi
exec "$here/GHR" "$@" >"$state/logs/run.log" 2>&1
