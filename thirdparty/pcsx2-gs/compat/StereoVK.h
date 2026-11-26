// pcsx2gs (Kamite): VR stereo's Vulkan side (StereoXR.cpp, docs/VR_ARCHITECTURE.md). With the headset on, OpenXR makes
// PCSX2's Vulkan instance and device and picks the GPU (XR_KHR_vulkan_enable2), and the runtime shares the device's
// graphics queue: every submit and present holds QueueMutex() then. Flat (no hooks, the lock off) none of this runs.
#pragma once

#include "GS/Renderers/Vulkan/VKLoader.h"

#include <mutex>

namespace pcsx2gs::stereo::vk
{
	struct Hooks
	{
		VkResult (*create_instance)(const VkInstanceCreateInfo* info, VkInstance* out);
		VkPhysicalDevice (*physical_device)(VkInstance instance);
		VkResult (*create_device)(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, VkDevice* out);
	};
	// Non-null between StereoXR's BeforeDevice and Start.
	const Hooks* GetHooks();
	// True while a session uses the device's queue.
	bool QueueLockOn();
	std::mutex& QueueMutex();
	void NoteQueueWait(double seconds); // PCSX2's wait for the lock ([vr-perf] q_wait)
	double TakeQueueWait();
}
