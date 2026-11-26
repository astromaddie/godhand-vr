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
| STQ triangles with Q = 1 on every vertex, depth writes off, Z giving 0.2 to 400 m | Billboards (dust, smoke, light streaks, the shadow blobs under the fighters). Their depth comes from Z through a least-squares fit of Z against Q over the field's world draws so far (only vertices in front of the camera: clipped triangles carry negative Q and Z near 2^24), then they're re-projected like the world. Both eyes' passes build the fit from the same original vertices in the same order, so a billboard gets the same depth in both eyes; until a field has 24 world vertices the last field's fit stands in. Vertices the game's clipper threw away (Z near 0, X and Y around -1800: the blob shadow of a fighter close to the camera) are dropped with their triangles and the rest of the draw stays a billboard. Before, one such vertex sent the whole shadow to the 2D rule, where it stayed at the game's screen spot |
| STQ triangles with Q = 1 otherwise (the HUD writes depth; the boot logos and the title come before any world) | 2D, below |
| Anything drawn into a target that isn't a display buffer (shadow maps, the fixed-camera passes, blur buffers) | Unchanged, identical in both eyes |
| 2D draws sampling a buffer drawn this field or a display buffer (depth of field, bloom, copies) | Unchanged: they work on that eye's own picture |
| Full-screen 2D draws (fades, clears) | Unchanged, except the clear (black, alpha 0, no blending), which gets alpha 0x80. The game's last pass of a field paints its fog colour (teal in Stage 1) by the frame's alpha; on the PS2 the world covers every pixel, in an eye it doesn't, and those pixels came out teal |
| The first 2D draw of a field with no world in it, after the field drew a blurred picture into the scene (the pause menu) | Only with `PS2X_VR_PAUSE_WORLD=1`, and it doesn't work yet: each eye's last world picture should go into the scene buffer first, dimmed (`PS2X_VR_PAUSE_DIM`, 0.45), so the menu floats in front of the frozen stereo world. With it on, the pause still showed teal round the menu |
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
- The flat window: while the headset shows the eyes (a session running and rendering), the GS doesn't present the
  flat window at all. Each field's work goes to the GPU as if PCSX2 ran surfaceless (`GSDeviceVK::BeginPresent`,
  `StereoVK.h`'s `SkipFlatPresent`). Its FIFO present was what slowed the fight: with SteamVR's compositor running,
  `vkAcquireNextImageKHR` on the flat window waited out whole display intervals (up to 33 ms) and the GS thread
  spent 75% of its time there, so fields came at 36 to 48 a second. Nobody sees that window in the headset.
  `PS2X_VR_MIRROR=1` keeps presenting it. The game keeps its own pace from GHR's frame wait.
- The eye thread (`VREyes`): `xrWaitFrame` paces it at the display's rate. It locates the eyes for the predicted
  display time (they feed the next field's reconstruction and the camera's steering), waits on the newest pair's fence
  outside the lock, and ends the frame with a projection layer of the latest pair at the poses it was drawn with.
  Between game fields that's the same pair again, so the compositor reprojects it to the head.
- Lifecycle: session states are followed (begin on READY, end on STOPPING, quit on EXITING or LOSS_PENDING). The GS
  closing stops the thread, waits for the device, and destroys the swapchains, spaces, session and instance before the
  device goes.

## Controls and focus

The game keeps its controller input exactly as flat: SDL3 reads Steam Input's virtual gamepad, which is how the Frame's
controllers reach it from a Steam launch. There are no OpenXR actions. Suggesting bindings for the Frame profile could
take the controllers away from Steam Input's pad, and I can't check that without someone holding them.

- Recentre: hold View (Back on Steam Input's pad) for 1 s. The input thread (`ps2_host_input.cpp`, `vrControl`) asks
  the GS through `pcsx2gs_vr_control(1)` and the eye thread recentres at its next frame, as on a system recentre. The
  press still reaches the game. No buzz yet.
- Focus: while the session exists but isn't focused (standby, the SteamVR menu, a Steam launch before the headset is in
  view) the game is paused with the runtime's own pause (`ps2x::timecontrol`, the vblank held back), and it runs on
  when focus comes back. A pause someone else set meanwhile is left alone. Forced-render runs never hold. The log says
  `[vr] headset focused` / `not focused: the game holds`.

## Cutscenes (planned, not built)

The detection is there: GameWork flags5E4 (0x747A84) bit 0x20000000 is EVENT, "a cutscene is running", the flag the
60 FPS mode already stands down on (`frame_patches.cpp`), and bit 0x00002000 is a movie. The plan:

1. The game side sends `vr_scene cutscene=0|1` with each change of EVENT or MOVIE (a latch with 0.25 s of hysteresis).
2. In a cutscene field the GS re-projects world draws with the `ipd` rule (the game's own camera and projection, the eye
   64 mm apart scaled to the screen), then puts the resulting 2D picture on a plane 3 m ahead, 3.6 m wide, like the HUD
   plane. Each eye sees its own picture on the same screen: a 3D cinema in the projection layer. 2D draws go on the
   same plane at zero disparity, subtitles below it.
3. The fade from black on each switch goes on a compositor quad.
4. GHR.ini `[VR] cutscenes = cinema|immersive` (settings-standard.md), `cinema` by default; `immersive` keeps today's
   behaviour.

## Settings (GHR.ini `[VR]`)

Key names from the cross-port standard. The game's ini loader turns each into `PS2X_VR_<KEY>` (the environment wins
over the file), and both the camera hooks and the GS read those.

| Key | Default | What it does |
| --- | --- | --- |
| `world_scale` | 1.0 | Apparent size of the world, 0.1 to 10 (2 = twice as big) |
| `head_translation` | 1.0 | Head-centre movement, 0 to 2 |
| `hud_distance` | 1.5 | Metres to the HUD and menu plane |
| `hud_fov` | 60 | Degrees tall the game's 448 lines are on that plane. 60 puts the life gauge out to the lower left and the radar to the upper right, about 30 degrees up and 38 across from the middle, inside the Frame's eye fov (about 49 up, 60 down, 41 to 46 across) |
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
  PCSX2's wait for the lock, the eye size and the display period. With `PS2X_VR_FORCE_HZ` it also gives the paced
  frames among them and their stand-in's GPU time.
- `[vr-gs]` every 10 s while stereo is on (`StereoTiming.h`): per call on the GS thread, the count, total ms and
  longest ms of PCSX2's command-buffer fence waits (`fence_ring`, `fence_sync`), its submits and presents, the flat
  window's image acquire, the swapchain acquire, wait and release, the eye copies, the second eye's pass
  (`field_end`), `GSvsync` and the whole field. This is what found the flat window's acquire.
- `PS2X_VR_FORCE_HZ=<hz>` (with `PS2X_VR_FORCE_RENDER=1`): a stand-in for the worn eye rate in standby. After each
  standby frame the eye thread paces `PS2X_VR_FORCE_HZ_SPAN` seconds (default 2) of frames from its own clock: the
  synthetic head's eyes for the next field, the newest pair's fence waited outside the lock, and in place of
  `xrBeginFrame`/`xrEndFrame` one submit under the queue lock that copies two eye-sized images (about the reads and
  writes of compositing two layers). `PS2X_VR_FORCE_HOLD_MS` keeps the lock that much longer per frame, as the
  runtime's own calls might. It doesn't stand in for the compositor's real GPU work or timing, the runtime's waits,
  or the display's deadline (no missed frames), so it's a floor for the worn load, not the same thing.
- `PS2X_VR_MIRROR=1` presents the flat window while the headset runs (it's off then by default, see above).
- `PS2X_VR_DRAWLOG` fields also list the transfers (`[vr-xfer]`: direction, source, destination, size) and, for unit-Q
  draws, the billboard fit and the depth range they'd get.
- `PS2X_VR_WATCH=<from>-<to>[,...]` (blocks, hex): a field whose first pass draws or transfers into one of the ranges
  gets its whole draw and transfer log printed (`[vr-watch]`), with the two fields before it, at most
  `PS2X_VR_WATCH_MAX` fields per range (20). `PS2X_VR_WATCH_TEX=<block>` triggers on a full-frame draw sampling that
  texture.
- `PS2X_VR_PTRACE=1` lets a sampler outside the game's container attach (Yama's ptrace scope 1).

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
  thread waits somewhere I hadn't found; round 3 found it, the flat window's present (below).

## Measured (2026-11-26, round 3: the speed)

Same setup, Stage 1's street fight with scripted keyboard fighting, `[fps]` seconds after the stage loads.

- Where the time went, per 10 s on the GS thread with the loop on (before): the flat window's `vkAcquireNextImageKHR`
  7.5 s (up to 33 ms a call), the whole of `GSvsync` 7.8 s, the field 8.8 s. The swapchain calls were nothing:
  acquire 3 ms, wait 1 ms, release 2 ms per 10 s. Fence waits 3 ms, submits 5 ms, the second eye's pass 1.0 s.
  At the title the same acquire was 7.3 s, but there it's just the 60 Hz pacing.
- After (the flat window not presented): the field 0.7 to 1.4 s per 10 s, `GSvsync` 0.1 s, and `xrBeginFrame` plus
  `xrEndFrame` hold the lock 0.3 ms a frame (5 to 8 ms before: they had been waiting behind the flat present).

| Run | Seconds | Game FPS avg (min) | Fields/s avg (min) | Speed avg (min) |
| --- | --- | --- | --- | --- |
| Before, loop on, standby eyes | 168 | 21.2 (14) | 42.3 (29) | 70.7% (48) |
| Flat window off, standby eyes | 188 | 30.0 (28) | 60.0 (56) | 100.0% (93) |
| Same, eyes paced at 90 Hz | 222 | 30.0 (26) | 60.0 (52) | 99.9% (87) |
| Same, 90 Hz, lock held 4 ms more a frame | 179 | 29.9 (25) | 59.9 (48) | 99.8% (81) |

The 90 Hz runs (`PS2X_VR_FORCE_HZ=90`) ran 82 to 87 eye frames a second with 0.07 ms of eye-thread CPU a frame, the
newest pair's fence waited 1.7 to 4.8 ms a frame (that's the field's own GPU work finishing), the stand-in's GPU
0.22 ms a frame, PCSX2's GPU time 5.6 to 9.8 ms a present. With the extra 4 ms hold the lock was held about 35% of
the time; PCSX2 then waited 5 to 36 ms per 10 s for it and the GS thread's swapchain acquire and release up to
0.6 s per 10 s, and the game still averaged 99.8%. Per-thread CPU in the fight at 90 Hz (top -H, 20 s): GameThread
43%, GSThread 35%, GameThread 33%, VUThread 22%, GIFThread 6%, VREyes 1%.

## Known defects

- The pause menu: the menu is one full-frame 2D picture (UI textures at 0x3800, not a capture) on the HUD plane, and
  the rest of each eye shows the fog teal. The game's pause field draws no world: it copies the scene to the display
  buffer, clears the scene to black, runs a depth-banded blur through 0x2800 (reading the depth buffer at 0x1F00) back
  into the scene, then draws the menu. My frozen-world paste (`PS2X_VR_PAUSE_WORLD=1`) didn't change the dumps, and I
  ran out of time before finding out whether it never fired or something paints over it. Next: log when it fires, and
  run a pause field's draw log in Full mode (I only have one from identity mode, run t3).

- A teal smear just right of the life gauge, in both eyes (wider in the left in some dumps; a gold one in the other eye
  behind the occlusion dither). It sits at the gauge's height wherever the camera looks, so it belongs to the HUD, not
  the world (round 3 thought it was the blob shadow under Gene; the shadow was a separate fault and is fixed). It isn't
  there in identity mode. The HUD draws there include bars drawn with vertex alpha 0 (`80808000`, GS 84..146 x
  384..412); my guess is they write the frame's alpha, which the fog pass turns teal, and that the HUD plane moves them
  off the pixels the game paints its bars on afterwards. Next: log the ALPHA, FBA and FBMSK registers for those draws
  and dump the frame's alpha.
- The Continue screen after Gene dies: the frozen picture behind it is drawn with unit Q and comes out as a tilted card
  with teal round it. It needs the same frozen world rule as the pause menu.
- Cutscenes use their own cameras, unturned, with the game's fov: the cinema above isn't built.
- No buzz on recentre, and no VR settings page yet.
- Sprites stay axis-aligned, so HUD sprites won't counter-roll with the head.

## Feature evidence

| Feature | Build | Unattended evidence | Wearer evidence |
| --- | --- | --- | --- |
| GS field replay per eye | vr-stereo, 2026-11-26 | identity: L == R, 0 px in 14 pairs; 0 skipped fields in about 62,000 | |
| Per-vertex eye re-projection | vr-stereo, 2026-11-26 | disparity falls with distance; title and fight dumps | |
| HUD and menus on a plane at 1.5 m, 60 degrees tall | vr-stereo, 2026-11-26 | fight and pause dumps at 40 and 60 | |
| Billboards from Z, unit-Q 2D, opaque clear | vr-stereo, 2026-11-26 | Stage 1 opening and fight dumps, draw log | |
| OpenXR session, swapchains, eye thread | vr-stereo, 2026-11-26 | forced render: a layer every eye frame on the runtime's Vulkan device | |
| Head-steered 120 degree camera | vr-stereo, 2026-11-26 | coverage 0 to 1% in the fight with a 30 degree swing | |
| Full game speed with the headset loop | vr-stereo, 2026-11-26 | 100% in the fight (188 s), 99.9% with 90 Hz paced eyes | |
| Blob shadows near the camera as billboards | vr-stereo, 2026-11-26 | draw log: the clipped shadow drawn as a billboard; open-ground dumps | |
| Frozen stereo world behind the pause menu | not working | the pause still teal with it on | |
| View hold recentre, pause on focus loss | vr-stereo, 2026-11-26 | builds; not exercised unattended (needs a wearer) | |
