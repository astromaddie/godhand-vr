# God Hand VR

God Hand for the Steam Frame, in VR. It's a personal port of [God Hand: Rearmed](https://github.com/God-Hand-Rearmed/God-Hand-Rearmed), which is a native PC build of Clover Studio's God Hand (PlayStation 2, 2006) made by recompiling the game's own code.

I built this for myself and I'm putting it up in case it's useful to someone else. I'm not promising support or a roadmap.

## Install

Download `GodHandVR-v0.1.0-SteamFrame-install.zip` from the [latest release](https://github.com/astromaddie/godhand-vr/releases/latest). It's a full build with nothing from the disc in it. You need your own disc image of the USA release, SLUS-21503, and it has to be that exact version ([DISC_HASHES.md](DISC_HASHES.md) has the hashes). Unzip it and run this on the Frame (Desktop Mode terminal or SSH):

```sh
bash install-godhand-vr.sh --disc /path/to/your.iso
```

Or run `bash install-godhand-vr.sh --frame steamos@frame.local --disc /path/to/your.iso` from a computer that can SSH to the Frame. It adds God Hand VR to your Steam library and copies your disc image to `~/.local/share/GodHandVR`. Steam restarts once. Running it again upgrades and keeps your saves. The release notes have the rest.

## What it is

God Hand: Rearmed turns the game's PS2 code into a native program and draws it with PCSX2's graphics renderer. This repo is that project with two changes on top:

- It builds for the Steam Frame (AArch64 Linux on SteamOS) and runs there flat.
- It has a VR mode. Each field the game draws goes through the renderer twice, once per eye, and every world vertex is re-projected for that eye. The game still runs its own 30 FPS loop; the headset gets the pictures through OpenXR.

The PS2 game never knew about stereo, so the VR picture is rebuilt from what the game sends to the GPU. [docs/VR_ARCHITECTURE.md](docs/VR_ARCHITECTURE.md) has the details and the measurements.

## What VR does

- The camera follows your head. Pitch and roll come from the head, and the game camera turns to where you look.
- Cutscenes and movies play on a cinema screen in front of you, and the pause menu and other full-screen menus open where you're looking.
- Held game cameras (grabs, finishers) are framed on the fight instead of yanking your view around.
- Walls between the camera and Gene dissolve per eye, like the flat game's see-through oval.
- Foveation: each eye's world pass shades less toward the edges, and it can follow your eyes when the runtime gives gaze.
- The Frame's controllers show up as one ordinary gamepad, with haptics.

The settings live in the `[VR]` section of `GHR.ini` (world scale, HUD distance and size, camera comfort, cinema size, foveation). The full table is in the architecture doc.

## What you need

- A Steam Frame.
- Your own copy of God Hand: the USA disc image, serial SLUS-21503. It has to be that exact version. [DISC_HASHES.md](DISC_HASHES.md) has the hashes, and the port refuses any other image.
- A Linux x86-64 machine to build on. I use WSL2 Ubuntu.

No game data is in this repo, and none ends up in the package. The game reads your disc image when it runs, and the recompiled game code is generated on your machine from it.

## Build from source

The short version: generate the game code from your disc the way [docs/BUILDING.md](docs/BUILDING.md) says, then cross-compile with zig.

```sh
export KAMITE_ISO=/path/to/your-disc.iso KAMITE_ALLOW_DOWNLOADS=1
python3 -I build.py generate
python3 -I tools/snr2/snr2.py --iso "$KAMITE_ISO" extract
python3 -I tools/snr2/gen_modules.py
python3 -I build.py modules
python3 -I build.py vu
KAMITE_ZIG=/path/to/zig-0.16.0/zig tools/steam_frame/build.sh
```

`tools/steam_frame/frame.sh` copies the package to the Frame over ssh, registers it as a Steam shortcut and puts your disc image next to it. The VR title is the same package installed as `GodHandFrameVR`; the launcher turns stereo on from the folder's name. The exact commands, paths and the Frame's layout are in [docs/STEAM_FRAME.md](docs/STEAM_FRAME.md).

`frame.sh` follows a booking script I use to share my Frame with other projects. If you don't have one, you'll want to edit it.

## Controls

The Frame's controllers act as one gamepad in GHR's usual Xbox layout.

| Frame Controller | PS2 |
| --- | --- |
| Left Stick | Left stick (click is L3) |
| Right Stick | Right stick (click is R3) |
| D-Pad | D-pad |
| A, B, X, Y | Cross, Circle, Square, Triangle |
| Left and Right Bumpers | L1 and R1 |
| Left and Right Triggers | L2 and R2 |
| View | Select. Hold for 1 s to recentre |
| Menu | Start |

The grips aren't bound.

## What doesn't work yet

- There's no VR settings page. You edit `GHR.ini`.
- The gameplay HUD is still a flat picture projected onto its plane in each eye, so its sprites don't counter-roll with your head.
- 60 FPS in VR is GPU-bound on the Frame. Close-up held cameras in a fight push it into slow seconds. 30 FPS at 3x internal resolution is the setting that holds with margin. The doc has the numbers.
- The intro cutscene's depth of field is slow at high internal resolution.
- The first start compiles shaders, and Stage 1's load runs slow for a few seconds while it does.
- Anything the game doesn't draw (it culls to its own frustum) is black at the edge of the view.

More in "Known defects" and "Known limits of reconstruction" in the architecture doc.

## Credits and license

This is built on [God Hand: Rearmed](https://github.com/God-Hand-Rearmed/God-Hand-Rearmed) and everything it's built on: [LasVola/godhand-recomp](https://github.com/LasVola/godhand-recomp), [PS2Recomp](https://github.com/ran-j/PS2Recomp), [PCSX2](https://github.com/PCSX2/pcsx2) and more. The upstream README, with its full credits, is kept at [docs/UPSTREAM_README.md](docs/UPSTREAM_README.md). The AArch64 pieces come from PCSX2 (including vixl) and [sse2neon](https://github.com/DLTcollab/sse2neon), and the OpenXR headers are Khronos'. Their licenses are in `thirdparty/` and `docs/licenses/`.

The code is GPL-3.0, like upstream ([LICENSE](LICENSE)). God Hand is a trademark of Capcom. This project isn't affiliated with or endorsed by Capcom or Clover Studio.
