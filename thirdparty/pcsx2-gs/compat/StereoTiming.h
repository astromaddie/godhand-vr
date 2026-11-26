// pcsx2gs (Kamite): VR stereo's per-call timing on the GS thread (the [vr-gs] line, docs/VR_ARCHITECTURE.md). Off unless
// stereo is on; then each timed call costs two clock reads.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace pcsx2gs::stereo::vk
{
	// Per-call timing on the GS thread while stereo is on ([vr-gs] line, Bridge.cpp): where a field's wall time goes.
	enum class T : int
	{
		FenceRing,  // ActivateCommandBuffer: waiting for the GPU to free the next of PCSX2's command buffers
		FenceSync,  // ExecuteCommandBuffer(wait) and WaitForFenceCounter: waiting for the GPU on purpose (readbacks)
		Submit,     // vkQueueSubmit (with the queue lock taken)
		Present,    // vkQueuePresentKHR of the flat window
		Acquire,    // vkAcquireNextImageKHR of the flat window
		XrAcquire,  // xrAcquireSwapchainImage
		XrWait,     // xrWaitSwapchainImage
		XrRelease,  // xrReleaseSwapchainImage
		EyeCopy,    // the GS thread's eye copies (StretchRect or into its own ring)
		FieldEnd,   // stereo::FieldEnd: the second eye's replay and the copies
		Vsync,      // GSvsync: the field's present
		Field,      // Bridge's whole Vsync on the GS thread
		Count
	};
	extern std::atomic<bool> g_timing;
	void NoteTime(T t, std::chrono::steady_clock::time_point since);
	struct TimeStat
	{
		uint64_t n;
		double total_ms, max_ms;
	};
	void TakeTimes(TimeStat out[static_cast<int>(T::Count)]);
	const char* TimeName(T t);
	struct Timed
	{
		T t;
		bool on;
		std::chrono::steady_clock::time_point t0;
		explicit Timed(T which) : t(which), on(g_timing.load(std::memory_order_relaxed))
		{
			if (on)
				t0 = std::chrono::steady_clock::now();
		}
		~Timed()
		{
			if (on)
				NoteTime(t, t0);
		}
	};
}
