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
| Perspective-textured triangles (TME, STQ, Q > 0, not all Q = 1) into a display buffer | Reconstructed in camera space from X, Y, Q and re-projected for the eye: new X, Y, Q, S and T scaled by Q'/Q, Z by Q'/Q (Z = A + B Q with A near 0). Triangles with a vertex behind the eye's near plane or off the GS's 4096 range are dropped |
| STQ triangles with Q = 1 on every vertex, depth writes off, Z giving 0.2 to 400 m | Billboards (dust, smoke, light streaks). Their depth comes from Z through a least-squares fit of Z against Q over the same field's world draws, then they're re-projected like the world |
| STQ triangles with Q = 1 otherwise (the HUD writes depth; the boot logos and the title come before any world) | 2D, below |
| Anything drawn into a target that isn't a display buffer (shadow maps, the fixed-camera passes, blur buffers) | Unchanged, identical in both eyes |
| 2D draws sampling a buffer drawn this field or a display buffer (depth of field, bloom, copies) | Unchanged: they work on that eye's own picture |
| Full-screen 2D draws (fades, clears) | Unchanged, except the clear (black, alpha 0, no blending), which gets alpha 0x80. The game's last pass of a field paints its fog colour (teal in Stage 1) by the frame's alpha; on the PS2 the world covers every pixel, in an eye it doesn't, and those pixels came out teal |
| Other 2D draws into a display buffer (HUD, text, menus, the title) | On a plane `hud_distance` ahead of the leveled view, `hud_fov` tall (40 degrees), projected per eye. It has its own size, so the wide VR game fov doesn't stretch the HUD |

The camera's intrinsics and orientation come from `km_cam_matrix` once per camera update (`vr_camera` option). The
GS draws a frame after the EE built it, so the intrinsics can be a frame old while the fov eases between
exploring and fighting; the error is the eased step of one frame.

## Eye maths and the steered camera

- Camera space here is the game's: x screen right, y screen down, z forward, metres.
- Eye poses come from the runtime (`xrLocateViews` at the predicted display time, in a LOCAL space recentred once the
  headset is in view and on a system recentre). Game units are metres, so at `world_scale` 1 Gene is his real size.
- The game camera turns to where the head looks. Around `cCamera_update` (0x138740, the player camera only, while its
  own logic runs) `camera.cpp` puts the look point (+0x200) on the head's line from the eye (+0x210), and puts it back
  after. The view matrix, the frustum and everything else the update builds follow the head; the game's own camera
  logic never sees the change. The yaw turns about world up from the camera's own heading. With `level_pitch` (the
  comfort default) the pitch is the head's alone, aimed at the middle of the eyes' fov (the Frame's lenses see further
  down than up), so the game's look-down tilt and its shake never drag the horizon. Shake is off in VR
  (`camera_shake`).
- The player camera's fov is fixed at `game_fov` (120 degrees tall) in VR, written where the game eases its own fov,
  so the stage's projection, culling and LOD all use it. The game's FieldOfView percentages stay at 100% then, so the
  enemies' facing cones and the orbit distance are the game's own.
- The turn goes to the GS with the camera's matrix (`vr_camera`: 16 floats, then yaw and pitch). The reconstruction's
  base frame is the camera's, leveled onto world up and turned back by that yaw, so the head's turn isn't counted
  twice; the eyes are that frame times the head's pose. Cutscene and other cameras aren't turned.
- The camera reaches the GS on another thread than the GIF data, so the GS takes the camera at a field's first GIF
  record and counts fields where a new one came in before the field ended (`camera mid-field` in the log). In
  gameplay that's 6 to 46 fields out of 4,000 to 7,000. It's high only in the title and cutscenes, where several
  cameras update.
- `world_scale` shrinks the eyes' positions (head centre and offsets) by the apparent size; `head_translation` scales
  the head centre's movement.
- Each eye's asymmetric fov tangents map onto the whole GS frame (512x448 or 640x448 at the internal scale); that
  frame is then stretched into the eye's swapchain image.

## The headset (OpenXR)

`thirdparty/pcsx2-gs/compat/StereoXR.cpp`, on when stereo is on and a runtime answers (`PS2X_VR_XR=0` keeps it off).

- Binding: `XR_KHR_vulkan_enable2`. Before the GS opens, the OpenXR instance is made and three hooks go into
  `GSDeviceVK` (`StereoVK.h`): the runtime creates PCSX2's Vulkan instance (`xrCreateVulkanInstanceKHR`), picks the
  physical device (`xrGetVulkanGraphicsDevice2KHR`) and creates the device (`xrCreateVulkanDeviceKHR`) from PCSX2's own
  extension and feature lists. The session then runs on that device and its graphics queue (family 0, queue 0).
- The loader is Khronos' from the pinned OpenXR SDK 1.1.63, built by `tools/steam_frame/build.sh` with the same
  toolchain and shipped as `lib/libopenxr_loader.so.1`; the Steam Linux Runtime container has none on its library
  path. The headers are in `thirdparty/openxr/include`. It's opened with dlopen, so a flat start never loads it.
- The queue: while a session runs, `GSDeviceVK::SubmitCommandBuffer` (submit and present) and `WaitForGPUIdle` hold
  `QueueMutex()`, and so do the OpenXR calls that may use the queue: `xrBeginFrame`, `xrEndFrame`, acquiring and
  releasing swapchain images. `xrWaitFrame` and `xrWaitSwapchainImage` never run under it.
- Swapchains: one per eye, 2160x2160 (`PS2X_VR_EYE_SIZE`, clamped to the runtime's limit), 3 images. The runtime
  offers 8-bit colour only as sRGB (format 43), so the images are created mutable and PCSX2 adopts them as render
  targets through a UNORM view (`GSTextureVK::Adopt`): the eye pictures are gamma-encoded already and aren't encoded
  twice.
- The eyes, on the GS thread at the field's end, after the replay: acquire both images, `StretchRect` each eye's
  picture (the frame's part of it, bilinear) into its image, and leave them in colour-attachment layout. The copies go
  to the queue with the field's present (`GSvsync`). Right after it the images are released, a fence of our own is
  queued behind them, and the pair is published with the poses it was drawn for.
- The eye thread (`VREyes`): `xrWaitFrame` paces it at the display's rate. It locates the eyes for the predicted
  display time (they feed the next field's reconstruction and the camera's steering), waits on the newest pair's fence
  outside the lock, and ends the frame with a projection layer of the latest pair at the poses it was drawn with.
  Between game fields that's the same pair again, so the compositor reprojects it to the head.
- Lifecycle: session states are followed (begin on READY, end on STOPPING, quit on EXITING or LOSS_PENDING). The GS
  closing stops the thread, waits for the device, and destroys the swapchains, spaces, session and instance before the
  device goes.

## Settings (GHR.ini `[VR]`)

Key names from the cross-port standard. The game's ini loader turns each into `PS2X_VR_<KEY>` (the environment wins
over the file), and both the camera hooks and the GS read those.

| Key | Default | What it does |
| --- | --- | --- |
| `world_scale` | 1.0 | Apparent size of the world, 0.1 to 10 (2 = twice as big) |
| `head_translation` | 1.0 | Head-centre movement, 0 to 2 |
| `hud_distance` | 1.5 | Metres to the HUD and menu plane |
| `hud_fov` | 40 | Degrees tall the game's 448 lines are on that plane |
| `level_pitch` | 1 | Comfort: the camera's pitch and roll from the head only. 0 keeps the game's own pitch and adds the head's yaw |
| `camera_shake` | 0 | The game camera's shake in VR |
| `game_fov` | 120 | Degrees tall of the player camera in VR (0: the game's own) |
| `head_steer` | 1 | The player camera turns to where the head looks |

None of them is written to GHR.ini unless the user adds it.

## Known limits of reconstruction

- The game culls and clips to its own frustum. With the head-steered 120 degree camera the eyes are covered in the
  fight (below); cutscene cameras keep the game's narrow fov and show black (now, not teal) outside it.
- Draws without perspective Q (untextured 3D, if the game has any into the display buffer) can't be reconstructed
  and stay at screen depth. The dumps show which.
- Sprites can't rotate in the GS, so HUD sprites don't counter-roll with the head.

## Diagnostics

- `PS2X_VR_STEREO`: `0` off (default), `identity` (both eyes the game's own view: the replay purity gate, left and
  right must match pixel for pixel), `ipd` (the game's view and fov with the eyes 64 mm apart), `1` full.
- `PS2X_VR_DUMP=<dir>` with `PS2X_VR_DUMP_EVERY=<fields>`: both eye pictures as BMP.
- `PS2X_VR_DRAWLOG=<n>`: every draw of every n-th replayed field and the rule it got (`[vr-draw]` in the log).
- `PS2X_VR_FORCE_RENDER=1`: eyes in standby from a synthetic head, the game running. `PS2X_VR_DIAG_YAW`,
  `PS2X_VR_DIAG_PITCH` (degrees) and `PS2X_VR_DIAG_SWING=<degrees>:<seconds>` move that head.
- With `PS2X_LOG_FPS=1`: the stereo counters every 300 fields, and `[vr-perf]` every 10 s: eye frames a second, missed
  display frames, layers and fresh pairs shown, `xrWaitFrame`'s wait, the eye fence wait, the eye thread's CPU, the GS
  thread's copy time, PCSX2's GPU time per present, the queue lock held by begin and end frame (average and longest),
  PCSX2's wait for the lock, the eye size and the display period.

## Measured (2026-11-26, Steam Frame, forced render in standby)

Unattended Steam launches of `GodHandFrameVR`, 3x internal resolution. In standby the runtime's `xrWaitFrame` returns
about every 100 ms, so the eye thread runs at 9 to 10 frames a second; eye fps and missed frames at the display's rate
can't be measured in standby.

- OpenXR: SteamVR/OpenXR 2.19.4. The instance, device and session are the runtime's, on PCSX2's Turnip Adreno 750
  device; 120 Hz offered by the per-app setting; 2160x2160 eyes, sRGB swapchains through UNORM views. Every eye frame
  in the fight submits a layer (91 to 96 a 10 s window, all fresh pairs).
- Skipped fields: 0 in about 62,000 fields over four runs (121 of about 5,500 before the transfer bytes were carried).
- Coverage, the share of each eye the game didn't draw (black or fog teal): 60% in Stage 1's opening at the game's own
  fov; 0 to 1% in the fight with the 120 degree steered camera, including during a synthetic 30 degree head swing.
- The fight with the headset loop on: game 18 to 24 FPS, 36 to 48 fields a second, speed about 70 to 80%. The same
  build without OpenXR (the 120 degree fov, no steering) held 30 FPS, 60 fields and 100%. CPU per thread with the
  loop (top -H, 20 s): GameThread 29%, GSThread 25%, GameThread 20%, VUThread 15%, GIFThread 5%, VREyes under 1%.
  GPU time per present 8.2 to 9.6 ms, the replay 2.6 to 3.2 ms of GS-thread CPU a field, the eye copies 0.1 to 0.2 ms
  a field, PCSX2 waiting for the queue lock 0.4 ms per 10 s, `xrBeginFrame` plus `xrEndFrame` holding it 7 to 10 ms a
  frame (25 to 32 ms at most). Turning the flat window's vsync off changed nothing. So nothing here is busy and the GS
  thread waits somewhere I haven't found yet; standby's 100 ms frames may be part of it.

## Known defects

- The fight doesn't hold 100% speed with the headset loop (above).
- The shadow blob under Gene shows teal, and not equally in both eyes.
- The pause menu's background is the fog teal: the pause picture is a copy of an earlier frame, which the eyes don't
  get. The VR rule should be the frozen, dimmed stereo world behind the menu panel.
- Cutscenes use their own cameras, unturned, with the game's fov: they should go to a cinema.
- No controller actions through OpenXR yet (the game's input is SDL, through Steam Input), so no recentre button.
- Sprites stay axis-aligned, so HUD sprites won't counter-roll with the head.

## Feature evidence

| Feature | Build | Unattended evidence | Wearer evidence |
| --- | --- | --- | --- |
| GS field replay per eye | vr-stereo, 2026-11-26 | identity: L == R, 0 px in 14 pairs; 0 skipped fields in about 62,000 | |
| Per-vertex eye re-projection | vr-stereo, 2026-11-26 | disparity falls with distance; title and fight dumps | |
| HUD and menus on a plane at 1.5 m, 40 degrees tall | vr-stereo, 2026-11-26 | title, pause and fight dumps | |
| Billboards from Z, unit-Q 2D, opaque clear | vr-stereo, 2026-11-26 | Stage 1 opening and fight dumps, draw log | |
| OpenXR session, swapchains, eye thread | vr-stereo, 2026-11-26 | forced render: a layer every eye frame on the runtime's Vulkan device | |
| Head-steered 120 degree camera | vr-stereo, 2026-11-26 | coverage 0 to 1% in the fight with a 30 degree swing | |
| Full game speed with the headset loop | not yet | 70 to 80% in the fight | |
