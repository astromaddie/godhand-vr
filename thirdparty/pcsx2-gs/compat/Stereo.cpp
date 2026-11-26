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
		EyePose g_eyes[2] = {};
		bool g_eyesSet = false;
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

		// The pause menu (Full mode). A pause field draws no world: it blurs the last picture into the scene buffer and
		// draws the menu as one full-frame 2D picture, which goes on the HUD plane. On the PS2 the menu covers the
		// screen; in an eye the rest is whatever the scene buffer holds (the fog teal). So in such a field, right before
		// its first 2D draw into the scene, each eye's last world picture goes into the scene buffer, dimmed: the menu
		// panel floats in front of the frozen stereo world.
		GSTexture* g_lastWorld[2] = {};
		uint32_t g_passWorld = 0;   // perspective world draws in this eye's pass so far
		bool g_passBlur = false;     // this pass drew a full-frame 2D picture into the scene with no world before it
		bool g_passBackdrop = false; // the frozen world went in already this pass
		void PassReset()
		{
			g_passWorld = 0;
			g_passBlur = false;
			g_passBackdrop = false;
		}
		// A buffer this field drew into, other than the scene itself (the blur's).
		bool DrawnBuffer(uint32_t tbp, uint32_t scene)
		{
			if (tbp == scene)
				return false;
			for (const Touched& t : g_touched)
				if (t.bp == tbp && t.type == GSTextureCache::RenderTarget)
					return true;
			return false;
		}
		// Off unless PS2X_VR_PAUSE_WORLD=1: not working yet (the pause menu still showed teal round it, 2026-11-26).
		bool PauseWorldOn()
		{
			static const bool on = EnvFloat("PS2X_VR_PAUSE_WORLD", 0.0f) != 0.0f;
			return on;
		}
		void FrozenWorld(const DrawCtx& d)
		{
			GSTexture* src = g_lastWorld[g_eye];
			if (!src || !g_texture_cache)
				return;
			GSTextureCache::Target* target = g_texture_cache->GetExactTarget(d.frame_fbp << 5, d.frame_fbw, GSTextureCache::RenderTarget, (d.frame_fbp << 5) + 1);
			GSTexture* live = target ? target->m_texture : nullptr;
			if (!live || live->IsDepthStencil())
				return;
			static const float dim = std::clamp(EnvFloat("PS2X_VR_PAUSE_DIM", 0.45f), 0.0f, 1.0f);
			const float params[4] = {dim, 1.0f, 0.8f, 1.0f}; // brightness, contrast, saturation, gamma (shadeboost.glsl)
			g_gs_device->KamiteShadeBoost(src, live, params);
			g_passBackdrop = true;
		}
		void KeepWorld()
		{
			for (int e = 0; e < 2; e++)
			{
				GSTexture* eye = g_eyeTex[e];
				if (!eye || eye->IsDepthStencil())
					continue;
				GSTexture*& copy = g_lastWorld[e];
				if (copy && (copy->GetSize() != eye->GetSize() || copy->GetFormat() != eye->GetFormat()))
				{
					g_gs_device->Recycle(copy);
					copy = nullptr;
				}
				if (!copy)
					copy = g_gs_device->CreateRenderTarget(eye->GetWidth(), eye->GetHeight(), eye->GetFormat(), false, false);
				if (copy)
					g_gs_device->CopyRect(eye, copy, GSVector4i(0, 0, eye->GetWidth(), eye->GetHeight()), 0, 0);
			}
		}

		Settings Current()
		{
			std::lock_guard<std::mutex> lock(g_inputMutex);
			return g_settings;
		}
		float Ipd() { static const float d = std::clamp(EnvFloat("PS2X_VR_IPD", 0.064f), 0.0f, 0.1f); return d; }
		Vec3 RotY(Vec3 v, double a) { return {v.x * std::cos(a) + v.z * std::sin(a), v.y, -v.x * std::sin(a) + v.z * std::cos(a)}; }

		uint64_t Key(uint32_t bp, int type) { return (static_cast<uint64_t>(type) << 32) | bp; }

		Camera CameraFromMatrix(const float* m)
		{
			Camera c;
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

		// The eyes for the field about to be drawn.
		void PrepareEyes()
		{
			float m[16];
			bool cameraSet;
			EyePose eyes[2];
			bool eyesSet;
			double steerYaw;
			const Settings set = Current();
			{
				std::lock_guard<std::mutex> lock(g_inputMutex);
				std::memcpy(m, g_cameraM, sizeof(m));
				cameraSet = g_cameraSet;
				eyes[0] = g_eyes[0];
				eyes[1] = g_eyes[1];
				eyesSet = g_eyesSet;
				steerYaw = g_steerYaw;
				g_fieldCamera = g_cameraSerial;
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
					eyes[e] = EyePose{{0, 0, 0, 1}, {(e == 0 ? -0.5f : 0.5f) * Ipd(), 0, 0}, -t, t, t, -t};
				}
			}
			g_used[0] = eyes[0];
			g_used[1] = eyes[1];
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
			}
			for (int e = 0; e < 2; e++)
			{
				EyeXf& xf = g_xf[e];
				xf = EyeXf{};
				xf.valid = true; // 2D draws work without a camera; world draws check g_cam
				if (mode == Identity)
					continue;
				// Leveled frame (camera coords, columns): full mode only. World up is +y.
				double B[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
				if (mode == Full && g_cam.valid)
				{
					// The base frame, in world: the camera's own (level_pitch off) or leveled onto world up (on), turned
					// back by the steering camera.cpp applied so the head's turn isn't counted twice. Then into camera
					// coordinates.
					Vec3 wr = g_cam.right, wd = g_cam.down, wf = g_cam.fwd;
					if (set.level_pitch)
					{
						wd = Vec3{0, -1, 0};
						wf = Unit(Vec3{g_cam.fwd.x, 0, g_cam.fwd.z});
						if (Dot(wf, wf) < 0.5)
							wf = Unit(Vec3{-g_cam.down.x, 0, -g_cam.down.z}); // looking straight down: the top of the picture
						wr = Cross(wd, wf);
						// keep the camera's handedness: right should agree with the camera's right
						if (Dot(wr, g_cam.right) < 0)
							wr = wr * -1.0;
					}
					wr = RotY(wr, -steerYaw);
					wd = RotY(wd, -steerYaw);
					wf = RotY(wf, -steerYaw);
					const auto toCam = [](Vec3 w) { return Vec3{Dot(w, g_cam.right), Dot(w, g_cam.down), Dot(w, g_cam.fwd)}; };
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

		// PS2X_VR_DUMP=<dir>: both eye pictures every PS2X_VR_DUMP_EVERY replayed fields (default 300) as BMP.
		void DumpEyes()
		{
			static const char* dir = std::getenv("PS2X_VR_DUMP");
			static const uint32_t every = static_cast<uint32_t>(std::max(1.0f, EnvFloat("PS2X_VR_DUMP_EVERY", 300.0f)));
			if (!dir || !*dir)
				return;
			const uint32_t serial = g_serial.load(std::memory_order_relaxed);
			if (serial == 0 || serial % every != 0)
				return;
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

	void SetEyes(const EyePose eyes[2])
	{
		std::lock_guard<std::mutex> lock(g_inputMutex);
		g_eyes[0] = eyes[0];
		g_eyes[1] = eyes[1];
		g_eyesSet = true;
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

	void SetCamera(const float m[16], float steer_yaw, float steer_pitch)
	{
		std::lock_guard<std::mutex> lock(g_inputMutex);
		std::memcpy(g_cameraM, m, sizeof(g_cameraM));
		g_cameraSet = true;
		g_cameraSerial++;
		g_steerYaw = steer_yaw;
		g_steerPitch = steer_pitch;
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
			g_fieldStarted = true;
			g_startOk = g_gs_renderer->KamiteSaveState(g_start);
			g_eye = 0;
			ZReset();
			PassReset();
			PrepareEyes();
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
			char line[640];
			std::snprintf(line, sizeof(line), "[vr-draw] eye %d %s: prim %d tme %d fst %d fb %x/%u psm %x z %x%s tex %x n %u box %.1f..%.1f x %.1f..%.1f q %g..%g z %u..%u abe %d "
								 "rgba %02x%02x%02x%02x scissor %d..%d x %d..%d%s\n",
				g_eye, rule, d.prim_class, d.tme, d.fst, d.frame_fbp, d.frame_fbw, d.frame_psm, d.zbuf_zbp, d.zbuf_zmsk ? " (masked)" : "",
				d.tex_tbp, d.nverts, (x0 - d.ofx) / 16.0, (x1 - d.ofx) / 16.0, (y0 - d.ofy) / 16.0, (y1 - d.ofy) / 16.0, q0, q1, z0, z1, d.abe,
				v.RGBAQ.R, v.RGBAQ.G, v.RGBAQ.B, v.RGBAQ.A, d.scax0, d.scax1, d.scay0, d.scay1, g_note);
			LogLine(line);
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

	void PrepareDraw(const DrawCtx& d)
	{
		g_note[0] = 0;
		Touch(d.frame_fbp << 5, d.frame_fbw, GSTextureCache::RenderTarget);
		if (!d.zbuf_zmsk)
			Touch(d.zbuf_zbp << 5, d.frame_fbw, GSTextureCache::DepthStencil);
		const EyeXf& xf = g_xf[g_eye];
		if (!xf.valid || !g_fieldStarted)
			return;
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
			g_stats.draws_world++;
			if (!unitQ)
			{
				g_passWorld++;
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
				Eye(xf, pc, pe);
				if (!Project(xf, pcx, pcy, hw, hh, pe, X, Y))
				{
					bad[i] = 1;
					anyBad = true;
					continue;
				}
				const double q2 = 1.0 / pe[2];
				const double r = q2 / q;
				const double rt = q2 / v.RGBAQ.Q; // texture coordinates: against the Q they were drawn with
				v.XYZ.X = static_cast<u16>(std::lround(X * 16.0));
				v.XYZ.Y = static_cast<u16>(std::lround(Y * 16.0));
				v.ST.S = static_cast<float>(v.ST.S * rt);
				v.ST.T = static_cast<float>(v.ST.T * rt);
				v.RGBAQ.Q = static_cast<float>(q2);
				v.XYZ.Z = static_cast<u32>(std::clamp(unitQ ? std::llround(za + zb * q2) : std::llround(v.XYZ.Z * r), 0ll, 0xFFFFFFll));
			}
		}
		else
		{
			// 2D. Full-screen passes and anything reading a picture stay as they are.
			if (d.tme && ReadsPicture(d.tex_tbp))
			{
				g_stats.draws_flat++;
				if (full && g_passWorld == 0 && d.frame_fbp != d.dispfb[0] && d.frame_fbp != d.dispfb[1] && DrawnBuffer(d.tex_tbp, d.frame_fbp << 5))
					g_passBlur = true;
				LogDraw(d, "reads-picture");
				return;
			}
			if (!d.tme)
			{
				int x0 = 0xFFFF, x1 = 0, y0 = 0xFFFF, y1 = 0;
				for (uint32_t i = 0; i < d.nverts; i++)
				{
					x0 = std::min<int>(x0, d.verts[i].XYZ.X);
					x1 = std::max<int>(x1, d.verts[i].XYZ.X);
					y0 = std::min<int>(y0, d.verts[i].XYZ.Y);
					y1 = std::max<int>(y1, d.verts[i].XYZ.Y);
				}
				if ((x1 - x0) / 16.0 >= 2.0 * hw * 0.95 && (y1 - y0) / 16.0 >= 2.0 * hh * 0.95)
				{
					g_stats.draws_flat++;
					LogDraw(d, "full-screen");
					// The clear (black, alpha 0, no blending): opaque in the eyes. The game's fog pass paints teal by the
					// frame's alpha at the end of the field, so whatever the world doesn't cover (all of it on the PS2,
					// not in an eye) would come out teal; with alpha 0x80 it stays black.
					if (mode != Identity && !d.abe)
					{
						bool black = true;
						for (uint32_t i = 0; i < d.nverts && black; i++)
							black = (d.verts[i].RGBAQ.U32[0] & 0xFFFFFFFFu) == 0;
						if (black)
							for (uint32_t i = 0; i < d.nverts; i++)
								d.verts[i].RGBAQ.A = 0x80;
					}
					return;
				}
			}
			if (full && g_passBlur && !g_passBackdrop && g_passWorld == 0 && PauseWorldOn())
				FrozenWorld(d);
			g_stats.draws_hud++;
			LogDraw(d, "hud");
			const double D = std::clamp<double>(set.hud_distance, 0.3, 10.0);
			bad.assign(d.nverts, 0);
			for (uint32_t i = 0; i < d.nverts; i++)
			{
				GSVertex& v = d.verts[i];
				// On a plane D ahead in the leveled frame (upright in front of the head, not tilted with the camera).
				const double ph[3] = {(v.XYZ.X / 16.0 - cam.cx) * D / cam.fx, (v.XYZ.Y / 16.0 - cam.cy) * D / cam.fy, D};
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
			if (g_cameraSerial != g_fieldCamera)
			{
				std::lock_guard<std::mutex> slock(g_statsMutex);
				g_stats.camera_mid_field++;
			}
		}
		const bool endOk = g_gs_renderer->KamiteSaveState(g_end);
		uint32_t leftWorldField = 0;
		const std::vector<Touched> touchedL = g_touched;
		if (g_startOk && endOk && !g_stream.empty())
		{
			for (const Touched& t : touchedL)
			{
				Store(0, t);
				Restore(1, t);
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
			g_whyStart = g_whyEnd = 0;
		}
		// The eye pictures: each eye's copy of the buffer the display shows now.
		const GSPrivRegSet* regs = reinterpret_cast<const GSPrivRegSet*>(g_gs_renderer->GetRegsMem());
		const uint32_t disp = regs->PMODE.EN2 ? regs->DISP[1].DISPFB.FBP : regs->DISP[0].DISPFB.FBP;
		for (int e = 0; e < 2; e++)
		{
			auto it = g_store[e].find(Key(disp << 5, GSTextureCache::RenderTarget));
			g_eyeTex[e] = it != g_store[e].end() ? it->second : nullptr;
		}
		if (g_mode.load(std::memory_order_relaxed) == Full && PauseWorldOn() && leftWorldField >= 20 && g_eyeTex[0] && g_eyeTex[1])
			KeepWorld();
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
			xr::SubmitEyes(g_eyeTex, src, g_used);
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
	}

	GSTexture* EyeTexture(int eye) { return (eye == 0 || eye == 1) ? g_eyeTex[eye] : nullptr; }
	uint32_t EyeSerial() { return g_serial.load(std::memory_order_relaxed); }

	Stats GetStats()
	{
		std::lock_guard<std::mutex> lock(g_statsMutex);
		return g_stats;
	}
}
