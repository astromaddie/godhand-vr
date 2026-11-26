#!/usr/bin/env python3
"""Checks the OpenXR controller bindings in thirdparty/pcsx2-gs/compat/StereoXR.cpp before they reach a headset.

One path the Frame profile doesn't have makes SteamVR refuse the whole profile, and the game then gets no controller
input at all. So every /user/hand/... path in StereoXR.cpp must be a component of the Frame profile, the
right-only and left-only buttons must be on their own hand, and action names and localized names must be unique.

The component list is the Frame controller's (steam-frame-porting controllers.md, and SteamVR's own path table for
/interaction_profiles/valve/frame_controller_valve in vrclient.so, 2026-11-26): the shared controller paths
(thumbstick, its click, trigger, squeeze value, poses, haptics) plus the Frame's own (A, B, X, Y and Menu on the right,
the D-pad and View on the left, bumpers on both). System is the runtime's and never bound.

    python3 -I tools/steam_frame/check_xr_bindings.py        # exit 0: all good
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "thirdparty/pcsx2-gs/compat/StereoXR.cpp"

BOTH = [
    "input/thumbstick", "input/thumbstick/x", "input/thumbstick/y", "input/thumbstick/click", "input/thumbstick/touch",
    "input/trigger/value", "input/trigger/touch", "input/squeeze/value", "input/bumper/click", "input/bumper/touch",
    "input/grip/pose", "input/aim/pose", "output/haptic",
]
RIGHT = ["input/a/click", "input/a/touch", "input/b/click", "input/b/touch", "input/x/click", "input/x/touch",
         "input/y/click", "input/y/touch", "input/menu/click", "input/menu/touch"]
LEFT = ["input/dpad_up/click", "input/dpad_down/click", "input/dpad_left/click", "input/dpad_right/click",
        "input/dpad_up/touch", "input/dpad_down/touch", "input/dpad_left/touch", "input/dpad_right/touch",
        "input/view/click", "input/view/touch"]

FRAME = {f"/user/hand/{h}/{c}" for h in ("left", "right") for c in BOTH}
FRAME |= {f"/user/hand/right/{c}" for c in RIGHT}
FRAME |= {f"/user/hand/left/{c}" for c in LEFT}


def main() -> int:
    text = SOURCE.read_text(encoding="utf-8")
    problems = []
    paths = re.findall(r'"(/user/hand/(?:left|right)/(?:input|output)/[^"]+)"', text)
    if not paths:
        problems.append("no binding paths found in StereoXR.cpp")
    for p in sorted(set(paths)):
        if p not in FRAME:
            problems.append(f"not a Frame profile component: {p}")
    if not re.search(r'"/interaction_profiles/valve/frame_controller_valve"', text):
        problems.append("the Frame profile isn't suggested")
    makes = re.findall(r'MakeAction\(g_act\.\w+,\s*"([^"]+)",\s*"([^"]+)"', text)
    names = [m[0] for m in makes]
    locs = [m[1] for m in makes]
    for label, items in (("action name", names), ("localized name", locs)):
        for item in sorted({i for i in items if items.count(i) > 1}):
            problems.append(f"duplicate {label}: {item}")
    for n in names:
        if not re.fullmatch(r"[a-z0-9_.-]+", n):
            problems.append(f"action name {n} isn't lower case path characters")
    for p in problems:
        print("FAIL", p)
    print(f"{len(set(paths))} paths, {len(makes)} actions checked against the Frame profile: "
          f"{'ok' if not problems else str(len(problems)) + ' problems'}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
