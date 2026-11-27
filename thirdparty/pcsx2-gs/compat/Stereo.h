// pcsx2gs (Kamite): VR stereo (docs/VR_ARCHITECTURE.md). Each field's GIF stream is drawn twice, once per eye, with
// every world vertex re-projected for that eye in GSState::FlushPrim. Off unless PS2X_VR_STEREO is set; when off
// none of this changes a draw.
#pragma once

#include <atomic>
#include <cstdint>

class GSTexture;
struct GSVertex;

namespace pcsx2gs::stereo
{
	enum Mode : int
	{
		Off = 0,
		Identity = 1, // both eyes the game's own view (the replay purity gate: left == right)
		Ipd = 2,      // the game's view and projection, eyes apart by the IPD
		Full = 3,     // eye poses and fov, the view leveled (pitch and roll from the head)
	};
	extern std::atomic<int> g_mode;
	inline bool On() { return g_mode.load(std::memory_order_relaxed) != Off; }

	// One eye as the runtime gives it: pose relative to the recentred reference (OpenXR axes: x right, y up, z back;
	// metres) and the fov tangents (left and down negative).
	struct EyePose
	{
		float orientation[4]; // x, y, z, w
		float position[3];
		float tan_left, tan_right, tan_up, tan_down;
	};
	// Where the eyes look, sampled with the eye poses for the same display time: per eye, the gaze as tangents of that
	// eye's own picture (x right, y up, as EyePose's tan_*). Vergence is ignored: both eyes look along the gaze ray's
	// direction, so the two differ only by the eyes' own orientations.
	struct Gaze
	{
		bool valid = false;
		bool injected = false; // PS2X_VR_GAZE_TEST (diagnostic), not the tracker
		float tx[2] = {}, ty[2] = {};
	};
	// Any thread: the poses the next field's eyes are drawn with (the XR thread, or the flat test's fixed eyes), and
	// the gaze taken with them (null: no gaze sample, which counts as an invalid one).
	void SetEyes(const EyePose eyes[2], const Gaze* gaze = nullptr);
	// Any thread: the game camera's world-to-screen matrix (column-major, as camera.cpp's project uses it), and the
	// turn camera.cpp gave it toward the head (radians: yaw about world up as Steer() gives it, pitch up).
	// player: the player camera (false: another one, which the game only sends while the player camera is idle: the
	// death camera, the Continue screen; such fields go on the cinema screen like cutscenes).
	// held: another camera of the game's (a grab, a finisher, the roulette) built on the player camera's inputs by
	// camera.cpp (round 9): drawn as the player's, logged and dumped as a held scene.
	// cut: the scenario's shot (round 15), a camera cut put on the cinema from its first field.
	// in_order: the GS thread's copy (vr_camera_gs, in order with the draws: what fields are rebuilt with); otherwise the
	// game thread's newest camera (what steering is worked out against).
	void SetCamera(const float m[16], float steer_yaw = 0.0f, float steer_pitch = 0.0f, bool player = true, bool held = false, bool cut = false,
		bool in_order = false);
	// Any thread: where the head looks relative to the game camera's own heading, for camera.cpp to turn the camera
	// there (yaw, pitch; radians). False without a headset or a camera.
	bool Steer(float& yaw, float& pitch);
	// Any thread: the game plays a cutscene or a movie (GameWork EVENT or MOVIE). With cutscenes = cinema (GHR.ini [VR],
	// the default) such fields go on a screen ahead (cinema_distance, cinema_width), the game's own view with the eyes
	// the IPD apart, from the field after the change on.
	void SetCutscene(bool on);
	// Any thread: a full-screen menu is up (the pause menu and its pages, the shops, the title: menu_buttons.cpp). While
	// it is, the HUD plane sits where the head looked when it opened (yaw and position) and stays there; gameplay's HUD
	// keeps to the recentred heading. Read at a field's start.
	void SetMenu(bool on);
	// The eye thread, after a recentre: a menu that's up is placed again at the next field.
	void NoteRecentred();
	// The GS thread (Bridge.cpp): the shape the game's picture is shown in, width over height (16:9 with [Video]
	// AspectRatio 16:9, 4:3 while a 4:3 menu is pillarboxed). The cinema screen follows it (cinema_aspect auto).
	void SetPictureAspect(float width_over_height);
	// The cinema screen in the recentred space: distance ahead and width (metres), and its height over its width.
	struct CinemaScreen
	{
		float distance, width, aspect;
	};
	CinemaScreen Cinema();
	// What a field's eyes show (SubmitEyes): gameplay, the cinema, or the cinema's last fields before gameplay (the
	// hold after the game's flag went: the eye thread fades out over them).
	enum Scene : int
	{
		Gameplay = 0,
		CinemaScene = 1,
		CinemaEnding = 2,
		MenuScene = 3, // a full-screen menu (round 15): the game's flat picture on a quad layer where the menu was placed
	};
	// Where a menu field's picture goes (MenuScene), in the recentred space (OpenXR axes, metres): the quad's centre, its
	// turn about +y (radians) and its size.
	struct MenuQuad
	{
		float pos[3] = {0, 0, -1.5f};
		float yaw = 0;
		float width = 2.31f, height = 1.73f;
	};
	MenuQuad FieldMenuQuad(); // GS thread, for the field being submitted

	// The world-steadiness measure (PS2X_VR_STEADY=<file>, a test): per field, how far the world as shown sits from where
	// it should be for the pose it's shown with, from the stage's static geometry (docs/VR_ARCHITECTURE.md). The eye
	// thread adds each layer: which field's pair it showed (0: none).
	bool SteadyOn();
	void SteadyLayer(uint32_t serial, bool fresh, double t, const float orientation[4]);

	// GSRendererHW::ApplySeeThrough through Bridge's GetSeeThrough, in Full mode: the see-through oval for the eye
	// being drawn. In: the oval as the game gives it (flat screen centre, radii in GS pixels, the distance where hiding
	// starts, the game's eye, the inverse of its world-to-screen matrix, row-major) and Gene's middle in the world.
	// Out: the same for this eye's own projection (its screen, eye and inverse), so the shader rebuilds each pixel's
	// world position from the eye's picture. False when there's no eye camera this draw (or a cinema field).
	bool EyeSeeThrough(float& cx, float& cy, float& rx, float& ry, float& start, float eye[3], float inverse[16], const float centre[3]);

	// Settings (GHR.ini [VR], sent by the game as the "vr_settings" option; settings-standard.md key names).
	struct Settings
	{
		float world_scale = 1.0f;      // apparent size of the world: 2 = twice as big (eyes and head move half as far)
		float head_translation = 1.0f; // head-centre movement, 0-2
		float hud_distance = 1.5f;     // metres to the HUD and menu plane
		float hud_fov = 60.0f;         // degrees: how tall the game's 448 lines look on that plane (60: the gauges out toward the corners)
		bool level_pitch = true;       // comfort: the view keeps the game camera's heading; pitch and roll from the head
		bool head_steer = true;        // the game camera turns to where the head looks (gameplay camera only)
	};
	void SetSettings(const Settings& s);
	Settings GetSettings();

	// GS thread. Bridge's Gif: the field's stream, kept for the second eye.
	void Record(const uint8_t* data, uint32_t qwc);
	// Bridge's Vsync, before GSvsync: the second eye's pass and the per-eye target swap.
	void FieldEnd();
	// GS closed or reset: drops the kept stream and every eye copy.
	void Drop();

	// GSState::FlushPrim, before the vertex trace: re-projects the draw's vertices for the eye being drawn.
	// Returns the triangles dropped (indices made degenerate).
	struct DrawCtx
	{
		GSVertex* verts;
		uint32_t nverts;
		uint16_t* indices;
		uint32_t nindices;
		int prim_class; // GS_PRIM_CLASS
		bool tme, fst, abe; // ABE: alpha blending on
		uint32_t frame_fbp, frame_fbw, frame_psm, zbuf_zbp, zbuf_zmsk;
		uint32_t tex_tbp;
		int ofx, ofy;               // XYOFFSET in 1/16 pixels
		int scax0, scax1, scay0, scay1;
		uint32_t dispfb[2];          // DISPFB FBP of both circuits (0xFFFFFFFF = off)
		uint32_t disp_fbw;           // the shown circuit's DISPFB FBW
		uint64_t prim, alpha, test, tex0; // raw registers, for the draw log
		uint32_t fba, fbmsk, pabe, fogcol;
	};
	void PrepareDraw(DrawCtx& d);
	// GSState's TRXDIR handler: a transfer starts (dir 0 host to local, 1 local to host, 2 local to local). Diagnostics
	// only (PS2X_VR_DRAWLOG, PS2X_VR_WATCH).
	void NoteTransfer(int dir, uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t dbp, uint32_t dbw, uint32_t dpsm,
		int sx, int sy, int dx, int dy, int w, int h);

	// The eye pictures after a field (GS thread): the eye copies of the target the display shows, or null.
	GSTexture* EyeTexture(int eye);
	uint32_t EyeSerial(); // counts the fields whose eyes were replayed
	int DrawingEye();     // GS thread: 0 while the live (left) pass draws, 1 during the right eye's replay
	bool LogFieldNow();   // GS thread: this field's left pass is draw-logged (PS2X_VR_DRAWLOG)

	// Foveation (GHR.ini [VR] foveation, PS2X_VR_FOVEATION): 0 off; 1 shades each eye's picture no coarser anywhere
	// than its middle's angular density; 2 (the default) lets it fall to half that past 30 to 50 degrees off the eye's
	// axis; 3 to a quarter past 25 to 50 degrees. GSDeviceVK applies it to the world pass with a fragment density map.
	int Foveation();
	// Round 16's test lever (GSRendererHW::HandleTextureHazards): the depth of field's strips share one downscaled copy
	// of the frame. Off unless PS2X_VR_DOWNSCALE_REUSE=1 (=right: the right eye's pass only); not the same picture at a
	// strip's edge. NoteDownscaleReuse counts the copies made and reused (the stereo downscale reuse line).
	bool DownscaleReuse();
	void NoteDownscaleReuse(bool reused);
	// GS thread, for the draw PrepareDraw just looked at: it's part of the eye's own picture (the world, billboards,
	// the post passes and full-screen draws into the scene buffer). False for the HUD and text, other targets and
	// cinema fields, which keep full density.
	bool FoveateDraw();
	// Gaze steering (GHR.ini [VR] gaze_foveation, PS2X_VR_GAZE_FOVEATION, on unless 0): while the runtime gives a valid
	// gaze the full-density region follows it; otherwise the fixed map.
	bool GazeFoveation();
	// The wear bench (PS2X_VR_WEAR_BENCH=1, armed through diag.env): every PS2X_VR_WEAR_BENCH_SECONDS (15) the next
	// foveation lever (off, fixed level 2, gaze level 2, gaze level 3) for a worn A/B, with [vr-perf] logged per
	// segment. BenchSeconds() is 0 when it's off; Bridge calls BenchNext() at each segment's [vr-perf] line.
	int BenchSeconds();
	void BenchNext();
	const char* BenchLeverName();
	// GS thread: what an eye's density map is built from this field. tan: the eye's fov tangents (left, right, up,
	// down); proj: where they land in the frame's GS pixels (the last world draw's scissor middle and half size: pcx - hw
	// at tan left, pcy - hh at tan up). The falloff: full density within inner degrees of the centre (cx, cy: tangents of
	// the eye's picture), then the density falls linearly to 1 / gmax of the middle's angular density over ramp degrees.
	// state: 0 the fixed map (centred on the eye's axis), 1 following the gaze, 2 holding through a blink or dropout,
	// 3 easing back to the fixed map. False until there's a world draw, and outside full stereo.
	struct Fovea
	{
		float tan[4], proj[4];
		float cx, cy, inner, ramp, gmax;
		int state;
	};
	bool FoveaFrame(int eye, Fovea& f);

	// Counters for the log line (any thread).
	struct Stats
	{
		uint64_t fields, replayed, skipped, draws_world, draws_hud, draws_flat, tris_dropped, copies, swaps;
		uint64_t camera_mid_field; // fields whose camera changed while their stream came in
		uint64_t camera_mid_field_in_order; // the same for the camera that comes in order with the draws (round 15)
		double replay_ms;
		double gpu_ms; uint64_t gpu_presents; // GPU time per present (both eyes and the copies), from PCSX2's timer
	};
	Stats GetStats();
	void NoteGpuTime(float ms); // PerformanceMetrics::OnGPUPresent

	// The headset (StereoXR.cpp; Linux, with the runtime's libopenxr_loader.so.1). PS2X_VR_XR=0 keeps it off.
	namespace xr
	{
		void BeforeDevice(); // GS thread, before the GS opens its device: OpenXR's instance, and the Vulkan hooks
		void AfterOpen();    // GS thread, after it opened: session, swapchains, the eye thread
		void Stop();         // GS thread, before the device closes
		bool Active();       // a session is running
		// The game should hold (pause): 1 while a session exists but isn't focused (standby, the system menu, before
		// the headset is in view), 0 when focused, -1 without a session or in a forced (standby) run. 2: the session
		// went focused during a test run (diagnostic settings set): the game quits (main.cpp).
		int Hold();
		void RequestRecentre(); // any thread: recentre at the next eye frame (the View hold)
		// The headset's controllers as one gamepad (OpenXR actions on the Frame profile, synced on the eye thread).
		// Buttons are bits in SDL3's gamepad button order (South, East, West, North, Back, Guide, Start, LeftStick,
		// RightStick, LeftShoulder, RightShoulder, DPadUp, DPadDown, DPadLeft, DPadRight); axes LeftX, LeftY, RightX,
		// RightY (-1..1, down and right positive), LeftTrigger, RightTrigger (0..1). live: the session is focused (or a
		// forced run) and the actions are attached; while it isn't, everything reads released.
		struct Pad
		{
			bool live = false;
			uint32_t buttons = 0;
			float axes[6] = {};
		};
		// Any thread: the newest snapshot, and the game's motors for the controllers' haptics (0..1: large on the left
		// hand, small on the right). False without a session.
		bool TakePad(Pad& out, float large, float small);
		// GS thread, at the field's end: each eye's picture (src: the frame's part of it, in texels) into the
		// swapchains, shown with the poses it was drawn for.
		// scene: what they show (Scene); in the cinema they go on the screen as a projection layer of their own.
		void SubmitEyes(GSTexture* const eyes[2], const int src[4], const EyePose used[2], int scene, uint32_t serial = 0);
		void AfterPresent(); // GS thread, after GSvsync: the eye images go back to the runtime once submitted
		// The eye thread's [vr-perf] numbers since the last call (any thread).
		struct Perf
		{
			double seconds, fps; uint64_t frames, missed, submitted, fresh;
			double wait_ms, gpu_wait_ms, cpu_ms, copy_ms;
			uint32_t eye_w, eye_h; double period_ms; int state; bool should_render;
			double hold_ms, hold_max_ms; // the queue lock held by xrBeginFrame and xrEndFrame, per frame and the longest
			double queue_wait_ms;        // PCSX2's submits and presents waiting for the lock, over the whole stretch
			uint64_t paced;              // PS2X_VR_FORCE_HZ: paced eye frames among the frames
			double standin_gpu_ms;       // their compositor stand-in's GPU time, per paced frame
		};
		bool TakePerf(Perf& p);
		// Bridge's Vsync: per-call timing on the GS thread on while stereo is on, and its [vr-gs] line every 10 s.
		void TimingTick(bool on);
	}
}
