// pcsx2gs (Kamite): VR stereo (Stereo.h, docs/VR_ARCHITECTURE.md).
#include "Stereo.h"
#include "StereoTiming.h"

#include "Config.h"
#include "GS/GS.h"
#include "GS/GSState.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Common/GSRenderer.h"
#include "GS/Renderers/HW/GSTextureCache.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pcsx2gs::stereo
{
	// Round 16: the downscale reuse lever's counters (the stereo downscale reuse line).
	static std::atomic<uint64_t> g_downscaleFilled{0}, g_downscaleReused{0};

	std::atomic<int> g_mode{[]() {
		const char* v = std::getenv("PS2X_VR_STEREO");
		if (!v || !*v || std::strcmp(v, "0") == 0)
			return static_cast<int>(Off);
		if (std::strcmp(v, "identity") == 0)
			return static_cast<int>(Identity);
		if (std::strcmp(v, "ipd") == 0)
			return static_cast<int>(Ipd);
		return static_cast<int>(Full);
	}()};

	namespace
	{
		float EnvFloat(const char* name, float fallback)
		{
			const char* v = std::getenv(name);
			if (!v || !*v)
				return fallback;
			char* end = nullptr;
			const float f = std::strtof(v, &end);
			return (end != v && std::isfinite(f)) ? f : fallback;
		}

		struct Vec3
		{
			double x = 0, y = 0, z = 0;
		};
		Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
		Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
		Vec3 operator*(Vec3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
		double Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
		Vec3 Cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
		Vec3 Unit(Vec3 a)
		{
			const double l = std::sqrt(Dot(a, a));
			return l > 1e-12 ? a * (1.0 / l) : Vec3{};
		}

		// The game camera as the GS sees it: screen X = cx + fx * x / z, Y = cy + fy * y / z in camera space (x
		// screen right, y screen down, z forward), and the camera axes in world space.
		struct Camera
		{
			bool valid = false;
			double fx = 0, fy = 0, cx = 2048, cy = 2048;
			Vec3 right, down, fwd; // world
			double m[16] = {};     // the world-to-screen matrix it came from (column-major)
		};

		// Camera space -> eye space and the eye's projection into the GS frame.
		struct EyeXf
		{
			bool valid = false;
			double a[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}; // row-major: p_e = A p_c + b
			double b[3] = {};
			bool game_projection = true; // X' = cx + fx * x / z (identity and ipd modes)
			double tl = -1, tr = 1, tu = 1, td = -1;
			double level[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}; // the leveled frame's axes in camera coords (columns)
		};

		std::mutex g_inputMutex;
		float g_cameraM[16] = {};
		bool g_cameraSet = false;
		uint32_t g_cameraSerial = 0;     // counts SetCamera calls
		float g_steerYaw = 0, g_steerPitch = 0; // the turn camera.cpp gave the camera toward the head
		bool g_cameraPlayer = true;      // the last camera was the player's (SetCamera)
		bool g_cameraHeld = false;       // and a game camera held on the player's view (SetCamera)
		bool g_cameraCut = false;        // and a scenario shot (round 15): a camera cut, the cinema from its first field
		// Round 15: the same camera on the GS thread, in order with the draws (vr_camera_gs): what a field is rebuilt with.
		// The game thread sends vr_camera as soon as it builds a camera, and the GS runs a field or more behind it, so the
		// newest camera at a field's start was often the next frame's: with the camera turned by the head every frame, the
		// world moved by one frame's head turn in about half of all fields.
		struct OrderedCamera
		{
			bool set = false;
			float m[16] = {};
			float yaw = 0, pitch = 0;
			bool player = true, held = false, cut = false;
			uint32_t serial = 0;
		} g_ordered;
		uint32_t g_fieldOrdered = 0; // g_ordered.serial at the field's start
		// The camera this field is rebuilt with, and what it is (PrepareEyes).
		struct FieldCamera
		{
			bool set = false, ordered = false, player = true, held = false, cut = false;
			float m[16] = {};
			double yaw = 0;
		} g_fieldCam;
		// PS2X_VR_STEADY's ring of the game thread's cameras (every vr_camera, newest last): the candidates the measure
		// tells a field's real camera from.
		struct RingCamera
		{
			uint32_t serial;
			float m[16];
			float yaw;
		};
		RingCamera g_ring[16] = {};
		uint32_t g_ringCount = 0;
		FILE* g_steadyFile = nullptr; // PS2X_VR_STEADY: the measure's trace
		bool g_steadyOn = false;
		struct { uint64_t n = 0; double sum = 0, max = 0; } g_menuWarp; // PS2X_VR_STEADY: menu sprites projected in the eyes, this field
		EyePose g_eyes[2] = {};
		bool g_eyesSet = false;
		Gaze g_gaze; // the gaze taken with g_eyes (SetEyes)
		// GHR.ini [VR] reaches here as PS2X_VR_<KEY> (the game's ini loader sets them); "vr_settings" changes them live.
		Settings g_settings = []() {
			Settings s;
			s.world_scale = std::clamp(EnvFloat("PS2X_VR_WORLD_SCALE", s.world_scale), 0.1f, 10.0f);
			s.head_translation = std::clamp(EnvFloat("PS2X_VR_HEAD_TRANSLATION", s.head_translation), 0.0f, 2.0f);
			s.hud_distance = std::clamp(EnvFloat("PS2X_VR_HUD_DISTANCE", EnvFloat("PS2X_VR_HUD_DEPTH", s.hud_distance)), 0.3f, 10.0f);
			s.hud_fov = std::clamp(EnvFloat("PS2X_VR_HUD_FOV", s.hud_fov), 10.0f, 120.0f);
			s.level_pitch = EnvFloat("PS2X_VR_LEVEL_PITCH", 1.0f) != 0.0f;
			s.head_steer = EnvFloat("PS2X_VR_HEAD_STEER", 1.0f) != 0.0f;
			return s;
		}();
		// Where the head looks relative to the game camera's own heading (SetEyes, for camera.cpp).
		bool g_steerValid = false;
		float g_wantYaw = 0, g_wantPitch = 0;

		// GS thread state.
		Camera g_cam;
		EyeXf g_xf[2];
		int g_eye = 0;            // the eye being drawn
		bool g_replaying = false; // the second eye's pass
		std::vector<uint8_t> g_stream;
		bool g_fieldStarted = false;
		bool g_startOk = false;
		GSState::KamiteState g_start;
		GSState::KamiteState g_end;
		struct Touched
		{
			uint32_t bp, bw;
			int type;
		};
		std::vector<Touched> g_touched;
		std::unordered_map<uint64_t, GSTexture*> g_store[2];
		uint32_t g_dispSeen[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
		std::atomic<uint32_t> g_serial{0};
		uint32_t g_whyStart = 0, g_whyEnd = 0, g_diagFields = 0;
		GSTexture* g_eyeTex[2] = {};
		EyePose g_used[2] = {};        // the poses this field's eyes are drawn with (shown with them)
		uint32_t g_fieldCamera = 0;    // the camera serial the field started with
		int g_frameRect[4] = {0, 0, 0, 0}; // the scene's scissor (GS pixels) in the last world draw
		bool g_fovDraw = false; // the draw PrepareDraw last saw is part of an eye's own picture (FoveateDraw)
		struct { bool valid = false; double pcx = 0, pcy = 0, hw = 0, hh = 0; } g_fovProj; // the last world draw's projection, kept across fields (FoveaFrame)
		// Gaze-steered foveation (SteerFovea, once a field): where each eye's full-density region is centred this field.
		struct GazeSteer
		{
			int state = 0;                          // Fovea::state
			float cx[2] = {}, cy[2] = {};           // the leash's centre per eye (tangents of the eye's picture)
			float from_cx[2] = {}, from_cy[2] = {}; // where an ease back to the fixed map starts
			double lost_at = 0, ease_at = 0;
			uint64_t fields[4] = {}; // fields in each state, for the log
			uint64_t moves = 0;      // fields the leash moved the centre
			double log_at = 0;
			int logged = 0;
		} g_steer;
		float g_foveaC[2][2] = {};           // this field's centre per eye (tangents)
		float g_foveaShape[3] = {30, 20, 2}; // and its inner, ramp, gmax
		int g_foveaState = 0;
		// PS2X_VR_DRAWLOG=<n>: every draw of every n-th replayed field (the left eye's pass) and the rule it got (stderr).
		uint32_t g_drawLogField = 0;
		bool g_drawLog = false;
		// Depth against Q in this field's world draws, Z = A + B Q (a least-squares fit): the depth of billboards drawn
		// with Q = 1 (dust, smoke) comes from their Z through it.
		// Both eyes' passes add the same original vertices in the same order (the fit is reset at each pass's start), so
		// a billboard gets the same fit in both eyes. Until this field has enough world draws, the last field's fit
		// stands in (once the field has drawn some world), the same one for both eyes.
		double g_zn = 0, g_zq = 0, g_zz = 0, g_zqq = 0, g_zqz = 0;
		double g_zPrevA = 0, g_zPrevB = 0, g_zNextA = 0, g_zNextB = 0;
		bool g_zPrev = false, g_zNext = false;
		bool ZFitNow(double& a, double& b)
		{
			const double den = g_zn * g_zqq - g_zq * g_zq;
			if (g_zn < 24 || !(std::fabs(den) > 1e-12))
				return false;
			b = (g_zn * g_zqz - g_zq * g_zz) / den;
			a = (g_zz - b * g_zq) / g_zn;
			return b > 0 && std::isfinite(a + b);
		}
		bool ZFit(double& a, double& b)
		{
			if (ZFitNow(a, b))
				return true;
			a = g_zPrevA;
			b = g_zPrevB;
			return g_zPrev && g_zn > 0; // a field with no world drawn yet (boot logos, the title) stays 2D
		}
		void ZReset() { g_zn = g_zq = g_zz = g_zqq = g_zqz = 0; }

		std::mutex g_statsMutex;
		Stats g_stats = {};

		// This eye's pass: its perspective world draws so far, and the targets it drew into (a target's first draw is
		// where the game clears it).
		uint32_t g_passWorld = 0;
		std::vector<uint32_t> g_passTargets;
		void PassReset()
		{
			g_passWorld = 0;
			g_passTargets.clear();
		}
		bool FirstDrawInto(uint32_t fbp)
		{
			for (uint32_t t : g_passTargets)
				if (t == fbp)
					return false;
			g_passTargets.push_back(fbp);
			return true;
		}

		// The cinema (cutscenes = cinema, Full mode): the game's own view with the eyes the IPD apart, on a screen
		// cinema_distance ahead, cinema_width wide, at head height in the recentred space. The game asks for it
		// (vr_scene) and it holds for whole fields: the flag is read once at a field's start.
		std::atomic<bool> g_cutsceneWanted{false};
		bool g_fieldCinema = false;
		int g_fieldScene = Gameplay; // Scene: the cinema's hold shows as CinemaEnding
		// Full-screen menus (SetMenu): the HUD plane turned to the head's yaw and moved to the head's place as the menu
		// opened, in the leveled frame (game axes: x right, y down, z forward), then held while it's up.
		std::atomic<bool> g_menuWanted{false};
		std::atomic<uint32_t> g_recentres{0};
		bool g_fieldMenu = false;
		bool g_fieldMenuLayer = false; // and on its own quad layer (round 15): the field's draws stay as the game drew them
		struct Anchor
		{
			double yaw = 0, pos[3] = {};
		} g_head, g_menu; // g_head: this field's head (PrepareEyes); g_menu: where the open menu sits
		// The projection of this pass's last world draw (the GS frame's centre and half size, primitive coordinates),
		// for the eye's see-through oval.
		struct Proj
		{
			bool valid = false;
			double pcx = 0, pcy = 0, hw = 0, hh = 0;
		} g_lastProj;
		bool CinemaOn()
		{
			static const bool on = []() {
				const char* v = std::getenv("PS2X_VR_CUTSCENES");
				return !(v && std::strcmp(v, "immersive") == 0);
			}();
			return on;
		}

		Settings Current()
		{
			std::lock_guard<std::mutex> lock(g_inputMutex);
			return g_settings;
		}
		float EyeIpd() { static const float d = std::clamp(EnvFloat("PS2X_VR_IPD", 0.064f), 0.0f, 0.1f); return d; }
		Vec3 RotY(Vec3 v, double a) { return {v.x * std::cos(a) + v.z * std::sin(a), v.y, -v.x * std::sin(a) + v.z * std::cos(a)}; }

		uint64_t Key(uint32_t bp, int type) { return (static_cast<uint64_t>(type) << 32) | bp; }

		Camera CameraFromMatrix(const float* m)
		{
			Camera c;
			for (int i = 0; i < 16; i++)
				c.m[i] = m[i];
			const Vec3 r0{m[0], m[4], m[8]}, r1{m[1], m[5], m[9]}, r3{m[3], m[7], m[11]};
			const double n3 = Dot(r3, r3);
			if (!(n3 > 1e-12))
				return c;
			const double s = 1.0 / std::sqrt(n3); // w = |r3| * z: normalise to z
			c.fwd = r3 * s;
			c.cx = Dot(r0, r3) / n3;
			c.cy = Dot(r1, r3) / n3;
			const Vec3 x = (r0 - r3 * c.cx) * s, y = (r1 - r3 * c.cy) * s;
			c.fx = std::sqrt(Dot(x, x));
			c.fy = std::sqrt(Dot(y, y));
			if (!(c.fx > 1.0) || !(c.fy > 1.0) || !std::isfinite(c.fx + c.fy + c.cx + c.cy))
				return c;
			c.right = x * (1.0 / c.fx);
			c.down = y * (1.0 / c.fy);
			c.valid = true;
			return c;
		}

		// Rotation matrix (row-major) of a quaternion.
		void QuatMatrix(const float* q, double* r)
		{
			const double x = q[0], y = q[1], z = q[2], w = q[3];
			r[0] = 1 - 2 * (y * y + z * z); r[1] = 2 * (x * y - z * w); r[2] = 2 * (x * z + y * w);
			r[3] = 2 * (x * y + z * w); r[4] = 1 - 2 * (x * x + z * z); r[5] = 2 * (y * z - x * w);
			r[6] = 2 * (x * z - y * w); r[7] = 2 * (y * z + x * w); r[8] = 1 - 2 * (x * x + y * y);
		}

		// Foveation's falloff for the level (Foveation()): {inner, ramp, gmax} for the fixed map on the eye's axis (round
		// 13's) and for the region that follows the gaze (PS2X_VR_GAZE_INNER and PS2X_VR_GAZE_RAMP degrees, default 8
		// and 16). Level 1 never goes below the middle's angular density (gmax 1), 2 to half of it, 3 to a quarter.
		void FoveaShape(bool gaze, float out[3])
		{
			static const float gInner = std::clamp(EnvFloat("PS2X_VR_GAZE_INNER", 8.0f), 0.0f, 60.0f);
			static const float gRamp = std::clamp(EnvFloat("PS2X_VR_GAZE_RAMP", 16.0f), 1.0f, 60.0f);
			const int level = Foveation();
			out[2] = level >= 3 ? 4.0f : level == 2 ? 2.0f : 1.0f;
			if (gaze)
			{
				out[0] = gInner;
				out[1] = gRamp;
			}
			else
			{
				out[0] = level >= 3 ? 25.0f : 30.0f;
				out[1] = level >= 3 ? 25.0f : 20.0f;
			}
		}

		// Unit direction of tangents (x right, y up, 1 forward), and the angle between two.
		void TanDir(float tx, float ty, double v[3])
		{
			const double n = std::sqrt(1.0 + double(tx) * tx + double(ty) * ty);
			v[0] = tx / n;
			v[1] = ty / n;
			v[2] = 1.0 / n;
		}
		double AngleDeg(float ax, float ay, float bx, float by)
		{
			double a[3], b[3];
			TanDir(ax, ay, a);
			TanDir(bx, by, b);
			return std::acos(std::clamp(a[0] * b[0] + a[1] * b[1] + a[2] * b[2], -1.0, 1.0)) * 57.29577951308232;
		}

		// Once a field, with its eyes: where each eye's full-density region sits. While the gaze is valid the centre
		// trails it on a leash (PS2X_VR_GAZE_LEASH degrees, default 2): it doesn't move while the gaze stays within the
		// leash, and moves only as far as it must when the gaze leaves it, so tracker noise and small drifts don't
		// rebuild the map. A lost gaze (a blink, a dropout) holds the centre for PS2X_VR_GAZE_HOLD seconds (0.3), then
		// eases back to the fixed map over PS2X_VR_GAZE_EASE seconds (0.5). A gaze coming back puts the centre on it at
		// once (only regions the eye isn't on get coarser).
		void SteerFovea(const Gaze& gaze)
		{
			static const float leash = std::clamp(EnvFloat("PS2X_VR_GAZE_LEASH", 2.0f), 0.0f, 20.0f);
			static const double hold = std::clamp(EnvFloat("PS2X_VR_GAZE_HOLD", 0.3f), 0.0f, 10.0f);
			static const double ease = std::clamp(EnvFloat("PS2X_VR_GAZE_EASE", 0.5f), 0.01f, 10.0f);
			GazeSteer& s = g_steer;
			const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
			const int before = s.state;
			const bool on = GazeFoveation() && Foveation() > 0;
			const bool valid = on && gaze.valid && std::isfinite(gaze.tx[0] + gaze.ty[0] + gaze.tx[1] + gaze.ty[1]);
			if (valid)
			{
				if (s.state == 0 || s.state == 3)
				{
					for (int e = 0; e < 2; e++)
						s.cx[e] = gaze.tx[e], s.cy[e] = gaze.ty[e];
				}
				else
				{
					bool moved = false;
					for (int e = 0; e < 2; e++)
					{
						const double d = AngleDeg(gaze.tx[e], gaze.ty[e], s.cx[e], s.cy[e]);
						if (d > leash && d > 1e-6)
						{
							// Along the arc from the centre toward the gaze, to the leash's length from the gaze.
							double a[3], b[3], v[3];
							TanDir(s.cx[e], s.cy[e], a);
							TanDir(gaze.tx[e], gaze.ty[e], b);
							const double t = 1.0 - leash / d;
							for (int k = 0; k < 3; k++)
								v[k] = a[k] + (b[k] - a[k]) * t;
							if (v[2] > 1e-3)
							{
								s.cx[e] = static_cast<float>(v[0] / v[2]);
								s.cy[e] = static_cast<float>(v[1] / v[2]);
							}
							else
							{
								s.cx[e] = gaze.tx[e];
								s.cy[e] = gaze.ty[e];
							}
							moved = true;
						}
					}
					s.moves += moved;
				}
				s.state = 1;
			}
			else if (s.state == 1)
			{
				s.state = 2;
				s.lost_at = now;
			}
			else if (s.state == 2 && now - s.lost_at > hold)
			{
				s.state = 3;
				s.ease_at = now;
				for (int e = 0; e < 2; e++)
					s.from_cx[e] = s.cx[e], s.from_cy[e] = s.cy[e];
			}
			if (!on)
				s.state = 0;
			float fixed[3], follow[3];
			FoveaShape(false, fixed);
			FoveaShape(true, follow);
			if (s.state == 3)
			{
				double b = std::clamp((now - s.ease_at) / ease, 0.0, 1.0);
				b = b * b * (3 - 2 * b);
				for (int e = 0; e < 2; e++)
				{
					g_foveaC[e][0] = static_cast<float>(s.from_cx[e] * (1 - b));
					g_foveaC[e][1] = static_cast<float>(s.from_cy[e] * (1 - b));
				}
				for (int k = 0; k < 3; k++)
					g_foveaShape[k] = static_cast<float>(follow[k] + (fixed[k] - follow[k]) * b);
				if (now - s.ease_at >= ease)
					s.state = 0;
			}
			if (s.state == 0)
			{
				for (int e = 0; e < 2; e++)
					g_foveaC[e][0] = g_foveaC[e][1] = 0.0f;
				std::memcpy(g_foveaShape, fixed, sizeof(fixed));
			}
			else if (s.state == 1 || s.state == 2)
			{
				for (int e = 0; e < 2; e++)
					g_foveaC[e][0] = s.cx[e], g_foveaC[e][1] = s.cy[e];
				std::memcpy(g_foveaShape, follow, sizeof(follow));
			}
			g_foveaState = s.state;
			s.fields[s.state]++;
			static const char* names[4] = {"the fixed map", "following the gaze", "holding through a lost gaze", "easing back to the fixed map"};
			if (s.state != before && s.logged < 60)
			{
				s.logged++;
				std::fprintf(stderr, "[vr-gaze] field %u: %s%s (left eye centre %.1f, %.1f degrees)\n", g_serial.load(std::memory_order_relaxed),
					names[s.state], gaze.injected ? ", injected gaze" : "", std::atan(g_foveaC[0][0]) * 57.29578, std::atan(g_foveaC[0][1]) * 57.29578);
			}
			if (now - s.log_at > 20.0)
			{
				s.log_at = now;
				std::fprintf(stderr, "[vr-gaze] fields: following %llu (leash moved %llu), holding %llu, easing %llu, fixed %llu; now %s, left eye centre %.1f, %.1f degrees\n",
					static_cast<unsigned long long>(s.fields[1]), static_cast<unsigned long long>(s.moves), static_cast<unsigned long long>(s.fields[2]),
					static_cast<unsigned long long>(s.fields[3]), static_cast<unsigned long long>(s.fields[0]), names[s.state],
					std::atan(g_foveaC[0][0]) * 57.29578, std::atan(g_foveaC[0][1]) * 57.29578);
			}
		}

		// Round 15: which camera a field is rebuilt with. PS2X_VR_CAMERA_IN_ORDER=0 (a test) goes back to the game thread's
		// newest camera, as before; PS2X_VR_STEADY_AB=<seconds> (a test) switches between the two every that many seconds
		// (the newest first), for an A/B in one run.
		bool InOrderNow()
		{
			static const bool on = EnvFloat("PS2X_VR_CAMERA_IN_ORDER", 1.0f) != 0.0f;
			static const double ab = EnvFloat("PS2X_VR_STEADY_AB", 0.0f);
			if (!(ab > 0))
				return on;
			static const auto t0 = std::chrono::steady_clock::now();
			const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
			const int now = static_cast<int>(static_cast<long long>(t / ab) % 2);
			static int was = -1;
			if (was != now)
			{
				was = now;
				std::fprintf(stderr, "[vr-steady] fields rebuilt with %s from field %u\n", now ? "the camera in order with the draws" : "the newest camera (before round 15)",
					g_serial.load(std::memory_order_relaxed) + 1);
			}
			return now == 1;
		}

		EyePose g_scaledEyes[2] = {}; // this field's eyes after world scale and head translation (the measure's)
		double g_worldScale = 1.0;

		// Camera space -> each eye (EyeXf) for a game camera, the turn camera.cpp gave it toward the head, and the eyes
		// (world-scaled).
		void BuildEyes(const Camera& cam, double steerYaw, const EyePose eyes[2], const Settings& set, int mode, EyeXf out[2])
		{
			for (int e = 0; e < 2; e++)
			{
				EyeXf& xf = out[e];
				xf = EyeXf{};
				xf.valid = true; // 2D draws work without a camera; world draws check g_cam
				if (mode == Identity)
					continue;
				// Leveled frame (camera coords, columns): full mode only. World up is +y.
				double B[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
				if (mode == Full && cam.valid)
				{
					// The base frame, in world: the camera's own (level_pitch off) or leveled onto world up (on), turned
					// back by the steering camera.cpp applied so the head's turn isn't counted twice. Then into camera
					// coordinates.
					Vec3 wr = cam.right, wd = cam.down, wf = cam.fwd;
					if (set.level_pitch)
					{
						wd = Vec3{0, -1, 0};
						wf = Unit(Vec3{cam.fwd.x, 0, cam.fwd.z});
						if (Dot(wf, wf) < 0.5)
							wf = Unit(Vec3{-cam.down.x, 0, -cam.down.z}); // looking straight down: the top of the picture
						wr = Cross(wd, wf);
						// keep the camera's handedness: right should agree with the camera's right
						if (Dot(wr, cam.right) < 0)
							wr = wr * -1.0;
					}
					wr = RotY(wr, -steerYaw);
					wd = RotY(wd, -steerYaw);
					wf = RotY(wf, -steerYaw);
					const auto toCam = [&cam](Vec3 w) { return Vec3{Dot(w, cam.right), Dot(w, cam.down), Dot(w, cam.fwd)}; };
					const Vec3 cols[3] = {toCam(wr), toCam(wd), toCam(wf)};
					for (int c = 0; c < 3; c++)
					{
						B[0 * 3 + c] = (&cols[c].x)[0];
						B[1 * 3 + c] = (&cols[c].x)[1];
						B[2 * 3 + c] = (&cols[c].x)[2];
					}
				}
				// Eye rotation and position in OpenXR axes -> leveled game axes (C = diag(1, -1, -1)).
				double R[9];
				if (mode == Full)
					QuatMatrix(eyes[e].orientation, R);
				else
				{
					static const double I[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
					std::memcpy(R, I, sizeof(R));
				}
				const double C[3] = {1, -1, -1};
				double RL[9];
				for (int i = 0; i < 3; i++)
					for (int j = 0; j < 3; j++)
						RL[i * 3 + j] = C[i] * R[i * 3 + j] * C[j];
				const double tL[3] = {eyes[e].position[0] * C[0], eyes[e].position[1] * C[1], eyes[e].position[2] * C[2]};
				double Rc[9], tc[3];
				for (int i = 0; i < 3; i++)
				{
					for (int j = 0; j < 3; j++)
						Rc[i * 3 + j] = B[i * 3 + 0] * RL[0 * 3 + j] + B[i * 3 + 1] * RL[1 * 3 + j] + B[i * 3 + 2] * RL[2 * 3 + j];
					tc[i] = B[i * 3 + 0] * tL[0] + B[i * 3 + 1] * tL[1] + B[i * 3 + 2] * tL[2];
				}
				// p_e = Rc^T (p_c - tc)
				for (int i = 0; i < 3; i++)
				{
					for (int j = 0; j < 3; j++)
						xf.a[i * 3 + j] = Rc[j * 3 + i];
					xf.b[i] = -(Rc[0 * 3 + i] * tc[0] + Rc[1 * 3 + i] * tc[1] + Rc[2 * 3 + i] * tc[2]);
				}
				std::memcpy(xf.level, B, sizeof(B));
				xf.game_projection = mode != Full;
				xf.tl = eyes[e].tan_left;
				xf.tr = eyes[e].tan_right;
				xf.tu = eyes[e].tan_up;
				xf.td = eyes[e].tan_down;
			}
		}

		// The eyes for the field about to be drawn.
		void PrepareEyes()
		{
			float m[16];
			bool cameraSet;
			EyePose eyes[2];
			bool eyesSet;
			Gaze gaze;
			double steerYaw;
			const Settings set = Current();
			const bool inOrder = InOrderNow();
			{
				std::lock_guard<std::mutex> lock(g_inputMutex);
				eyes[0] = g_eyes[0];
				eyes[1] = g_eyes[1];
				eyesSet = g_eyesSet;
				gaze = g_gaze;
				g_fieldCamera = g_cameraSerial;
				g_fieldOrdered = g_ordered.serial;
				FieldCamera fc;
				if (inOrder && g_ordered.set)
				{
					fc.set = fc.ordered = true;
					std::memcpy(fc.m, g_ordered.m, sizeof(fc.m));
					fc.yaw = g_ordered.yaw;
					fc.player = g_ordered.player;
					fc.held = g_ordered.held;
					fc.cut = g_ordered.cut;
				}
				else if (g_cameraSet)
				{
					fc.set = true;
					std::memcpy(fc.m, g_cameraM, sizeof(fc.m));
					fc.yaw = g_steerYaw;
					fc.player = g_cameraPlayer;
					fc.held = g_cameraHeld;
					fc.cut = g_cameraCut;
				}
				// Into and out of a scenario shot the game builds one more frame's draws with the camera it had: the
				// shot's camera comes in order before the last frame drawn from the player's (round 15's run s2x60, field
				// 7212: the player's picture with the HUD, rebuilt with the shot's camera). So the field where the kind
				// of camera changes keeps the last field's camera, and the change shows from the next one.
				static FieldCamera lastUsed;
				static bool lagged = false;
				if (fc.ordered && lastUsed.set && fc.set && fc.cut != lastUsed.cut && !lagged)
				{
					fc = lastUsed;
					lagged = true;
				}
				else
					lagged = false;
				lastUsed = fc;
				g_fieldCam = fc;
				std::memcpy(m, fc.m, sizeof(m));
				cameraSet = fc.set;
				steerYaw = fc.yaw;
			}
			const Camera cam = cameraSet ? CameraFromMatrix(m) : Camera{};
			if (cam.valid)
				g_cam = cam;
			const int mode = g_mode.load(std::memory_order_relaxed);
			if (!eyesSet)
			{
				// The flat test's fixed eyes: straight ahead, the IPD apart, PS2X_VR_TAN (default 1: 90 degrees).
				const float t = std::clamp(EnvFloat("PS2X_VR_TAN", 1.0f), 0.2f, 3.0f);
				for (int e = 0; e < 2; e++)
				{
					eyes[e] = EyePose{{0, 0, 0, 1}, {(e == 0 ? -0.5f : 0.5f) * EyeIpd(), 0, 0}, -t, t, t, -t};
				}
			}
			g_used[0] = eyes[0];
			g_used[1] = eyes[1];
			SteerFovea(gaze);
			// World scale and head translation (settings-standard.md 5): the head's centre moves head_translation times
			// as far, and both it and the eyes' offsets from it shrink by the world's apparent size.
			{
				float c[3];
				for (int k = 0; k < 3; k++)
					c[k] = 0.5f * (eyes[0].position[k] + eyes[1].position[k]);
				const float ws = std::clamp(set.world_scale, 0.1f, 10.0f), ht = std::clamp(set.head_translation, 0.0f, 2.0f);
				for (int e = 0; e < 2; e++)
					for (int k = 0; k < 3; k++)
						eyes[e].position[k] = (c[k] * ht + (eyes[e].position[k] - c[k])) / ws;
				g_scaledEyes[0] = eyes[0];
				g_scaledEyes[1] = eyes[1];
				g_worldScale = ws;
				// The head for a menu's anchor, in leveled game axes (C = diag(1, -1, -1)): its centre, and the yaw of its
				// forward (-z in OpenXR) about up.
				double R[9];
				QuatMatrix(eyes[0].orientation, R);
				g_head.yaw = std::atan2(-R[2], R[8]);
				g_head.pos[0] = 0.5 * (eyes[0].position[0] + eyes[1].position[0]);
				g_head.pos[1] = -0.5 * (eyes[0].position[1] + eyes[1].position[1]);
				g_head.pos[2] = -0.5 * (eyes[0].position[2] + eyes[1].position[2]);
			}
			BuildEyes(g_cam, steerYaw, eyes, set, mode, g_xf);
		}

		void Touch(uint32_t bp, uint32_t bw, int type)
		{
			for (const Touched& t : g_touched)
				if (t.bp == bp && t.type == type)
					return;
			g_touched.push_back({bp, bw, type});
		}

		bool IsDisplay(uint32_t fbp, const uint32_t dispfb[2])
		{
			for (int i = 0; i < 2; i++)
			{
				if (dispfb[i] == 0xFFFFFFFFu)
					continue;
				bool seen = false;
				for (uint32_t s : g_dispSeen)
					seen |= s == dispfb[i];
				if (!seen)
				{
					std::memmove(g_dispSeen + 1, g_dispSeen, sizeof(uint32_t) * 3);
					g_dispSeen[0] = dispfb[i];
				}
			}
			for (uint32_t s : g_dispSeen)
				if (s == fbp)
					return true;
			return false;
		}

		// A texture that is a buffer drawn this field or a display buffer (a post effect reading the picture).
		bool ReadsPicture(uint32_t tbp)
		{
			for (const Touched& t : g_touched)
				if (tbp >= t.bp && tbp < t.bp + std::max(1u, t.bw) * 512u)
					return true;
			for (uint32_t s : g_dispSeen)
				if (s != 0xFFFFFFFFu && tbp >= (s << 5) && tbp < (s << 5) + 10u * 512u)
					return true;
			return false;
		}

		// Whether every picture a texture reads is a narrow page (128 pixels wide or less, never the display): the font
		// and icon pages the game draws into at 0x3900..0x3B00. A sprite smaller than the screen reading one is 2D text
		// (the map screen's NEXT line after a room change), not a pass over the frame.
		bool ReadsNarrowPage(uint32_t tbp)
		{
			for (uint32_t s : g_dispSeen)
				if (s != 0xFFFFFFFFu && tbp >= (s << 5) && tbp < (s << 5) + 10u * 512u)
					return false;
			bool any = false;
			for (const Touched& t : g_touched)
				if (tbp >= t.bp && tbp < t.bp + std::max(1u, t.bw) * 512u)
				{
					if (t.bw > 2u)
						return false;
					any = true;
				}
			return any;
		}

		// A billboard vertex (Q = 1, depth from Z through the world fit) with a usable depth: 0.2 to 400 m, and not one
		// the game's clipper threw far off the screen.
		bool BillboardVertex(const DrawCtx& d, uint32_t i, double za, double zb)
		{
			const GSVertex& v = d.verts[i];
			const double w = zb / (v.XYZ.Z - za);
			if (!(w > 0.2 && w < 400.0))
				return false;
			const double x = (v.XYZ.X - d.ofx) / 16.0, y = (v.XYZ.Y - d.ofy) / 16.0;
			return x > d.scax0 - 1024.0 && x < d.scax1 + 1024.0 && y > d.scay0 - 1024.0 && y < d.scay1 + 1024.0;
		}

		// Projects an eye-space point into the GS frame. False when behind the near plane or off the GS range.
		bool Project(const EyeXf& xf, double pcx, double pcy, double hw, double hh, const double* p, double& X, double& Y)
		{
			if (!(p[2] > 0.05))
				return false;
			const double u = p[0] / p[2], v = p[1] / p[2];
			if (xf.game_projection)
			{
				X = g_cam.cx + g_cam.fx * u;
				Y = g_cam.cy + g_cam.fy * v;
			}
			else
			{
				// Camera y is down: the view's v runs from -tan_up (top) to -tan_down (bottom).
				const double mx = 0.5 * (xf.tr + xf.tl), sx = hw / (0.5 * (xf.tr - xf.tl));
				const double my = -0.5 * (xf.tu + xf.td), sy = hh / (0.5 * (xf.tu - xf.td));
				X = pcx + sx * (u - mx);
				Y = pcy + sy * (v - my);
			}
			return X > 0.0 && X < 4095.0 && Y > 0.0 && Y < 4095.0;
		}

		void Eye(const EyeXf& xf, const double* pc, double* pe)
		{
			for (int i = 0; i < 3; i++)
				pe[i] = xf.a[i * 3 + 0] * pc[0] + xf.a[i * 3 + 1] * pc[1] + xf.a[i * 3 + 2] * pc[2] + xf.b[i];
		}

		void Store(int eye, const Touched& t)
		{
			GSTextureCache::Target* target = g_texture_cache ? g_texture_cache->GetExactTarget(t.bp, t.bw, t.type, t.bp + 1) : nullptr;
			GSTexture* live = target ? target->m_texture : nullptr;
			if (!live)
				return;
			GSTexture*& copy = g_store[eye][Key(t.bp, t.type)];
			if (copy && (copy->GetSize() != live->GetSize() || copy->GetFormat() != live->GetFormat()))
			{
				g_gs_device->Recycle(copy);
				copy = nullptr;
			}
			if (!copy)
				copy = live->IsDepthStencil() ? g_gs_device->CreateDepthStencil(live->GetWidth(), live->GetHeight(), false, false)
											  : g_gs_device->CreateRenderTarget(live->GetWidth(), live->GetHeight(), live->GetFormat(), false, false);
			if (!copy)
				return;
			g_gs_device->CopyRect(live, copy, GSVector4i(0, 0, live->GetWidth(), live->GetHeight()), 0, 0);
			g_stats.copies++;
		}

		void Restore(int eye, const Touched& t)
		{
			auto it = g_store[eye].find(Key(t.bp, t.type));
			if (it == g_store[eye].end() || !it->second)
				return;
			GSTextureCache::Target* target = g_texture_cache ? g_texture_cache->GetExactTarget(t.bp, t.bw, t.type, t.bp + 1) : nullptr;
			GSTexture* live = target ? target->m_texture : nullptr;
			if (!live || live->GetSize() != it->second->GetSize() || live->GetFormat() != it->second->GetFormat())
				return;
			g_gs_device->CopyRect(it->second, live, GSVector4i(0, 0, live->GetWidth(), live->GetHeight()), 0, 0);
			g_stats.copies++;
		}

		// Round 11: the eyes' targets by swapping textures, not copying them. Store and Restore move every target the
		// field drew four times a field (left eye out, right in, right out, left in). At 4x that's about 60 MB a set
		// and several GB a second, which a phone GPU's bandwidth feels. Here each target keeps a parked texture with
		// the other eye's picture, and the target's own texture is swapped with it after each pass. That's the same
		// as the copies: the picture moves with the texture, so the device's bound textures and render passes stay
		// right. The texture cache's sources made from the target are dropped at each swap, so a source made in one
		// eye's pass is never sampled in the other's. PS2X_VR_SWAP=0 keeps the copies.
		std::unordered_map<uint64_t, GSTexture*> g_parked; // per target: the eye's picture not in the target now
		std::vector<Touched> g_swapped;                    // swapped (or parked) after the left pass, to swap back

		bool SwapOn()
		{
			static const bool on = EnvFloat("PS2X_VR_SWAP", 1.0f) != 0.0f;
			return on;
		}

		GSTextureCache::Target* TargetOf(const Touched& t)
		{
			return g_texture_cache ? g_texture_cache->GetExactTarget(t.bp, t.bw, t.type, t.bp + 1) : nullptr;
		}

		bool SameShape(const GSTexture* a, const GSTexture* b)
		{
			return a->GetSize() == b->GetSize() && a->GetFormat() == b->GetFormat() && a->IsDepthStencil() == b->IsDepthStencil();
		}

		GSTexture* CopyOf(GSTexture* live)
		{
			GSTexture* copy = live->IsDepthStencil() ? g_gs_device->CreateDepthStencil(live->GetWidth(), live->GetHeight(), false, false)
													 : g_gs_device->CreateRenderTarget(live->GetWidth(), live->GetHeight(), live->GetFormat(), false, false);
			if (copy)
			{
				g_gs_device->CopyRect(live, copy, GSVector4i(0, 0, live->GetWidth(), live->GetHeight()), 0, 0);
				g_stats.copies++;
			}
			return copy;
		}

		// After the left pass: the right eye's last picture goes into the target and the left one is parked. The first
		// time there's no right picture yet, so the left one is copied and the right pass starts from it (as Restore
		// does when it finds nothing).
		void SwapToRight(const Touched& t)
		{
			GSTextureCache::Target* target = TargetOf(t);
			GSTexture* live = target ? target->m_texture : nullptr;
			if (!live)
				return;
			GSTexture*& parked = g_parked[Key(t.bp, t.type)];
			if (parked && !SameShape(parked, live))
			{
				g_gs_device->Recycle(parked);
				parked = nullptr;
			}
			if (!parked)
			{
				parked = CopyOf(live);
				if (!parked)
					return;
			}
			else
			{
				std::swap(target->m_texture, parked);
				g_texture_cache->InvalidateSourcesFromTarget(target);
				g_stats.swaps++;
			}
			g_swapped.push_back(t);
		}

		// After the right pass: the left eye's picture back into the target, the right one parked. A target the left
		// pass didn't have (or one resized or gone meanwhile) keeps the right picture, as Restore leaves it then.
		void SwapToLeft(const Touched& t, bool wasSwapped)
		{
			GSTextureCache::Target* target = TargetOf(t);
			GSTexture* live = target ? target->m_texture : nullptr;
			auto it = g_parked.find(Key(t.bp, t.type));
			GSTexture* parked = it != g_parked.end() ? it->second : nullptr;
			if (wasSwapped && live && parked && SameShape(parked, live))
			{
				std::swap(target->m_texture, it->second);
				g_texture_cache->InvalidateSourcesFromTarget(target);
				g_stats.swaps++;
				return;
			}
			// The parked texture (if any) holds the left picture now, or has the wrong shape: start it again.
			if (parked)
			{
				g_gs_device->Recycle(parked);
				g_parked.erase(it);
			}
			if (live)
				if (GSTexture* copy = CopyOf(live))
					g_parked[Key(t.bp, t.type)] = copy;
		}

		// PS2X_VR_DUMP=<dir>: both eye pictures every PS2X_VR_DUMP_EVERY replayed fields (default 300) as BMP.
		uint32_t g_dumpForce = 0; // fields still to dump whatever the interval: the switch to or from the cinema
		void DumpEyes()
		{
			static const char* dir = std::getenv("PS2X_VR_DUMP");
			static const uint32_t every = static_cast<uint32_t>(std::max(1.0f, EnvFloat("PS2X_VR_DUMP_EVERY", 300.0f)));
			if (!dir || !*dir)
				return;
			const uint32_t serial = g_serial.load(std::memory_order_relaxed);
			// PS2X_VR_DUMP_TRIGGER=<file>: a run script creates it to dump the next PS2X_VR_DUMP_TRIGGER_FIELDS fields
			// (default 2; checked every 30).
			static const char* trigger = std::getenv("PS2X_VR_DUMP_TRIGGER");
			static const uint32_t runFields = static_cast<uint32_t>(std::clamp(EnvFloat("PS2X_VR_DUMP_TRIGGER_FIELDS", 2.0f), 1.0f, 60.0f));
			if (trigger && *trigger && serial % 30 == 0 && std::remove(trigger) == 0)
				g_dumpForce = std::max<uint32_t>(g_dumpForce, runFields);
			if (serial == 0 || (serial % every != 0 && g_dumpForce == 0))
				return;
			if (g_dumpForce)
				g_dumpForce--;
			// Where each eye's fovea was for this field (foveation's image checks).
			std::fprintf(stderr, "[vr-dump] field %u: fovea state %d, left %.2f, %.2f degrees, right %.2f, %.2f, full within %.1f, 1/%.1f past %.1f\n", serial,
				g_foveaState, std::atan(g_foveaC[0][0]) * 57.29578, std::atan(g_foveaC[0][1]) * 57.29578, std::atan(g_foveaC[1][0]) * 57.29578,
				std::atan(g_foveaC[1][1]) * 57.29578, g_foveaShape[0], g_foveaShape[2], g_foveaShape[0] + g_foveaShape[1]);
			for (int e = 0; e < 2; e++)
			{
				GSTexture* t = g_eyeTex[e];
				if (!t || t->IsDepthStencil())
					continue;
				const u32 w = t->GetWidth(), h = t->GetHeight();
				std::unique_ptr<GSDownloadTexture> dl = g_gs_device->CreateDownloadTexture(w, h, t->GetFormat());
				if (!dl)
					continue;
				const GSVector4i rc(0, 0, w, h);
				dl->CopyFromTexture(rc, t, rc, 0, true);
				dl->Flush();
				if (!dl->Map(rc))
					continue;
				char path[1024];
				std::snprintf(path, sizeof(path), "%s/eye_%06u_%c.bmp", dir, serial, e == 0 ? 'L' : 'R');
				std::FILE* f = std::fopen(path, "wb");
				if (f)
				{
					const u32 rowBytes = (w * 3u + 3u) & ~3u;
					u8 header[54] = {'B', 'M'};
					const auto put32 = [&](u32 o, u32 v) { std::memcpy(header + o, &v, 4); };
					put32(2, 54u + rowBytes * h);
					put32(10, 54u);
					put32(14, 40u);
					put32(18, w);
					put32(22, h);
					header[26] = 1;
					header[28] = 24;
					put32(34, rowBytes * h);
					std::fwrite(header, 1, sizeof(header), f);
					std::vector<u8> row(rowBytes, 0);
					const u8* base = dl->GetMapPointer();
					const u32 pitch = dl->GetMapPitch();
					for (u32 y = h; y-- > 0;)
					{
						const u8* src = base + static_cast<size_t>(y) * pitch;
						for (u32 x = 0; x < w; x++)
						{
							row[x * 3 + 0] = src[x * 4 + 2];
							row[x * 3 + 1] = src[x * 4 + 1];
							row[x * 3 + 2] = src[x * 4 + 0];
						}
						std::fwrite(row.data(), 1, rowBytes, f);
					}
					std::fclose(f);
				}
				dl->Unmap();
			}
		}
	}

	void SetEyes(const EyePose eyes[2], const Gaze* gaze)
	{
		std::lock_guard<std::mutex> lock(g_inputMutex);
		g_eyes[0] = eyes[0];
		g_eyes[1] = eyes[1];
		g_eyesSet = true;
		g_gaze = gaze ? *gaze : Gaze{};
		// Where the head looks, as a turn of the game camera's own heading (the same RotY convention camera.cpp turns
		// it with): the head's forward in the leveled frame, its yaw about up and its pitch. OpenXR: -z forward, +y up.
		const float* q = eyes[0].orientation;
		const double fx = -2.0 * (q[0] * q[2] + q[1] * q[3]), fy = -2.0 * (q[1] * q[2] - q[0] * q[3]),
					 fz = -(1.0 - 2.0 * (q[0] * q[0] + q[1] * q[1]));
		const Camera cam = g_cameraSet ? CameraFromMatrix(g_cameraM) : Camera{};
		if (!cam.valid)
		{
			g_steerValid = false;
			return;
		}
		// The base heading in world (the camera's forward, flattened, turned back by the steering it has) and its right.
		Vec3 base = Unit(Vec3{cam.fwd.x, 0, cam.fwd.z});
		if (Dot(base, base) < 0.5)
		{
			g_steerValid = false;
			return;
		}
		base = RotY(base, -g_steerYaw);
		Vec3 right = Cross(Vec3{0, -1, 0}, base);
		if (Dot(right, cam.right) < 0)
			right = right * -1.0;
		// The head's forward in world: OpenXR's x is the base's right, -z its forward, y world up.
		const Vec3 want = Unit(right * fx + base * (-fz) + Vec3{0, 1, 0} * fy);
		const double yaw = std::atan2(base.z * want.x - base.x * want.z, base.x * want.x + base.z * want.z);
		g_wantYaw = static_cast<float>(yaw);
		// Aimed at the middle of the eyes' fov, not the head's forward: the Frame's lenses see further down than up.
		const double centre = 0.25 * (std::atan(eyes[0].tan_up) + std::atan(eyes[0].tan_down) + std::atan(eyes[1].tan_up) +
										 std::atan(eyes[1].tan_down));
		g_wantPitch = static_cast<float>(std::asin(std::clamp(want.y, -1.0, 1.0)) + (std::isfinite(centre) ? centre : 0.0));
		g_steerValid = true;
	}

	void SetCutscene(bool on) { g_cutsceneWanted.store(on, std::memory_order_relaxed); }
	void SetMenu(bool on) { g_menuWanted.store(on, std::memory_order_relaxed); }
	void NoteRecentred() { g_recentres.fetch_add(1, std::memory_order_relaxed); }

	namespace
	{
		std::atomic<float> g_pictureAspect{4.0f / 3.0f};
	}
	void SetPictureAspect(float width_over_height)
	{
		if (width_over_height > 0.5f && width_over_height < 5.0f)
			g_pictureAspect.store(width_over_height, std::memory_order_relaxed);
	}

	CinemaScreen Cinema()
	{
		// GHR.ini [VR] cinema_distance and cinema_width (the width stays, the height follows the shape). cinema_aspect:
		// auto (the default) is the shape the game's picture is shown in ([Video] AspectRatio: 16:9 is 3.6 by 2.03 m);
		// "4:3", "16:9" or a number fix it. Before round 9 it was always 4:3, so a 16:9 picture came out squeezed.
		static const float distance = std::clamp(EnvFloat("PS2X_VR_CINEMA_DISTANCE", 3.0f), 1.0f, 20.0f);
		static const float width = std::clamp(EnvFloat("PS2X_VR_CINEMA_WIDTH", 3.6f), 0.5f, 30.0f);
		static const float fixed = []() {
			const char* v = std::getenv("PS2X_VR_CINEMA_ASPECT");
			if (!v || !*v || std::strcmp(v, "auto") == 0)
				return 0.0f;
			float w = 0, h = 0;
			if (std::sscanf(v, "%f:%f", &w, &h) == 2 && w > 0 && h > 0)
				return w / h;
			const float a = static_cast<float>(std::atof(v));
			return a > 0.5f && a < 5.0f ? a : 0.0f;
		}();
		const float shape = fixed > 0.0f ? fixed : g_pictureAspect.load(std::memory_order_relaxed);
		return CinemaScreen{distance, width, 1.0f / shape};
	}

	namespace
	{
		// 4x4 inverse (row-major), false when singular.
		bool Invert4(const double* m, double* out)
		{
			double a[4][8];
			for (int r = 0; r < 4; r++)
				for (int c = 0; c < 4; c++)
				{
					a[r][c] = m[r * 4 + c];
					a[r][c + 4] = r == c ? 1.0 : 0.0;
				}
			for (int c = 0; c < 4; c++)
			{
				int p = c;
				for (int r = c + 1; r < 4; r++)
					if (std::fabs(a[r][c]) > std::fabs(a[p][c]))
						p = r;
				if (!(std::fabs(a[p][c]) > 1e-30))
					return false;
				if (p != c)
					for (int k = 0; k < 8; k++)
						std::swap(a[c][k], a[p][k]);
				const double inv = 1.0 / a[c][c];
				for (int k = 0; k < 8; k++)
					a[c][k] *= inv;
				for (int r = 0; r < 4; r++)
					if (r != c && a[r][c] != 0.0)
					{
						const double f = a[r][c];
						for (int k = 0; k < 8; k++)
							a[r][k] -= f * a[c][k];
					}
			}
			for (int r = 0; r < 4; r++)
				for (int c = 0; c < 4; c++)
				{
					out[r * 4 + c] = a[r][c + 4];
					if (!std::isfinite(out[r * 4 + c]))
						return false;
				}
			return true;
		}
		void Apply4(const double* m, const double* p, double* out) // row-major m times (p, 1)
		{
			for (int i = 0; i < 4; i++)
				out[i] = m[i * 4 + 0] * p[0] + m[i * 4 + 1] * p[1] + m[i * 4 + 2] * p[2] + m[i * 4 + 3];
		}
	}

	bool EyeSeeThrough(float& cx, float& cy, float& rx, float& ry, float& start, float eye[3], float inverse[16], const float centre[3])
	{
		// GS thread, inside a draw of this pass: the eye being drawn, the field's camera, the last world draw's frame.
		if (g_mode.load(std::memory_order_relaxed) != Full || g_fieldCinema || g_fieldMenuLayer || !g_fieldStarted || !g_cam.valid || !g_lastProj.valid)
			return false;
		const EyeXf& xf = g_xf[g_eye];
		if (!xf.valid || xf.game_projection)
			return false;
		const Camera& c = g_cam;
		// The eye's world-to-screen matrix, row-major, as PrepareDraw re-projects a world vertex: the camera-space point
		// from the game's matrix M (x = (Xh - cx Wh) / fx, y likewise, z = Wh), the eye's p_e = A p_c + b, its screen
		// X = pcx + sx (x/z - mx), Y likewise, and the depth Z' = Z Q'/Q = Zh / z_e, so the depth row is M's own.
		const auto row = [&](int i, double* r) {
			for (int k = 0; k < 4; k++)
				r[k] = c.m[k * 4 + i];
		};
		double R[4][4];
		for (int i = 0; i < 4; i++)
			row(i, R[i]);
		double P[3][4]; // camera-space rows (affine in world)
		for (int k = 0; k < 4; k++)
		{
			P[0][k] = (R[0][k] - c.cx * R[3][k]) / c.fx;
			P[1][k] = (R[1][k] - c.cy * R[3][k]) / c.fy;
			P[2][k] = R[3][k];
		}
		double E[3][4]; // eye-space rows
		for (int i = 0; i < 3; i++)
			for (int k = 0; k < 4; k++)
				E[i][k] = xf.a[i * 3 + 0] * P[0][k] + xf.a[i * 3 + 1] * P[1][k] + xf.a[i * 3 + 2] * P[2][k] + (k == 3 ? xf.b[i] : 0.0);
		const Proj& pj = g_lastProj;
		const double mx = 0.5 * (xf.tr + xf.tl), sx = pj.hw / (0.5 * (xf.tr - xf.tl));
		const double my = -0.5 * (xf.tu + xf.td), sy = pj.hh / (0.5 * (xf.tu - xf.td));
		double Me[16];
		for (int k = 0; k < 4; k++)
		{
			Me[0 * 4 + k] = sx * E[0][k] + (pj.pcx - sx * mx) * E[2][k];
			Me[1 * 4 + k] = sy * E[1][k] + (pj.pcy - sy * my) * E[2][k];
			Me[2 * 4 + k] = R[2][k];
			Me[3 * 4 + k] = E[2][k];
		}
		double inv[16];
		if (!Invert4(Me, inv))
			return false;
		// The oval: its flat centre is a point at Gene's depth (the game's inverse, with the depth Gene's middle has in
		// the game's own view), seen from the eye; the radii scale by the eye's pixels per metre there over the flat's.
		double flatInv[16], flat[16];
		for (int i = 0; i < 16; i++)
			flatInv[i] = inverse[i];
		if (!Invert4(flatInv, flat))
			return false;
		const double g[3] = {centre[0], centre[1], centre[2]};
		double gh[4];
		Apply4(flat, g, gh);
		if (!(gh[3] > 0.05))
			return false;
		const double sp[3] = {cx, cy, gh[2] / gh[3]};
		double wh[4];
		Apply4(flatInv, sp, wh);
		if (!(std::fabs(wh[3]) > 1e-12))
			return false;
		const double w[3] = {wh[0] / wh[3], wh[1] / wh[3], wh[2] / wh[3]};
		double eh[4];
		Apply4(Me, w, eh);
		if (!(eh[3] > 0.05))
			return false;
		// One metre across the flat view at that point, in both pictures.
		const double side[3] = {w[0] + c.right.x, w[1] + c.right.y, w[2] + c.right.z};
		double fs[4], es[4];
		Apply4(flat, side, fs);
		Apply4(Me, side, es);
		if (!(fs[3] > 0.05) || !(es[3] > 0.05))
			return false;
		double fw[4];
		Apply4(flat, w, fw);
		const double flatPerM = std::hypot(fs[0] / fs[3] - fw[0] / fw[3], fs[1] / fs[3] - fw[1] / fw[3]);
		const double eyePerM = std::hypot(es[0] / es[3] - eh[0] / eh[3], es[1] / es[3] - eh[1] / eh[3]);
		if (!(flatPerM > 1e-6) || !(eyePerM > 1e-6))
			return false;
		const double k = eyePerM / flatPerM;
		// The flat oval's height is in the flat picture's pixels at its x scale; the eye's pixels aren't the same shape.
		const double kyx = (sy / sx) / (c.fy / c.fx);
		// The eye in the world: where p_e = 0.
		double eyeWorld[3] = {};
		{
			double Einv[16], E4[16] = {E[0][0], E[0][1], E[0][2], E[0][3], E[1][0], E[1][1], E[1][2], E[1][3], E[2][0], E[2][1], E[2][2],
									  E[2][3], 0, 0, 0, 1};
			if (!Invert4(E4, Einv))
				return false;
			for (int i = 0; i < 3; i++)
				eyeWorld[i] = Einv[i * 4 + 3];
		}
		const double dFlat = std::sqrt((g[0] - eye[0]) * (g[0] - eye[0]) + (g[1] - eye[1]) * (g[1] - eye[1]) + (g[2] - eye[2]) * (g[2] - eye[2]));
		const double dEye = std::sqrt((g[0] - eyeWorld[0]) * (g[0] - eyeWorld[0]) + (g[1] - eyeWorld[1]) * (g[1] - eyeWorld[1]) +
									  (g[2] - eyeWorld[2]) * (g[2] - eyeWorld[2]));
		// The log, once 600 fields: the oval per eye (PS2X_VR_DUMP also dumps the field it first comes on in).
		static uint32_t loggedAt[2] = {}, lastOn = 0;
		const uint32_t serial = g_serial.load(std::memory_order_relaxed);
		if (serial - lastOn > 600)
			g_dumpForce = std::max<uint32_t>(g_dumpForce, 2);
		lastOn = serial;
		static const uint32_t logEvery = std::getenv("PS2X_VR_DUMP") ? 30u : 600u; // dumped fields come on multiples of 30
		if (serial - loggedAt[g_eye] >= logEvery || loggedAt[g_eye] == 0)
		{
			loggedAt[g_eye] = std::max<uint32_t>(serial, 1);
			std::fprintf(stderr, "[vr] see-through eye %d field %u: flat oval %.1f %.1f r %.1f %.1f -> eye %.1f %.1f r %.1f %.1f, start %.2f -> %.2f\n", g_eye,
				serial, cx - pj.pcx, cy - pj.pcy, rx, ry, eh[0] / eh[3] - pj.pcx, eh[1] / eh[3] - pj.pcy, rx * k, ry * k * kyx, start,
				start + (dEye - dFlat));
		}
		cx = static_cast<float>(eh[0] / eh[3]);
		cy = static_cast<float>(eh[1] / eh[3]);
		rx = static_cast<float>(rx * k);
		ry = static_cast<float>(ry * k * kyx);
		start = static_cast<float>(start + (dEye - dFlat));
		for (int i = 0; i < 3; i++)
			eye[i] = static_cast<float>(eyeWorld[i]);
		for (int i = 0; i < 16; i++)
			inverse[i] = static_cast<float>(inv[i]);
		return std::isfinite(cx + cy + rx + ry + start);
	}

	void SetCamera(const float m[16], float steer_yaw, float steer_pitch, bool player, bool held, bool cut, bool in_order)
	{
		std::lock_guard<std::mutex> lock(g_inputMutex);
		if (in_order)
		{
			OrderedCamera& o = g_ordered;
			std::memcpy(o.m, m, sizeof(o.m));
			o.yaw = steer_yaw;
			o.pitch = steer_pitch;
			o.player = player;
			o.held = held;
			o.cut = cut;
			o.serial++;
			o.set = true;
			return;
		}
		g_cameraPlayer = player;
		g_cameraHeld = held;
		g_cameraCut = cut;
		std::memcpy(g_cameraM, m, sizeof(g_cameraM));
		g_cameraSet = true;
		g_cameraSerial++;
		g_steerYaw = steer_yaw;
		g_steerPitch = steer_pitch;
		RingCamera& r = g_ring[g_ringCount++ % 16u];
		r.serial = g_cameraSerial;
		std::memcpy(r.m, m, sizeof(r.m));
		r.yaw = steer_yaw;
	}

	bool Steer(float& yaw, float& pitch)
	{
		std::lock_guard<std::mutex> lock(g_inputMutex);
		if (!g_steerValid || !g_settings.head_steer || g_mode.load(std::memory_order_relaxed) != Full)
			return false;
		yaw = g_wantYaw;
		pitch = g_wantPitch;
		return true;
	}

	void SetSettings(const Settings& s)
	{
		std::lock_guard<std::mutex> lock(g_inputMutex);
		g_settings = s;
	}

	Settings GetSettings() { return Current(); }

	void NoteGpuTime(float ms)
	{
		if (!On())
			return;
		std::lock_guard<std::mutex> lock(g_statsMutex);
		g_stats.gpu_ms += ms;
		g_stats.gpu_presents++;
	}

	void Record(const uint8_t* data, uint32_t qwc)
	{
		if (!On() || g_replaying || !g_gs_renderer)
			return;
		if (!g_fieldStarted)
		{
			static const bool steadyInit = []() {
				const char* path = std::getenv("PS2X_VR_STEADY");
				if (path && *path)
					g_steadyFile = std::fopen(path, "w");
				g_steadyOn = g_steadyFile != nullptr;
				if (g_steadyOn)
					std::fprintf(stderr, "[vr-steady] measuring the world's steadiness into %s" "\n", path);
				return g_steadyOn;
			}();
			(void)steadyInit;
			g_fieldStarted = true;
			g_startOk = g_gs_renderer->KamiteSaveState(g_start);
			g_eye = 0;
			ZReset();
			PassReset();
			PrepareEyes();
			// The game clears EVENT a field before its last cutscene picture (the cut out showed one field of the
			// cutscene camera immersive), so the cinema holds 8 fields after the flag goes.
			static uint32_t hold = 0;
			const bool wanted = g_mode.load(std::memory_order_relaxed) == Full && CinemaOn() && g_cutsceneWanted.load(std::memory_order_relaxed);
			// Another camera than the player's (the death camera, the Continue screen) is a camera cut: the cinema too,
			// once it has drawn two fields running (a lone field of another camera between player fields is noise).
			static uint32_t other = 0;
			// The field's own camera (PrepareEyes: in order with the draws since round 15).
			const bool otherCamera = g_fieldCam.set && !g_fieldCam.player;
			const bool heldCamera = g_fieldCam.set && g_fieldCam.held;
			const bool cutCamera = g_fieldCam.set && g_fieldCam.cut;
			// Round 9: the game's own camera moves during play (grabs, finishers, the roulette) come as the player's view
			// (camera.cpp holds them there), so they stay immersive. Logged, and dumped at the start and 40 fields in.
			{
				static uint32_t heldFields = 0;
				const uint32_t field = g_serial.load(std::memory_order_relaxed) + 1;
				if (heldCamera && heldFields == 0)
					std::fprintf(stderr, "[vr] scene: game camera held on the player's view, immersive, from field %u\n", field);
				else if (!heldCamera && heldFields > 0)
					std::fprintf(stderr, "[vr] scene: the player camera again from field %u (held %u fields)\n", field, heldFields);
				heldFields = heldCamera ? heldFields + 1 : 0;
				if (heldFields == 1 || heldFields == 40)
					g_dumpForce = std::max<uint32_t>(g_dumpForce, 2);
			}
			other = otherCamera ? other + 1u : 0u;
			// A scenario shot (round 15: the stronger enemy walking in) is a cut from its first field.
			const bool cut = g_mode.load(std::memory_order_relaxed) == Full && CinemaOn() && (other >= 2 || cutCamera);
			static bool wasCut = false;
			if (cutCamera != wasCut)
				std::fprintf(stderr, cutCamera ? "[vr] scene: the scenario's camera shot, on the cinema screen from field %u\n" : "[vr] scene: the scenario's shot ended at field %u\n",
					g_serial.load(std::memory_order_relaxed) + 1);
			wasCut = cutCamera;
			// PS2X_VR_DUMP: the shot 30, 60 and 90 fields in as well (the switch dumps its first three).
			static uint32_t cutFields = 0;
			cutFields = cutCamera ? cutFields + 1 : 0;
			if (cutFields == 30 || cutFields == 60 || cutFields == 90)
				g_dumpForce = std::max<uint32_t>(g_dumpForce, 2);
			const bool wantedOrCut = wanted || cut;
			hold = wantedOrCut ? 8u : (hold ? hold - 1u : 0u);
			const bool cinema = wantedOrCut || hold > 0;
			if (cinema != g_fieldCinema)
				g_dumpForce = 3; // PS2X_VR_DUMP: this field's eyes and the next two
			if (cinema != g_fieldCinema)
				std::fprintf(stderr, "[vr] scene: %s from field %u\n", cinema ? "cutscene, on the cinema screen" : "gameplay, immersive",
					g_serial.load(std::memory_order_relaxed) + 1);
			g_fieldCinema = cinema;
			g_fieldScene = !cinema ? Gameplay : wantedOrCut ? CinemaScene : CinemaEnding;
			// A full-screen menu: placed where the head looks as it opens (and again after a recentre), then held.
			// PS2X_VR_MENU_ANCHOR=0 keeps menus on the gameplay HUD's plane; PS2X_VR_MENU_ANCHOR_SKIP=n leaves the
			// first n openings there (before/after dumps in one run).
			{
				static const bool anchorOn = EnvFloat("PS2X_VR_MENU_ANCHOR", 1.0f) != 0.0f;
				static uint32_t skip = static_cast<uint32_t>(std::max(0.0f, EnvFloat("PS2X_VR_MENU_ANCHOR_SKIP", 0.0f)));
				static uint32_t placedAt = 0;
				static bool wasMenu = false, skipping = false;
				const bool menu = g_mode.load(std::memory_order_relaxed) == Full && !cinema && g_menuWanted.load(std::memory_order_relaxed);
				const uint32_t recentres = g_recentres.load(std::memory_order_relaxed);
				if (menu && !wasMenu)
				{
					skipping = skip > 0;
					if (skipping)
						skip--;
				}
				const bool anchored = menu && anchorOn && !skipping;
				// Round 15: the menu's own flat picture on a quad layer where it was placed (MenuScene). Before, its
				// 2D draws were projected onto that plane in each eye, and sprites stay axis-aligned in the GS: with the
				// head turned the panel came out a rectangle that wasn't the plane's shape, different in each eye and
				// changing with every turn. PS2X_VR_MENU_LAYER=0 (a test) keeps that; PS2X_VR_MENU_LAYER_AB=<seconds>
				// switches between the two every that many seconds (the old way first), for before and after in one run.
				static const bool layerOn = EnvFloat("PS2X_VR_MENU_LAYER", 1.0f) != 0.0f;
				static const double layerAb = EnvFloat("PS2X_VR_MENU_LAYER_AB", 0.0f);
				bool layerNow = layerOn;
				if (layerAb > 0)
				{
					static const auto t0 = std::chrono::steady_clock::now();
					const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
					layerNow = static_cast<long long>(t / layerAb) % 2 == 1;
					static int was = -1;
					if (menu && was != (layerNow ? 1 : 0))
					{
						was = layerNow ? 1 : 0;
						std::fprintf(stderr, "[vr-steady] menus %s from field %u\n", layerNow ? "on their own layer" : "projected in the eyes (before round 15)",
							g_serial.load(std::memory_order_relaxed) + 1);
					}
				}
				g_fieldMenuLayer = anchored && layerNow;
				if (anchored && (!g_fieldMenu || placedAt != recentres))
				{
					g_menu = g_head;
					placedAt = recentres;
					g_dumpForce = std::max<uint32_t>(g_dumpForce, 2);
					std::fprintf(stderr, "[vr] menu: placed at yaw %.1f deg, head %.2f %.2f %.2f, from field %u\n", g_menu.yaw * 57.2958,
						g_menu.pos[0], g_menu.pos[1], g_menu.pos[2], g_serial.load(std::memory_order_relaxed) + 1);
				}
				else if (menu && !wasMenu)
					std::fprintf(stderr, "[vr] menu: up on the HUD plane from field %u\n", g_serial.load(std::memory_order_relaxed) + 1);
				if (wasMenu && !menu)
					std::fprintf(stderr, "[vr] menu: closed from field %u\n", g_serial.load(std::memory_order_relaxed) + 1);
				g_fieldMenu = anchored;
				wasMenu = menu;
				if (g_fieldMenuLayer)
					g_fieldScene = MenuScene;
			}
			g_lastProj.valid = false;
			static const uint32_t logEvery = static_cast<uint32_t>(EnvFloat("PS2X_VR_DRAWLOG", 0.0f));
			g_drawLog = logEvery && (g_serial.load(std::memory_order_relaxed) + 1) % logEvery == 0;
		}
		g_stream.insert(g_stream.end(), data, data + static_cast<size_t>(qwc) * 16u);
	}

	namespace
	{
		// PS2X_VR_WATCH=<from>-<to>[,...] (blocks, hex): a field whose first pass draws or transfers into one of those
		// ranges gets its whole draw and transfer log printed ([vr-watch]), up to PS2X_VR_WATCH_MAX fields (default 40).
		struct WatchRange
		{
			uint32_t from, to;
		};
		const std::vector<WatchRange>& Watch()
		{
			static const std::vector<WatchRange> ranges = []() {
				std::vector<WatchRange> r;
				const char* v = std::getenv("PS2X_VR_WATCH");
				while (v && *v)
				{
					char* end = nullptr;
					const unsigned long a = std::strtoul(v, &end, 16);
					if (end == v)
						break;
					unsigned long b = a + 1;
					v = end;
					if (*v == '-')
					{
						b = std::strtoul(v + 1, &end, 16);
						v = end;
					}
					r.push_back({static_cast<uint32_t>(a), static_cast<uint32_t>(b)});
					while (*v == ',' || *v == ' ')
						v++;
				}
				return r;
			}();
			return ranges;
		}
		uint32_t Watched(uint32_t bp) // a bit per range
		{
			uint32_t hit = 0;
			for (size_t i = 0; i < Watch().size() && i < 32; i++)
				if (bp >= Watch()[i].from && bp < Watch()[i].to)
					hit |= 1u << i;
			return hit;
		}
		std::string g_fieldLog, g_prevLog[2]; // this field's and the two before it
		uint32_t g_watchHit = 0;
		uint32_t g_watchPrinted[32] = {}; // per range
		char g_note[160] = {}; // extra detail for the draw being logged (the billboard fit)
		void LogLine(const char* line)
		{
			if (g_drawLog)
				std::fputs(line, stderr);
			else if (!Watch().empty())
				g_fieldLog += line;
		}

		// PS2X_VR_SNAP=<dir>: in draw-logged fields from replayed field PS2X_VR_SNAP_FROM on (at most PS2X_VR_SNAP_MAX
		// fields, default 4), the scene (0xE00) and the display buffer (0) as they are before each change of pass (rule,
		// target, texture), at the GS's own resolution as colour | alpha (alpha as grey, 0x80 white).
		uint32_t g_lastFieldWorld = 1; // the last field's world draws (left pass)
		uint32_t g_snapFields = 0, g_snapSerial = 0xFFFFFFFFu, g_snapIndex = 0, g_snapPrevFb = 0xFFFFFFFFu;
		char g_snapKey[96] = {};
		void SnapTarget(uint32_t bp, uint32_t bw, const char* tag)
		{
			static const char* dir = std::getenv("PS2X_VR_SNAP");
			GSTextureCache::Target* target = g_texture_cache ? g_texture_cache->GetExactTarget(bp, bw, GSTextureCache::RenderTarget, bp + 1) : nullptr;
			GSTexture* t = target ? target->m_texture : nullptr;
			if (!t || t->IsDepthStencil())
				return;
			const u32 w = t->GetWidth(), h = t->GetHeight();
			std::unique_ptr<GSDownloadTexture> dl = g_gs_device->CreateDownloadTexture(w, h, t->GetFormat());
			if (!dl)
				return;
			const GSVector4i rc(0, 0, w, h);
			dl->CopyFromTexture(rc, t, rc, 0, true);
			dl->Flush();
			if (!dl->Map(rc))
				return;
			const int sc = std::max(1, static_cast<int>(g_gs_renderer->GetUpscaleMultiplier() + 0.5f));
			const u32 ow = w / sc, oh = h / sc, W = ow * 2;
			char path[1024];
			std::snprintf(path, sizeof(path), "%s/snap_%06u_%03u_%s.bmp", dir, g_snapSerial, g_snapIndex, tag);
			if (std::FILE* f = std::fopen(path, "wb"))
			{
				const u32 rowBytes = (W * 3u + 3u) & ~3u;
				u8 header[54] = {'B', 'M'};
				const auto put32 = [&](u32 o, u32 v) { std::memcpy(header + o, &v, 4); };
				put32(2, 54u + rowBytes * oh);
				put32(10, 54u);
				put32(14, 40u);
				put32(18, W);
				put32(22, oh);
				header[26] = 1;
				header[28] = 24;
				put32(34, rowBytes * oh);
				std::fwrite(header, 1, sizeof(header), f);
				std::vector<u8> row(rowBytes, 0);
				const u8* base = dl->GetMapPointer();
				const u32 pitch = dl->GetMapPitch();
				for (u32 y = oh; y-- > 0;)
				{
					const u8* src = base + static_cast<size_t>(y * sc) * pitch;
					for (u32 x = 0; x < ow; x++)
					{
						const u8* p = src + static_cast<size_t>(x * sc) * 4;
						row[x * 3 + 0] = p[2];
						row[x * 3 + 1] = p[1];
						row[x * 3 + 2] = p[0];
						const u8 a = static_cast<u8>(std::min(255, p[3] * 2));
						row[(ow + x) * 3 + 0] = row[(ow + x) * 3 + 1] = row[(ow + x) * 3 + 2] = a;
					}
					std::fwrite(row.data(), 1, rowBytes, f);
				}
				std::fclose(f);
			}
			dl->Unmap();
		}
		void Snap(const DrawCtx& d, const char* rule)
		{
			static const char* dir = std::getenv("PS2X_VR_SNAP");
			static const uint32_t from = static_cast<uint32_t>(EnvFloat("PS2X_VR_SNAP_FROM", 0.0f));
			static const uint32_t most = static_cast<uint32_t>(EnvFloat("PS2X_VR_SNAP_MAX", 4.0f));
			if (!dir || !*dir || !g_drawLog || g_eye != 0)
				return;
			const uint32_t serial = g_serial.load(std::memory_order_relaxed);
			// PS2X_VR_SNAP_IDLE=<n>: and up to n fields after a field that drew no world (the pause, menus), any time.
			static const uint32_t idle = static_cast<uint32_t>(EnvFloat("PS2X_VR_SNAP_IDLE", 0.0f));
			static uint32_t idleFields = 0;
			if (serial != g_snapSerial)
			{
				if (g_lastFieldWorld == 0 && idleFields < idle && serial >= from)
					idleFields++;
				else if (serial < from || g_snapFields >= most)
					return;
				else
					g_snapFields++;
				g_snapSerial = serial;
				g_snapIndex = 0;
				g_snapKey[0] = 0;
			}
			// PS2X_VR_PROBE=x,y (GS pixels): the scene's pixels (x, y) and (x + 1, y) before every draw of the field.
			static const char* probe = std::getenv("PS2X_VR_PROBE");
			if (probe && *probe)
			{
				int px = 0, py = 0;
				std::sscanf(probe, "%d,%d", &px, &py);
				GSTextureCache::Target* target = g_texture_cache ? g_texture_cache->GetExactTarget(0xE00, 8, GSTextureCache::RenderTarget, 0xE01) : nullptr;
				GSTexture* t = target ? target->m_texture : nullptr;
				static std::unique_ptr<GSDownloadTexture> dl;
				static GSVector2i dlSize;
				if (t && !t->IsDepthStencil())
				{
					if (!dl || dlSize != t->GetSize())
					{
						dl = g_gs_device->CreateDownloadTexture(t->GetWidth(), t->GetHeight(), t->GetFormat());
						dlSize = t->GetSize();
					}
					const int sc = std::max(1, static_cast<int>(g_gs_renderer->GetUpscaleMultiplier() + 0.5f));
					const GSVector4i rc(px * sc + sc / 2, py * sc + sc / 2, px * sc + sc / 2 + sc + 1, py * sc + sc / 2 + 1);
					if (dl && rc.z <= t->GetWidth() && rc.w <= t->GetHeight())
					{
						dl->CopyFromTexture(rc, t, rc, 0, false);
						dl->Flush();
						if (dl->Map(rc))
						{
							const u8* p = dl->GetMapPointer() + static_cast<size_t>(rc.y) * dl->GetMapPitch() + static_cast<size_t>(rc.x) * 4;
							const u8* q = p + static_cast<size_t>(sc) * 4;
							float z[2] = {-1, -1};
							GSTextureCache::Target* zt = g_texture_cache->GetExactTarget(0x1F00, 8, GSTextureCache::DepthStencil, 0x1F01);
							GSTexture* ztex = zt ? zt->m_texture : nullptr;
							static std::unique_ptr<GSDownloadTexture> zdl;
							if (ztex && ztex->GetSize() == t->GetSize())
							{
								if (!zdl)
									zdl = g_gs_device->CreateDownloadTexture(ztex->GetWidth(), ztex->GetHeight(), ztex->GetFormat());
								if (zdl)
								{
									zdl->CopyFromTexture(rc, ztex, rc, 0, false);
									zdl->Flush();
									if (zdl->Map(rc))
									{
										const u8* zp = zdl->GetMapPointer() + static_cast<size_t>(rc.y) * zdl->GetMapPitch() + static_cast<size_t>(rc.x) * 4;
										std::memcpy(&z[0], zp, 4);
										std::memcpy(&z[1], zp + static_cast<size_t>(sc) * 4, 4);
										zdl->Unmap();
									}
								}
							}
							std::fprintf(stderr, "[vr-probe] field %u before %s fb %x tex %x: %02x%02x%02x%02x %02x%02x%02x%02x z %.8f %.8f\n", serial, rule,
								d.frame_fbp, d.tex_tbp, p[0], p[1], p[2], p[3], q[0], q[1], q[2], q[3], z[0], z[1]);
							dl->Unmap();
						}
					}
				}
			}
			const bool world = std::strcmp(rule, "world") == 0 || std::strcmp(rule, "billboard") == 0;
			char key[96];
			std::snprintf(key, sizeof(key), "%s %x %x", world ? "world" : rule, d.frame_fbp, world ? 0u : d.tex_tbp);
			if (std::strcmp(key, g_snapKey) == 0)
				return;
			std::memcpy(g_snapKey, key, sizeof(key));
			std::fprintf(stderr, "[vr-snap] field %u #%03u before: %s\n", serial, g_snapIndex, key);
			SnapTarget(0xE00, 8, "scene");
			if (d.frame_fbp == 0 || g_snapPrevFb == 0)
				SnapTarget(0, 8, "disp");
			g_snapPrevFb = d.frame_fbp;
			g_snapIndex++;
		}

		void LogDraw(const DrawCtx& d, const char* rule)
		{
			if (g_eye != 0)
				return;
			if (!Watch().empty())
				g_watchHit |= Watched(d.frame_fbp << 5);
			if (!g_drawLog && Watch().empty())
				return;
			int x0 = 0xFFFF, x1 = 0, y0 = 0xFFFF, y1 = 0;
			float q0 = 1e30f, q1 = -1e30f;
			uint32_t z0 = 0xFFFFFFFFu, z1 = 0;
			for (uint32_t i = 0; i < d.nverts; i++)
			{
				x0 = std::min<int>(x0, d.verts[i].XYZ.X);
				x1 = std::max<int>(x1, d.verts[i].XYZ.X);
				y0 = std::min<int>(y0, d.verts[i].XYZ.Y);
				y1 = std::max<int>(y1, d.verts[i].XYZ.Y);
				q0 = std::min(q0, d.verts[i].RGBAQ.Q);
				q1 = std::max(q1, d.verts[i].RGBAQ.Q);
				z0 = std::min<uint32_t>(z0, d.verts[i].XYZ.Z);
				z1 = std::max<uint32_t>(z1, d.verts[i].XYZ.Z);
			}
			// PS2X_VR_WATCH_TEX=<block>: a full-frame draw sampling that texture triggers the watch too (bit 31).
			static const long watchTex = []() { const char* t = std::getenv("PS2X_VR_WATCH_TEX"); return t && *t ? static_cast<long>(std::strtoul(t, nullptr, 16)) : -1L; }();
			if (watchTex >= 0 && d.tme && d.tex_tbp == static_cast<uint32_t>(watchTex) && (x1 - x0) >= 16 * 400 && (y1 - y0) >= 16 * 380)
				g_watchHit |= 1u << 31;
			const GSVertex& v = d.verts[0];
			uint32_t f0 = 0xFF, f1 = 0;
			for (uint32_t i = 0; i < d.nverts; i++)
			{
				f0 = std::min(f0, d.verts[i].FOG >> 24);
				f1 = std::max(f1, d.verts[i].FOG >> 24);
			}
			char line[800];
			std::snprintf(line, sizeof(line), "[vr-draw] eye %d %s: prim %d tme %d fst %d fb %x/%u psm %x z %x%s tex %x n %u box %.1f..%.1f x %.1f..%.1f q %g..%g z %u..%u abe %d "
								 "rgba %02x%02x%02x%02x scissor %d..%d x %d..%d | regs prim %llx alpha %llx test %llx tex0 %llx fba %u fbmsk %x pabe %u fog %x f %u..%u%s\n",
				g_eye, rule, d.prim_class, d.tme, d.fst, d.frame_fbp, d.frame_fbw, d.frame_psm, d.zbuf_zbp, d.zbuf_zmsk ? " (masked)" : "",
				d.tex_tbp, d.nverts, (x0 - d.ofx) / 16.0, (x1 - d.ofx) / 16.0, (y0 - d.ofy) / 16.0, (y1 - d.ofy) / 16.0, q0, q1, z0, z1, d.abe,
				v.RGBAQ.R, v.RGBAQ.G, v.RGBAQ.B, v.RGBAQ.A, d.scax0, d.scax1, d.scay0, d.scay1, static_cast<unsigned long long>(d.prim),
				static_cast<unsigned long long>(d.alpha), static_cast<unsigned long long>(d.test), static_cast<unsigned long long>(d.tex0), d.fba,
				d.fbmsk, d.pabe, d.fogcol, f0, f1, g_note);
			LogLine(line);
			Snap(d, rule);
		}
	}

	void NoteTransfer(int dir, uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t dbp, uint32_t dbw, uint32_t dpsm,
		int sx, int sy, int dx, int dy, int w, int h)
	{
		if (g_eye != 0 || g_replaying)
			return;
		if (!Watch().empty() && dir != 1)
			g_watchHit |= Watched(dbp);
		if (!g_drawLog && Watch().empty())
			return;
		char line[256];
		std::snprintf(line, sizeof(line), "[vr-xfer] dir %d src %x/%u psm %x at %d,%d -> dst %x/%u psm %x at %d,%d size %dx%d\n", dir, sbp, sbw,
			spsm, sx, sy, dbp, dbw, dpsm, dx, dy, w, h);
		LogLine(line);
	}

	namespace
	{
		// The world-steadiness measure (PS2X_VR_STEADY=<file>, a test; docs/VR_ARCHITECTURE.md, round 15).
		//
		// A field's world vertices come to the GS in the game camera's screen space, and with Q they give the point in that
		// camera's space exactly. What the eye then shows depends on which camera the field is rebuilt with: the right one
		// puts a static point where it is in the world for the pose the pair is shown with; any other moves it. So, per
		// field, the measure finds the camera the field's draws really were built with, among the game thread's last 16
		// cameras, as the one under which the stage's static geometry lands where it was seen before in the world, and
		// compares each static point as the eye shows it (the camera the field was rebuilt with) against where it should
		// be (that real camera), both in the eye's own frame for the pose the pair goes out with: an angle per point.
		//
		// Points are matched across fields by what the camera can't change: the draw's texture, its vertex count and the
		// vertex's own texture coordinates (S/Q, T/Q). Keys seen twice in a field (repeated props) are left out, and a
		// key whose world position doesn't hold under the best camera (the fighters, anything moving) is dropped.
		struct SteadySample
		{
			uint64_t key;
			double X, Y, w; // GS pixels, 1/Q
		};
		struct SteadyRef
		{
			double p[3];
			uint32_t field;
			uint16_t good, bad;
		};
		std::vector<SteadySample> g_steadySamples;
		std::unordered_map<uint64_t, SteadyRef> g_steadyRefs;
		uint32_t g_steadyLost = 0; // fields in a row where no camera fit (a room change: the references go)
		float g_steadyPrevQ[4] = {0, 0, 0, 1};
		double g_steadyPrevT = -1;
		std::mutex g_steadyMutex; // the file: GS thread fields, eye thread layers
		double SteadyNow()
		{
			static const auto t0 = std::chrono::steady_clock::now();
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		}

		uint64_t SteadyKey(const DrawCtx& d, uint32_t i)
		{
			const GSVertex& v = d.verts[i];
			const double q = v.RGBAQ.Q;
			const int64_t u = std::llround(v.ST.S / q * 4096.0), t = std::llround(v.ST.T / q * 4096.0);
			uint64_t h = 1469598103934665603ull;
			const auto mix = [&h](uint64_t x) {
				h ^= x;
				h *= 1099511628211ull;
				h ^= h >> 29;
			};
			mix(d.tex0 & 0x3FFFFFFFFull); // TBP0, TBW, PSM, TW, TH
			mix(d.nverts);
			mix(i);
			mix(static_cast<uint64_t>(u));
			mix(static_cast<uint64_t>(t));
			return h;
		}

		// GS thread, in PrepareDraw for a perspective world draw of the left pass, before it's re-projected.
		void SteadyCollect(const DrawCtx& d)
		{
			if (!g_steadyOn || g_eye != 0 || g_replaying || g_fieldCinema || g_fieldMenuLayer || g_steadySamples.size() >= 900)
				return;
			const uint32_t pick[3] = {0, d.nverts / 2, d.nverts ? d.nverts - 1 : 0};
			for (int k = 0; k < 3 && d.nverts >= 3; k++)
			{
				const GSVertex& v = d.verts[pick[k]];
				const double q = v.RGBAQ.Q;
				if (!(q > 1e-4) || !std::isfinite(q) || !(1.0 / q < 60.0))
					continue;
				g_steadySamples.push_back({SteadyKey(d, pick[k]), v.XYZ.X / 16.0, v.XYZ.Y / 16.0, 1.0 / q});
			}
		}

		// A camera's camera-space rows (affine in world: p_c = P [W; 1]) and their inverse.
		struct CamAffine
		{
			bool ok = false;
			Camera cam;
			double P[3][4];
			double inv[3][4]; // W = inv [p_c; 1]
		};
		CamAffine Affine(const float* m)
		{
			CamAffine a;
			a.cam = CameraFromMatrix(m);
			if (!a.cam.valid)
				return a;
			const Camera& c = a.cam;
			double R[4][4];
			for (int i = 0; i < 4; i++)
				for (int k = 0; k < 4; k++)
					R[i][k] = m[k * 4 + i];
			for (int k = 0; k < 4; k++)
			{
				a.P[0][k] = (R[0][k] - c.cx * R[3][k]) / c.fx;
				a.P[1][k] = (R[1][k] - c.cy * R[3][k]) / c.fy;
				a.P[2][k] = R[3][k];
			}
			double M[16] = {a.P[0][0], a.P[0][1], a.P[0][2], a.P[0][3], a.P[1][0], a.P[1][1], a.P[1][2], a.P[1][3], a.P[2][0], a.P[2][1],
				a.P[2][2], a.P[2][3], 0, 0, 0, 1};
			double I[16];
			if (!Invert4(M, I))
				return a;
			for (int i = 0; i < 3; i++)
				for (int k = 0; k < 4; k++)
					a.inv[i][k] = I[i * 4 + k];
			a.ok = true;
			return a;
		}
		void CamPoint(const Camera& c, const SteadySample& s, double pc[3])
		{
			pc[0] = (s.X - c.cx) * s.w / c.fx;
			pc[1] = (s.Y - c.cy) * s.w / c.fy;
			pc[2] = s.w;
		}
		void WorldPoint(const CamAffine& a, const double pc[3], double W[3])
		{
			for (int i = 0; i < 3; i++)
				W[i] = a.inv[i][0] * pc[0] + a.inv[i][1] * pc[1] + a.inv[i][2] * pc[2] + a.inv[i][3];
		}
		double Median(std::vector<double>& v)
		{
			if (v.empty())
				return 1e9;
			std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
			return v[v.size() / 2];
		}

		// GS thread, at the field's end (left pass done, before the right eye's replay).
		void SteadyField()
		{
			if (!g_steadyOn)
				return;
			const uint32_t field = g_serial.load(std::memory_order_relaxed) + 1;
			const double now = SteadyNow();
			// The head's turn rate from the pose the field is shown with.
			double rate = 0;
			{
				const float* q = g_used[0].orientation;
				const double dot = std::fabs(q[0] * g_steadyPrevQ[0] + q[1] * g_steadyPrevQ[1] + q[2] * g_steadyPrevQ[2] + q[3] * g_steadyPrevQ[3]);
				const double ang = 2.0 * std::acos(std::min(1.0, dot)) * 57.29578;
				if (g_steadyPrevT >= 0 && now > g_steadyPrevT)
					rate = ang / (now - g_steadyPrevT);
				std::memcpy(g_steadyPrevQ, q, sizeof(g_steadyPrevQ));
				g_steadyPrevT = now;
			}
			if (g_menuWarp.n)
			{
				std::lock_guard<std::mutex> lock(g_steadyMutex);
				std::fprintf(g_steadyFile, "M %u %.4f sprites %llu warp %.3f %.3f rate %.1f yaw_off %.1f\n", field, now, static_cast<unsigned long long>(g_menuWarp.n),
					g_menuWarp.sum / static_cast<double>(g_menuWarp.n), g_menuWarp.max, rate, (g_head.yaw - g_menu.yaw) * 57.29578);
				g_menuWarp.n = 0;
				g_menuWarp.sum = g_menuWarp.max = 0;
			}
			std::vector<SteadySample> samples;
			samples.swap(g_steadySamples);
			if (g_fieldCinema || g_fieldMenuLayer || g_mode.load(std::memory_order_relaxed) != Full || !g_cam.valid)
				return;
			// Keys seen once in this field only.
			std::unordered_map<uint64_t, int> count;
			for (const SteadySample& s : samples)
				count[s.key]++;
			RingCamera ring[16];
			uint32_t n;
			{
				std::lock_guard<std::mutex> lock(g_inputMutex);
				n = std::min<uint32_t>(g_ringCount, 16u);
				for (uint32_t i = 0; i < n; i++)
					ring[i] = g_ring[(g_ringCount - n + i) % 16u];
			}
			if (n == 0 || samples.size() < 30)
				return;
			// The camera the field was rebuilt with, in the ring (the same matrix), and each candidate's fit.
			int used = -1;
			for (uint32_t i = 0; i < n; i++)
				if (std::memcmp(ring[i].m, g_fieldCam.m, sizeof(ring[i].m)) == 0)
					used = static_cast<int>(i);
			CamAffine aff[16];
			double med[16];
			int known[16] = {};
			int best = -1;
			for (uint32_t c = 0; c < n; c++)
			{
				med[c] = 1e9;
				aff[c] = Affine(ring[c].m);
				if (!aff[c].ok)
					continue;
				std::vector<double> res;
				for (const SteadySample& s : samples)
				{
					if (count[s.key] != 1)
						continue;
					auto it = g_steadyRefs.find(s.key);
					if (it == g_steadyRefs.end() || it->second.bad > 2)
						continue;
					double pc[3], W[3];
					CamPoint(aff[c].cam, s, pc);
					WorldPoint(aff[c], pc, W);
					res.push_back(std::sqrt((W[0] - it->second.p[0]) * (W[0] - it->second.p[0]) + (W[1] - it->second.p[1]) * (W[1] - it->second.p[1]) +
											(W[2] - it->second.p[2]) * (W[2] - it->second.p[2])));
				}
				known[c] = static_cast<int>(res.size());
				med[c] = Median(res);
				if (known[c] >= 15 && (best < 0 || med[c] < med[best]))
					best = static_cast<int>(c);
			}
			const bool fit = best >= 0 && med[best] < 0.03;
			if (!fit)
			{
				// Nothing known fits (the first field, or a new room): start the references again from the camera the
				// field was rebuilt with, if that has gone on for a few fields.
				if (rate < 5.0 && (++g_steadyLost >= 3 || g_steadyRefs.empty()))
				{
					g_steadyRefs.clear();
					g_steadyLost = 0;
					if (used >= 0 && aff[used].ok)
						for (const SteadySample& s : samples)
							if (count[s.key] == 1)
							{
								double pc[3], W[3];
								CamPoint(aff[used].cam, s, pc);
								WorldPoint(aff[used], pc, W);
								g_steadyRefs[s.key] = SteadyRef{{W[0], W[1], W[2]}, field, 0, 0};
							}
				}
				std::lock_guard<std::mutex> lock(g_steadyMutex);
				std::fprintf(g_steadyFile, "F %u %.4f nofit used %d best %d known %d med %.4f rate %.1f\n", field, now, used >= 0 ? static_cast<int>(ring[used].serial) : -1,
					best >= 0 ? static_cast<int>(ring[best].serial) : -1, best >= 0 ? known[best] : 0, best >= 0 ? med[best] : -1.0, rate);
				return;
			}
			g_steadyLost = 0;
			// The real camera's eyes for this field's poses, and each static point's angle between as shown and as it should be.
			const Settings set = Current();
			EyeXf truth[2];
			BuildEyes(aff[best].cam, ring[best].yaw, g_scaledEyes, set, Full, truth);
			std::vector<double> err;
			for (const SteadySample& s : samples)
			{
				if (count[s.key] != 1)
					continue;
				double pcT[3], W[3];
				CamPoint(aff[best].cam, s, pcT);
				WorldPoint(aff[best], pcT, W);
				auto it = g_steadyRefs.find(s.key);
				if (it == g_steadyRefs.end())
				{
					g_steadyRefs[s.key] = SteadyRef{{W[0], W[1], W[2]}, field, 1, 0};
					continue;
				}
				SteadyRef& r = it->second;
				const double d = std::sqrt((W[0] - r.p[0]) * (W[0] - r.p[0]) + (W[1] - r.p[1]) * (W[1] - r.p[1]) + (W[2] - r.p[2]) * (W[2] - r.p[2]));
				if (d > 0.05)
				{
					r.bad++;
					continue;
				}
				r.good = static_cast<uint16_t>(std::min(60000, r.good + 1));
				if (r.bad > 2)
					continue;
				double pcU[3];
				CamPoint(g_cam, s, pcU); // as PrepareDraw reconstructed it
				double eU[3], eT[3];
				Eye(g_xf[0], pcU, eU);
				Eye(truth[0], pcT, eT);
				const double nu = std::sqrt(eU[0] * eU[0] + eU[1] * eU[1] + eU[2] * eU[2]), nt = std::sqrt(eT[0] * eT[0] + eT[1] * eT[1] + eT[2] * eT[2]);
				if (!(nu > 1e-6) || !(nt > 1e-6) || eT[2] <= 0.05)
					continue;
				const double c = (eU[0] * eT[0] + eU[1] * eT[1] + eU[2] * eT[2]) / (nu * nt);
				err.push_back(std::acos(std::clamp(c, -1.0, 1.0)) * 57.29578);
			}
			if (g_steadyRefs.size() > 20000) // forget what hasn't been seen lately
				for (auto it = g_steadyRefs.begin(); it != g_steadyRefs.end();)
					it = (field - it->second.field > 600) ? g_steadyRefs.erase(it) : std::next(it);
			double mean = 0, mx = 0, p95 = 0;
			if (!err.empty())
			{
				for (double e : err)
					mean += e, mx = std::max(mx, e);
				mean /= static_cast<double>(err.size());
				std::sort(err.begin(), err.end());
				p95 = err[std::min(err.size() - 1, static_cast<size_t>(0.95 * static_cast<double>(err.size())))];
			}
			std::lock_guard<std::mutex> lock(g_steadyMutex);
			std::fprintf(g_steadyFile, "F %u %.4f fit used %d best %d ordered %d known %d med_best %.4f med_used %.4f pts %zu err %.4f %.4f %.4f rate %.1f\n", field, now,
				used >= 0 ? static_cast<int>(ring[used].serial) : -1, static_cast<int>(ring[best].serial), g_fieldCam.ordered ? 1 : 0, known[best], med[best],
				used >= 0 ? med[used] : -1.0, err.size(), mean, p95, mx, rate);
		}
	}

	bool SteadyOn() { return g_steadyOn; }

	void SteadyLayer(uint32_t serial, bool fresh, double, const float orientation[4])
	{
		if (!g_steadyOn)
			return;
		std::lock_guard<std::mutex> lock(g_steadyMutex);
		std::fprintf(g_steadyFile, "L %.4f %u %d %.5f %.5f %.5f %.5f\n", SteadyNow(), serial, fresh ? 1 : 0, orientation[0], orientation[1], orientation[2],
			orientation[3]);
	}

	MenuQuad FieldMenuQuad()
	{
		// The plane the 2D rule projects a menu onto (PrepareDraw): hud_distance ahead of the head where the menu opened,
		// turned to its yaw, hud_fov tall and 4:3 (the game's 448 lines at the HUD's own fx, fy), here in OpenXR axes.
		const Settings set = Current();
		const double D = std::clamp<double>(set.hud_distance, 0.3, 10.0), ws = g_worldScale;
		const double h = 2.0 * D * std::tan(0.5 * std::clamp<double>(set.hud_fov, 10.0, 120.0) * 3.14159265358979 / 180.0);
		MenuQuad q;
		const double s = std::sin(g_menu.yaw), c = std::cos(g_menu.yaw);
		// g_menu.pos is in leveled game axes (x right, y down, z forward) in the eyes' scaled space; the plane's middle is D
		// ahead along (sin yaw, 0, cos yaw) there.
		q.pos[0] = static_cast<float>(ws * (g_menu.pos[0] + D * s));
		q.pos[1] = static_cast<float>(-ws * g_menu.pos[1]);
		q.pos[2] = static_cast<float>(-ws * (g_menu.pos[2] + D * c));
		q.yaw = static_cast<float>(-g_menu.yaw);
		q.height = static_cast<float>(ws * h);
		q.width = static_cast<float>(ws * h * 4.0 / 3.0);
		return q;
	}

	void PrepareDraw(DrawCtx& d)
	{
		g_note[0] = 0;
		g_fovDraw = false;
		Touch(d.frame_fbp << 5, d.frame_fbw, GSTextureCache::RenderTarget);
		if (!d.zbuf_zmsk)
			Touch(d.zbuf_zbp << 5, d.frame_fbw, GSTextureCache::DepthStencil);
		const EyeXf& xf = g_xf[g_eye];
		if (!xf.valid || !g_fieldStarted)
			return;
		// A menu on its own layer (round 15): the field as the game drew it, the same in both eyes.
		if (g_fieldMenuLayer)
		{
			g_stats.draws_flat++;
			LogDraw(d, "menu-layer");
			return;
		}
		// The scene: a display buffer, or a buffer as wide as the display (God Hand draws its frame at 0xE00 and copies
		// it to the display at 0). Narrower targets (shadow maps, small effect buffers) are the same in both eyes.
		if (!IsDisplay(d.frame_fbp, d.dispfb) && !(d.disp_fbw && d.frame_fbw >= d.disp_fbw))
		{
			g_stats.draws_flat++;
			LogDraw(d, "offscreen");
			return;
		}
		if (g_frameRect[2] <= g_frameRect[0]) // until a world draw gives it: the scene buffer's scissor (boot, title)
		{
			g_frameRect[0] = d.scax0;
			g_frameRect[1] = d.scay0;
			g_frameRect[2] = d.scax1 + 1;
			g_frameRect[3] = d.scay1 + 1;
		}
		const double pcx = d.ofx / 16.0 + 0.5 * (d.scax0 + d.scax1 + 1);
		const double pcy = d.ofy / 16.0 + 0.5 * (d.scay0 + d.scay1 + 1);
		const double hw = 0.5 * (d.scax1 - d.scax0 + 1), hh = 0.5 * (d.scay1 - d.scay0 + 1);
		const bool triangles = d.prim_class == GS_TRIANGLE_CLASS;
		// The game's camera for world draws. 2D (HUD, menus, screens drawn before any camera) gets a camera of its own,
		// hud_fov tall, so the HUD keeps its size whatever fov the game camera has (it's wide in VR).
		const Settings set = Current();
		Camera cam = g_cam;
		const bool full = g_mode.load(std::memory_order_relaxed) == Full;
		if (!cam.valid || (full && !(triangles && d.tme && !d.fst)))
		{
			cam.cx = pcx;
			cam.cy = pcy;
			cam.fy = hh / std::tan(0.5 * std::clamp<double>(set.hud_fov, 10.0, 120.0) * 3.14159265358979 / 180.0);
			cam.fx = cam.fy * (hw / hh) / (4.0 / 3.0);
		}
		std::vector<uint8_t> bad;
		bool anyBad = false;
		const int mode = g_mode.load(std::memory_order_relaxed);
		// Perspective-textured triangles. Q = 1 on every vertex is a picture drawn with STQ, not perspective: a billboard
		// (its depth from Z, through this field's world draws' Z against Q) or, with no world drawn yet, 2D (the boot
		// logos and the title are drawn this way). The identity gate keeps the game's draws exactly as they are.
		bool stq = triangles && d.tme && !d.fst, unitQ = false;
		double za = 0, zb = 0;
		if (stq)
		{
			unitQ = true;
			for (uint32_t i = 0; i < d.nverts && unitQ; i++)
				unitQ = d.verts[i].RGBAQ.Q == 1.0f;
			// A billboard is an effect: no depth writes, and a depth from its Z between 0.2 and 400 m. The HUD (also Q = 1)
			// writes depth.
			if (unitQ && (mode == Identity || !d.zbuf_zmsk || !ZFit(za, zb)))
				stq = false;
			// Every vertex needs a depth in range, except clipped ones: a blob shadow close to the camera comes with
			// vertices the game's clipper left at Z near 0 (the far plane) and X, Y around -1800. Those are dropped with
			// their triangles; the rest of the draw is still a billboard. Left as 2D, it stayed at the game's screen spot
			// in both eyes (the teal and gold patch under Gene). A draw that's all far (Z 0: menus, fades) stays 2D.
			double w0 = 1e30, w1 = -1e30;
			uint32_t inRange = 0;
			for (uint32_t i = 0; i < d.nverts && stq && unitQ; i++)
			{
				const double w = zb / (d.verts[i].XYZ.Z - za);
				w0 = std::min(w0, w);
				w1 = std::max(w1, w);
				if (BillboardVertex(d, i, za, zb))
					inRange++;
				else if (w > 0.0 && w <= 0.2)
					stq = false; // nearer than any billboard: not one
			}
			if (unitQ && stq && inRange < 3)
				stq = false;
			if (unitQ && (g_drawLog || !Watch().empty()))
			{
				double fa = 0, fb = 0;
				const bool now = ZFitNow(fa, fb);
				std::snprintf(g_note, sizeof(g_note), " | fit %s n %.0f a %.1f b %.1f used a %.1f b %.1f w %.2f..%.2f", now ? "now" : "prev", g_zn, fa, fb, za, zb, w0, w1);
			}
		}
		if (full) // the game camera for what gets re-projected, the HUD's own for the rest
		{
			const Camera hud = cam.valid ? cam : Camera{};
			if (stq)
				cam = g_cam;
			else if (cam.fx == g_cam.fx && cam.fy == g_cam.fy && g_cam.valid)
			{
				cam.cx = pcx;
				cam.cy = pcy;
				cam.fy = hh / std::tan(0.5 * std::clamp<double>(set.hud_fov, 10.0, 120.0) * 3.14159265358979 / 180.0);
				cam.fx = cam.fy * (hw / hh) / (4.0 / 3.0);
			}
			(void)hud;
		}
		if (stq)
		{
			LogDraw(d, unitQ ? "billboard" : "world");
			if (!g_cam.valid)
				return;
			g_fovDraw = !g_fieldCinema;
			g_stats.draws_world++;
			if (!unitQ)
			{
				SteadyCollect(d);
				g_passWorld++;
				g_lastProj = Proj{true, pcx, pcy, hw, hh};
				g_fovProj.valid = true;
				g_fovProj.pcx = pcx - d.ofx / 16.0; // frame pixels: the scissor's middle
				g_fovProj.pcy = pcy - d.ofy / 16.0;
				g_fovProj.hw = hw;
				g_fovProj.hh = hh;
				g_frameRect[0] = d.scax0;
				g_frameRect[1] = d.scay0;
				g_frameRect[2] = d.scax1 + 1;
				g_frameRect[3] = d.scay1 + 1;
				for (uint32_t i = 0; i < d.nverts; i++) // both eyes: the original vertices, before the re-projection
				{
					const double q = d.verts[i].RGBAQ.Q, z = d.verts[i].XYZ.Z;
					// Only vertices in front of the camera with a real depth: clipped sky and ground triangles carry
					// negative Q and Z near 2^24, which pull a least-squares fit far off.
					if (!(q > 1e-4) || !(z > 0.0) || z >= 16776000.0)
						continue;
					g_zn += 1;
					g_zq += q;
					g_zz += z;
					g_zqq += q * q;
					g_zqz += q * z;
				}
			}
			bad.assign(d.nverts, 0);
			for (uint32_t i = 0; i < d.nverts; i++)
			{
				GSVertex& v = d.verts[i];
				const float q = unitQ ? static_cast<float>((v.XYZ.Z - za) / zb) : v.RGBAQ.Q;
				if (!(q > 0.0f) || !std::isfinite(q) || (unitQ && !BillboardVertex(d, i, za, zb)))
				{
					bad[i] = 1;
					anyBad = true;
					continue;
				}
				const double w = 1.0 / q;
				const double pc[3] = {(v.XYZ.X / 16.0 - cam.cx) * w / cam.fx, (v.XYZ.Y / 16.0 - cam.cy) * w / cam.fy, w};
				double pe[3], X, Y;
				if (g_fieldCinema)
				{
					// The cinema: the game's own view and projection from an eye half the IPD to the side, in the GS
					// frame as flat (the eye thread puts that frame on the screen). The picture moves the eye's
					// offset along the screen too, so far things sit far behind it rather than on it.
					static const EyeXf game = []() {
						EyeXf g;
						g.valid = true;
						return g;
					}();
					const double half = (g_eye == 0 ? -0.5 : 0.5) * EyeIpd();
					const double pcs[3] = {pc[0] - half, pc[1], pc[2]};
					Eye(game, pcs, pe);
					if (!Project(game, pcx, pcy, hw, hh, pe, X, Y))
					{
						bad[i] = 1;
						anyBad = true;
						continue;
					}
					X += half / (Cinema().width / (2.0 * hw)); // metres along the screen -> GS pixels
				}
				else
				{
					Eye(xf, pc, pe);
					if (!Project(xf, pcx, pcy, hw, hh, pe, X, Y))
					{
						bad[i] = 1;
						anyBad = true;
						continue;
					}
				}
				const double q2 = 1.0 / pe[2];
				const double r = q2 / q;
				const double rt = q2 / v.RGBAQ.Q; // texture coordinates: against the Q they were drawn with
				v.XYZ.X = static_cast<u16>(std::lround(X * 16.0));
				v.XYZ.Y = static_cast<u16>(std::lround(Y * 16.0));
				v.ST.S = static_cast<float>(v.ST.S * rt);
				v.ST.T = static_cast<float>(v.ST.T * rt);
				v.RGBAQ.Q = static_cast<float>(q2);
				v.XYZ.Z = static_cast<u32>(std::clamp(unitQ ? std::llround(za + zb * q2) : std::llround(v.XYZ.Z * (q2 / q)), 0ll, 0xFFFFFFll));
			}
		}
		else
		{
			// 2D. Full-screen passes and anything reading a picture stay as they are.
			bool fullScreen = false;
			{
				int x0 = 0xFFFF, x1 = 0, y0 = 0xFFFF, y1 = 0;
				for (uint32_t i = 0; i < d.nverts; i++)
				{
					x0 = std::min<int>(x0, d.verts[i].XYZ.X);
					x1 = std::max<int>(x1, d.verts[i].XYZ.X);
					y0 = std::min<int>(y0, d.verts[i].XYZ.Y);
					y1 = std::max<int>(y1, d.verts[i].XYZ.Y);
				}
				fullScreen = (x1 - x0) / 16.0 >= 2.0 * hw * 0.95 && (y1 - y0) / 16.0 >= 2.0 * hh * 0.95;
			}
			if (d.tme && ReadsPicture(d.tex_tbp) && (fullScreen || mode == Identity || !ReadsNarrowPage(d.tex_tbp)))
			{
				g_stats.draws_flat++;
				LogDraw(d, "reads-picture");
				g_fovDraw = !g_fieldCinema;
				return;
			}
			if (!d.tme)
			{
				if (fullScreen)
				{
					g_stats.draws_flat++;
					LogDraw(d, "full-screen");
					g_fovDraw = !g_fieldCinema;
					// A target's clear (its first draw this pass, no blending, alpha 0): opaque black in the eyes. On the PS2
					// the world or a full-screen picture covers every pixel after it; in an eye it doesn't (outside the
					// game camera's view, round a menu on the HUD plane, round the cinema screen), and those pixels
					// showed the clear's colour: the fog teal in the stages. Black, alpha 0x80, is what the eye shows
					// there. The game's own fades blend (or come later in the pass) and are left alone.
					bool clear = mode != Identity && !d.abe && FirstDrawInto(d.frame_fbp);
					for (uint32_t i = 0; i < d.nverts && clear; i++)
						clear = d.verts[i].RGBAQ.A == 0;
					if (clear)
						for (uint32_t i = 0; i < d.nverts; i++)
							d.verts[i].RGBAQ.U32[0] = 0x80000000u;
					return;
				}
			}
			g_stats.draws_hud++;
			LogDraw(d, "hud");
			if (g_fieldCinema) // the cutscene's 2D (letterbox, subtitles) stays where the game drew it: on the screen
				return;
			const double D = std::clamp<double>(set.hud_distance, 0.3, 10.0);
			// PS2X_VR_STEADY: how far a menu's sprites drawn this way are from the plane they stand for. The GS draws a
			// sprite as the axis-aligned box between its two projected corners; the plane's real corners are elsewhere as
			// soon as the plane isn't square to the eye. The angle at the worst corner, per sprite.
			if (g_steadyOn && g_fieldMenu && g_eye == 0 && d.prim_class == GS_SPRITE_CLASS && !xf.game_projection)
			{
				const double mx = 0.5 * (xf.tr + xf.tl), my = -0.5 * (xf.tu + xf.td);
				const auto dir = [&](double sx, double sy, double out[3]) {
					double ph[3] = {(sx - cam.cx) * D / cam.fx, (sy - cam.cy) * D / cam.fy, D};
					const double s = std::sin(g_menu.yaw), c = std::cos(g_menu.yaw);
					const double x = ph[0] * c + ph[2] * s, z = -ph[0] * s + ph[2] * c;
					ph[0] = x + g_menu.pos[0];
					ph[1] += g_menu.pos[1];
					ph[2] = z + g_menu.pos[2];
					double pc[3];
					for (int k = 0; k < 3; k++)
						pc[k] = xf.level[k * 3 + 0] * ph[0] + xf.level[k * 3 + 1] * ph[1] + xf.level[k * 3 + 2] * ph[2];
					Eye(xf, pc, out);
				};
				for (uint32_t i = 0; i + 1 < d.nindices; i += 2)
				{
					const GSVertex& a = d.verts[d.indices[i]];
					const GSVertex& b = d.verts[d.indices[i + 1]];
					const double ax = a.XYZ.X / 16.0, ay = a.XYZ.Y / 16.0, bx = b.XYZ.X / 16.0, by = b.XYZ.Y / 16.0;
					double pa[3], pb[3];
					dir(ax, ay, pa);
					dir(bx, by, pb);
					if (!(pa[2] > 0.05) || !(pb[2] > 0.05))
						continue;
					// The drawn box: x from one projected corner, y from the other, as tangents of the eye's picture.
					const double ua = pa[0] / pa[2], va = pa[1] / pa[2], ub = pb[0] / pb[2], vb = pb[1] / pb[2];
					const double corners[4][2] = {{ax, ay}, {bx, ay}, {ax, by}, {bx, by}};
					const double drawn[4][2] = {{ua, va}, {ub, va}, {ua, vb}, {ub, vb}};
					double worst = 0;
					for (int k = 0; k < 4; k++)
					{
						double p[3];
						dir(corners[k][0], corners[k][1], p);
						if (!(p[2] > 0.05))
							continue;
						const double t[3] = {p[0] / p[2], p[1] / p[2], 1.0}, q[3] = {drawn[k][0], drawn[k][1], 1.0};
						const double c = (t[0] * q[0] + t[1] * q[1] + 1.0) / (std::sqrt(t[0] * t[0] + t[1] * t[1] + 1.0) * std::sqrt(q[0] * q[0] + q[1] * q[1] + 1.0));
						worst = std::max(worst, std::acos(std::clamp(c, -1.0, 1.0)) * 57.29578);
					}
					g_menuWarp.n++;
					g_menuWarp.sum += worst;
					g_menuWarp.max = std::max(g_menuWarp.max, worst);
				}
				(void)mx;
				(void)my;
			}
			bad.assign(d.nverts, 0);
			for (uint32_t i = 0; i < d.nverts; i++)
			{
				GSVertex& v = d.verts[i];
				// On a plane D ahead in the leveled frame (upright in front of the head, not tilted with the camera). A
				// full-screen menu's plane is turned to its anchor's yaw, D ahead of the head as it opened.
				double ph[3] = {(v.XYZ.X / 16.0 - cam.cx) * D / cam.fx, (v.XYZ.Y / 16.0 - cam.cy) * D / cam.fy, D};
				if (g_fieldMenu)
				{
					const double s = std::sin(g_menu.yaw), c = std::cos(g_menu.yaw);
					const double x = ph[0] * c + ph[2] * s, z = -ph[0] * s + ph[2] * c;
					ph[0] = x + g_menu.pos[0];
					ph[1] += g_menu.pos[1];
					ph[2] = z + g_menu.pos[2];
				}
				double pc[3];
				for (int k = 0; k < 3; k++)
					pc[k] = xf.level[k * 3 + 0] * ph[0] + xf.level[k * 3 + 1] * ph[1] + xf.level[k * 3 + 2] * ph[2];
				double pe[3], X, Y;
				Eye(xf, pc, pe);
				const Camera saved = g_cam;
				g_cam = cam; // game projection modes use these
				const bool ok = Project(xf, pcx, pcy, hw, hh, pe, X, Y);
				g_cam = saved;
				if (!ok)
				{
					bad[i] = 1;
					anyBad = true;
					continue;
				}
				v.XYZ.X = static_cast<u16>(std::lround(X * 16.0));
				v.XYZ.Y = static_cast<u16>(std::lround(Y * 16.0));
			}
		}
		if (anyBad)
		{
			const uint32_t per = triangles ? 3u : (d.prim_class == GS_SPRITE_CLASS || d.prim_class == GS_LINE_CLASS) ? 2u : 1u;
			for (uint32_t i = 0; i + per <= d.nindices; i += per)
			{
				bool drop = false;
				for (uint32_t k = 0; k < per; k++)
					drop |= d.indices[i + k] < d.nverts && bad[d.indices[i + k]];
				if (drop)
				{
					for (uint32_t k = 1; k < per; k++)
						d.indices[i + k] = d.indices[i];
					g_stats.tris_dropped++;
				}
			}
		}
	}

	void FieldEnd()
	{
		{
			std::lock_guard<std::mutex> lock(g_statsMutex);
			g_stats.fields++;
		}
		if (!On() || !g_gs_renderer || g_replaying)
			return;
		if (!g_fieldStarted)
			return; // no GIF data this field: the eyes keep their pictures
		const auto t0 = std::chrono::steady_clock::now();
		const vk::Timed timed(vk::T::FieldEnd);
		g_gs_renderer->Flush(GSState::VSYNC);
		{
			std::lock_guard<std::mutex> lock(g_inputMutex);
			std::lock_guard<std::mutex> slock(g_statsMutex);
			if (g_cameraSerial != g_fieldCamera)
				g_stats.camera_mid_field++;
			if (g_ordered.serial != g_fieldOrdered)
				g_stats.camera_mid_field_in_order++;
		}
		SteadyField();
		if (g_drawLog && g_snapSerial == g_serial.load(std::memory_order_relaxed) && g_snapIndex)
		{
			std::fprintf(stderr, "[vr-snap] field %u #%03u: the field's end\n", g_snapSerial, g_snapIndex);
			SnapTarget(0xE00, 8, "scene");
			SnapTarget(0, 8, "disp");
			g_snapIndex = 0;
		}
		const bool endOk = g_gs_renderer->KamiteSaveState(g_end);
		uint32_t leftWorldField = 0;
		const std::vector<Touched> touchedL = g_touched;
		if (g_startOk && endOk && !g_stream.empty())
		{
			g_swapped.clear();
			for (const Touched& t : touchedL)
			{
				if (SwapOn())
					SwapToRight(t);
				else
				{
					Store(0, t);
					Restore(1, t);
				}
			}
			g_gs_renderer->KamiteLoadState(g_start);
			g_zNext = ZFitNow(g_zNextA, g_zNextB); // the left pass's whole field: the next field's fallback
			ZReset();
			leftWorldField = g_passWorld;
			PassReset();
			g_eye = 1;
			g_replaying = true;
			const uint32_t qwc = static_cast<uint32_t>(g_stream.size() / 16u);
			GSgifTransfer(g_stream.data(), qwc);
			g_gs_renderer->Flush(GSState::VSYNC);
			g_replaying = false;
			g_eye = 0;
			if (SwapOn())
			{
				for (const Touched& t : g_touched)
				{
					bool was = false;
					for (const Touched& w : g_swapped)
						was |= w.bp == t.bp && w.type == t.type;
					SwapToLeft(t, was);
				}
				// Swapped after the left pass but not drawn by the right one: the left picture back all the same.
				for (const Touched& w : g_swapped)
				{
					bool drawn = false;
					for (const Touched& t : g_touched)
						drawn |= w.bp == t.bp && w.type == t.type;
					if (!drawn)
						SwapToLeft(w, true);
				}
				g_swapped.clear();
			}
			else
				for (const Touched& t : g_touched)
				{
					Store(1, t);
					Restore(0, t);
				}
			g_gs_renderer->KamiteLoadState(g_end);
			g_serial.fetch_add(1, std::memory_order_relaxed);
			std::lock_guard<std::mutex> lock(g_statsMutex);
			g_stats.replayed++;
		}
		else
		{
			std::lock_guard<std::mutex> lock(g_statsMutex);
			g_stats.skipped++;
			g_whyStart |= g_startOk ? 0u : g_start.why;
			g_whyEnd |= endOk ? 0u : g_end.why;
		}
		// Once every 300 fields: where this field drew and what the display shows (the log's stereo line).
		if (++g_diagFields % 300u == 0)
		{
			std::string s;
			char buf[96];
			for (const Touched& t : g_touched)
			{
				std::snprintf(buf, sizeof(buf), " %s%x/%u", t.type == GSTextureCache::DepthStencil ? "z" : "", t.bp, t.bw);
				s += buf;
			}
			std::fprintf(stderr, "[pcsx2-gs] stereo diag: targets%s; display seen %x %x %x %x; skip start %x end %x\n", s.c_str(),
				g_dispSeen[0], g_dispSeen[1], g_dispSeen[2], g_dispSeen[3], g_whyStart, g_whyEnd);
			if (const uint64_t made = g_downscaleFilled.load(std::memory_order_relaxed))
				std::fprintf(stderr, "[pcsx2-gs] stereo downscale reuse: copies made %llu, reused %llu\n", (unsigned long long)made,
					(unsigned long long)g_downscaleReused.load(std::memory_order_relaxed));
			g_whyStart = g_whyEnd = 0;
		}
		// The eye pictures: each eye's copy of the buffer the display shows now.
		const GSPrivRegSet* regs = reinterpret_cast<const GSPrivRegSet*>(g_gs_renderer->GetRegsMem());
		const uint32_t disp = regs->PMODE.EN2 ? regs->DISP[1].DISPFB.FBP : regs->DISP[0].DISPFB.FBP;
		if (SwapOn())
		{
			// The target holds the left eye's picture, the parked texture the right one's.
			const uint32_t dbw = regs->PMODE.EN2 ? regs->DISP[1].DISPFB.FBW : regs->DISP[0].DISPFB.FBW;
			GSTextureCache::Target* target = TargetOf({disp << 5, dbw, GSTextureCache::RenderTarget});
			auto it = g_parked.find(Key(disp << 5, GSTextureCache::RenderTarget));
			const bool both = target && target->m_texture && it != g_parked.end() && it->second && SameShape(target->m_texture, it->second);
			g_eyeTex[0] = both ? target->m_texture : nullptr;
			g_eyeTex[1] = both ? it->second : nullptr;
		}
		else
			for (int e = 0; e < 2; e++)
			{
				auto it = g_store[e].find(Key(disp << 5, GSTextureCache::RenderTarget));
				g_eyeTex[e] = it != g_store[e].end() ? it->second : nullptr;
			}
		g_lastFieldWorld = leftWorldField;
		DumpEyes();
		g_drawLog = false;
		bool watchPrint = false;
		for (int i = 0; i < 32; i++)
			if ((g_watchHit >> i) & 1u && g_watchPrinted[i] < static_cast<uint32_t>(EnvFloat("PS2X_VR_WATCH_MAX", 20.0f)))
			{
				g_watchPrinted[i]++;
				watchPrint = true;
			}
		if (watchPrint)
		{
			for (int k = 1; k >= 0; k--)
				if (!g_prevLog[k].empty())
				{
					std::fprintf(stderr, "[vr-watch] field %u-%d begin\n", g_serial.load(std::memory_order_relaxed), k + 1);
					std::fputs(g_prevLog[k].c_str(), stderr);
				}
			g_prevLog[0].clear();
			g_prevLog[1].clear();
			std::fprintf(stderr, "[vr-watch] field %u begin\n", g_serial.load(std::memory_order_relaxed));
			std::fputs(g_fieldLog.c_str(), stderr);
			std::fprintf(stderr, "[vr-watch] field %u end\n", g_serial.load(std::memory_order_relaxed));
		}
		else
		{
			g_prevLog[1].swap(g_prevLog[0]);
			g_prevLog[0].swap(g_fieldLog);
		}
		g_fieldLog.clear();
		g_watchHit = 0;
		// The headset: this field's eye pictures into the swapchains, with the poses they were drawn for.
		if (g_eyeTex[0] && g_eyeTex[1] && g_frameRect[2] > g_frameRect[0] && g_frameRect[3] > g_frameRect[1])
		{
			const float scale = g_gs_renderer->GetUpscaleMultiplier();
			const int src[4] = {static_cast<int>(g_frameRect[0] * scale), static_cast<int>(g_frameRect[1] * scale),
				std::min(static_cast<int>(g_frameRect[2] * scale), g_eyeTex[0]->GetWidth()),
				std::min(static_cast<int>(g_frameRect[3] * scale), g_eyeTex[0]->GetHeight())};
			xr::SubmitEyes(g_eyeTex, src, g_used, g_fieldScene, g_serial.load(std::memory_order_relaxed));
		}
		g_stream.clear();
		g_touched.clear();
		g_fieldStarted = false;
		if (g_zNext)
		{
			g_zPrev = true;
			g_zPrevA = g_zNextA;
			g_zPrevB = g_zNextB;
			g_zNext = false;
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		std::lock_guard<std::mutex> lock(g_statsMutex);
		g_stats.replay_ms += ms;
	}

	void Drop()
	{
		g_stream.clear();
		g_touched.clear();
		g_fieldStarted = false;
		g_replaying = false;
		g_eye = 0;
		g_eyeTex[0] = g_eyeTex[1] = nullptr;
		for (auto& store : g_store)
		{
			for (auto& kv : store)
				if (kv.second && g_gs_device)
					g_gs_device->Recycle(kv.second);
			store.clear();
		}
		for (auto& kv : g_parked)
			if (kv.second && g_gs_device)
				g_gs_device->Recycle(kv.second);
		g_parked.clear();
		g_swapped.clear();
	}

	GSTexture* EyeTexture(int eye) { return (eye == 0 || eye == 1) ? g_eyeTex[eye] : nullptr; }
	uint32_t EyeSerial() { return g_serial.load(std::memory_order_relaxed); }
	int DrawingEye() { return g_eye; }

	namespace
	{
		// The wear bench (PS2X_VR_WEAR_BENCH, a diag.env setting): the lever it has on now, -1 before it starts.
		std::atomic<int> g_benchLever{-1};
		struct BenchLeverDef
		{
			const char* name;
			int level;
			bool gaze;
		};
		// Off, round 13's fixed map, and the map that follows the gaze at both falloffs.
		const BenchLeverDef kBenchLevers[] = {{"off", 0, false}, {"fixed level 2", 2, false}, {"gaze level 2", 2, true}, {"gaze level 3", 3, true}};
		constexpr int kBenchLeverCount = 4;
	}

	// PS2X_VR_DOWNSCALE_REUSE: 0 off (the default), 1 on, "right" in the right eye's pass only (with
	// PS2X_VR_STEREO=identity the left eye is then the exact reference picture).
	bool DownscaleReuse()
	{
		static const int mode = [] {
			const char* v = std::getenv("PS2X_VR_DOWNSCALE_REUSE");
			return !v ? 0 : v[0] == '1' ? 1 : v[0] == 'r' ? 2 : 0;
		}();
		return mode == 1 || (mode == 2 && g_eye == 1);
	}

	void NoteDownscaleReuse(bool reused)
	{
		(reused ? g_downscaleReused : g_downscaleFilled).fetch_add(1, std::memory_order_relaxed);
	}

	int Foveation()
	{
		static const int level = []() {
			const char* v = std::getenv("PS2X_VR_FOVEATION");
			if (!v || !*v)
				return 2; // the default (round 13's image check: level 3 coarsened the fighters' legs)
			return std::clamp(std::atoi(v), 0, 3);
		}();
		const int b = g_benchLever.load(std::memory_order_relaxed);
		return b >= 0 && level > 0 ? kBenchLevers[b].level : level;
	}

	int BenchSeconds()
	{
		static const int secs = []() {
			const char* v = std::getenv("PS2X_VR_WEAR_BENCH");
			if (!v || !*v || std::atoi(v) <= 0)
				return 0;
			return std::clamp(static_cast<int>(EnvFloat("PS2X_VR_WEAR_BENCH_SECONDS", 15.0f)), 5, 120);
		}();
		return secs;
	}

	void BenchNext()
	{
		if (!BenchSeconds() || Foveation() <= 0 && g_benchLever.load() < 0)
			return;
		const int next = (g_benchLever.load() + 1) % kBenchLeverCount;
		g_benchLever.store(next);
		std::fprintf(stderr, "[vr-bench] segment of %d s from now: foveation %s (level %d, gaze %s)\n", BenchSeconds(), kBenchLevers[next].name,
			kBenchLevers[next].level, kBenchLevers[next].gaze ? "on" : "off");
	}

	const char* BenchLeverName()
	{
		const int b = g_benchLever.load(std::memory_order_relaxed);
		return b >= 0 ? kBenchLevers[b].name : "";
	}

	bool FoveateDraw()
	{
		// PS2X_VR_FOVEATION_EYES=left or right (tests): one eye only, so the other is the check picture (with
		// PS2X_VR_STEREO=identity both eyes draw the same view).
		static const int eyes = []() {
			const char* v = std::getenv("PS2X_VR_FOVEATION_EYES");
			return (v && v[0] == 'l') ? 1 : (v && v[0] == 'r') ? 2 : 3;
		}();
		return g_fovDraw && (eyes & (1 << g_eye)) != 0;
	}

	bool GazeFoveation()
	{
		static const bool on = []() {
			const char* v = std::getenv("PS2X_VR_GAZE_FOVEATION");
			return !(v && *v && std::atoi(v) <= 0);
		}();
		const int b = g_benchLever.load(std::memory_order_relaxed);
		return b >= 0 ? on && kBenchLevers[b].gaze : on;
	}

	bool FoveaFrame(int eye, Fovea& f)
	{
		// The eye's tangents as the layer shows the picture (identity mode stretches the game's own picture over them).
		const EyePose& p = g_used[eye & 1];
		if (g_mode.load(std::memory_order_relaxed) == Off || !g_fovProj.valid || !(g_fovProj.hw > 0) || !(g_fovProj.hh > 0) ||
			!(p.tan_right > p.tan_left) || !(p.tan_up > p.tan_down))
			return false;
		f.tan[0] = p.tan_left;
		f.tan[1] = p.tan_right;
		f.tan[2] = p.tan_up;
		f.tan[3] = p.tan_down;
		f.proj[0] = static_cast<float>(g_fovProj.pcx);
		f.proj[1] = static_cast<float>(g_fovProj.pcy);
		f.proj[2] = static_cast<float>(g_fovProj.hw);
		f.proj[3] = static_cast<float>(g_fovProj.hh);
		f.cx = g_foveaC[eye & 1][0];
		f.cy = g_foveaC[eye & 1][1];
		f.inner = g_foveaShape[0];
		f.ramp = g_foveaShape[1];
		f.gmax = g_foveaShape[2];
		f.state = g_foveaState;
		return true;
	}

	bool LogFieldNow() { return g_drawLog && g_eye == 0; }

	Stats GetStats()
	{
		std::lock_guard<std::mutex> lock(g_statsMutex);
		return g_stats;
	}
}
