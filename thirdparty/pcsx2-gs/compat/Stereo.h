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
	// Any thread: the poses the next field's eyes are drawn with (the XR thread, or the flat test's fixed eyes).
	void SetEyes(const EyePose eyes[2]);
	// Any thread: the game camera's world-to-screen matrix (column-major, as camera.cpp's project uses it).
	void SetCamera(const float m[16]);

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
		bool tme, fst;
		uint32_t frame_fbp, frame_fbw, frame_psm, zbuf_zbp, zbuf_zmsk;
		uint32_t tex_tbp;
		int ofx, ofy;               // XYOFFSET in 1/16 pixels
		int scax0, scax1, scay0, scay1;
		uint32_t dispfb[2];          // DISPFB FBP of both circuits (0xFFFFFFFF = off)
		uint32_t disp_fbw;           // the shown circuit's DISPFB FBW
	};
	void PrepareDraw(const DrawCtx& d);

	// The eye pictures after a field (GS thread): the eye copies of the target the display shows, or null.
	GSTexture* EyeTexture(int eye);
	uint32_t EyeSerial(); // counts the fields whose eyes were replayed

	// Counters for the log line (any thread).
	struct Stats
	{
		uint64_t fields, replayed, skipped, draws_world, draws_hud, draws_flat, tris_dropped, copies;
		double replay_ms;
	};
	Stats GetStats();
}
