# God Hand VR: architecture

2026-11-26. Current state of the VR work on the Steam Frame. Chronology goes in `docs/STEAM_FRAME.md`.

## The probe facts

- Simulation: the game's own 30 FPS loop on the EE thread, no interpolation. GHR's frame wait paces it from the PS2's
  60 Hz vsync. Nothing here changes that.
- Units: metres. Gene's middle is 0.95 above his feet (`camera.cpp`), the camera sits about 4 m behind him.
- Camera: `cCamera_update` builds the camera's world-to-screen matrix (view-screen times view) at `+0x00` of the
  camera, hooked at 0x1388F0 (`km_cam_matrix`, `camera.cpp`). The projection is `sceVu0ViewScreenMatrix`: screen
  X = cx + fx * x / z, Y = cy + fy * y / z, in GS primitive coordinates (cx, cy about 2048).
- Renderer: the EE builds every object's own local-to-screen matrix and its VU1 packets (`cModel_calcParts` and the
  fused natives in `src/kamite/native/packet.cpp`), VU1 transforms and clips (three programs native, the rest
  compiled microcode) and kicks GIF packets, and PCSX2's GS draws them. Several passes use cameras of their own
  (`func_0014C7E8`, `func_0014D0E8`: fixed cameras for shadows and effects), all baked into the matrices on the EE.
- Every perspective-textured vertex the GS gets carries Q = 1/w in full float precision. With X, Y and Q the
  camera-space point is exact: z = 1/Q, x = (X - cx) z / fx, y = (Y - cy) z / fy. The fork already leans on that
  for precise depth (`GSRendererHW::ApplyPreciseDepth`).

## The stereo decision

Two eyes come from replaying each field's GIF stream through the GS twice, with every world vertex re-projected
for that eye on the way in.

I looked at replaying the frame earlier, at VU1, with a shifted view. It doesn't work without running game code
twice: the camera is folded into each object's local-to-screen matrix on the EE by the game's own code (plus fixed
cameras for shadows), so a second view means either running the draw build again (game code, with its side effects
on the packet buffers) or patching the matrices inside each VU1 program's upload, which only the three native
programs document, so effects drawn by the compiled microcode would stay flat. Either way the GS would still have to
draw twice. So the GS replay is needed in any design, and the per-eye change goes where it covers every program at
once: the GS vertex queue.

How it runs (`thirdparty/pcsx2-gs/compat/Stereo.cpp`):

1. The game's GIF data for a field goes to the GS as usual, drawn as the left eye, and is kept.
2. At the vsync, every target the field drew into is saved as the left eye's copy and the right eye's copy from the
   last field goes back in. The GS register state from the field's start is restored and the kept stream runs
   again as the right eye. Its targets are saved as the right eye's, the left eye's go back, and the GS state from
   the end of the left pass is restored, so the game's next field carries on from exactly what it would have seen
   flat. Then the vsync composes and presents (the window shows the left eye).
3. Each eye's picture is that eye's copy of the target the display points at.

What runs twice is GS work only: vertex queue, texture cache, draws. Game logic, VU1, sound, RNG and the EE's GS
reads all run once. Feedback effects (a draw reading last frame's picture) read their own eye's last picture,
because each eye keeps its own copy of every target it drew.

Per-draw rules, decided in `GSState::FlushPrim` before the GS looks at the vertices:

| Draw | Rule |
| --- | --- |
| Perspective-textured triangles (TME, STQ, Q > 0) into a display buffer | Reconstructed in camera space from X, Y, Q and re-projected for the eye: new X, Y, Q, S and T scaled by Q'/Q, Z by Q'/Q (Z = A + B Q with A near 0). Triangles with a vertex behind the eye's near plane or off the GS's 4096 range are dropped |
| Anything drawn into a target that isn't a display buffer (shadow maps, the fixed-camera passes, blur buffers) | Unchanged, identical in both eyes |
| 2D draws sampling a buffer drawn this field or a display buffer (depth of field, bloom, copies) | Unchanged: they work on that eye's own picture |
| Full-screen 2D draws (fades, clears) | Unchanged |
| Other 2D draws into a display buffer (HUD, text, menus) | Placed on a plane at HUD depth in front of the game camera and projected per eye |

The camera's intrinsics and orientation come from `km_cam_matrix` once per camera update (`vr_camera` option). The
GS draws a frame after the EE built it, so the intrinsics can be a frame old while the fov eases between
exploring and fighting; the error is the eased step of one frame.

## Eye maths

- Camera space here is the game's: x screen right, y screen down, z forward, metres.
- Eye poses come from the runtime (`xrLocateViews`), relative to a recentred reference, at metres scale 1 (game
  units are metres, so Gene is his real size).
- Comfort default for a third-person camera: the view keeps the game camera's position and yaw, and pitch and roll
  come from the head only, so the camera's look-down tilt and shake don't drag the horizon. The leveled frame is
  built from the camera's own up vector each update.
- Each eye's asymmetric fov tangents map onto the whole GS frame (640x448 at the internal scale); the frame is then
  stretched into the eye's swapchain image.

## Known limits of reconstruction

- The game culls and clips to its own frustum. Looking past the game's fov shows black. A wider game fov
  (`[Video] FieldOfView`) draws more; that's a presentation choice left to the user.
- Draws without perspective Q (untextured 3D, if the game has any into the display buffer) can't be reconstructed
  and stay at screen depth. The dumps show which.
- Sprites can't rotate in the GS, so HUD sprites don't counter-roll with the head.

## Diagnostics

- `PS2X_VR_STEREO`: `0` off (default), `identity` (both eyes the game's own view: the replay purity gate, left and
  right must match pixel for pixel), `ipd` (the game's view and fov with the eyes 64 mm apart), `1` full.
- `PS2X_VR_DUMP=<dir>` with `PS2X_VR_DUMP_EVERY=<fields>`: both eye pictures as BMP.
- The stereo counters (fields replayed, skipped, draws re-projected, triangles dropped) go to the log once a
  second with `PS2X_LOG_FPS=1`.

## Measured (2026-11-26, Steam Frame, flat window, nobody wearing)

Unattended Steam launches of `GodHandFrameVR` with the stereo pass on and fixed test eyes (64 mm apart, 90 degree
fov, no OpenXR yet), 3x internal resolution, the eye pictures dumped as BMP.

- Replay purity (`PS2X_VR_STEREO=identity`, 150 s from boot through the title into Stage 1's opening): 14 eye pairs,
  0 of 2,064,384 pixels differ between left and right in every pair. Every field with GIF data was replayed (0
  skipped).
- Full mode, 200 s and 130 s runs: game 30 FPS, 60 presents a second, speed 100% throughout. The replay costs the GS
  thread 2.4 to 2.6 ms of CPU per replayed field on average (the stored target copies included). 121 of about 5,500
  fields were skipped (the GS was mid-transfer at a field edge); those fields' right eye kept its last picture.
- Parallax at Stage 1's gate (one dump pair): the right eye's features sit left of the left eye's by 3 px at the gate,
  6 px at Gene and Olivia and 40 px or more at the ground near the camera. At this fov 64 mm gives 49 / d px, so
  that's about 16 m, 8 m and closer than 1.2 m.
- Per-thread CPU (top -H, 20 s, in the pause menu, not the fight): GameThread 32%, GSThread 27% (19% flat in the
  fight), second GameThread 23%, VUThread 4%, GIFThread 3%.
- GPU time per eye: not measured yet.

## Known defects

- The boot logos and the title still fill the whole eye: their 2D draws are taken for post effects (the "reads a
  picture" address range is too wide, or those screens are drawn as copies of a picture). They should go on the HUD
  plane like the menus do.
- The Dolby screen's panel comes out as a trapezoid, so a 2D plane is still tilted somewhere before a camera exists.
- Soft teal-tinted blobs around the characters' feet in Stage 1's opening (dust or shadows): not checked against a
  flat dump of the same frame yet.
- Sprites stay axis-aligned, so HUD sprites won't counter-roll with the head.

## Feature evidence

| Feature | Build | Unattended evidence | Wearer evidence |
| --- | --- | --- | --- |
| GS field replay per eye | vr-stereo, 2026-11-26 | identity: L == R, 0 px in 14 pairs; full: 30 FPS, 100% | |
| Per-vertex eye re-projection | vr-stereo, 2026-11-26 | Stage 1 dump pair: disparity falls with distance, right eye left of left | |
| HUD and menus on a plane at 1.5 m | vr-stereo, 2026-11-26 | pause menu and Techniques dumps: crossed disparity, upright | |
| OpenXR session and swapchains | not built | | |
