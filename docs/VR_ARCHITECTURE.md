# God Hand VR: architecture

2026-11-27 (round 15). Current state of the VR work on the Steam Frame. Chronology goes in `docs/STEAM_FRAME.md`.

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

Since round 11 the saving and restoring is a swap, not a copy (`PS2X_VR_SWAP=0` keeps the copies). Each target the
field drew keeps a parked texture with the other eye's picture. After the left pass the target's texture and the
parked one change places, and again after the right pass, so the target holds the left eye's picture and the
parked texture the right eye's. The texture cache's sources made from the target are dropped at each swap, so a
source made in one eye's pass is never sampled in the other's. A target seen for the first time is copied once.
Four full-target copies a field became two pointer swaps; at 4x that took PCSX2's GPU time from 13.0 to 12.2 ms a
present. The identity check (both eyes the game's view) differs by up to a few hundred pixels per eye with swaps or
with copies alike, so that's older than the swaps.

Two GPU cuts from round 12, both stereo only:

- With a headset session the vsync's picture only goes to the flat window, which isn't shown (the eyes are the GS
  targets themselves). `GSRenderer::Merge` skips its full-resolution FXAA and ShadeBoost then: about 1.2 ms of GPU a
  vsync at 4x. `PS2X_VR_MIRROR=1` windows go without FXAA.
- God Hand ends each frame by copying its scene (0xE00) into the display buffer (0x0) with two full-frame sprites
  that also write Z=256 with ALWAYS over the whole depth buffer (0x1F00), which the next frame's clear wipes before
  anything reads it. `GSRendererHW::Draw` turns that depth write into PCSX2's deferred depth clear to the same value
  and draws the sprite without depth; the second sprite writes the same value onto that pending clear, so it drops
  depth too. If nothing reads the depth before the next clear, the clear never runs. The copy pass went from 1.8 ms
  to about 0.75 ms an eye at 4x (`PS2X_VR_DEPTH_FILL=0` for the old draw, `=right` for the right eye only).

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
| 2D draws sampling a buffer drawn this field or a display buffer (depth of field, bloom, copies) | Unchanged: they work on that eye's own picture. Except a sprite smaller than the screen whose texture is only on narrow pages (128 pixels wide or less, never the display): the game draws its font and icon pages into 0x3900..0x3B00, so that's text. It goes on the HUD plane with the rest. Before round 7 the map screen's NEXT line after a room change stayed at the flat screen spot, outside the menu |
| Full-screen 2D draws (fades, clears) | Unchanged, except a target's clear (its first full-screen draw of the pass, no blending, alpha 0), which becomes black with alpha 0x80. Each field opens with a clear in the fog teal; on the PS2 the world or a full-screen picture covers every pixel after it, in an eye it doesn't (outside the game camera's view, round a menu on the HUD plane, round the cinema screen), and those pixels came out teal. The game's own fades blend or come later in the pass and are left alone |
| Other 2D draws into a display buffer (HUD, text, menus, the title) | On a plane `hud_distance` ahead of the leveled view, `hud_fov` tall, projected per eye. It has its own size, so the wide VR game fov doesn't stretch the HUD |
| Any draw in a cinema field (below) | World and billboards: the game's own view and projection from an eye 32 mm to the side, in the GS frame as flat, shifted 32 mm along the screen. 2D: as the game drew it. The eye thread puts the frame on the cinema screen |
| Any draw in a full-screen menu field (round 15) | As the game drew it, the same in both eyes. The eye thread shows the left picture on a quad layer where the menu was placed (`MenuScene`): `hud_distance` ahead of the head as it opened, turned to its yaw, `hud_fov` tall and 4:3, the plane the 2D rule used, over a black projection layer. Drawn the old way, a menu's sprites stayed axis-aligned in each eye while the plane they stood for turned: up to 1.5 degrees off at its corners with the head 25 degrees from the menu, 21 at 55 degrees, pieces overlapping, different in each eye |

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
- The camera reaches the GS in order with the draws (round 15). camera.cpp sends each camera twice: `vr_camera` at
  once from the game thread (what steering is worked out against: the newest heading) and `vr_camera_gs` through
  `GSPcsx2Backend::SetOptionInOrder`. That one rides the game's own GIF pipeline: an empty job on the VU worker
  (`ps2x::asyncvif::postInBand`) puts a mark in the GIF stage's stream after every job the game kicked before the
  camera was built, the GIF thread runs it there, and it queues a task on the GS worker (`GSThreadedBackend::PostInOrder`)
  behind the GIF data already queued. So the GS sets it after the draws kicked before that camera and before the ones
  kicked after. A field is rebuilt with the in-order camera current at its first GIF record.
- Before round 15 the GS took the game thread's newest camera at a field's first GIF record. The GS runs a field or
  more behind the game, so that was usually the next frame's camera, and with the camera turned by the head every
  frame each turn moved the world by one frame's turn: 1.2 degrees on average and 4.7 at the 95th percentile while
  turning, 3.8 and 9.0 on fast turns, at 2x and 60 FPS (Measured, round 15). That was the head-turn jitter.
- `camera mid-field` in the log counts fields where a newer camera came in before the field ended; `(in order N)` the
  same for the in-order camera. Both are high in every run, on the head or forced, 30 or 60 FPS, and that's expected: the
  game builds the next frame's camera before the field ends, so the in-order camera changes at almost every field's
  tail, after its draws (17,750 of 19,500 fields in run s2x60), and the newest one in about a quarter to a half of
  fields (4,452 of 19,500 in s2x60; my 2x/60 session 1,711 of 6,900; round 14's forced 3x/30 9,131 of
  19,200). Until round 15 these docs said 6 to 46 of 4,000 to 7,000 in gameplay; no recent run matches that.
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

## Controls (2026-11-26, round 8)

While the headset session runs, SteamVR owns the Frame's controllers and the game only saw them through Steam Input's
virtual pad, which needed a per-shortcut Steam setting. Now they come in through OpenXR and act as one ordinary
gamepad, in GHR's own default pad layout (the Xbox layout it uses on PC and the Steam Deck), so the prompts and the PC
layout agree. Nothing differs from GHR's PC layout.

| Frame controller | Xbox name in GHR | PS2 |
| --- | --- | --- |
| Left stick, its click | Left stick, LS | Left stick, L3 |
| Right stick, its click | Right stick, RS | Right stick, R3 |
| D-pad (left controller) | D-pad | D-pad |
| A (right) | A | Cross |
| B (right) | B | Circle |
| X (right) | X | Square |
| Y (right) | Y | Triangle |
| Left bumper | LB | L1 |
| Right bumper | RB | R1 |
| Left trigger | LT | L2 |
| Right trigger | RT | R2 |
| View (left) | Back | Select. Held 1 s: recentre |
| Menu (right) | Start | Start |
| Grips | | Not bound for now |

- Actions (`StereoXR.cpp`): one action set, 15 actions. Paired controls (sticks, stick clicks, bumpers, triggers, the
  haptics) are one action with a subaction path per hand. They're suggested for
  `/interaction_profiles/valve/frame_controller_valve` (`XR_VALVE_frame_controller_interaction`, enabled when the
  runtime offers it) and attached once, after the session is made. If the runtime refuses the 20 suggestions it gets
  them again without the stick clicks. `tools/steam_frame/check_xr_bindings.py` checks every path against the Frame
  profile's components, the one-hand buttons' hands and that action and localized names are unique. The log has the
  suggest result, `controller actions attached`, and the active interaction profile 2 s after attaching and on every
  change.
- The eye thread syncs the actions after each `xrWaitFrame` and writes a snapshot (buttons in SDL3's order, six axes)
  under a mutex. The input thread takes it once a sample (`vrPad` in `ps2_host_input.cpp`, through `pcsx2gs_vr_pad`)
  and `ps2_host_gamepads` merges it into SDL-0: buttons OR-ed with whatever SDL has there (Steam Input's pad shows up as
  `Steam Frame Controllers`), each axis whichever is further from rest. So the default bindings, the menus, the button
  prompts and the View hold read it like any pad, and the keyboard and other pads keep working. With no SDL pad in
  slot 0 the prompts use Steam's art, as the flat build does on the Frame.
- Focus: while the session isn't focused (and isn't a forced run) the snapshot reads released. When input goes live
  again, a control only acts once it's been seen released (sticks under 0.3, triggers under 0.15), so a button held
  through the system menu doesn't press and a pushed stick doesn't walk.
- Haptics: the game's motors for pad 1 go back with each sample and play on the controllers, large on the left, small on
  the right, refreshed every 50 ms with 150 ms pulses so they stop by themselves. The recentre buzz goes the same way.
- Recentre: hold View for 1 s. The input thread (`vrControl`) asks the GS through `pcsx2gs_vr_control(1)` and the eye
  thread recentres at its next frame, as on a system recentre. The press still reaches the game as Select. That hold
  doesn't quick-save when it's let go: GHR's Select save/load command (tap Select to save a state, Select + Start to
  load one) would otherwise save on every recentre. A tap still saves. The pad that held it buzzes (0.6 for 80 ms,
  settings-standard.md's `system`), over the game's own rumble while it lasts.
- Flat (`GodHandFrame`) and the x86-64 builds don't change: `vrPad` only runs with `PS2X_VR_STEREO`, and the GS only
  reports a live pad while a session runs.

## Focus

While the session exists but isn't focused (standby, the SteamVR menu, a Steam launch before the headset is in view)
the game is paused with the runtime's own pause (`ps2x::timecontrol`, the vblank held back), and it runs on when focus
comes back. A pause someone else set meanwhile is left alone. Forced-render runs never hold. The log says
`[vr] headset focused` / `not focused: the game holds`.

## Cutscenes and camera cuts: the cinema (rounds 5 and 6)

- Detection: GameWork flags5E4 (0x747A84) EVENT (0x20000000, "a cutscene is running", the flag the 60 FPS mode stands
  down on) or MOVIE (0x2000). `frame_patches.cpp` sends `vr_scene` 1 or 0 on each change, once a game frame.
- The GS reads the flag once at a field's first GIF record, so a field is all cinema or all immersive, in both eyes.
  The game clears EVENT a field before its last cutscene picture: without a hold the cut out showed one field of the
  cutscene camera immersive (a narrow card of the world). The cinema holds 8 fields after the flag goes; the first
  immersive field after the opening cutscene is then the loading screen.
- Camera cuts: camera.cpp marks each `vr_camera` as the player camera's (1), another's (0), or another camera held on
  the player's view (2, below). It only sends another camera while the player camera has been idle for 100 ms. Two
  fields running of another camera (now only the title and anything outside a stage) put the field on the cinema too,
  with the same 8-field hold after. Before round 6 the death and Continue cameras came out as a tilted card of the
  world in each eye; rounds 6 to 8 put them, and the grabs, on the cinema.
- The game's own camera moves during play (`game_cameras = player`, the default): grabs, suplexes, finishers, the
  roulette, the punishes and Gene's death stay in the world. It was jarring when these jumped from play
  into a 3D cinema (round 8). When another camera than the player's is updated (`cCamera_update`) while a stage plays
  (no EVENT, MOVIE or TITLE flag, not the title room, and the player camera has run in this room within the last
  minute), that update runs on the player camera's inputs: the base matrix (+0x180) and up (+0x240) as the player
  camera last left them, an eye and look point the hold picks (below), the VR fov (`game_fov`), no shake, and the
  head's turn as for the player camera. `cCamera_calcViewMatrix` reads exactly those (and `cCamera_update` +0x250 and
  the shake channels); everything below +0x180 is what they write. So the matrix, the frustum and the culling the game
  builds that frame are the held view, and the trace's matrix eye (the point the built matrix sends to x = y = w = 0)
  sits exactly on the eye the hold chose. The other camera's own inputs go back right after its update, so its logic
  (the roulette's bones, the grab's keyframes) carries on as the game's.
- What the cameras are (round 10, `PS2X_VR_HOLD_TRACE=1` logs the game camera's own eye and look, Gene, the nearest
  enemies and the held eye every 10 updates). Both belong to cCamManager at 0x463050:
  - 0x463970 is its parts camera (+0x920, `cCamManager_setPartsCamera`): the roulette, the punishes, suplexes and
    throws. Its own look point sits on Gene or on the enemy he holds (0.3 to 0.8 m from him), its eye 3 to 4 m off,
    often on the far side of him from the player camera.
  - 0x463580 is its motion camera (+0x530, `cCamManager_setMotCamera`), started only by `cScenario_startCamMotion`:
    a keyframed path in the world. In Stage 1's fight it shows the stronger enemy (148 hp) walking in from 27 m away
    while Gene stands still 20 m from the camera's look point. It isn't a camera on Gene at all.
- The held view for the parts camera and anything else (`vrHoldView`): the player camera's heading and its eye's
  height over its look point (0.3 to 2.5 m), round the fight's middle (Gene, or halfway to the enemy nearest him when
  the hold began if that was within 3 m, while it stays within 6 m), at the height where the hold began so a jump or a
  throw doesn't bob the view. The distance is the player camera's (2.5 to 6 m), longer if the two fighters are spread
  across the view (both inside 30 degrees of the middle). Then the line from the middle to that eye is tested against
  the stage's collision (cCollisionScroll, the same polygons as the see-through trigger), and the eye comes in to 0.4 m
  short of the first hit, never nearer than 1.2 m across the floor: in at once when a wall comes nearer, back out
  eased (0.1 an update). The middle follows the fighters eased (0.15 an update). Round 9 aimed a made-up eye at Gene
  without any collision test: in run a1's first hold its line to Gene crossed a wall for all 93 fields.
  Since round 12 the eye also steps in along that line, 0.25 m at a time, while short lines fanning out from it (1 m,
  10 to 40 degrees either side, at its height and 0.6 m under) hit collision; if no spot before the 1.2 m floor clears,
  it stays where it was (`PS2X_VR_HOLD_NEAR=0` turns this off). The first update's log line says what it did
  (`near the eye clear`, `blocked, in 2.10 -> 1.60`, `blocked, kept`).
- The scenario's shots (0x463580, round 15) go on the cinema screen like a cutscene: the game's own camera, with the
  cinema's fade through black in and out, then gameplay again. camera.cpp doesn't hold that camera
  (`vrScenarioShot`: the camera, a stage playing, VR on) and sends it from its first update marked 3, a cut; the GS
  puts a field rebuilt with it on the cinema at once instead of after two fields. The game draws one more frame from
  the camera it had when it switches into or out of the shot (run s2x60's field 7212: the player's picture, HUD and
  all, under the shot's camera), so the field where the kind of camera changes keeps the last field's camera and the
  change shows from the next. The log says `[vr] scene: the scenario's camera shot, on the cinema screen from field N`
  and `the scenario's shot ended at field N`; `PS2X_VR_DUMP` dumps the shot's first three fields and 30, 60 and 90 in.
  Rounds 9 to 14 held these shots on the player's own view, so you saw Gene and not the entrance (round 14 on the head). `PS2X_VR_SCENARIO_SHOTS=hold` (a test) keeps that. The parts camera (0x463970) keeps its hold.
- No see-through oval round Gene during a hold: with it on, a fence, a boardwalk or a low wall just below and in front
  of the eye dissolved into a band across the lower half of the eye (round 9's b7, round 10's a1, a4 and a5: 24 to 96%
  of the lower half). Since round 12 a hold sends an oval over the whole view instead, hiding only scenery within 1 m
  of the held eye (all of it inside 0.9 m): posts and railings the collision probes miss (round 11's h1 and round
  12's h2 each had one filling part of a hold's first field). The eye sits 0.3 m or more over Gene's middle, so the
  floor is always further away, the shader keeps the ground anyway, and the fighters aren't scenery. The band
  measure on round 12's holds: 0.9 to 7.8% of the lower half, as without it. It takes effect from the hold's second
  field (the first still has the previous oval). `PS2X_VR_HOLD_DISSOLVE=0` turns it off; a number sets the reach in
  metres (run h4 used 3 to show it: the wall and bench beside the eye were gone from the second field).
- `vr_camera` carries 2 for a held camera, from the hold's first update (until round 10 the GS only got it once the
  player camera had been idle 100 ms, so a hold's first 3 fields were rebuilt with the player camera's matrix). The GS
  draws it as the player's and logs `[vr] scene: game camera held on the player's view, immersive, from field N` and
  `[vr] scene: the player camera again from field N (held K fields)`; camera.cpp logs which camera and how it's
  framed (`[vr] game camera 0x463970 held: the player camera 4.33 m back across the floor; held at 4.33 m (fit 4.33,
  clear 4.33), framing Gene and his enemy`). Full-screen 2D (death text, Continue) is the 2D rule as before: the menu
  plane. `game_cameras = cinema` brings back rounds 6 to 8.
- The picture (round 6): in a cinema field each world vertex is reconstructed in the game camera's space as always and
  projected back with the game's own projection from an eye 32 mm left or right, so each eye's GS frame is the flat
  picture seen from that eye. It's also shifted 32 mm along the screen (in GS pixels at the screen's scale), so far
  things sit far behind the screen and things about 3 m from the camera on it. The game's guard band supplies the
  strip the shift uncovers at the frame's edge. 2D draws stay as the game drew them.
- The screen: the eye thread submits that frame as a projection layer of its own over a black one. Each view's pose is
  the screen's orientation (facing back along +z in the recentred space) at that eye's position, and its fov the
  screen's corners from there: `cinema_distance` (3 m) ahead, `cinema_width` (3.6 m) wide, centred at head height.
  Its height follows the shape the picture is shown in (round 9, `cinema_aspect = auto`): Bridge.cpp publishes it
  whenever the presentation's aspect changes, the same one the flat window uses. With `[Video] AspectRatio=16:9` that's
  3.6 by 2.02 m; while the port pillarboxes a 4:3 menu frame (`hud_layout.cpp`, the title at times) it's 3.6 by 2.7.
  Before round 9 it was always 4:3, so a 16:9 cutscene came out squeezed (my first headset session).
  The compositor maps the frame exactly onto that rectangle whatever the head does, which is the usual cinema
  pattern. Round 5 instead put every vertex on the screen in the eye's view and clipped with the GS scissor, a
  bounding box: the picture came out a lopsided card with the game's guard-band clip showing, and spilled past the
  corners with the head turned.
- The black surround is a projection layer of one opaque black cell of the fade swapchain at the eyes' own poses.
- Fades: SteamVR on the Frame has no `XR_KHR_composition_layer_color_scale_bias` (not in its `vrclient.so`), so the
  fade is a quad layer 1 m ahead in view space, 4 m square, showing one cell of a 264x8 swapchain of black cells with
  alpha k/32, filled once. Every switch between the cinema and gameplay goes to black at once (the field's picture is
  already the new scene's), holds 0.08 s and comes up over 0.25 s; the cinema's 8-field hold before gameplay fades out
  over 0.12 s first. Darkening is immediate and brightening rate-limited, so a switch back mid-fade can't pop.
- Log: `[vr] cinema layer: eyes at ..., fov L ... R ... (deg)` and `[vr] cinema screen: W x H m at D m (A:1)` on the
  switch and every 5 s.
- `cutscenes = immersive` keeps the old behaviour: cutscenes drawn like gameplay, from their own cameras.
- Log: `[vr] scene: cutscene, on the cinema screen from field N` and `[vr] scene: gameplay, immersive from field N`.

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
| `cutscenes` | cinema | `cinema`: cutscenes and movies on the cinema screen. `immersive`: drawn like gameplay |
| `cinema_distance` | 3.0 | Metres to the cinema screen |
| `cinema_width` | 3.6 | Metres wide |
| `cinema_aspect` | auto | The screen's shape: `auto` follows the game's picture (16:9 with AspectRatio 16:9), or `4:3`, `16:9`, a number |
| `game_cameras` | player | `player`: the game's own camera moves during play (grabs, finishers, the roulette, death) keep the player's view. `cinema`: on the cinema screen, as in rounds 6 to 8 |
| `foveation` | 2 | Shading density across each eye's world pass (round 13). `0` off. `1` never below the middle's angular density (at 4x that changes nothing, see below). `2` down to half of it past 30 to 50 degrees off the eye's axis, or 8 to 24 degrees off the gaze. `3` down to a quarter past 25 to 50 degrees off the axis (it coarsens the fighters' legs where you look) or 8 to 24 off the gaze |
| `gaze_foveation` | 1 | Round 14: the full-density region follows the eyes while the runtime gives a valid gaze (`XR_EXT_eye_gaze_interaction`), with the fixed map as the fallback. `0` keeps the fixed map |

None of them is written to GHR.ini unless you add it. Before round 9 `cutscenes`, `cinema_distance` and
`cinema_width` were only read from the environment; now all of these come from the ini too.

## Foveation (round 13, 2026-11-27)

Each eye's picture is a planar projection over the eye's own fov tangents (about -1.66 to 1.22 across and 1.17 to
-1.74 up and down for the left eye), and the layer shows it over the same tangents. A planar picture already spends
more pixels per degree toward its edges: along x at tangents (tx, ty) it has (1 + tx^2 + ty^2) / sqrt(1 + ty^2) times
the middle's (y likewise), so about 3.4 times in the corners. That's the room foveation takes.

- `GSDeviceVK` gives the world pass of each eye a Vulkan fragment density map (`VK_EXT_fragment_density_map`,
  non-subsampled targets, since PCSX2 samples its own targets afterwards). Stereo only: the extension isn't even
  enabled without stereo, the headset's device and `foveation` above 0, so the flat title is untouched.
- The map is one linear R8G8 image per eye and target size, 32-pixel texels, written on the CPU from the eye's
  tangents and the frame the last world draw used (`stereo::FoveaFrame`). Turnip reads it on the CPU too, one value
  per bin at the bin's middle, when it records the pass; so a rebuild needs no copy, and each texel holds the finest
  value within half a bin of it (`PS2X_VR_FOVEATION_REACH`, default a sixth of the target's height).
- Level 1 shades a fragment as many pixels wide as the local excess, so nothing ends up below the middle's density.
  Levels 2 and 3 also let the density fall below the middle's: to half past 30 to 50 degrees off axis (2), to a
  quarter past 25 to 50 degrees (3). Fragment areas are 1, 2 or 4 a side.
- Only draws `stereo::PrepareDraw` marks as the eye's own picture (world, billboards, the clear and full-screen draws
  into the scene) and only passes with depth get the map. HUD and text draws, menus and cinema fields don't. The
  full-size post passes (a draw or two each, no depth) don't either: Turnip renders a pass with a density map tiled,
  and those passes cost more tiled (a load and store of the whole target each) than untiled, so foveating them made
  the GPU time a present 12.9 ms against 11.5 (f4b). The native-resolution blur chain isn't the picture at all.
- Turnip picks bins by count, not by the map: a foveated 2048x1792 world pass gets 12 bins of 576x608 (4 across, 3
  down) instead of 11 of 192x1792. So the map really has 12 cells at 4x. Level 1 comes out full density in all of
  them (an exact A/B differs by 3 to 3,769 pixels, identity noise), so at 4x it only costs the bin change (2.5% more
  for the world pass). Level 2 is full in the middle two columns of the top two rows, 2x1 or 2x2 in the outer column
  and 1x2 to 2x2 along the bottom row.
- `DISABLE_VULKAN_FDM_INJECTION_LAYER=1` is set at start-up while foveation is on (Vulkan allows one density map
  per pass). Valve's layer never touched this app's passes anyway: with `FDM_DEBUG=debug` only its OpenXR side logs
  (`added swapchain size 2160`), and no GS target is that size.
- Turnip (Mesa 27.0.0-devel) doesn't advertise `VK_FORMAT_FEATURE_FRAGMENT_DENSITY_MAP_BIT_EXT` on any format, though
  it takes R8G8_UNORM maps, so the bit isn't required on Qualcomm's GPUs.
- Tests: `PS2X_VR_FOVEATION_EYES=left` (or `right`) foveates one eye only; with `PS2X_VR_STEREO=identity` the other
  eye is the exact reference picture. `[vr-fov]` lines log each map (texel counts by fragment size, the share of
  fragments left) and every 20 s the foveated draw count.

## Foveation that follows the eyes (round 14, 2026-11-27)

Round 13's map sat on each eye's axis, so it had to keep the whole middle 30 degrees dense. Now the dense region sits
where you look, and the fixed map is only used while there's no gaze.

- Gaze: `XR_EXT_eye_gaze_interaction` is enabled at instance creation when the runtime offers it and `gaze_foveation`
  and `foveation` are on (`[openxr] XR_EXT_eye_gaze_interaction offered, enabled ...`, then the system's
  `supportsEyeGazeInteraction`, which SteamVR on the Frame says yes to). Its own action set (one pose action on
  `/user/eyes_ext/input/gaze_ext/pose`, profile `/interaction_profiles/ext/eye_gaze_interaction`) is attached in the
  same `xrAttachSessionActionSets` call as the controllers' and synced with them, and an action space is made for the
  pose.
- Timing: on every eye frame, right after the eye views are located for the predicted display time, the gaze space is
  located in the same space for the same time. A sample counts only with the orientation valid and tracked bits. The
  views and the gaze go to the GS together (`SetEyes(eyes, &gaze)`), so a field's gaze is the one sampled with the
  poses it's drawn with, for the display time those poses are for.
- Into each eye: the gaze direction (the pose's -z) is rotated into each eye's own frame and becomes tangents of that
  eye's picture, the same tangents the layer shows the picture over. Vergence is ignored: both eyes take the gaze ray's
  direction, not a point at a depth. For something 0.5 m away that puts each eye's centre about 4 degrees off, which
  is inside the full-density region.
- Light noise filtering on the eye thread: each sample moves the filtered gaze 0.6 of the way to it, and jumps over
  4 degrees (saccades) are taken at once.
- Steering, once a field on the GS thread (`stereo::SteerFovea`): the centre trails the gaze on a 2 degree leash
  (`PS2X_VR_GAZE_LEASH`). It stays put while the gaze is within the leash and moves only as far as it must when the
  gaze leaves it. A lost gaze holds the centre for 0.3 s (`PS2X_VR_GAZE_HOLD`, blinks), then eases back to the fixed
  map over 0.5 s (`PS2X_VR_GAZE_EASE`). A gaze coming back puts the centre on it at once, which only coarsens bins the
  eye isn't on.
- The falloff: full density within 8 degrees of the centre (`PS2X_VR_GAZE_INNER`), then linearly down to half
  (`foveation` 2) or a quarter (3) of the middle's angular density over the next 16 degrees (`PS2X_VR_GAZE_RAMP`), on
  top of the planar picture's own excess toward its edges as in round 13. So it goes full, 2x2, then 4x4 at level 3,
  never full straight to a quarter. The fixed map is round 13's.
- Snapping to Turnip's bins: the map only counts at the bin middles (576x608 at 4x, 576x576 at 5x), so each texel
  takes the finest value within half a bin (288x304 target pixels), and a texel turns coarser only once the full
  region plus 3 degrees (`PS2X_VR_FOVEATION_HYST`) no longer reaches it. A gaze resting near a bin edge doesn't flip
  the bin from field to field. In practice the full region is the bin the gaze is in plus any the 8 degrees reach
  into, 1 to 4 bins.
- Rewriting the map, not `VK_EXT_fragment_density_map_offset`. Turnip has the offset extension, but with it the bins
  slide, which adds a bin row and column and drops the fast store for non-subsampled images (ours are, since PCSX2
  samples its targets). Every attachment of the pass would also need the offset flag (every GS target) and the pass
  `vkCmdEndRenderPass2`, and the coarse blocks' grid would move with every gaze change, shimmering in the periphery. A
  rewritten map keeps the grid fixed and costs 0.4 to 0.9 ms of CPU a rebuild.
- The rewrite: Turnip reads the map on the CPU in `vkCmdEndRenderPass` (`tu_cmd_render_tiles` calls
  `tu_calc_tile_config`, Mesa's `tu_cmd_buffer.cc`), GMEM passes included. Each map has two images; a changed map goes
  into the one no open pass uses, and switching views ends the pass that had the other. Maps are rebuilt only when the
  centre, the shape or the frame changes.
- Menus, cinema and the HUD stay full density as before (`stereo::FoveateDraw`).
- With the headset on (4x, level 2): the gaze is valid in every eye frame, the centre mostly within 8 degrees of the
  eye's axis, and the map is rebuilt about 7 times a second (0.43 ms each). Each sample is 53 to 65 ms older than the
  display time it's located for (82 ms at most). That's counted from the sample's own time (`XrEyeGazeSampleTimeEXT`),
  so locating it for a later field time would only make it bigger; the time asked for is already the display time
  the field's poses are for. The 10 s `[vr-gaze]` line now splits the age into how far ahead that display time is and
  how old the sample is right now (`XR_KHR_convert_timespec_time`), so a run on the head shows how much is the tracker.

## Known limits of reconstruction

- The game culls and clips to its own frustum. With the head-steered 120 degree camera the eyes are covered in the
  fight (below); what the game doesn't draw is black.
- The port's see-through oval (walls between the camera and Gene dissolve) rebuilds each pixel's world position from
  the screen position, the depth and an inverse world-to-screen matrix. With the flat camera's matrix in a re-projected
  eye it hid a checkerboard oval of the ground (round 5's teal). Since round 6 each eye gets its own
  (`stereo::EyeSeeThrough`, through `Bridge.cpp` GetSeeThrough): the eye's world-to-screen matrix is built the way
  PrepareDraw moves a world vertex (camera space from the game's matrix rows, the eye's A and b, the eye's projection
  into the GS frame) and its depth row is the game matrix's own, because the re-projected Z is Z Q'/Q = Zh / z_eye. The
  oval's flat centre is put at Gene's depth (camera.cpp now sends Gene's middle after the wall value) and projected
  into the eye; its radii scale by the eye's pixels per metre there over the flat's; the hiding distance moves by the
  eye's distance to Gene minus the game eye's. Off in ipd mode and in cinema fields. Since round 12 both eyes of a
  field use the oval as the left pass first saw it (`GetSeeThrough` keeps it for the right eye's replay): the game
  sends it from its own thread, and a change landing between the two passes gave round 11's scenario hold the
  dither in the left eye only.
- Draws without perspective Q (untextured 3D, if the game has any into the display buffer) can't be reconstructed
  and stay at screen depth. The dumps show which.
- Sprites can't rotate in the GS, so HUD sprites don't counter-roll with the head.

## Diagnostics

- `PS2X_VR_STEREO`: `0` off (default), `identity` (both eyes the game's own view: the replay purity gate, left and
  right must match pixel for pixel), `ipd` (the game's view and fov with the eyes 64 mm apart), `1` full.
- `PS2X_VR_DUMP=<dir>` with `PS2X_VR_DUMP_EVERY=<fields>`: both eye pictures as BMP. `[vr-dump]` lines give each dumped
  field's fovea (state, centre per eye, shape).
- `PS2X_VR_GAZE_TEST` (environment only, a test setting): a made-up gaze for unattended runs. `<x>,<y>` degrees right
  and up, `wander[:<ax>,<ay>[:<dwell>]]` (fixations at pseudo-random points, saccade jumps, 0.3 degrees of jitter),
  `sweep[:<ax>,<ay>[:<period>]]`, `off`, or `file:<path>` to read one of those from a file whenever it changes.
  `PS2X_VR_GAZE_TEST_DROP=<at>:<for>,...` makes it invalid for those windows (seconds from the session start).
  Tunables: `PS2X_VR_GAZE_INNER` (8), `PS2X_VR_GAZE_RAMP` (16), `PS2X_VR_GAZE_LEASH` (2), `PS2X_VR_GAZE_HOLD` (0.3),
  `PS2X_VR_GAZE_EASE` (0.5), `PS2X_VR_FOVEATION_HYST` (3) and `PS2X_VR_FOVEATION_REACH` (`288,304`). `[vr-gaze]` lines:
  validity changes, every 10 s the share of valid eye frames and the samples' age, every 20 s the fields in each
  steering state; `[vr-fov]` adds the map builds' CPU time and the average share of fragments.
- `PS2X_VR_WEAR_BENCH=1` (through the one-shot `diag.env`, never the play folder): an on-head A/B. Every
  `PS2X_VR_WEAR_BENCH_SECONDS` (15) the foveation lever moves on (off, fixed level 2, gaze level 2, gaze level 3) and
  `[vr-perf]` is logged on the same boundaries, after a `[vr-bench] segment ended: foveation ...` line naming what
  that stretch had.
- `PS2X_VR_DUMP_TRIGGER_FIELDS=<n>`: the trigger file dumps that many fields in a row (default 2).
- `PS2X_VR_DRAWLOG=<n>`: every draw of every n-th replayed field and the rule it got (`[vr-draw]` in the log). Since
  round 12 those fields also log PCSX2's Vulkan side (`[vr-rp]`): each render pass begun (size, targets, whether it
  starts with a clear), each HW draw (targets, depth test and write, blending, barriers) and each stretch copy, so a
  Turnip trace (`MESA_GPU_TRACES=print_json`) can be matched to the game's draws.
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
- `PS2X_VR_FORCE_HZ=<hz>` (with `PS2X_VR_FORCE_RENDER=1`): a stand-in for the eye rate on the head, in standby. After each
  standby frame the eye thread paces `PS2X_VR_FORCE_HZ_SPAN` seconds (default 2) of frames from its own clock: the
  synthetic head's eyes for the next field, the newest pair's fence waited outside the lock, and in place of
  `xrBeginFrame`/`xrEndFrame` one submit under the queue lock that copies two eye-sized images (about the reads and
  writes of compositing two layers). `PS2X_VR_FORCE_HOLD_MS` keeps the lock that much longer per frame, as the
  runtime's own calls might. It doesn't stand in for the compositor's real GPU work or timing, the runtime's waits,
  or the display's deadline (no missed frames), so it's a floor for the load on the head, not the same thing.
- `PS2X_VR_MIRROR=1` presents the flat window while the headset runs (it's off then by default, see above).
- `PS2X_VR_SWAP=0` saves and restores the eyes' targets by copying, as before round 11. `PS2X_VR_HOLD_KEEP=0` puts a
  held camera's own eye, look, up and fov back right after its update, as before round 11 (the fighters then drop
  out of suplex holds). Since round 11 they stay until the camera's next update, and go back there only where
  nothing else wrote meanwhile.
- `PS2X_VR_PAD_SCRIPT=<file>`: scripted controller action values for unattended runs. When the file appears the eye
  thread reads it, deletes it and plays it through the same snapshot, gate and merge as real presses. Tokens are
  `<controls>:<ms>`, controls joined by `+`: `a b x y lb rb lt rt ls rs view menu up down left right`, and `lx= ly= rx=
  ry=` with a value (OpenXR's sign, y up positive); `wait:<ms>` holds nothing. The eye thread checks for it every
  0.25 s and steps it each eye frame, paced ones included (round 10: before, a paced span starved it, and round 9 had
  to cut the span to 0.1 s), so steps shorter than a frame (11 ms at 90 Hz) can be missed. `[vr-pad]` in
  the log gives every change of the snapshot while a script is set, and the first 60 otherwise (a headset test's presses).
- `PS2X_VR_DRAWLOG` fields also list the transfers (`[vr-xfer]`: direction, source, destination, size) and, for unit-Q
  draws, the billboard fit and the depth range they'd get.
- `PS2X_VR_WATCH=<from>-<to>[,...]` (blocks, hex): a field whose first pass draws or transfers into one of the ranges
  gets its whole draw and transfer log printed (`[vr-watch]`), with the two fields before it, at most
  `PS2X_VR_WATCH_MAX` fields per range (20). `PS2X_VR_WATCH_TEX=<block>` triggers on a full-frame draw sampling that
  texture.
- The draw log also gives each draw's raw PRIM, ALPHA, TEST, TEX0, FBA, FBMSK, PABE and FOGCOL.
- `PS2X_VR_SNAP=<dir>` with `PS2X_VR_SNAP_FROM=<field>`, `PS2X_VR_SNAP_MAX=<n>` (4) and `PS2X_VR_SNAP_IDLE=<n>`: in
  draw-logged fields, the scene (0xE00) and the display buffer before each change of pass, colour beside alpha, at the
  GS's own resolution. IDLE also takes fields after one with no world (menus). `PS2X_VR_PROBE=x,y`: in those fields,
  the scene's colour and depth at (x, y) and (x+1, y) before every draw (`[vr-probe]`). That's what found the oval.
- `PS2X_VR_DUMP` also dumps the three fields from each cinema switch, and two when the see-through oval comes on.
- `PS2X_VR_DUMP_TRIGGER=<file>`: a run script creates the file to dump the next two fields (checked every 30 fields).
- `[vr] see-through eye N field F`: the flat oval and the eye's (centre from the frame's middle, radii, hiding
  distance), every 600 fields, every 30 with `PS2X_VR_DUMP`.
- `PS2X_VR_PTRACE=1` lets a sampler outside the game's container attach (Yama's ptrace scope 1).
- Round 15's steadiness measure (`PS2X_VR_STEADY=<file>`, a test; see Measured, round 15). Per field it finds the
  camera the field's draws were really built with, among the game thread's last 16 cameras, as the one under which the
  stage's static geometry lands where it was seen before in the world (points matched across fields by the draw's
  texture, vertex count and the vertex's own S/Q, T/Q; a key seen twice in a field is left out, one whose world
  position doesn't hold is dropped, and the references start again after a room change). Then each static point as the
  eye shows it (the camera the field was rebuilt with) against where it should be (the real camera), both in the eye's
  frame for the pose the pair goes out with: an angle per point, written per field as `F` lines (mean, 95th and max of
  the field's points, the head's turn rate). The eye thread writes an `L` line per eye frame with the field it showed,
  so per-layer numbers count each field once per frame it was shown. In menu fields drawn the old way, `M` lines give
  each sprite's worst corner against the plane it stands for. `tools/steam_frame/vr_steady.py <run dir>` makes the tables from a run's `shots/steady.txt`.
- `PS2X_VR_HEAD_PATH=1` (forced runs only): a scripted head in a 30 s cycle from the session's start, driving
  everything a real pose drives (steering, the eyes, the layer, a menu's placing): 4 s still, 12 s of smooth turning
  (yaw 40 degrees either way every 4 s, 63 degrees a second at the middle, pitch 12 degrees every 5.3 s), 12 s of sharp
  turns of 50 to 80 degrees in 0.3 s each (310 to 500 degrees a second at the peak) with 1.2 s held between, 2 s still.
- `PS2X_VR_DOWNSCALE_REUSE=1` (round 16, a test lever, off by default): the depth of field's 8 strips share one
  downscaled copy of the frame instead of a copy each; `=right` does it in the right eye only, so with
  `PS2X_VR_STEREO=identity` the left eye is the reference. `[pcsx2-gs] stereo downscale reuse` counts the copies made
  and reused. It isn't the same picture at a strip's edge (Measured, round 16).
- `PS2X_VR_CAMERA_IN_ORDER=0` rebuilds fields with the newest camera as before round 15; `PS2X_VR_STEADY_AB=<s>`
  switches between that and the in-order camera every s seconds (the old way first) for an A/B in one run, logged as
  `[vr-steady] fields rebuilt with ...`. `PS2X_VR_MENU_LAYER=0` puts menus back in the eyes;
  `PS2X_VR_MENU_LAYER_AB=<s>` switches likewise (`[vr-steady] menus ...`).
- `PS2X_VR_MENU_ANCHOR=0` keeps full-screen menus on the gameplay HUD's plane; `PS2X_VR_MENU_ANCHOR_SKIP=<n>` leaves
  the first n openings there, for before and after dumps in one run. `[vr] menu: placed at yaw ...` logs each placing.
- Test runs and a headset on (round 9): a run with any of `PS2X_VR_FORCE_RENDER`, `PS2X_VR_FORCE_HZ`, `PS2X_VR_PAD_SCRIPT`,
  `PS2X_VR_DUMP`, `PS2X_VR_DIAG_*`, `KAMITE_CHEATS`, `KAMITE_ROOM_JUMP` or `GHR_RUN_SECONDS` logs `[vr] test run (...):
  it quits if the headset is put on`. If the session then goes visible (4) or focused (5), someone has the headset on:
  runs with the headset off stay at state 3 the whole run (every round 7 run, forced or not), and round 8's went 4 then 5 when I
  put it on and played the scripted, cheated run (enemies couldn't die). The eye thread drops the pad script at
  once and logs `[vr] SAFETY: ...` three times; `Hold()` returns 2, main.cpp's guard thread sees it within 0.2 s and
  stops the run the way the time limit does (exit code 0). I picked quitting over carrying on without the cheats:
  by then the cheats, a room jump and the script's progress are already in the game, so only a fresh start is a clean
  game. `PS2X_VR_GUARD_SELFTEST=<s>` trips it that long after start, to check the path unattended.
  Run scripts also poll the log for `[vr] session state 4` or `5` and stop the run themselves.
- `KAMITE_ROOM_JUMP=<room hex>:<point>[:<frames>]` (any build, scripted runs): the F2 menu's room jump, once, after
  Gene has been in play that many frames in a row (300 by default). `104:0` is Elvis's room; jumping there from the
  first street ends level 1-1 and brings up the map screen (save, continue, shop, casino). With
  `KAMITE_CHEATS=god=1+onehit=1` a script gets from the title to the shop, Elvis and Stage 1's clear in a few minutes.
- In a scripted run the mouse buttons are the attacks (square on the left button, triangle on the right, through
  `xkey`'s `button1` and `button3`), arrow keys move menu cursors, Space confirms and BackSpace backs out.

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

## Measured (2026-11-26, round 7)

Run s4: the final build at 90 Hz paced eyes (`PS2X_VR_FORCE_HZ=90`), 150 s of Stage 1's street fight (scripted mouse
attacks, god mode and dizzy on so nobody dies). Game 30.0 FPS (28 at the lowest second), 60.0 fields (59), speed
100.0% (99). Eye thread 85.5 to 86.5 frames a second, 0 missed, 0.05 to 0.08 ms of CPU a frame, the newest pair's
fence 2.8 to 3.8 ms. PCSX2's GPU 6.2 to 9.6 ms a present. Skipped fields 0. Per thread (top -H, 20 s): GameThread
38%, GameThread 28%, GSThread 21%, VUThread 15%, GIFThread 4%, VREyes 1%.

## Measured (2026-11-26, round 9)

Run b7, the final build: `PS2X_VR_FORCE_HZ=90` with `PS2X_VR_FORCE_HZ_SPAN=0.09`, Stage 1's street fight driven by
the pad script (god mode and dizzy on, nodeath off), 220 s after the stage load. Game 30.0 FPS (28 at the lowest
second), 60.0 fields (56), speed 100.0% (95). Skipped fields 0. Six game cameras were held on the player's view in it
(18 to 180 fields each) and the stage never switched to the cinema. The short span was needed because the pad script
only steps on the eye thread's standby frames, and with the default 2 s span it missed the title's presses; so the
eye thread ran 48.8 to 50.0 frames a second here, not round 7's 85 to 86. It's a lighter stand-in than round 7's
measurement, not the same one. Eye-thread CPU 0.09 to 0.11 ms a frame, the newest pair's fence 1.8 to 3.7 ms, PCSX2's
GPU 6.0 to 9.2 ms a present.

## Measured (2026-11-27, round 10)

Run a6, the final build: `PS2X_VR_FORCE_HZ=90` at the default 2 s span (the pad script now steps on the paced
frames), Stage 1's street fight driven by the pad script (god mode and dizzy on), 220 s after the stage load. Game
30.0 FPS (29 at the lowest second), 60.0 fields (59), speed 100.0% (99), 0 skipped fields, the eye thread at 85.5 to
86.7 frames a second (round 9's 0.09 s stand-in: 43.7 to 50). Eye-thread CPU 0.07 to 0.09 ms a frame, the newest
pair's fence 2.4 to 3.8 ms, PCSX2's GPU 6.0 to 8.6 ms a present. Four holds (three suplexes on 0x463970, one scenario
shot on 0x463580), 59 to 88 fields each.

The band, measured on the eye dumps at each hold's first and 40th field (a pixel counts when, over 9 by 9 pixels,
the rows alternate by more than 18 levels at the stripes' period and 2.5 times more than the columns do; play reads 1
to 5% on this): share of the eye's lower half in the band.

| Run | Build | Holds (cameras) | Lower half in the band |
| --- | --- | --- | --- |
| a1 | round 9 | 4 (3 parts, 1 scenario) | 24 to 32% at the first suplex's start, 73 to 80% on the scenario shot, 1 to 6% on the rest |
| a4 | framed, eye clear, oval on | 5 (4 parts, 1 scenario) | 82 to 88% at one suplex's 40th field, 2 to 7% on the rest |
| a5 | as a4, oval on for the scenario only | 4 (3 parts, 1 scenario) | 94 to 96% at the scenario's 40th field, 1 to 6% on the rest |
| a6 | final, no oval in a hold | 4 (3 parts, 1 scenario) | 0.6 to 3.1% on all |

The trace's sight line from the fight's middle to the held eye crossed the stage's collision in every traced update
of a1's first hold (and the scenario hold's made-up eye), and in none of a6's 39.

## Measured (2026-11-27, round 11: resolution and frame rate)

Stage 1's fight at 90 Hz paced eyes (`PS2X_VR_FORCE_HZ=90`, 2 s span), pad script, god mode and dizzy on, about 200
s after the stage load, forced render in standby. The settings came from the environment (`PS2X_GS_SCALE`,
`KAMITE_FPS60`). Speed and game FPS are averages with the lowest second in brackets; GPU is PCSX2's per present.

| Run | Build | Internal x Fps60 | Game FPS | Fields/s | Speed | Skipped | GPU ms/present | Eye fps |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| b1 | round 10 | 3x, 30 | 30.0 (29) | 60.0 (58) | 100.0% (99) | 0 | 7.3 (6.0 to 8.7) | 85.4 to 86.8 |
| r4 | round 10 | 4x, 30 | 29.8 (22) | 59.4 (44) | 99.1% (75) | 0 | 13.0 (11.2 to 16.0) | 54.9 to 85.9 |
| x-dof | round 10, DOF off | 4x, 30 | 29.0 (20) | 58.0 (40) | 96.6% (66) | 0 | 14.6 | 26.9 to 84.8 |
| s4 | swaps | 4x, 30 | 29.5 (21) | 59.0 (44) | 98.4% (72) | 0 | 12.2 (10.2 to 15.4) | 59.2 to 86.0 |
| c4 | swaps | 4x, 30 | 29.9 (21) | 59.8 (43) | 99.6% (70) | 0 | 12.0 (9.9 to 14.1) | 67.3 to 86.7 |
| f3 | swaps, held fix | 3x, 60 | 58.6 (40) | 58.6 (40) | 97.6% (67) | 0 | 13.9 (10.6 to 21.9) | 21.7 to 86.3 |
| f3g | same, `TU_DEBUG=gmem` | 3x, 60 | 58.2 (38) | 58.2 (38) | 97.0% (63) | 0 | 14.5 | 31.0 to 86.5 |
| h1 | final | 3x, 30 | 30.0 (29) | 60.0 (58) | 100.0% (98) | 0 | | |

- The GPU clock sat at 903 MHz the whole time in every run, so it says nothing about load. GPU temperature went from
  50 to 75 C over the session. Per-thread CPU at 3x, 30 FPS: GameThread 41% and 30%, GSThread 27%, VUThread 18%;
  at 3x, 60 FPS: 54%, 41%, GSThread 46%, VUThread 31%. The CPU has room; the GPU doesn't.
- A Turnip trace (`MESA_GPU_TRACES=print_json`) of the 4x fight: about 880 ms of GPU a second. Per eye and game
  frame: a 1.7 ms two-draw pass (the game's full-frame sprites that write one depth with ALWAYS), the world pass
  (6 to 7 ms tiled, plus about 2 ms more), three pairs of post passes (a one-draw 512x448 pass reading the frame,
  about 0.9 ms, then a full-resolution one-draw pass with depth, about 0.7 ms), and a chain of small 512x448 blur
  passes. Low-resolution Z is off in every pass; the depth writes with ALWAYS turn it off.
- Things that didn't help: depth of field off (`PS2X_PCSX2_DOF=0`, run x-dof), `TU_DEBUG=gmem` (f3g), and turning
  those depth-writing sprites into a depth clear plus the draw with depth writes masked (run z4: 15.7 ms a present
  against 12.0; a clear outside the pass costs more than the draw). The last one isn't in the code.
- So 3x at 30 FPS is what holds with margin: about 7.3 ms of PCSX2 GPU per present, half a field's 16.7 ms, and
  the lowest second at 98 to 99%. 4x needs about 20% less GPU and 3x at 60 FPS about 25 to 30% less. Standby GPU
  times are a floor for the load on the head, so the margin counts.
- What the eye can use: SteamVR recommends 1728x1728 eyes (we use 2160x2160). The GS frame (512x448 at the scale)
  covers the same fov as the swapchain, so 3x (1536x1344) is a little under the recommended size, 4x (2048x1792)
  is about at it, and 5x and up is detail the eye can't resolve.
- `Fps60=1` in VR plays at 60 game frames a second (30 in cutscenes, as flat), replays every field, and the held
  cameras update every 16.7 ms. Scene detection, holds, the cinema, menus and the test-run guard behaved as at 30.

## Measured (2026-11-27, round 12: GPU per eye)

Same method as round 11 (Stage 1's fight, 90 Hz paced eyes, pad script, god mode and dizzy, forced render in
standby, settings from the environment). Averages, lowest second in brackets. GPU is PCSX2's per present (60 a
second); a field is 16.7 ms.

| Run | Build | Internal x Fps60 | Game FPS | Speed | Seconds under 95% | Skipped | GPU ms/present |
| --- | --- | --- | --- | --- | --- | --- | --- |
| b0 | round 11 | 3x, 30 | 30.0 (30) | 100.0% (100) | 0 of 218 | 0 | 7.3 (5.9 to 9.6) |
| c0 | round 11 | 4x, 30 | 28.2 (23) | 93.6% (76) | 74 of 203 | 0 | 15.8 (12.2 to 21.0) |
| f3 (round 11) | round 11 | 3x, 60 | 58.6 (40) | 97.6% (67) | | 0 | 13.9 |
| c1 | both cuts | 4x, 30 | 30.0 (28) | 99.9% (92) | 1 of 204 | 0 | 11.3 (8.9 to 13.5) |
| c2 | final | 4x, 30 | 30.0 (29) | 100.0% (97) | 0 of 205 | 0 | 11.6 (9.0 to 12.8) |
| c3 | final, GPU at 70 C from the start | 4x, 30 | 29.3 (25) | 97.5% (83) | 42 of 204 | 0 | 12.8 (9.8 to 18.7) |
| a8 | final, anisotropic 8x (137 s) | 4x, 30 | 30.0 (28) | 99.9% (93) | 1 of 137 | 0 | 11.9 (10.5 to 13.4) |
| ps4 | final, PostEffects=ps2 (a look change), GPU at 69 C | 4x, 30 | 29.9 (26) | 99.7% (84) | 4 of 205 | 0 | 12.0 (9.0 to 15.7) |
| f1 | both cuts | 3x, 60 | 59.6 (48) | 99.3% (80) | 11 of 219 | 0 | 12.1 (9.7 to 15.5) |
| h2 | both cuts | 3x, 30 | 30.0 (30) | 100.0% (100) | 0 of 248 | 0 | 6.1 (4.8 to 7.2) |
| h3 | final | 3x, 30 | 30.0 (28) | 100.0% (94) | 1 of 248 | 0 | 5.9 (5.1 to 7.1) |

- c0 ran hot (GPU 76 C at its end against 62 C for c1), so the 4x gap is wider in it than in round 11's c4 (12.0
  ms). h3's one 94% second is a single 90 ms frame late in the run, away from any hold.
- Turnip traces at 4x (tr0 before, tr2 after): 861 ms of GPU a second at 26.5 game frames (32.5 ms a game frame)
  against 788 at 30.0 (26.3 ms), about 19% less. A game frame at 4x is now: the world pass 6 to 6.6 ms an eye, the
  full-resolution post passes about 3.5 ms an eye (the depth-tested depth-of-field pass 1.5 of it), the native
  post chain about 2.1 ms an eye (its first pass, the "upscaled" post-effect downsample, 1 ms), the copy into the
  display buffer 0.75 ms an eye, the HUD 0.1, the swapchain copies 0.5 to 0.8 and the vsync's Merge 0.2 to 0.4 ms
  a vsync.
- Picture checks: FXAA only ever reached the window (the eyes are the targets; no code path between). The depth
  fill was checked in identity mode with the change in the right eye only (`PS2X_VR_DEPTH_FILL=right`): L against
  R over 20 fight dumps differs by 0 to 1,311 pixels of 2 million, single pixels along wires and roof edges, the
  identity noise round 11 saw with or without swaps; no surface or region differs.
- What didn't make it: the world pass's low-resolution Z is off because its first draw blends and writes depth
  (Turnip: "Depth write + blending"), which is the game's own draw. The downsample can't take fewer fetches
  without changing values (16 texels at a stride of 2). Merge on the repeated vsync at 30 FPS and the
  eye-independent 128x128 passes are worth about 1% together.
- So 3x at 30 FPS holds with room: 6 ms a present of the field's 16.7. 4x at 30 FPS holds in a cool run (c2) and not
  in a warm one (c3, after two runs back to back), so it has no margin for the load on the head. Anisotropic filtering at
  8x instead of 16x bought nothing measurable, and PostEffects=ps2 (the post effects at the PS2's resolution, which
  changes the look) about 6% at 4x warm: not enough to make 4x hold either. 3x at 60 FPS still drops to 80% at its worst second. Fractional
  scales aren't possible yet: `PS2X_GS_SCALE` is read as a whole number, and PCSX2 falls back to a nearest-pixel
  downsample for the post effects at a fractional scale, which would change their look.

## Measured (2026-11-27, round 13: foveation)

Round 11's method again. "Back to back" means the run started straight after another one, which is the warm case
round 12's c3 failed in. Traced runs (b4, f4a, f4b) carry the trace's own cost.

| Run | Build, foveation | Internal x Fps60 | Game FPS | Speed | Seconds under 95% | Skipped | GPU ms/present | GPU in the fight |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| b3 | round 12, `FDM_DEBUG=debug` | 3x, 30 | 30.0 (29) | 100.0% (100) | 0 of 218 | 0 | 6.6 (5.2 to 9.2) | 53 to 50 C |
| b4 | round 12, traced | 4x, 30 | 29.8 (23) | 99.1% (76) | 12 of 205 | 0 | 11.8 (9.2 to 14.9) | 66 to 64 C |
| f4a | round 13, off (traced) | 4x, 30 | 29.8 (23) | 99.3% (75) | 6 of 204 | 0 | 11.5 (9.3 to 15.2) | 63 to 62 C |
| f4b | level 1, post passes too (traced) | 4x, 30 | 29.9 (26) | 99.4% (85) | 6 of 204 | 0 | 12.9 (10.9 to 14.7) | 63 to 64 C |
| m4a | final, level 2 | 4x, 30 | 30.0 (29) | 100.0% (97) | 0 of 205 | 0 | 10.3 (8.7 to 12.0) | 61 to 63 C |
| m4b | final, level 2, back to back | 4x, 30 | 30.0 (29) | 99.9% (97) | 0 of 205 | 0 | 11.1 (10.4 to 13.0) | 65 to 68 C |
| m5a | final, level 2, back to back | 5x, 30 | 28.0 (16) | 93.3% (54) | 47 of 184 | 0 | 16.8 (14.4 to 27.7) | 72 to 74 C |
| m4off | final, off, back to back | 4x, 30 | 29.8 (26) | 99.4% (84) | 9 of 205 | 0 | 11.5 (9.2 to 13.9) | 69 to 70 C |
| m4c | final, level 2, back to back | 4x, 30 | 30.0 (29) | 100.0% (95) | 0 of 205 | 0 | 10.2 (8.6 to 11.2) | 62 to 61 C |

- Exact A/B of the world pass (identity mode, left eye foveated, Turnip traces over 60 s): level 1 255 against 249
  ms of GPU a second (the bins change, the shading doesn't), level 2 187 against 230 (19% less), level 3 118 against
  197 (40% less). The world pass is about a third of the GPU a present at 4x, so level 2 is worth 4 to 11% of it.
- Picture (`[vr-fov]` maps, identity A/B dumps): the middle 30 degrees round each eye's axis is the same picture,
  pixel for pixel, at every level. Level 2 resampled to equal angles at 20 pixels a degree (about the panel's) differs
  from the full picture in 0.1 to 0.3% of pixels by more than 8 levels, and I can't tell the two apart there. Level 3
  shows stair-steps on Gene's coat hem and the wall's top edge in the lower and outer bins at that scale, so it's not
  the default. The HUD is the same with and without (it's drawn without the map), and consecutive fields change as
  much in the foveated eye as in the other (no crawling at the bin edges).
- So 4x at 30 FPS now holds back to back (m4b, m4c) where it didn't without foveation (m4off, round 12's c3), with
  5.6 to 6.5 ms of each field's 16.7 spare. 5x doesn't come close (lowest second 54%), so 6x and the 60 FPS steps
  weren't run: 3x at 60 already dropped to 80% in round 12, and 60 FPS doubles the world pass.

## Measured (2026-11-27, round 14: foveation that follows the eyes)

Forced-render runs in standby (round 11's method, injected gaze where named). They never miss a display frame, so they
say nothing about whether a resolution holds on the head: round 13's 4x passed this way and jittered on the head. Read them
for game speed, regressions, pictures and relative GPU cost only.

| Run | Build, foveation, gaze | Internal | Game FPS | Speed | Seconds under 95% | Skipped | GPU ms/present | GPU in the fight |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| p5a | round 14, level 3, wander +-35/30 degrees | 5x | 29.9 (25) | 99.7% (82) | 4 of 185 | 0 | 12.9 (11.4 to 15.1) | 63 to 67 C |
| p5w | same, fixed gaze at a 4-bin corner (-20, -18), back to back | 5x | 30.0 (29) | 100.0% (96) | 0 of 185 | 0 | 12.4 (11.1 to 13.6) | 67 to 66 C |
| p5b | same as p5a, back to back | 5x | 29.9 (26) | 99.7% (86) | 3 of 185 | 0 | 13.6 (11.8 to 14.8) | 65 to 76 C |
| p5c | p5a with full within 6 degrees, a quarter past 18 | 5x | 29.9 (22) | 99.7% (71) | 3 of 185 | 0 | 13.1 (11.4 to 15.1) | 68 to 69 C |
| r3s | round 13 (shipped), level 2, no gaze | 3x | 30.0 (29) | 100.0% (100) | 0 of 218 | 0 | 6.0 (4.9 to 7.0) | 54 to 59 C |
| r3g | round 14, level 2, no gaze (the fixed map) | 3x | 30.0 (28) | 100.0% (100) | 0 of 218 | 0 | 6.2 (5.0 to 7.4) | 53 to 57 C |

- With the gaze wandering the dense bins cover 25% of the picture's pixels on average at 5x and level 3 (round 13's
  fixed level 2: 71%). Map rebuilds take 0.8 ms on the GS thread, about 10 a second with the wander.
- Exact A/B (identity mode, left eye foveated, 5x, level 3, Turnip trace in 10 s slices): with the gaze in the middle
  the left world pass costs 44% of the right one's, 55 to 60% with it at the lower left edge (more full bins there),
  and round 13's fixed map at level 3 about 68%.
- Picture (`abgaze.py` on those dumps): within 16 degrees of the gaze 0 pixels differ from the full eye, in the middle
  and at the lower left edge; the 1:1 crops at the gaze are the same picture. The blockiness map shows the full bins
  where the gaze is and nowhere else, and six consecutive fields of a sweeping gaze keep the same full bins (no flicker
  at the bin edges). Resampled to 20 pixels a degree, 1.8% of pixels differ by more than 8 levels, almost all of it
  the quarter-density periphery (stair-steps on fingers 40 degrees below a gaze in the middle).
- After the gaze goes (injected `off`): 9 fields held, 16 easing, then the fixed map.
- 5x doesn't hold even here with the gaze wandering: 3 or 4 short dips a run to 71 to 86%, worst frames 62 to 89 ms,
  where the fixed gaze run had none. A smaller full region (p5c) didn't help.
- The 3x pair (r3s, r3g) is the regression check for the build that ships: the title, the opening cutscene and its
  cinema switches are the same picture pixel for pixel, the cutscene's slow stretch is the same (down to 76 to 78% for
  4 s in both), the fight holds 100% with the lowest second 100% in both, and the pause menu looks the same.
- The intro cutscene: Turnip's trace at 4x has the GPU busy 930 to 994 ms a second for about 20 s, almost all of it in
  small 512x448 passes (about 1,150 a second at 0.6 ms each). That's the game's depth of field reading the upscaled
  frame into its native-size buffer in 8 strips per eye per field, each strip a native-scaling hazard copy. Caching
  those copies within a field (reused 240 to 300 of every 2,000) changed nothing (47.7 ms a present against 47.6), so
  it was dropped. `PostEffects=off` (no native scaling) at 4x keeps the stretch at 30 FPS with 7 to 11 ms a present.

## Measured (2026-11-27, round 15: steady head turns)

Forced-render runs in standby with the scripted head (`PS2X_VR_HEAD_PATH=1`) and the steadiness measure
(`PS2X_VR_STEADY`), eyes paced at 72 Hz as on the head (`PS2X_VR_FORCE_HZ=72`), Stage 1: the street with Gene idle, then the
fight driven by the pad script, then the pause. Each run switched every 10 s between rebuilding fields with the newest
camera (rounds 1 to 14) and the camera in order with the draws (`PS2X_VR_STEADY_AB=10`), so before and after share
the run, the head path and the load. The error is the angle between a static point of the stage as the eye shows it
and where it should be for the pose the pair goes out with, counted once per eye frame that showed the field. Turning
means the head moved over 5 degrees a second at that field; fast is over 100.

The world's error while the head turns, degrees, per eye frame (mean / 95th / max), and the fields whose camera was
the right one:

| Run | Internal x FPS | Before: turning | Before: fast | Right camera before | After: turning | After: fast | Right camera after |
| --- | --- | --- | --- | --- | --- | --- | --- |
| s2x60 | 2x, 60 | 1.15 / 4.71 / 51.6 | 3.75 / 8.98 / 51.6 | 9% | 0.000 / 0.000 / 0.003 | 0.000 / 0.000 / 0.002 | 99% |
| s3x60 | 3x, 60 | 0.88 / 4.22 / 38.6 | 2.96 / 9.52 / 38.6 | 38% | 0.000 / 0.000 / 0.004 | 0.000 / 0.000 / 0.000 | 99% |
| s3x30 | 3x, 30 | 0.007 / 0.000 / 2.67 | 0.000 / 0.000 / 0.000 | 99% | 0.000 / 0.000 / 0.003 | 0.000 / 0.000 / 0.000 | 100% |

With the head still both are 0 (means 0.000 to 0.017; the newest camera's rare large maxima are camera changes).

| Run | Game FPS | Speed | Seconds under 95% | Skipped | GPU ms/present | Eye frames a second |
| --- | --- | --- | --- | --- | --- | --- |
| s2x60 | 60.0 (56) | 100.0% (98) | 0 of 220 | 0 | 6.9 (3.2 to 8.8) | 68.7 to 69.5 |
| s3x60 | 59.5 (48) | 99.2% (80) | 12 of 219 | 0 | 11.7 (3.8 to 18.9) | 33.8 to 69.5 |
| s3x30 | 30.0 (28) | 100.0% (99) | 0 of 218 | 0 | 6.0 (2.6 to 7.7) | 68.5 to 69.5 |

- At 60 FPS the newest camera was one frame ahead of the draws in 90% (2x) and 59% (3x) of the fields while turning,
  so the world moved by one frame's head turn in those fields and not in the others: the jitter. At 30 FPS in these
  runs the GS kept up and the newest camera was right in 99% of fields; it goes wrong whenever the GS falls a field
  behind, which is what a heavy load does (my 4x/30 session on the head missed frames). The in-order camera doesn't depend on
  the GS keeping up.
- The measure on the old way at my 2x/60 shows the defect plainly: errors that follow the head's turn rate,
  up to 9 degrees at the 95th on fast turns, and none with the head still.
- The time and GPU numbers are the same for both cameras: the choice changes nothing but which matrix a field uses.
  3x at 60 FPS still dips to 80% at its worst second (round 12's f1 too).
- Menus drawn the old way (`M` lines): each sprite's worst corner was 0.4 to 0.9 degrees off on average and 21 to 32
  degrees at most, with the head 55 to 90 degrees off the menu; 1.5 degrees at 25 degrees off for the pause panel. On
  the layer the compositor draws the plane, so the pause menu holds still in the room
  (round 15's `evidence/pause-before-after.png`: the old eye picture with the plane's real outline, and the layer
  composited for the same head).
- The entrance (0x463580): on the cinema from its second field at 2x/60, 3x/30 and 3x/60, with the dumps showing the
  stronger enemy coming out of the pub's door 30 fields in, and gameplay again after the cinema's 8-field hold.
- Regression pair at 3x/30 (round 14's installed build against this one, the same scripted route without the head
  path, eyes paced at 90 Hz): game 30.0 FPS and 100.0% with the lowest second 100% in both, GPU 7.6 and 5.4 ms a
  present, 0 skipped fields. The cinema switches of the title and the opening cutscene (fields 77 to 79, 188 to 190,
  630, 2369) are the same pictures pixel for pixel; dumps later in the cutscene differ only by the game's timing (a
  frame of animation, the loading text's glow), as gameplay started one field apart. The pause menu with the head
  straight is the same picture at the same place and size.

## Measured (2026-11-27, round 16: where 3x at 60 FPS goes)

Forced-render runs in standby, round 15's method: the scripted head (`PS2X_VR_HEAD_PATH=1`), eyes paced at 72 Hz, Stage
1's street, the fight driven by the pad script, the pause. Same caveat as round 14: forced runs never miss a frame, so
they give game speed and GPU cost, not whether 3x at 60 FPS holds on the head.

Where a field's GPU time goes in the fight (a Turnip trace of round 15's build, 70 s of the fight, 4,161 fields; the
trace's own cost included), ms per field:

| Pass | Left eye | Right eye | After both eyes |
| --- | --- | --- | --- |
| World (two passes: about 250 draws, then about 56 after the first post effects), foveated | 3.84 | 3.90 | |
| Native-size depth of field: the downsample, 8 strips each with its own downscaled copy | 0.64 | 0.64 | |
| Full-resolution one-draw passes (hazard copies, the post effects' copies) | 0.47 | 0.48 | |
| Full-resolution post passes of 3 to 8 draws | 0.49 | 0.49 | |
| The frame copy into the display buffer (two sprites) | 0.39 | 0.39 | |
| The depth of field's layered composite (9 to 30 draws, and its depth-tested part) | 0.36 | 0.36 | |
| 128x128 effect passes (they read the eye's picture) | 0.11 | 0.11 | |
| Eye copies into the 2160x2160 swapchain images | | | 0.44 |
| The vsync's Merge (only the flat window, which isn't shown) | | | 0.14 |
| The forced run's stand-in for the compositor (not there on the head) | | | 0.24 |
| Total | 6.42 | 6.51 | 0.84 |

- That's 13.8 ms a field, about 81% of the GPU's time at 59 fields a second. The world pass is 57% of it and is real
  shading at 1536x1344 an eye; the rest is the game's post effects at full and native size, all of which read the
  eye's own picture. Nothing in a field is the same in both eyes except the 128x128 and 256x256 passes' inputs, and
  those read the scene too, so there's no eye-independent work to share.
- CPU per thread (top -H over 20 s of the fight, untraced): GSThread 65 to 67%, GameThread 52% and 40%, VUThread 28%,
  GIFThread 8 to 9%. The CPU has room.
- The slow seconds are GPU: they come in bursts where a held view frames the fighters close up (the player camera held
  1 to 3 m from Gene), GPU per present goes to 15 to 19 ms, and the GS thread waits on its command-buffer fences (1.1 s
  of fence waits in a 10 s window against 8 ms in a normal one).
- At 3x the fragment density map gives the world pass 6 bins of 768x448 and the fixed map shades 82% of the pixels.
  Turnip turns off low-resolution Z for every pass with a density map ("Uses a fragment density map"), but the world
  pass had it off anyway (round 12: its first draw blends and writes depth). A forced run cycling the bench's
  levers every 15 s couldn't separate them: the scene changes more between segments than the levers do.

What I tried:

| Lever | Look | GPU ms/present (fight average) | Speed, lowest second, seconds under 95% |
| --- | --- | --- | --- |
| None: round 15's build (s3x60, b1) | | 11.7, 11.7 | 99.2% (80), 12 of 219; 99.4% (86), 10 of 219 |
| Strips share one downscaled copy (`PS2X_VR_DOWNSCALE_REUSE`, trace A/B in one run) | differs at a strip's edge | 0.13 less an eye | |
| Whole-target hazard copies as image copies | same | none: no such copy in the fight | |
| `PostEffects=ps2` (run ops2, shorter run) | changes the depth of field and bloom | 11.4 | 99.1% (83), 7 of 159 |
| `PostEffects=off` (run ooff, shorter run) | no native-size fix at all | 12.9 | 98.9% (75), 11 of 140 |

- The strip copies: each of the depth of field's 8 strips per eye gets its own cleared 512x448 copy of its part of the
  frame. One copy of the whole frame shared by the strips (`PS2X_VR_DOWNSCALE_REUSE=1`) saves 0.13 ms an eye (identity
  run, the right eye with it and the left without, Turnip trace). It isn't the same picture: the identity A/B differs in
  a thin band at a strip's edge, up to 418 pixels over 8 levels at the top of the sky (field 4681), because each strip's
  own copy has the clear colour just past its part and the strip's filtering reaches it. So it's a test switch, off.
- The hazard copies that looked like 1:1 copies drawn as passes don't come through the hazard path in the fight, so
  turning them into image copies saved nothing; that change isn't in the code.
- The Merge at each vsync (0.14 ms) only feeds the flat window, but it's also where PCSX2 looks up the display target,
  which keeps an uploaded display picture (the movies) current. Skipping it wasn't worth that risk for 1%.
- ops2 and ooff ran a shorter route (12 fight rounds, 250 to 270 s), so their averages hold more fight and less street
  and pause than the 219 s baselines; read them as "no big win", not to the tenth. Neither holds the slow seconds.
- So there's no invisible saving worth having. 3x at 60 FPS needs about 20% less GPU in its slow seconds, and the only
  levers that size change the look: foveation that follows the eyes (level 2 is the default on the head; with the gaze the
  dense bins cover far less of the picture than the fixed map, round 14), level 3, or the post effects.
- 4x at 30 FPS is where round 13 and 14 left it: nothing this round makes it cheaper, so there's nothing new for an on-head
  qualification.

## Known defects

- The intro cutscene's depth of field with `PostEffects=upscaled` costs 47 ms of GPU a present at 4x and 93 at 5x
  (9 and 5 FPS for about 20 s), and dips to about 77% for a few seconds at 3x. It was the same in round 13's build.
  `PostEffects=off` keeps that stretch at 30 FPS at 4x (7 to 11 ms a present), but it's a look change, so it's open.
- A held view follows the fighters' middle, so after a throw the view drifts a metre or two toward where the body
  landed, and an enemy walking past the eye can fill part of it (the hold's dissolve takes scenery only). Something right at the held eye still shows on the hold's first field; the dissolve starts on the second.
- The title is sometimes a 4:3 menu frame to the port (`hud_layout.cpp` pillarboxes it), so its cinema screen flips
  between 3.6 by 2.7 and 3.6 by 2.02 m with the flat window's shape. Cutscenes and movies are 16:9.

- The first field of a cinema switch can still be the old rule's picture (a camera cut's first field drawn
  immersive). It's under the fade's black hold.
- The see-through oval's dither outside the oval (the `SeeThroughWall` share of an opened wall) reads as banded
  horizontal stripes. Round 7 put the flat game's own dump beside the eye at 1:1: the flat picture has the same bands,
  so it's the game's look and stays.
- The pause menu and the other full-screen menus are the game's flat picture on a quad layer 60 degrees tall at 1.5 m,
  placed where the head looks when they open (round 15; round 7 placed them, round 15 put them on a layer). Round 7's
  menus had the live world round them where the game drew one (the map screen after a room change); on the layer the
  surround is black, as the pause menu's always was. The pause menu's picture (8-bit, uploaded by the game to 0x3800
  every field: the panel over brick) is the whole flat screen, so nothing of the game's is missing.
- The gameplay HUD (the life gauge, the radar) is still 2D projected onto its plane in each eye, so its sprites have
  the same axis-aligned error the menus had. Its pieces are small, so the error is smaller than a full-screen panel's,
  but I haven't measured it. It could go on its own layer the same way.
- The large hard-edged dark patches on the ground in Stage 1's fight are the buildings' own shadows. The identity
  dumps (the flat camera through the same pipeline) show the same hard shadows.
- The Stage 1 load drops to about 72% speed for 5 to 8 seconds on a fresh install while the stage's shaders compile
  (round 3 and round 7 runs both have it). The fight after it holds 100%.
- No VR settings page yet.
- Sprites stay axis-aligned, so HUD sprites won't counter-roll with the head.

## Feature evidence

| Feature | Build | Unattended evidence | Headset evidence |
| --- | --- | --- | --- |
| GS field replay per eye | vr-stereo, 2026-11-26 | identity: L == R, 0 px in 14 pairs; 0 skipped fields in about 62,000 | |
| Per-vertex eye re-projection | vr-stereo, 2026-11-26 | disparity falls with distance; title and fight dumps | |
| HUD and menus on a plane at 1.5 m, 60 degrees tall | vr-stereo, 2026-11-26 | fight and pause dumps at 40 and 60 | |
| Billboards from Z, unit-Q 2D, opaque clear | vr-stereo, 2026-11-26 | Stage 1 opening and fight dumps, draw log | |
| OpenXR session, swapchains, eye thread | vr-stereo, 2026-11-26 | forced render: a layer every eye frame on the runtime's Vulkan device | |
| Head-steered 120 degree camera | vr-stereo, 2026-11-26 | coverage 0 to 1% in the fight with a 30 degree swing | |
| Full game speed with the headset loop | vr-stereo, 2026-11-26 | 100% in the fight (188 s), 99.9% with 90 Hz paced eyes | |
| Blob shadows near the camera as billboards | vr-stereo, 2026-11-26 | draw log: the clipped shadow drawn as a billboard; open-ground dumps | |
| No teal: opaque black clear | vr-stereo, 2026-11-26 | fight, title, pause and cutscene dumps (round 5) | |
| Cutscene cinema as its own projection layer, fade through black | vr-stereo, 2026-11-26 | eye dumps fill the frame; the logged layer fov composited offline lands on the ideal 3.6 m rectangle at yaw 0 and 30 | |
| Camera cuts (death, Continue, grabs, roulette) on the cinema | vr-stereo, 2026-11-26 | `[vr] scene` switches and dumps (round 6); replaced in round 9 for play | |
| Cinema screen in the picture's shape (16:9) | vr-scenes, 2026-11-26 | `cinema screen: 3.60 x 2.02 m`; a face from the title's attract scene on 4:3 and on 16:9 | |
| Game camera moves during play held on the player's view | vr-scenes, 2026-11-26 | Stage 1 fight: roulette and grab cameras held, no cinema switch during play | |
| Eye targets swapped, not copied | vr-perf, 2026-11-27 | 0 skipped fields; 4x GPU 13.0 to 12.2 ms a present; identity differences the same as with copies | |
| Suplex holds keep the fighters in view | vr-perf, 2026-11-27 | dumps at each hold's 40th field, same build with and without the fix (`PS2X_VR_HOLD_KEEP=0`) | |
| Held views framed on the fight, eye clear of the walls, no band | vr-holds, 2026-11-27 | Stage 1 fight dumps at each hold's first and 40th field; dither band in the lower half of the eye from up to 96% to 6% or less; held eye's line to the fight clear of collision in every traced update | |
| Pad script steps on paced eye frames | vr-holds, 2026-11-27 | Stage 1 route at FORCE_HZ=90 with the default 2 s span, eyes at 85 to 87 a second | |
| A test run quits when the headset is put on | vr-scenes, 2026-11-26 | self-test: script dropped, clean exit 0 in 0.2 s (session state 4/5 itself needs a headset on) | |
| See-through oval per eye | vr-stereo, 2026-11-26 | dumps behind a wall (both eyes open round Gene) and in open ground (no holes) | |
| Full-screen menus placed where the head looks as they open | vr-stereo, 2026-11-26 | pause dumps with the head at 45 degrees, before and after (round 7) | |
| Stage 1 screens: level-up, map, shop, buy pages, Elvis, Stage 1 clear, save | vr-stereo, 2026-11-26 | both-eye dumps (round 7) | |
| Text on narrow pages on the HUD plane | vr-stereo, 2026-11-26 | map screen after a room change, before and after (round 7) | |
| View hold recentre and buzz, pause on focus loss | vr-stereo, 2026-11-26 | builds; not exercised unattended (needs a headset on) | |
| The Frame's controllers as the first gamepad (OpenXR) | vr-pad, 2026-11-26 | the Frame profile took all 20 suggestions and was active on both hands; presses (scripted and from the controllers, mixed) went through the snapshot from the title into Stage 1's fight; the View hold recentred without a quick save | |
| Window-only FXAA skipped with a headset session | vr-gpu, 2026-11-27 | Turnip trace: the 1.2 ms full-res pass after each Merge gone | |
| Frame-end depth fill as a deferred depth clear | vr-gpu, 2026-11-27 | copy pass 1.8 to 0.75 ms an eye at 4x; identity L/R with the change in one eye: single edge pixels only | |
| Same see-through oval in both eyes of a field | vr-gpu, 2026-11-27 | scenario hold's first field: no one-eye dither (h2, h3) against round 11's h1 | |
| Foveation follows the gaze (`XR_EXT_eye_gaze_interaction`, leash, hold, ease, two map images) | vr-gaze, 2026-11-27 | identity A/B at 5x with an injected gaze: 0 differing pixels within 16 degrees of it, middle and lower left edge; dense bins steady over 6 consecutive fields of a sweeping gaze; world pass 44% of the unfoveated one (gaze in the middle, level 3) | gaze valid in every eye frame with the headset on (4x), samples 53 to 65 ms old |
| World pass foveated (level 2, fragment density map) | vr-fov, 2026-11-27 | identity A/B: world pass 19% less GPU, middle 30 degrees identical, 0.1 to 0.3% of pixels differ at 20 px/degree; 4x/30 holds back to back (m4b, m4c) | |
| Held eye clear of what's right at it | vr-gpu, 2026-11-27 | dissolve within 1 m from the hold's second field (h4 at 3 m: wall and bench beside the eye gone in both eyes); band 0.9 to 7.8% of the lower half | |
| Fields rebuilt with the camera in order with the draws | vr-steady, 2026-11-27 | steadiness measure with a scripted head, before and after in one run: turning error 1.15 / 4.71 degrees (mean / 95th) to 0.000 at 2x/60, 0.88 / 4.22 to 0.000 at 3x/60, right camera 99% | |
| Full-screen menus on a quad layer | vr-steady, 2026-11-27 | old sprites off their plane by up to 21 to 32 degrees at 55 to 90 degrees off; pause dumps with the plane's outline and the layer composited at the same head | |
| Scenario shots (the entrance) on the cinema | vr-steady, 2026-11-27 | `[vr] scene: the scenario's camera shot` in three runs; dumps 30 fields in show the enemy coming out of the door; gameplay after the 8-field hold | |
