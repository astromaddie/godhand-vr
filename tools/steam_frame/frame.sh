#!/usr/bin/env bash
# Install and drive God Hand: Rearmed on the Steam Frame over SSH, following the shared-Frame protocol
# (steam-frame-porting, sharing-frame.md): book it, check nothing else is running, stop only our own process,
# release after. Adapted from the SM3DL port's tools/steam_frame/frame.sh.
#
#   frame.sh install PACKAGE_DIR    claim, copy, register the Steam shortcut, hash-check, release
#   frame.sh disc ISO               copy your disc image to the play folder (once; no booking: nothing is launched)
#   frame.sh disc-link              the VR title: link the flat title's disc image and copy its settings (no copy of
#                                   the disc)
#   frame.sh claim [MINUTES]        book the Frame for a run (default 20)
#   frame.sh start                  launch through Steam with a one-shot diag.env: GS snapshots every
#                                   FRAME_SHOT_EVERY fields (default 600) into the test folder, stop after
#                                   FRAME_RUN_SECONDS (default 600)
#   frame.sh keys KEY[:MS] ...      scripted keyboard input into the game's window (xkey, XTest)
#   frame.sh pad STEP ...           scripted controller input: a virtual gamepad through uinput (vpad.c)
#   frame.sh sample SECONDS         per-thread CPU (top -H), CPU placement, audio streams and the log so far
#   frame.sh shots                  fetch the GS snapshots so far
#   frame.sh stop                   stop our game, fetch the log and snapshots, clean the test files
#   frame.sh release                give the booking back
#
# Everything after claim checks the booking is still ours first. The play folder is ~/.local/share/GodHandFrame
# (GHR.ini, saves, caches, logs, disc.iso); the test files live in its test/ folder.
#
# FRAME_HOST (default frame), FRAME_LOCK (default ~/.local/bin/frame-lock.sh), FRAME_SESSION (booking name),
# FRAME_PURPOSE, FRAME_OUT (default ./frame-run), FRAME_TOOLS (where build.sh put xkey and vpad, ~/build/ghr-frame),
# FRAME_DIAG_EXTRA (more diag.env lines), FRAME_TITLE (default GodHandFrame; GodHandFrameVR is the VR title: the
# same package, the launcher turns stereo on from the folder's name).
set -euo pipefail

host="${FRAME_HOST:-frame}"
lock="${FRAME_LOCK:-$HOME/.local/bin/frame-lock.sh}"
me="${FRAME_SESSION:-godhand-frame}"
purpose="${FRAME_PURPOSE:-God Hand Frame port (flat): install and unattended run}"
title="${FRAME_TITLE:-GodHandFrame}"
dir="/home/steamos/devkit-game/$title"
state=".local/share/$title"
test="$state/test"
binary="[d]evkit-game/$title/GHR"
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
out="${FRAME_OUT:-$PWD/frame-run}"
tools="${FRAME_TOOLS:-$HOME/build/ghr-frame}"

remote() { ssh -n -o ConnectTimeout=10 "$host" "$@"; }

claim() {
    local result
    if ! result=$("$lock" claim "$me" "$purpose" "${1:-20}"); then
        printf '%s\n' "$result" >&2
        exit 1
    fi
    case "$result" in
        "CLAIMED by $me for"*) printf '%s\n' "$result" ;;
        *) printf '%s\n' "$result" >&2; exit 1 ;;
    esac
}

ours() {
    local status
    status=$("$lock" status)
    case "$status" in
        "HELD by $me for"*) ;;
        *) echo "the Frame isn't booked by $me: $status" >&2; exit 1 ;;
    esac
}

guard() {
    # Exit non-zero if any other title or VR app is running.
    local busy
    busy=$(remote "ps -eo args | grep -E '[S]teamLaunch|[t]respasser-frame|[l]epton-steamlaunch|[d]evkit-game/' | grep -v 'devkit-game/$title/' || true")
    if [[ -n "$busy" ]]; then
        echo "Something else is running on the Frame:" >&2
        printf '%s\n' "$busy" >&2
        return 1
    fi
}

appid() {
    ssh -o ConnectTimeout=10 "$host" "python3 - $title" < "$here/frame_appid.py"
}

pid_of() {
    remote "pgrep -f '^/home/steamos/$binary' | head -1"
}

stop_own() {
    local pids
    pids=$(remote "pgrep -f '$binary' || true" | tr '\n' ' ')
    if [[ -n "${pids// /}" ]]; then
        remote "kill $pids; sleep 3; pgrep -f '$binary' >/dev/null && kill -9 $pids || true"
        echo "stopped our own process: $pids"
    fi
}

case "${1:-}" in
install)
    package="${2:?package dir}"
    [[ -f "$package/GHR" && -f "$package/BUILD-METADATA.json" ]] || { echo "not a package: $package" >&2; exit 2; }
    claim 15
    trap '"$lock" release "$me"' EXIT INT TERM
    guard
    remote "pgrep -f '$binary'" && { echo "our game is still running" >&2; exit 1; }
    rsync -a --delete "$package/" "$host:$dir/"
    if ! appid >/dev/null 2>&1; then
        parms=$(printf '{"gameid":"%s","directory":"%s","force_appid":"","argv":["LAUNCH-STEAM-FRAME.sh"],"env":{},"settings":{"steam_play":"0","compat_tool":"SteamLinuxRuntime_4-arm64"},"lepton_args":""}' "$title" "$dir")
        remote "python3 ~/devkit-utils/steam-client-create-shortcut --parms '$parms'"
    fi
    read -r id gameid < <(appid)
    echo "app id $id (game id $gameid)"
    remote "cd $dir && python3 -c 'import hashlib,json;m=json.load(open(\"BUILD-METADATA.json\"));bad=[f for f,h in m[\"files\"].items() if hashlib.sha256(open(f,\"rb\").read()).hexdigest()!=h];print(\"installed copy:\", \"ok\" if not bad else bad, len(m[\"files\"]), \"files\", m[\"source_revision\"][:12], m[\"source_state\"])'"
    ;;
disc)
    iso="${2:?disc image}"
    remote "mkdir -p ~/$state"
    rsync -a --info=progress2 "$iso" "$host:$state/disc.iso"
    remote "sha256sum ~/$state/disc.iso"
    ;;
disc-link)
    [[ "$title" != GodHandFrame ]] || { echo "disc-link is for another title than GodHandFrame" >&2; exit 2; }
    remote "mkdir -p ~/$state && test -f ~/.local/share/GodHandFrame/disc.iso && ln -sfn ../GodHandFrame/disc.iso ~/$state/disc.iso"
    remote "cd ~/.local/share/GodHandFrame && for f in GHR.ini controls.ini; do test -f ~/$state/\$f || cp \$f ~/$state/\$f; done; test -d ~/$state/shadercache_pcsx2 || cp -r shadercache_pcsx2 ~/$state/ 2>/dev/null || true"
    remote "ls -la ~/$state"
    ;;
claim)
    claim "${2:-20}"
    ;;
start)
    ours
    guard
    remote "pgrep -f '$binary'" && { echo "our previous run is still alive" >&2; exit 1; }
    remote "test -f ~/$state/disc.iso" || { echo "no disc image on the Frame: frame.sh disc ISO first" >&2; exit 1; }
    remote "rm -rf ~/$test && mkdir -p ~/$test/shots"
    # The launcher window would wait for a click: straight into the game.
    remote "test -f ~/$state/GHR.ini || printf '[Launcher]\nShow=0\n' > ~/$state/GHR.ini"
    for tool in xkey vpad; do
        [[ -f "$tools/$tool" ]] && scp -q "$tools/$tool" "$host:$test/$tool"
    done
    # One-shot: the launcher sources this and deletes it.
    remote "printf 'export GHR_RUN_SECONDS=%s\nexport PS2X_PCSX2_SNAPSHOT_DIR=%s\nexport PS2X_PCSX2_SNAPSHOT_EVERY=%s\n%s\n' '${FRAME_RUN_SECONDS:-600}' \"\$HOME/$test/shots\" '${FRAME_SHOT_EVERY:-600}' '${FRAME_DIAG_EXTRA:-}' > ~/$state/diag.env"
    read -r id gameid < <(appid)
    remote "printf 'steam://rungameid/%s\n' $gameid > ~/.steam/steam.pipe"
    for _ in $(seq 1 30); do
        sleep 2
        remote "test -f ~/$state/diag.env" || break
    done
    if remote "test -f ~/$state/diag.env"; then
        remote "rm -f ~/$state/diag.env"
        echo "the launcher never read diag.env: the launch didn't start" >&2
        exit 1
    fi
    echo "launched $title ($id)"
    ;;
keys)
    ours
    shift
    pid=$(pid_of)
    [[ -n "$pid" ]] || { echo "the game isn't running" >&2; exit 1; }
    display=$(remote "tr '\\0' '\\n' < /proc/$pid/environ | sed -n 's/^DISPLAY=//p'")
    remote "DISPLAY=$display ~/$test/xkey $*"
    ;;
pad)
    ours
    shift
    remote "pgrep -f '$binary' >/dev/null" || { echo "the game isn't running" >&2; exit 1; }
    remote "~/$test/vpad $*"
    ;;
sample)
    ours
    seconds="${2:-10}"
    mkdir -p "$out"
    pid=$(pid_of)
    [[ -n "$pid" ]] || { echo "the game isn't running" >&2; exit 1; }
    remote "top -H -b -d $seconds -n 2 -p $pid | awk '/^top -/{n++} n==2' | head -45" > "$out/threads.txt"
    remote "grep -E 'VmRSS|Threads' /proc/$pid/status; cat /proc/$pid/task/*/stat | awk '{print \$39}' | sort | uniq -c; taskset -pc $pid" > "$out/placement.txt" || true
    remote "pactl list sink-inputs | grep -E 'Sink Input|application.name|application.process.binary|Corked|Mute|Volume: front' ; pactl get-sink-mute @DEFAULT_SINK@; pactl get-sink-mute frame-speaker-eq-sink" > "$out/audio.txt" 2>&1 || true
    scp -q "$host:$state/logs/run.log" "$out/run.log" || true
    cat "$out/threads.txt"
    ;;
shots)
    ours
    mkdir -p "$out/shots"
    rsync -a "$host:$test/shots/" "$out/shots/"
    ls "$out/shots" | tail -5
    ;;
stop)
    ours
    stop_own || true
    mkdir -p "$out/shots"
    scp -q "$host:$state/logs/run.log" "$out/run.log" || true
    rsync -a "$host:$test/shots/" "$out/shots/" 2>/dev/null || true
    remote "rm -rf ~/$test ~/$state/diag.env"
    echo "log: $out/run.log"
    ;;
release)
    "$lock" release "$me"
    ;;
*)
    sed -n '2,25p' "$0"
    exit 2
    ;;
esac
