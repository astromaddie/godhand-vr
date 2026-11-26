// pcsx2gs (Kamite): VR stereo (Stereo.h, docs/VR_ARCHITECTURE.md).
#include "Stereo.h"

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
		EyePose g_eyes[2] = {};
		bool g_eyesSet = false;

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

		std::mutex g_statsMutex;
		Stats g_stats = {};

		float HudDepth() { static const float d = std::max(0.3f, EnvFloat("PS2X_VR_HUD_DEPTH", 1.5f)); return d; }
		float Ipd() { static const float d = std::clamp(EnvFloat("PS2X_VR_IPD", 0.064f), 0.0f, 0.1f); return d; }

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
			{
				std::lock_guard<std::mutex> lock(g_inputMutex);
				std::memcpy(m, g_cameraM, sizeof(m));
				cameraSet = g_cameraSet;
				eyes[0] = g_eyes[0];
				eyes[1] = g_eyes[1];
				eyesSet = g_eyesSet;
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
					const Vec3 up{g_cam.right.y, g_cam.down.y, g_cam.fwd.y}; // world up in camera coords
					const Vec3 down = Unit(up * -1.0);
					Vec3 fwd = Unit(Vec3{0, 0, 1} - down * Dot(Vec3{0, 0, 1}, down));
					if (Dot(fwd, fwd) < 0.5)
						fwd = Vec3{0, 0, 1};
					const Vec3 right = Cross(down, fwd);
					const Vec3 cols[3] = {right, down, fwd};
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
	}

	void SetCamera(const float m[16])
	{
		std::lock_guard<std::mutex> lock(g_inputMutex);
		std::memcpy(g_cameraM, m, sizeof(g_cameraM));
		g_cameraSet = true;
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
			PrepareEyes();
		}
		g_stream.insert(g_stream.end(), data, data + static_cast<size_t>(qwc) * 16u);
	}

	void PrepareDraw(const DrawCtx& d)
	{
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
			return;
		}
		const double pcx = d.ofx / 16.0 + 0.5 * (d.scax0 + d.scax1 + 1);
		const double pcy = d.ofy / 16.0 + 0.5 * (d.scay0 + d.scay1 + 1);
		const double hw = 0.5 * (d.scax1 - d.scax0 + 1), hh = 0.5 * (d.scay1 - d.scay0 + 1);
		const bool triangles = d.prim_class == GS_TRIANGLE_CLASS;
		// The game's camera, or a stand-in for screens drawn before any camera (2D only): 40 degrees tall.
		Camera cam = g_cam;
		if (!cam.valid)
		{
			cam.cx = pcx;
			cam.cy = pcy;
			cam.fy = hh / std::tan(20.0 * 3.14159265358979 / 180.0);
			cam.fx = cam.fy * (hw / hh) / (4.0 / 3.0);
		}
		std::vector<uint8_t> bad;
		bool anyBad = false;
		if (triangles && d.tme && !d.fst)
		{
			if (!g_cam.valid)
				return;
			g_stats.draws_world++;
			bad.assign(d.nverts, 0);
			for (uint32_t i = 0; i < d.nverts; i++)
			{
				GSVertex& v = d.verts[i];
				const float q = v.RGBAQ.Q;
				if (!(q > 0.0f) || !std::isfinite(q))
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
				v.XYZ.X = static_cast<u16>(std::lround(X * 16.0));
				v.XYZ.Y = static_cast<u16>(std::lround(Y * 16.0));
				v.ST.S = static_cast<float>(v.ST.S * r);
				v.ST.T = static_cast<float>(v.ST.T * r);
				v.RGBAQ.Q = static_cast<float>(q2);
				v.XYZ.Z = static_cast<u32>(std::clamp(std::llround(v.XYZ.Z * r), 0ll, 0xFFFFFFll));
			}
		}
		else
		{
			// 2D. Full-screen passes and anything reading a picture stay as they are.
			if (d.tme && ReadsPicture(d.tex_tbp))
			{
				g_stats.draws_flat++;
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
					return;
				}
			}
			g_stats.draws_hud++;
			const double D = HudDepth();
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
		g_gs_renderer->Flush(GSState::VSYNC);
		const bool endOk = g_gs_renderer->KamiteSaveState(g_end);
		const std::vector<Touched> touchedL = g_touched;
		if (g_startOk && endOk && !g_stream.empty())
		{
			for (const Touched& t : touchedL)
			{
				Store(0, t);
				Restore(1, t);
			}
			g_gs_renderer->KamiteLoadState(g_start);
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
		DumpEyes();
		g_stream.clear();
		g_touched.clear();
		g_fieldStarted = false;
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
