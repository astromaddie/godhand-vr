#!/usr/bin/env bash
# Installs God Hand VR on a Steam Frame as an ordinary Steam library entry.
#
#   bash install-godhand-vr.sh [--disc /path/to/god-hand.iso]
#                         on the Frame itself (Desktop Mode terminal or SSH)
#   bash install-godhand-vr.sh --frame steamos@frame.local [--disc /path/to/god-hand.iso]
#                         from a computer that can SSH to the Frame: copies this folder (and your
#                         disc image, if you give one) over and runs it there
#   bash install-godhand-vr.sh --uninstall
#                         takes the library entry and ~/Games/GodHandVR away again (your saves,
#                         settings and disc image stay)
#
# What it does on the Frame:
#   - puts the game in ~/Games/GodHandVR (running it again upgrades it in place)
#   - makes ~/.local/share/GodHandVR for your disc image, saves, settings and logs
#   - adds "God Hand VR" to the Steam library, run in Steam Linux Runtime 4 (arm64), with its
#     cover, logo and icon. Steam restarts once for this, so don't run it while you're playing.
#
# You need your own God Hand disc image: the USA release, SLUS-21503. Nothing from the game is
# in this download.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# The folder name has to end in VR: the launcher turns stereo on from it.
folder="${GODHAND_FOLDER:-GodHandVR}"
name="${GODHAND_NAME:-God Hand VR}"
install_dir="$HOME/Games/$folder"
play_dir="$HOME/.local/share/$folder"
steam_root="$HOME/.local/share/Steam"
disc_sha256="268b8e284619bb9e07d5c522d7e7cfa14cb0498623d7fba04a97d18b63bc0a7c"

say() { printf '%s\n' "$*"; }
die() { printf 'install-godhand-vr: %s\n' "$*" >&2; exit 1; }

sha256() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
    else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

check_disc() {
    say "Checking the disc image (a few seconds) ..."
    if [[ "$(sha256 "$1" | tr 'A-F' 'a-f')" == "$disc_sha256" ]]; then
        say "It's the USA disc (SLUS-21503)."
    else
        say "Heads up: that image doesn't match the USA disc's SHA-256. The game only runs the USA release, SLUS-21503."
    fi
}

disc=""
mode="install"
target=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --frame) target="${2:-}"; [[ -n "$target" ]] || die "--frame needs the Frame's SSH address, like steamos@frame.local"; shift 2 ;;
        --disc) disc="${2:-}"; [[ -f "$disc" ]] || die "--disc needs your disc image (.iso), and $disc isn't a file"; shift 2 ;;
        --uninstall) mode="uninstall"; shift ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) die "I don't know $1 (try --help)" ;;
    esac
done

# ---- from a computer: run it on the Frame ------------------------------------
if [[ -n "$target" ]]; then
    tty=(-n)
    [[ -t 0 ]] && tty=(-t)
    tmp="/tmp/godhand-vr-install-$$"
    if [[ -n "$disc" ]]; then
        check_disc "$disc"
        say "Copying your disc image to $target (1.5 GB) ..."
        ssh -n "$target" "mkdir -p '.local/share/$folder'"
        scp -q "$disc" "$target:.local/share/$folder/disc.iso.part"
        ssh -n "$target" "mv -f '.local/share/$folder/disc.iso.part' '.local/share/$folder/disc.iso'"
    fi
    say "Copying the installer to $target ..."
    ssh -n "$target" "mkdir -p $tmp"
    scp -q -r "$here"/. "$target:$tmp/"
    args=""
    [[ "$mode" == "uninstall" ]] && args="--uninstall"
    status=0
    ssh "${tty[@]}" "$target" "GODHAND_FOLDER=$(printf %q "$folder") GODHAND_NAME=$(printf %q "$name") bash $tmp/install-godhand-vr.sh $args" || status=$?
    ssh -n "$target" "rm -rf $tmp"
    exit $status
fi

[[ "$(uname -m)" == "aarch64" && -d "$steam_root" ]] \
    || die "run this on the Steam Frame (or use --frame steamos@<your Frame> from a computer)"
[[ "$folder" == *VR ]] || die "the install folder's name has to end in VR"

game_running() { pgrep -f '[r]eaper SteamLaunch' >/dev/null 2>&1; }

# ---- uninstall ---------------------------------------------------------------
if [[ "$mode" == "uninstall" ]]; then
    game_running && die "a game is running; quit it first (Steam restarts to drop the entry)"
    shortcut="$install_dir/steam/steam_shortcut.py"
    [[ -f "$shortcut" ]] || shortcut="$here/steam/steam_shortcut.py"
    python3 "$shortcut" remove "$name"
    rm -rf "$install_dir"
    say "God Hand VR is gone from the library. Your saves, settings and disc image are still in $play_dir."
    exit 0
fi

[[ -f "$here/GodHandVR/GHR" && -f "$here/GodHandVR/BUILD-METADATA.json" ]] || die "no GodHandVR folder next to this script"
game_running && die "a game is running; quit it first (Steam restarts once during the install)"
[[ -d "$steam_root/steamapps/common/SteamLinuxRuntime_4-arm64" ]] \
    || say "Heads up: Steam Linux Runtime 4 (arm64) isn't in steamapps/common yet. Steam fetches it the first time you start the game."

# ---- files -------------------------------------------------------------------
say "Installing to $install_dir ..."
mkdir -p "$HOME/Games"
rm -rf "$install_dir.new"
cp -r "$here/GodHandVR" "$install_dir.new"
mkdir -p "$install_dir.new/steam/art"
cp "$here/steam/steam_shortcut.py" "$install_dir.new/steam/"
images="$install_dir.new/resources/images"
cp "$images/steam_cover.jpg" "$install_dir.new/steam/art/capsule.jpg"
cp "$images/steam_logo.png" "$install_dir.new/steam/art/logo.png"
cp "$images/steam_icon.png" "$install_dir.new/steam/art/icon.png"
chmod +x "$install_dir.new/GHR" "$install_dir.new/LAUNCH-STEAM-FRAME.sh"
(cd "$install_dir.new" && python3 - <<'EOF'
import hashlib, json, sys
m = json.load(open("BUILD-METADATA.json"))
bad = [f for f, h in m["files"].items() if hashlib.sha256(open(f, "rb").read()).hexdigest() != h]
if bad:
    sys.exit("these files didn't copy right: " + ", ".join(bad))
print("Checked %d files." % len(m["files"]))
EOF
)
rm -rf "$install_dir"
mv "$install_dir.new" "$install_dir"

# ---- the play folder: your disc image, saves and settings ----------------------
mkdir -p "$play_dir"
if [[ ! -f "$play_dir/GHR.ini" ]]; then
    # Straight into the game (the flat launcher window isn't shown in the headset), at the
    # internal resolution that holds 30 FPS in VR.
    printf '[Launcher]\nShow=0\n\n[Video]\nInternalResolution=3\n' > "$play_dir/GHR.ini"
fi
if [[ -n "$disc" ]]; then
    check_disc "$disc"
    if [[ "$(readlink -f "$disc")" != "$(readlink -f "$play_dir/disc.iso" 2>/dev/null || true)" ]]; then
        say "Copying your disc image ..."
        cp "$disc" "$play_dir/disc.iso.part"
        mv -f "$play_dir/disc.iso.part" "$play_dir/disc.iso"
    fi
fi

# ---- the library entry -----------------------------------------------------------
say "Adding $name to the Steam library (Steam restarts for a moment) ..."
python3 "$install_dir/steam/steam_shortcut.py" add "$name" "$install_dir/LAUNCH-STEAM-FRAME.sh" "$install_dir" \
    --icon "$install_dir/steam/art/icon.png" --art "$install_dir/steam/art" --compat SteamLinuxRuntime_4-arm64

say ""
say "Done. Start $name from your Steam library."
if [[ -e "$play_dir/disc.iso" ]]; then
    say "Your disc image is in place."
else
    cat <<EOF

One more thing: the game needs your disc image (God Hand, USA, SLUS-21503) at

    $play_dir/disc.iso

Copy it there yourself, or run this again with --disc /path/to/your.iso
(from a computer: --frame steamos@<your Frame> --disc /path/to/your.iso).
EOF
fi
say ""
say "Saves, settings and logs: $play_dir"
