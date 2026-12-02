# God Hand on the Steam Frame

2026-11-26. GHR built natively for the Frame (AArch64 Linux, SteamOS), installed as a Steam shortcut called
`GodHandFrame` and run flat. This is the base the VR work builds on.

## What it is

The same GHR as the x86-64 Linux build, cross-compiled from x86-64 Linux (WSL2 Ubuntu here) with zig 0.16 for
`aarch64-linux-gnu.2.31`. libc++ is static, so the binary needs glibc 2.31 or newer, the Vulkan loader and the X11
libraries SDL3 and GLFW open, which the Frame's SteamOS and Steam Linux Runtime 4 both have.

What changed for ARM64, all behind an aarch64 check so the x86-64 build is the same as before:

- `cmake/toolchains/linux-arm64-frame.cmake` and `tools/steam_frame/zig-cc` / `zig-c++`: zig for aarch64 with the
  Steam Runtime sniper ARM64 sysroot's headers (X11, ALSA, PulseAudio, Wayland, libudev). zig's own libc headers come
  first, so glibc stays at 2.31.
- `thirdparty/sse2neon/`: sse2neon 1.9.1 plus one-line `xmmintrin.h`, `smmintrin.h`, etc. that include it. The ~30
  runtime files that use SSE build unchanged. 1.9 matters because its `_mm_cvttps_epi32` gives x86's 0x80000000 on
  overflow (NEON saturates), and the VU `ftoi` code relies on that. `_mm_setcsr` maps the rounding mode and FTZ/DAZ
  onto FPCR, so the PS2's round-to-zero setup carries over.
- `-ffp-contract=off` on AArch64. clang fuses `a*b+c` into FMA there by default, which x86-64 without `-mfma` never
  does, and that would change the PS2's float results.
- PCSX2's GS: no port needed. PCSX2 has had ARM64 support for a while, it just wasn't in the trimmed copy. I copied
  PCSX2's own ARM64 files from the same commit (`2954ebe`): the NEON `GSVector4_arm64.h` / `GSVector4i_arm64.h`, the
  vixl SW code generators, `arm64/AsmHelpers` and `3rdparty/vixl`. The x86 `GSVector` headers in the tree are
  byte-identical to that commit, so the port's GS changes needed nothing on the ARM64 side.
  `thirdparty/pcsx2-gs/CMakeLists.txt` picks them on AArch64 and sets 4 KB pages and 64-byte cache lines (PCSX2's ARM64
  defaults are Apple's 16 KB and 128).
- `PS2X_LOG_FPS=1` writes the FPS Counter line (game frames, presents, emulation speed, worst frame) to the log once a
  second. Handy for runs nobody watches.

## Building

The game code is generated on the host exactly as `docs/BUILDING.md` says, then only the CMake build is
cross-compiled:

```sh
export KAMITE_ISO=/path/to/your-disc.iso KAMITE_ALLOW_DOWNLOADS=1
python3 -I build.py generate
python3 -I tools/snr2/snr2.py --iso "$KAMITE_ISO" extract
python3 -I tools/snr2/gen_modules.py
python3 -I build.py modules
python3 -I build.py vu
KAMITE_ZIG=/path/to/zig-0.16.0/zig tools/steam_frame/build.sh     # work dir: ~/build/ghr-frame
```

`build.sh` downloads and pins the sniper ARM64 sysroot, reuses the host build's FetchContent sources, builds
`RelWithDebInfo` with `KAMITE_RELEASE=ON`, strips the debug info into `~/build/ghr-frame/debug/`, checks the ELFs
(`validate_elf.py`: AArch64, glibc at most 2.31, no libstdc++) and writes `~/build/ghr-frame/package/GodHandFrame/`
with `BUILD-METADATA.json` (source revision and the SHA-256 of every file). It also builds two test tools that stay
out of the package, `xkey` and `vpad` (below).

I built in a plain copy of the tree on WSL's own filesystem, not in the Windows checkout: it's much faster than
`/mnt/d`, and the generated code and everything else made from the disc then never sits next to the git tree. On a
Windows checkout the shell scripts come out with CRLF line endings; `.gitattributes` now pins `tools/steam_frame/` to
LF, but `tools/linux/zig-*` still need `sed -i 's/\r$//'` in the copy.

Times on an i9-9900K, `-j12`: generate and the SNR2/VU steps about 7 minutes, the cross build about 20 minutes from
scratch (most of it is the 10,600 generated files; configure alone is a few minutes because every zig try-compile is
slow). The package is 171 MB.

The package never holds anything from the disc. GHR reads the image at run time.

## Deploying and running

`tools/steam_frame/frame.sh` follows the shared-Frame booking (`frame-lock.sh`): it claims, checks nothing else runs,
stops only its own process and releases.

```sh
F=tools/steam_frame/frame.sh
$F install ~/build/ghr-frame/package/GodHandFrame   # copy, register the GodHandFrame shortcut, hash-check
$F disc /path/to/your-disc.iso                       # once: ~/.local/share/GodHandFrame/disc.iso on the Frame
$F claim 15
$F start                 # Steam launch, one-shot diag.env: GS snapshots, stops by itself after FRAME_RUN_SECONDS
$F pad start wait:3000 a # controller input through a virtual pad (vpad)
$F keys Escape space     # keyboard input through XTest (xkey)
$F sample 20             # per-thread CPU, placement, audio streams
$F stop; $F release
```

On the Frame:

- install folder `~/devkit-game/GodHandFrame`, Steam shortcut `GodHandFrame` (app id 4092219686), compat tool
  `SteamLinuxRuntime_4-arm64`, started by `LAUNCH-STEAM-FRAME.sh`;
- play folder `~/.local/share/GodHandFrame` (`KAMITE_HOME`): GHR.ini, controls.ini, saves, caches, logs
  (`logs/kamite.log`, `logs/run.log`), and the disc image as `disc.iso`. The launcher passes `--iso` when it's there.
  `frame.sh start` seeds GHR.ini with `[Launcher] Show=0` so a launch goes straight into the game.

`vpad` creates a gamepad through `/dev/uinput` (the steamos user is in the input group). It uses pid.codes' test ids
(1209:0001). With an Xbox 360 id, Steam Input grabbed it and made its own virtual pad instead, and GHR never saw it.

## Releases

`tools/steam_frame/release/make_release.sh VERSION ~/build/ghr-frame/package/GodHandFrame OUT` zips the package as
`GodHandVR-v<VERSION>-SteamFrame-install.zip` with `install-godhand-vr.sh`, `steam_shortcut.py` (the same one
FrameZDoom's installer uses) and a README.txt, and writes SHA256SUMS. It refuses anything that looks like it came
from the disc.

The installer runs on the Frame, or from a computer with `--frame steamos@<host>`. It needs no devkit tools: it copies
the package to `~/Games/GodHandVR`, checks every file against `BUILD-METADATA.json`, and adds an ordinary Steam
shortcut called God Hand VR (compat tool `SteamLinuxRuntime_4-arm64`, the repo's cover, logo and icon) by rewriting
`shortcuts.vdf` with Steam stopped for a moment. The play folder is `~/.local/share/GodHandVR`. A fresh one gets a
GHR.ini with `[Launcher] Show=0` and `InternalResolution=3`; `--disc` copies the image there as `disc.iso`. Running it
again replaces the program folder and leaves the play folder alone. `--uninstall` takes the shortcut and the program
folder out. `GODHAND_FOLDER` and `GODHAND_NAME` install under another name for tests (the folder has to end in VR).

## Measured on the Frame (2026-11-26)

All from a Steam launch of commit `9c7a940`, flat, 1920x1080 window, PCSX2 GS on Vulkan (Turnip, Adreno 750) at 3x
internal resolution, Normal difficulty, Stage 1.

- Boot: first frame 741 ms after the GS opened, 72 shaders compiled on the first start. The title shows about
  20 s after launch with Intro Skipper off, a few seconds with it on.
- Title: game 30 FPS, 60 presents a second, emulation speed 100%, no vblank time dropped.
- Stage 1 street fight, 74 s of fighting (run 5): game 30.0 FPS on average (29 to 31), 60 presents a second (59 to 60),
  speed 100% (lowest second 98%), worst frame 35 ms typically and 54 ms at most. 22.7 ms of vblank time dropped over
  the whole stretch. Audio: about 48,000 samples a second produced and requested, 0 underruns, through PulseAudio.
  Two slow seconds (24 FPS, 79% speed) happened while the stage loaded and compiled its shaders on the first start.
- Per-thread CPU in the fight (`top -H`, 20 s, % of one core): GameThread 43%, a second GameThread 31%, VUThread 20%,
  GSThread 19%, GIFThread 6%, the rest under 2%. The EE thread itself reports 29% CPU. The process can use cpu3-7, as
  Steam gives every game; RSS about 500 MB.
- Input: scripted keyboard (xkey) and a scripted controller (vpad, seen by SDL as `SDL-0: GHR test pad (vpad)`) both
  took the game from the title through New Game, Normal and the intro into Stage 1, and the fight inputs land (enemies
  go down, gold drops).

GHR runs God Hand at its own 30 FPS with a lot of headroom: the busiest thread is under half a core.

I didn't compare against a PC run this round.

## What's left

- The Frame's own controllers from a Steam launch. Only the SDL path is proven, with a virtual pad. The real
  controllers come through Steam Input's virtual gamepad, which only shows up while they're awake.
- On the Frame GHR thinks it's on a Steam Deck (`Steam Deck detected` in the log), because Steam sets `SteamDeck=1`
  for every game here. It only picks the Deck's starting window and scale, but the Frame should get its own.
- The release GHR.ini that GHR writes has `[Sound]` keys its own loader then calls unknown (`unknown setting [sound]
  Mode (ignored)`). That's not ARM-specific; I haven't looked at the x86 build for it.
- FPCR's FZ flushes denormal inputs and outputs together and before rounding, where MXCSR has separate FTZ and DAZ
  after rounding. Nothing in these runs looked off, but I haven't compared game state against the x86 build frame for
  frame (the replay cases in `tools/fps60` would do it).
- The rest of the game, saves across a reinstall, and the 60 FPS option.

## VR (stage 2, started 2026-11-26)

The design and its numbers are in `docs/VR_ARCHITECTURE.md`. In short: each field's GIF stream goes through the GS
twice, once per eye, and every world vertex is re-projected for that eye from its X, Y and Q before the GS sees it.
`PS2X_VR_STEREO` turns it on (off by default, so `GodHandFrame` and the PC build draw exactly as before).

The VR title is the same package installed as `GodHandFrameVR` (the launcher turns stereo on from the folder's name).
Its play folder is `~/.local/share/GodHandFrameVR` with a link to the flat title's disc image, not a copy:

```sh
FRAME_TITLE=GodHandFrameVR FRAME_SESSION=... tools/steam_frame/frame.sh install ~/build/ghr-frame/package/GodHandFrame
FRAME_TITLE=GodHandFrameVR tools/steam_frame/frame.sh disc-link
```

The virtual pad didn't reach the game from the new shortcut in my runs (the keyboard did), so check Steam Input's
setting for that shortcut before trusting `frame.sh pad` there.

### Round 2 (2026-11-26): the headset

- `GodHandFrameVR` is a real OpenXR app now. The runtime makes PCSX2's Vulkan instance and device, the GS copies each
  field's two eye pictures into 2160x2160 swapchains, and an eye thread paced by `xrWaitFrame` submits them with the
  poses they were drawn for. The details are in `docs/VR_ARCHITECTURE.md`.
- `build.sh` builds Khronos' OpenXR loader (SDK 1.1.63, pinned) with the same zig toolchain and puts it in the package
  as `lib/libopenxr_loader.so.1`. The Steam Linux Runtime container doesn't have one on the library path, which is
  why other ports on the Frame ship their own too. Only the VR title opens it.
- The player camera turns where your head looks and draws 120 degrees tall, so the eyes are full of game instead of
  black. GHR.ini `[VR]` has the settings (`world_scale`, `hud_distance`, `level_pitch` and the rest).
- Fixed: the teal blobs and corner wedges (the game's fog pass painting what the world didn't cover, and dust
  billboards placed 1 m from the camera), the boot logos, title and Dolby screen coming out as tilted planes (they're
  drawn with Q = 1 and were taken for world), and the fields skipped with a transfer mid-flight (0 in about 62,000
  now).
- Not fixed: with the headset loop on, the Stage 1 fight ran at 70 to 80% speed in my forced-render runs, while the
  same build without it held 100%. The busy numbers are all low, so I haven't found where the GS thread waits yet.
- Scripted input into the fight with the keyboard: Escape at the title, Space for New Game, Space for Normal once its
  menu is up (it takes about 12 s), then one Escape and Space to skip the intro. A second Escape lands in the pause
  menu, which is what sent the earlier runs into the Techniques screen.

### Round 3 (2026-11-26): full speed with the headset

- The fight runs at 30 FPS, 60 fields and 100% with the OpenXR loop on now (was 70% on average). Per-call timing on
  the GS thread (`[vr-gs]`) showed the wait: the flat window's FIFO present. With SteamVR's compositor running,
  acquiring the next window image waited out whole display intervals, up to 33 ms, and took 75% of the GS thread's
  time. The OpenXR swapchain calls were a few ms per 10 s, so it wasn't the swapchain. While the headset shows the
  eyes the flat window isn't presented any more (`PS2X_VR_MIRROR=1` brings it back).
- `PS2X_VR_FORCE_HZ=90` paces the eye thread at 90 Hz in forced standby with a stand-in for the compositor's copies.
  The fight held 99.9% with it, and 99.8% with the queue lock held 4 ms longer a frame. Numbers and what the stand-in
  doesn't cover are in `docs/VR_ARCHITECTURE.md`.
- The HUD plane is 60 degrees tall by default now (`hud_fov`, was 40), so the life gauge and the radar sit out toward
  the corners instead of crowding Gene.
- The billboard depth fit is the same in both eyes now and leaves clipped vertices out. It didn't fix the teal blob
  under Gene, which turned out to be a draw reading memory inside the depth target. That and the pause menu's teal
  background are still open (VR_ARCHITECTURE.md, Known defects).
- The scripted route that works from the VR title: Escape about 22 s after launch, then Space every 3 s six times,
  then `w`/`d`/`s`/`a` with Space to fight. The longer waits I tried first sat on the title.

### Round 4 (2026-11-26): shadows, the pause menu, focus and recentre

- What 0x2600 is: the blob shadow's texture (white, alpha 0x13 to 0x26, a 16-triangle disc per fighter), not a
  capture. The new transfer log (`[vr-xfer]`) shows it uploaded once (64x32) and nothing else writing it. Most shadows were already drawn as
  billboards. The one that wasn't was a shadow close to the camera with clipped vertices (Z near 0, X and Y around
  -1800): one bad vertex sent it to the 2D rule, and there it stayed at the game's screen spot. Those vertices are
  dropped now and the shadow is re-projected like the others.
- The teal patch round 3 put on that shadow is something else: it sits just right of the life gauge, at the gauge's
  height wherever you look, so it's part of the HUD. It's still there (`docs/VR_ARCHITECTURE.md`, Known defects).
- 0x3800 isn't a capture either. It's where the game uploads its UI textures, and the pause menu is one full-frame
  picture from there. On the PS2 it covers the screen; in an eye it's a panel on the HUD plane with the scene buffer
  round it, which comes out fog teal. I tried putting each eye's last world picture in first, dimmed; the dumps didn't
  change, so it's off unless `PS2X_VR_PAUSE_WORLD=1` and the pause is still teal round the menu.
- Recentre: hold View for 1 s. Pause: the game holds while the headset session isn't focused (standby, the SteamVR
  menu) and runs on when it is. Both go through the SDL pad and the runtime's own pause, so play input is untouched.
- Cutscenes on a cinema: the detection is the game's own EVENT flag; the plan is in `docs/VR_ARCHITECTURE.md`. Not
  built yet.
- The fight with eyes paced at 90 Hz (`PS2X_VR_FORCE_HZ=90`), 123 s from the stage loading, pause included: game
  30.0 FPS on average (28 at the lowest second), 60.0 fields (59), speed 100.0% (99). Eye thread 85.6 frames a second,
  0.07 ms of CPU a frame, PCSX2's GPU 8.2 ms a present, the replay 2.9 ms a field, 0 skipped fields. Per thread (top
  -H, 20 s): GameThread 43%, GameThread 32%, GSThread 32%, VUThread 21%, GIFThread 6%, VREyes 1% and 1%.
- Steam Input for the VR shortcut is a per-shortcut setting in Steam's own config, which Steam rewrites while it runs,
  so I didn't touch it from the Frame side. In Steam on the Frame: `GodHandFrameVR`, Properties, Controller, Steam
  Input on (Default).

### Round 5 (2026-11-26): no teal, and the cutscene cinema

- The teal beside the life gauge wasn't the HUD. It was the port's own see-through oval (`PS_SEE_THROUGH`, walls
  between the camera and Gene dissolve in a checkerboard). It works out where each pixel is in the world from the flat
  camera's screen and inverse matrix, which is wrong in a re-projected eye, so it punched a checkerboard oval into the
  ground in front of Gene and the field's teal clear showed through. Found by reading the scene's colour and depth at
  one pixel before every draw (`PS2X_VR_PROBE`): the ground draw covered it, the depth was free, the texture's alpha
  was all 0x80, and it still didn't write every other pixel. It's off in Full and ipd modes now, kept in identity.
- Every field opens by clearing the scene to the fog teal. Whatever an eye sees that the game didn't draw (round a menu
  on the HUD plane, outside a cutscene camera's view, round the cinema) showed that teal. That clear is opaque black
  in the eyes now. Title, pause menu and fight dumps have no teal left.
- The pause menu is an 8-bit full-frame picture the game uploads to 0x3800 every field (the panel over brick), on the
  HUD plane over black now. It's the whole flat screen, so nothing of the game's is lost. The frozen-world paste from
  round 4 is gone.
- The Continue screen's tilted card is the same thing as the cutscenes': a non-player camera's narrow view seen from
  the eye, teal round it. With the opaque clear it's on black. I didn't get to a death this round to dump it.
- Cutscenes go on a cinema screen (3 m ahead, 3.6 m wide) from the game's EVENT and MOVIE flags, in stereo from the
  game's own camera with the eyes 64 mm apart. The flag clears a field before the last cutscene picture, so the cinema
  holds 8 fields after it. Details in `docs/VR_ARCHITECTURE.md`. GHR.ini `[VR] cutscenes = cinema|immersive`.
- The fight with eyes paced at 90 Hz, 65 s of it: game 30.0 FPS (30 at the lowest second), 60.0 fields (60), speed
  100.0% (100). Eye thread 85.4 to 86.4 frames a second, 0 missed, 0.06 to 0.07 ms of CPU a frame. PCSX2's GPU 5.0 to
  7.2 ms a present, the replay 3.0 ms a field, 0 skipped fields. Per thread (top -H, 20 s): GameThread 42%, GSThread
  31%, GameThread 30%, VUThread 19%, GIFThread 5%, VREyes 1%.

### Round 6 (2026-11-26): a clean cinema, see-through per eye, camera cuts

- The cinema was a lopsided card (round 5 put every vertex on the screen in the eye's view and clipped with the GS
  scissor, a bounding box, so the game's guard band showed and the corners spilled with the head turned). Now each
  eye's GS frame is just the flat picture seen from 32 mm to the side, and the eye thread submits it as a projection
  layer of its own: pose at the eye facing the way the screen faces, fov from the screen's corners. The compositor puts
  it on the rectangle exactly. I checked that offline: the logged layer fov, composited the way a projection view maps,
  lands on the ideal 3.6 m by 2.7 m rectangle 3 m ahead with the head straight and turned 30 degrees.
- Fades: SteamVR's `vrclient.so` on the Frame has no colour scale extension, so the fade is a view-space quad showing
  one cell of a tiny swapchain of black cells (alpha k/32). Black at once on each switch, 0.08 s hold, 0.25 s up; the
  cinema's last 8 fields fade out over 0.12 s first.
- Death, Continue, grabs and the roulette open on cameras that aren't the player's, and in the eyes they came out as
  a tilted card (seen in run a1: the death sequence and the Continue screen). camera.cpp now flags which camera it
  sends, and two fields running of another camera go to the cinema too. Run c1's grabs, death and Continue are clean
  pictures on the screen now. The first field of a switch can still be the old picture, under the fade's black.
- The see-through oval works per eye. Each eye gets its own world-to-screen inverse (built the way the re-projection
  moves a vertex, with the game matrix's own depth row), the oval's centre and radii in its view, and its own eye
  position; camera.cpp sends Gene's middle with the oval. Dumps behind a wall open it round Gene in both eyes, and the
  open ground has no holes. It's back on in Full mode.
- The recentre buzzes the pad that held View (0.6 for 80 ms through SDL's rumble).
- Reached and dumped: the opening cutscene, the title, grabs, the roulette (on the cinema, it opens on its own
  camera), death and the Continue screen, and the pause menu at a 30 degree head turn. Not reached: a level-up (my
  keyboard fight only jumps and walks, and I couldn't tell whether vpad's scripted attacks reached the game; Gene died within about 30 s either way) and a shop.
- The fight at 90 Hz paced eyes (run c1, 96 s from the fight's start): game 30.0 FPS (28 at the lowest second), 60.0
  fields (59), speed 100.0% (99). Eye thread 85.4 to 86.9 frames a second, 0 missed, 0.06 to 0.07 ms of CPU a frame.
  PCSX2's GPU 6.3 to 9.2 ms a present (5.0 to 7.2 in round 5; the oval's shader is back on in the scenery draws), 0
  skipped fields. Per thread (top -H, 20 s): GameThread 43%, GSThread 35%, GameThread 32%, VUThread 21%, GIFThread 6%,
  VREyes 1%.

### Round 7 (2026-11-26): the rest of Stage 1's screens

- Full-screen menus (the pause menu and its pages, the shops, the save screen, the title) used to sit on the gameplay
  HUD's plane, so with the head turned the pause menu opened off to the side. `menu_buttons.cpp` now tells the GS when
  one is up, and the GS turns the menu's plane to the head's yaw as it opens (and again after a recentre), then holds
  it there till it closes. The gameplay HUD still follows the game's heading. Dumps with the head at 45 degrees show
  the old one off to the side and the new one straight ahead.
- The see-through stripes: I put the flat game's own picture beside the eye at 1:1 and it has the same banded dither.
  It's the game's look, so nothing changed.
- The dark hard-edged patches on the ground in the fight are the buildings' shadows. The same scripted fight in
  identity mode (the flat camera through the same pipeline) has the same hard shadows.
- Attacks in scripts: the mouse buttons through `xkey` reach the game (square and triangle), which got a level-up
  (Lv 1 to Lv 2) in a scripted fight.
- `KAMITE_ROOM_JUMP=104:0` runs the F2 room jump to Elvis's room once Gene has been in play a while. From the first
  street that ends level 1-1 and opens the map screen, so a script with `KAMITE_CHEATS=god=1+onehit=1` reaches the
  map, the shop, Elvis and Stage 1's clear in a few minutes.
- Checked in both eyes: the map screen, the shop room, the shop's menu, the buy pages (they open on the shop's own
  camera, so they go on the cinema), Elvis's intro and fight, the Stage 1 ending cutscene, the map for Stage 2, the save
  screen and the memory card prompt. All clean and matching in both eyes.
- One fix: the map screen after the room jump left its NEXT line at the flat screen spot, outside the menu, low in the
  view. The game draws its font pages into small buffers at 0x3900..0x3B00, so the text sprites counted as "reads a
  picture" and stayed flat. A sprite smaller than the screen that only reads pages 128 pixels wide or less now goes on
  the HUD plane. After the fix the line sits under the map in both eyes.
- The shop has a teal-lit patch of floor under its teal lamp, in both eyes. It's lit floor, not a hole.
- Not reached: the results screens between Elvis and the map (my script skipped through them).
- The fight at 90 Hz paced eyes (run s4, 150 s): game 30.0 FPS (28 at the lowest second), 60.0 fields (59), speed
  100.0% (99). Eye thread 85.5 to 86.5 frames a second, 0 missed, 0.05 to 0.08 ms of CPU a frame. PCSX2's GPU 6.2 to
  9.6 ms a present, 0 skipped fields. Per thread (top -H, 20 s): GameThread 38%, GameThread 28%, GSThread 21%,
  VUThread 15%, GIFThread 4%, VREyes 1%. The stage load before it dips to about 72% for a few seconds while shaders
  compile on a fresh install; round 3's runs had that too.

### Round 8 (2026-11-26): the controllers as a normal gamepad

- The Frame's controllers now reach the game through OpenXR actions on the Frame profile, in GHR's own pad layout, as
  SDL-0. No Steam Input setting is needed. The table and how it works are in `docs/VR_ARCHITECTURE.md`, "Controls".
- From a Steam launch of `GodHandFrameVR` (run p1): `suggest /interaction_profiles/valve/frame_controller_valve (20
  bindings, with the stick clicks): XR_SUCCESS`, `controller actions attached`. The active profile was `none` on both
  hands at first, then `/interaction_profiles/valve/frame_controller_valve` on both once the headset was in use.
  Steam Input's own pad still showed up in SDL as `Steam Frame Controllers`; the OpenXR pad merges into the same slot.
- The run fed scripted action values (`PS2X_VR_PAD_SCRIPT`) and also got real presses from the controllers: left stick
  sweeps, A, B, X, Y and Menu that no script sent. Both went through the same snapshot. Together they took the game
  from the title into Stage 1 (room r100 loaded), through the fight to Lv 2, the pause menu and back, and the View hold
  recentred (`[vr] recentre: View held for 1 s`). The two kinds of input are mixed in that log, so I can't say which
  presses moved which menu.
- That View hold also quick-saved a state on release, because GHR's Select command saves on release by default. A
  hold that recentres doesn't save any more; a tap still does.
- The eye thread with the actions synced every frame: 0.40 to 0.47 ms of CPU a frame, 71 to 72 frames a second at
  72 Hz, 0 to 9 missed per 10 s. I don't have a run at 72 Hz from before the actions to compare against.
- `tools/steam_frame/check_xr_bindings.py` checks the suggested paths against the Frame profile's components (from
  SteamVR's own path table for it). A path moved to the wrong hand and a duplicated localized name both fail it.
- The changed runtime and GS files also build for x86-64 Linux (checked with zig, object only).

### Round 9 (2026-11-26): three things from my first headset session

- Cutscenes were 4:3 on the cinema screen and squeezed, since the game shows them 16:9 (`AspectRatio=16:9`). The
  screen now keeps `cinema_width` and takes its height from the picture's shape as the flat window has it: 3.6 by
  2.02 m. A face from the title's attract scene drawn onto the old and new screen shows the old one tall and narrow.
  `cinema_aspect` overrides it.
- Grabs, suplexes, finishers and the roulette no longer jump to the cinema. While a stage plays, another camera's
  update is built from the player's view aimed at Gene with the head's turn, so they play in front of you, culled for
  that view, with the see-through oval. Story cutscenes and movies still go to the cinema. In run b7 six of these
  were held (`[vr] scene: game camera held on the player's view, immersive, from field N`) and the stage had no
  cinema switch after the title. `game_cameras = cinema` gives the old behaviour.
- The enemies that never died were the test run's `nodeath` cheat, in a run I ended up putting the headset on for. Now a test run
  quits when the session goes visible or focused (someone has the headset on): the pad script stops at once, the log
  says so three times, and the game stops cleanly in about 0.2 s. The self-test (`PS2X_VR_GUARD_SELFTEST`) ended runs
  b1, b2 and b3 that way with exit code 0. My run scripts also poll for state 4 or 5 and stop. Runs with the headset off stay at
  state 3, so none of them trip it.
- The fight at 90 Hz paced eyes with a 0.09 s span: 30.0 FPS, 60.0 fields, 100.0% (lowest second 28, 56, 95), 0
  skipped fields. Details and why the span changed are in `docs/VR_ARCHITECTURE.md`.
- The changed runtime, GS and game files also build for x86-64 Linux (zig, objects only).

### Round 10 (2026-11-27): held game cameras that show the move

- I traced what the held cameras are. 0x463970 is the camera manager's parts camera (the roulette, punishes,
  suplexes); its own look point is on Gene or the enemy he holds. 0x463580 is its motion camera, started only by
  `cScenario_startCamMotion`: in Stage 1's fight it's a scripted shot of the stronger enemy walking in, 20 m from Gene.
  That's why round 9's hold on Gene showed open ground.
- The held view is now framed on the fight's middle (Gene and the enemy he's fighting), far enough back to fit both,
  and its eye comes in along its line to the fight until that line clears the stage's collision. Round 9's made-up eye
  sat behind a wall for a whole grab in run a1.
- The scenario's shots keep the player camera's own view. Showing the shot itself needs a 20 m jump with a fade,
  so I've left that for now.
- No see-through oval during a hold. With it on, a fence or a boardwalk just in front of the eye dissolved into a band
  across the lower half of the eye: up to 96% of it in my runs, 0.6 to 3.1% now (run a6, measured on the dumps).
- The GS gets a held camera from its first update; it used to wait 100 ms, so a hold's first 3 fields were rebuilt
  with the player camera's matrix.
- The pad script steps on paced eye frames too, so FORCE_HZ=90 runs at the full rate with a script: 30.0 FPS,
  60.0 fields, 100% (lowest second 29, 59, 99), 0 skipped fields, eyes at 85.5 to 86.7 a second.
- Left: in the suplexes the two fighters drop out of the picture by the 40th field though the game puts them in
  front of the eye. `PS2X_VR_HOLD_TRACE=1` logs the cameras, Gene, the enemies and the held eye for it.

### Round 11 (2026-11-27): resolution and frame rate

- I measured the Stage 1 fight at 90 Hz paced eyes for 3x and 4x at 30 FPS and 3x at 60 FPS (`Fps60=1`). Only 3x at
  30 FPS holds full speed: 4x drops to 70 to 75% at its worst second and 3x at 60 FPS to 67%. The GPU is the limit
  (a Turnip trace at 4x puts it at about 880 ms a second). The numbers are in `docs/VR_ARCHITECTURE.md`. The VR
  defaults stay `InternalResolution=3` and `Fps60=0`.
- The eyes' targets are swapped now, not copied four times a field. That took about 6% off PCSX2's GPU time at 4x.
  Two other things I tried didn't help and aren't in: depth of field off, and turning the game's full-frame depth
  writes into real depth clears (slower, 15.7 against 12.0 ms a present).
- 60 FPS works in VR as in the flat game: 60 game frames a second in play, 30 in cutscenes, every field replayed,
  held cameras updating every 16.7 ms, scene switches, menus and the cinema as at 30. The held view's eases step
  the same per second at either rate. It's the GPU that can't keep up with it at 3x yet.
- Suplexes keep Gene and the thrown enemy in view to the end of the hold. The hold used to put the camera's own
  values back right after its update, and whatever reads them later in the frame got the game's shot. Now they go
  back at the camera's next update (`PS2X_VR_HOLD_KEEP=0` for the old way).

### Round 12 (2026-11-27): less GPU per eye

- I traced where PCSX2's GPU time goes at 4x and matched the Turnip passes to the game's draws (`PS2X_VR_DRAWLOG`
  fields now log the Vulkan render passes too). Two things were pure waste in VR. The vsync ran a full-res FXAA pass
  for the flat window, which nobody sees with the headset on (the eyes are the GS targets, they never had FXAA). And
  the game's frame-end copy into the display buffer also wrote one depth value over the whole depth buffer, which the
  next frame clears before anything reads it. That depth write is now PCSX2's own deferred clear, and the copy draws
  without depth. Both are stereo only.
- At 4x that's 32.5 ms of GPU a game frame down to 26.3 (Turnip traces), and PCSX2's time a present went from 15.8 to
  11.3 ms (from 12.0 in round 11's run). At 3x it's 7.3 to 6.1 ms. I checked the depth change in identity mode with it
  in one eye only: the eyes differ by single edge pixels, the same noise identity always had.
- 4x at 30 FPS holds in a cool run now (c2: 30.0 FPS, 100%, lowest second 97%) but not once the GPU is warm (c3:
  lowest second 83%). 3x at 60 FPS reaches 59.6 FPS but drops to 80% at its worst second. Neither has the margin a run on the head needs, so the play folder stays at 3x and 30 FPS, which now runs with more than half of each field's GPU
  time to spare. The rest of the cost is the world pass and the game's post effects at the internal resolution; I
  didn't find more that's waste without changing the look. The numbers are in `docs/VR_ARCHITECTURE.md`.
- The scenario hold's one-eye dither is fixed. The game sends the see-through oval from its own thread, and a hold
  switching it off could land between the two eyes' passes. Both eyes now use the oval as the left pass first saw it.
- Posts and railings right at a held eye go away now. The eye steps in while short lines fanning out from it hit
  collision, and a hold dissolves scenery within 1 m of the eye (never the fighters or the ground, and the
  floor is always further than that, so round 10's band stays away: 0.9 to 7.8% of the lower half). The dissolve
  starts on the hold's second field.

### Round 13 (2026-11-27): foveated eyes, and 4x

- Each eye's world pass now renders with a Vulkan fragment density map: full shading in the middle, coarser toward
  the edges, where the planar eye picture already has up to 3.4 times the middle's pixels per degree. The map comes
  from the eye's own fov tangents. `GHR.ini [VR] foveation` picks the level (0 off, 2 the default). Details in
  `docs/VR_ARCHITECTURE.md`.
- Turnip only foveates tiled passes and takes one density per bin, and it bins a 4x eye 4 across and 3 down. So the
  middle two columns of the top two rows stay full and the outer bins shade at half. In an exact A/B (identity
  mode, one eye foveated) that's 19% off the world pass. The post passes stay unfoveated: a map forces them tiled and
  they got dearer.
- The middle 30 degrees of each eye is pixel for pixel the same picture. Resampled to the panel's density the
  foveated eye differs in 0.1 to 0.3% of pixels and I couldn't spot it. Level 3 saves 40% of the world pass but
  stair-steps Gene's coat in the lower bins, so it's there but not the default.
- 4x at 30 FPS holds back to back now (lowest second 97% and 95%, 0 seconds under 95%, 5.6 to 6.5 ms spare a field),
  and still didn't without foveation in the same session (lowest 84%). 5x drops to 54%. The play folder's GHR.ini
  now has `InternalResolution=4`; nothing else in it changed.

### Round 14 (2026-11-27): foveation that follows the eyes

- The dense part of each eye's world pass now sits where you look. The game turns on `XR_EXT_eye_gaze_interaction`,
  reads the gaze with the eye poses each frame and moves each eye's density map to it, on a small leash so tracker
  noise doesn't move it. A blink holds it for 0.3 s, and a longer loss eases back to round 13's fixed map in half a
  second. `GHR.ini [VR] gaze_foveation=0` keeps the fixed map. Details in `docs/VR_ARCHITECTURE.md`.
- With a made-up gaze in the middle or at the lower left edge, the picture round the gaze is pixel for pixel the full
  one, and the dense bins follow a sweeping gaze without flicker from field to field. At 5x and level 3 the world pass
  costs 44% of the unfoveated one with the gaze in the middle.
- The tracker's gaze is valid in every eye frame with the headset on, but each sample is about 64 ms old by the
  display time it's read for, so the dense region lands roughly 90 to 110 ms after the eyes move.
- Forced-render runs in standby never miss a display frame, so they can't say whether a resolution holds on the head. They're
  only good for game speed, regressions, pictures and relative GPU cost now. `PS2X_VR_WEAR_BENCH=1` (through
  `diag.env`) is the on-head check instead: it cycles foveation off, fixed, gaze at level 2 and gaze at level 3 every
  15 s and logs missed frames and GPU per present for each stretch.
- The slow stretch in the intro cutscene at 4x and 5x (9 and 5 FPS, 47 and 93 ms of GPU a present) was there in round
  13's build too. It's the game's depth of field with `PostEffects=upscaled`: with `off` the same stretch keeps 30 FPS
  at 4x and 7 to 11 ms a present. At 3x it dips to about 77% for a few seconds. Switching the post effects for the
  cinema is a look change, so it's waiting on a decision.
- The installed build is this round's, at the play folder's `InternalResolution=3`; its GHR.ini wasn't touched this
  round. At 3x it matches round 13's build in the unattended regression pair: same title and cutscene pictures, same
  cutscene speed, the fight at 100% in both. Whether a higher resolution holds now is for the on-head bench.

### Round 15 (2026-11-27): steady head turns, the pause menu, the enemy's entrance

- The jitter on every head turn was the camera. The GS rebuilt each field with the newest camera the game thread had
  sent, but it runs behind the game, so at 60 FPS that was usually the next frame's camera. The camera turns with the
  head every frame, so in those fields the world moved by one frame's head turn. Now camera.cpp also sends the camera
  in order with the draws (through the VU worker and the GIF stage, then a task on the GS worker), and fields are
  rebuilt with that. With a scripted head path and a measure of where the stage's static geometry shows against where
  it should be: 1.15 degrees mean and 4.7 at the 95th while turning at 2x/60 before, 3.8 and 9.0 on fast turns, and
  0.000 after. 3x/60 the same. At 3x/30 the old camera was right in 99% of fields in these runs; it goes wrong when
  the GS falls behind, which a heavy load does.
- The pause menu warped because its pieces were 2D projected onto the menu's plane in each eye, and the GS keeps
  sprites axis-aligned: with the head turned they landed off the plane, by 1.5 degrees at 25 degrees off and over 20
  at 55. Full-screen menus are now the game's flat picture on a quad layer at the same place and size, so the
  compositor draws the plane. The map screen after a room change goes the same way and loses the live world round it.
- The stronger enemy's entrance (the scenario's camera, 0x463580) goes on the cinema screen with the cutscene fades,
  then back to play. Grabs, suplexes and the roulette keep their hold.
- `docs/VR_ARCHITECTURE.md` has the measure (`PS2X_VR_STEADY`, `PS2X_VR_HEAD_PATH`) and the numbers.
- The installed build is this round's (GHR c265f272, libpcsx2gs 47a23d13), at the play folder's `InternalResolution=3`
  and `Fps60=0`; its GHR.ini wasn't touched. Against round 14's at 3x/30 the regression pair has the same speed (100%,
  lowest second 100%) and the same title and cutscene pictures; the pause menu is the same picture with the head
  straight.

### Round 16 (2026-11-27): where 3x at 60 FPS goes

- I traced a 3x/60 fight to see where each field's 13.8 ms of GPU goes: the world pass is 3.9 ms an eye, the game's
  post effects (depth of field, bloom, the frame copy) another 2.5 an eye, then 0.4 ms for the copies into the
  headset's swapchain. All of it reads the eye's own picture, so there's nothing to do once and share between eyes.
  The table is in `docs/VR_ARCHITECTURE.md`.
- The slow seconds are the GPU, not the CPU (the GS thread sits at 65%). They come when a held view frames the fighters
  close up and the world pass gets dearer: 15 to 19 ms a present.
- I didn't find a saving that leaves the picture alone and is worth having. Sharing one downscaled frame between the
  depth of field's strips saves 0.13 ms an eye but shifts a thin band at a strip's edge, so it's a test switch
  (`PS2X_VR_DOWNSCALE_REUSE=1`), off. The post effects at PS2 resolution or off don't fix the slow seconds either.
- What's left for 3x at 60 is foveation, which already follows the eyes with the headset on and isn't in these standby numbers.
  The bench at 3x/60 measures that on the head. 4x at 30 FPS didn't get cheaper, so it stays where round 14 left it.
- The installed build and the play folder are round 15's, untouched.

## Notes for VR

- Every frame goes through PCSX2's GS in `libpcsx2gs.so`: `GSRendererHW::Draw` and `GSDeviceVK::RenderHW`. The draws
  there are already projected by the game's VU1 microcode, in GS screen space with a 24-bit Z. That's the place for
  depth-based tricks, not for true stereo.
- True stereo needs the 3D view before VU1. The camera is `cPlCamera` (`src/kamite/camera.cpp` has the eye,
  orbit, fov and the hooks that already change them). The VU1 programs run natively (`runtime/ps2_vu1_native.h`,
  `build.py vu`), so a second eye means submitting the frame's 3D work twice with a shifted view matrix, into two GS
  targets.
- The final picture leaves the GS at present (`pcsx2gs_api.h`, the present path on the GS thread), which is where an
  OpenXR swapchain would take it.
