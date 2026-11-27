// pcsx2gs (Kamite): VR stereo's headset side (Stereo.h, docs/VR_ARCHITECTURE.md).
//
// - Binding: XR_KHR_vulkan_enable2. OpenXR makes PCSX2's Vulkan instance and device and picks the GPU (StereoVK.h hooks
//   in GSDeviceVK), so the eyes, the game's targets and the flat window share one device and its graphics queue. The
//   runtime's loader is opened with dlopen (libopenxr_loader.so.1, in the Steam Linux Runtime the Frame's games run in);
//   without it the game runs flat.
// - The queue: PCSX2 holds StereoVK's QueueMutex around every submit and present while a session runs, and so does
//   this file around the OpenXR calls that may use the queue (xrBeginFrame, xrEndFrame, acquiring and releasing a
//   swapchain image). Never across xrWaitFrame or xrWaitSwapchainImage: the eye thread waits for the eyes' GPU work on
//   a fence of its own, outside the lock, before the frame that first shows them.
// - The eyes: the GS thread draws each field twice (Stereo.cpp) and, at the field's end, stretches each eye's picture
//   into that eye's swapchain image (a UNORM view of it: the pictures are gamma-encoded already), submits, and
//   releases the images. They're shown with the poses they were drawn for.
// - The eye thread paces itself with xrWaitFrame at the display's rate, locates the eyes at each predicted display
//   time (those poses go to the next field's reconstruction and to the game camera's steering), and ends every frame
//   with the latest eye pictures. Between game fields that's the same pictures with the same poses, and the compositor
//   reprojects them to the head.
// - The controllers: OpenXR actions on the Frame profile in GHR's pad layout, synced by the eye thread each frame into
//   a snapshot the game's input thread takes as SDL-0 (TakePad, pcsx2gs_vr_pad), with the game's motors on the haptics.
// - Diagnostics (environment, one-shot diag.env): PS2X_VR_FORCE_RENDER=1 draws in standby from a synthetic head
//   (PS2X_VR_DIAG_YAW / PS2X_VR_DIAG_PITCH degrees, PS2X_VR_DIAG_SWING=<degrees>:<seconds> swings the yaw) and keeps the
//   game running; PS2X_VR_XR=0 keeps the headset off.
#include "Stereo.h"
#include "StereoVK.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

namespace pcsx2gs::stereo::vk
{
	namespace
	{
		std::atomic<const Hooks*> g_hooks{nullptr};
		std::atomic<bool> g_queueLock{false};
		std::mutex g_queueMutex;
	}
	const Hooks* GetHooks() { return g_hooks.load(std::memory_order_acquire); }
	bool QueueLockOn() { return g_queueLock.load(std::memory_order_acquire); }
	std::mutex& QueueMutex() { return g_queueMutex; }
	void SetHooks(const Hooks* h) { g_hooks.store(h, std::memory_order_release); }
	void SetQueueLock(bool on) { g_queueLock.store(on, std::memory_order_release); }
	namespace { std::atomic<uint64_t> g_queueWaitNs{0}; }
	void NoteQueueWait(double seconds) { g_queueWaitNs.fetch_add(static_cast<uint64_t>(seconds * 1e9), std::memory_order_relaxed); }
	double TakeQueueWait() { return g_queueWaitNs.exchange(0, std::memory_order_relaxed) * 1e-9; }
	void NoteSkippedPresentGpu(float ms) { NoteGpuTime(ms); }

	std::atomic<bool> g_timing{false};
	namespace
	{
		constexpr int kTimers = static_cast<int>(T::Count);
		std::atomic<uint64_t> g_timeN[kTimers], g_timeNs[kTimers], g_timeMaxNs[kTimers];
	}
	void NoteTime(T t, std::chrono::steady_clock::time_point since)
	{
		const int i = static_cast<int>(t);
		const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count());
		g_timeN[i].fetch_add(1, std::memory_order_relaxed);
		g_timeNs[i].fetch_add(ns, std::memory_order_relaxed);
		uint64_t m = g_timeMaxNs[i].load(std::memory_order_relaxed);
		while (ns > m && !g_timeMaxNs[i].compare_exchange_weak(m, ns, std::memory_order_relaxed))
		{
		}
	}
	void TakeTimes(TimeStat out[])
	{
		for (int i = 0; i < kTimers; i++)
			out[i] = TimeStat{g_timeN[i].exchange(0, std::memory_order_relaxed), g_timeNs[i].exchange(0, std::memory_order_relaxed) * 1e-6,
				g_timeMaxNs[i].exchange(0, std::memory_order_relaxed) * 1e-6};
	}
	const char* TimeName(T t)
	{
		static const char* const names[] = {"fence_ring", "fence_sync", "submit", "present", "acquire", "xr_acquire", "xr_wait",
			"xr_release", "eye_copy", "field_end", "gsvsync", "field"};
		static_assert(sizeof(names) / sizeof(names[0]) == kTimers);
		return names[static_cast<int>(t)];
	}
}

namespace pcsx2gs::stereo::xr
{
	void TimingTick(bool on)
	{
		vk::g_timing.store(on, std::memory_order_relaxed);
		static auto last = std::chrono::steady_clock::now();
		const auto now = std::chrono::steady_clock::now();
		if (!on || now - last < std::chrono::seconds(10))
			return;
		const double secs = std::chrono::duration<double>(now - last).count();
		last = now;
		vk::TimeStat t[static_cast<int>(vk::T::Count)];
		vk::TakeTimes(t);
		std::string line;
		char buf[96];
		for (int i = 0; i < static_cast<int>(vk::T::Count); i++)
		{
			if (!t[i].n)
				continue;
			std::snprintf(buf, sizeof(buf), " %s=%llu/%.0f/%.1f", vk::TimeName(static_cast<vk::T>(i)), static_cast<unsigned long long>(t[i].n),
				t[i].total_ms, t[i].max_ms);
			line += buf;
		}
		std::fprintf(stderr, "[vr-gs] %.1fs (calls/total ms/max ms):%s\n", secs, line.c_str());
	}
}

#if defined(__linux__)

#include "GS/GS.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#include "GS/Renderers/Vulkan/GSTextureVK.h"

#define XR_USE_GRAPHICS_API_VULKAN
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <dlfcn.h>
#include <pthread.h>
#include <sys/prctl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pcsx2gs::stereo::xr
{
	namespace
	{
		double NowS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
		double ThreadS()
		{
			timespec t{};
			clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
			return t.tv_sec + t.tv_nsec * 1e-9;
		}
		const char* Env(const char* name, const char* fallback)
		{
			const char* v = std::getenv(name);
			return (v && *v) ? v : fallback;
		}

#define XR_FUNCS(X)                                                                                                     \
	X(xrEnumerateInstanceExtensionProperties) X(xrCreateInstance) X(xrDestroyInstance) X(xrGetInstanceProperties)       \
	X(xrGetSystem) X(xrCreateSession) X(xrDestroySession) X(xrCreateReferenceSpace) X(xrDestroySpace)                  \
	X(xrEnumerateSwapchainFormats) X(xrEnumerateViewConfigurationViews) X(xrCreateSwapchain) X(xrDestroySwapchain)    \
	X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage)        \
	X(xrPollEvent) X(xrBeginSession) X(xrEndSession) X(xrRequestExitSession) X(xrWaitFrame) X(xrBeginFrame)            \
	X(xrEndFrame) X(xrLocateViews) X(xrLocateSpace) X(xrResultToString) X(xrEnumerateEnvironmentBlendModes)            \
	X(xrStringToPath) X(xrPathToString) X(xrCreateActionSet) X(xrDestroyActionSet) X(xrCreateAction)                   \
	X(xrSuggestInteractionProfileBindings) X(xrAttachSessionActionSets) X(xrSyncActions) X(xrGetActionStateBoolean)    \
	X(xrGetActionStateFloat) X(xrGetActionStateVector2f) X(xrApplyHapticFeedback) X(xrStopHapticFeedback)              \
	X(xrGetCurrentInteractionProfile) X(xrGetSystemProperties) X(xrCreateActionSpace) X(xrGetActionStatePose)

		struct Api
		{
			void* lib = nullptr;
			PFN_xrGetInstanceProcAddr gipa = nullptr;
#define X(name) PFN_##name name = nullptr;
			XR_FUNCS(X)
#undef X
			PFN_xrGetVulkanGraphicsRequirements2KHR get_requirements = nullptr;
			PFN_xrCreateVulkanInstanceKHR create_vk_instance = nullptr;
			PFN_xrGetVulkanGraphicsDevice2KHR get_vk_device = nullptr;
			PFN_xrCreateVulkanDeviceKHR create_vk_device = nullptr;
			PFN_xrEnumerateDisplayRefreshRatesFB enumerate_refresh = nullptr;
			PFN_xrGetDisplayRefreshRateFB get_refresh = nullptr;
			// XR_KHR_convert_timespec_time (when offered): the runtime's clock now, for the gaze samples' latency in the log.
			XrResult(XRAPI_PTR* convert_timespec)(XrInstance, const struct timespec*, XrTime*) = nullptr;
		} a;

		struct Eye
		{
			XrSwapchain chain = XR_NULL_HANDLE;
			std::vector<std::unique_ptr<GSTextureVK>> images;
		};

		struct Pair // a field's eye pictures, released and ready to show
		{
			bool valid = false;
			int scene = Gameplay; // Scene: in the cinema the pictures go on the screen
			EyePose pose[2];
			VkFence fence = VK_NULL_HANDLE; // signalled once the copies into the swapchain images are done
			bool fence_waited = true;
			uint32_t serial = 0; // the field's (EyeSerial), for PS2X_VR_STEADY's layers
			MenuQuad menu;       // MenuScene: where the picture goes
		};

		constexpr int kFadeLevels = 32; // fade cells 1..32: alpha k / 32 (cell 0 unused)
		constexpr int kFadeCell = 8;    // texels a cell; a layer samples its middle 4x4

		struct Host
		{
			XrInstance instance = XR_NULL_HANDLE;
			XrSystemId system = XR_NULL_SYSTEM_ID;
			XrSession session = XR_NULL_HANDLE;
			XrSpace play = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
			std::atomic<int> state{XR_SESSION_STATE_UNKNOWN};
			std::atomic<bool> running{false}, quit{false}, should_render{false};
			bool has_refresh = false;
			bool has_frame_profile = false;
			bool has_gaze = false; // XR_EXT_eye_gaze_interaction is on in the instance (gaze_foveation)
			Eye eyes[2];
			uint32_t w = 0, h = 0;
			int64_t format = 0;
			VkDevice device = VK_NULL_HANDLE;
			VkQueue queue = VK_NULL_HANDLE;
			std::thread thread;
			bool force = false;
			bool head_path = false; // PS2X_VR_HEAD_PATH: the scripted head of a forced run (HeadPath)
			double head_path_t0 = -1;
			float diag_yaw = 0, diag_pitch = 0, swing_deg = 0, swing_s = 0;
			// Round 9: the test settings this run has (empty: none), and whether the session went focused with them
			// (someone put the headset on during a test run): the scripted input stops at once and the game quits.
			std::string test_settings;
			std::atomic<bool> worn_test{false};
			double guard_selftest_at = 0;
			// The pair the eye thread shows (written by the GS thread, both under pair_mutex).
			std::mutex pair_mutex;
			Pair pair;
			bool pending = false; // eye copies recorded, waiting for the present's submit
			uint64_t pending_counter = 0;
			EyePose pending_pose[2];
			int pending_scene = Gameplay;
			uint32_t pending_serial = 0;
			MenuQuad pending_menu;
			// The fade (and the cinema's black surround): a small swapchain of black cells, cell k with alpha k / 32,
			// filled once. A fade is a quad of one cell over the view; the cinema's surround is a projection layer of
			// the opaque cell. (SteamVR has no XR_KHR_composition_layer_color_scale_bias.)
			Eye fade;
			bool fade_filling = false;           // GS thread: filled, to be released after the present's submit
			std::atomic<bool> fade_ready{false}; // released once: the eye thread can show it
			// The eye thread's fade state.
			double black = 0, black_at = 0, switch_at = -1, ending_since = -1;
			int shown_cinema = -1;
			int shown_menu = -1;
			VkFence fences[3] = {};
			int fence_next = 0;
			// recentre
			bool recentre_pending = true;
			std::atomic<bool> recentre_request{false}; // Recentre() from another thread (the View hold)
			double focused_since = -1;
			// [vr-perf] (eye thread, under perf_mutex)
			std::mutex perf_mutex;
			double perf_since = 0;
			uint64_t frames = 0, missed = 0, submitted = 0, fresh = 0;
			double wait_s = 0, gpu_wait_s = 0, cpu_s = 0, copy_s = 0;
			double hold_s = 0, hold_max = 0; // the queue lock held by xrBeginFrame and xrEndFrame
			double period_ms = 0;
			int64_t last_display = 0;
			// PS2X_VR_FORCE_HZ (forced render only): paced eye frames from our own clock between standby frames.
			uint64_t paced = 0;
			double standin_gpu_s = 0;
			VkPhysicalDevice physical = VK_NULL_HANDLE;
		} x;

		bool Ok(XrResult r, const char* what)
		{
			if (XR_SUCCEEDED(r))
				return true;
			char name[XR_MAX_RESULT_STRING_SIZE] = {};
			if (!x.instance || !a.xrResultToString || XR_FAILED(a.xrResultToString(x.instance, r, name)))
				std::snprintf(name, sizeof(name), "%d", static_cast<int>(r));
			std::fprintf(stderr, "[openxr] %s failed: %s\n", what, name);
			return false;
		}

		template <class F>
		XrResult Queued(F&& f)
		{
			std::lock_guard<std::mutex> lock(vk::QueueMutex());
			return f();
		}

		bool LoadLoader()
		{
			// The package's own (lib/ next to this library: tools/steam_frame/build.sh), then the system's.
			std::string own;
			Dl_info info{};
			if (dladdr(reinterpret_cast<void*>(&LoadLoader), &info) && info.dli_fname)
			{
				own = info.dli_fname;
				own = own.substr(0, own.find_last_of('/') + 1) + "lib/libopenxr_loader.so.1";
			}
			const char* names[] = {own.c_str(), "libopenxr_loader.so.1", "libopenxr_loader.so"};
			for (const char* n : names)
				if (*n && (a.lib = dlopen(n, RTLD_NOW | RTLD_LOCAL)))
				{
					std::fprintf(stderr, "[openxr] loader: %s\n", n);
					break;
				}
			if (!a.lib)
			{
				std::fprintf(stderr, "[openxr] no OpenXR loader (%s); the game runs flat\n", dlerror());
				return false;
			}
			a.gipa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(a.lib, "xrGetInstanceProcAddr"));
			if (!a.gipa)
				return false;
			a.gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
				reinterpret_cast<PFN_xrVoidFunction*>(&a.xrEnumerateInstanceExtensionProperties));
			a.gipa(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&a.xrCreateInstance));
			return a.xrEnumerateInstanceExtensionProperties && a.xrCreateInstance;
		}

		bool LoadInstanceFunctions()
		{
			bool all = true;
#define X(name)                                                                                     \
	if (!a.name)                                                                                    \
		all &= XR_SUCCEEDED(a.gipa(x.instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&a.name))) && a.name;
			XR_FUNCS(X)
#undef X
			const auto fn = [](const char* name, auto& out) {
				a.gipa(x.instance, name, reinterpret_cast<PFN_xrVoidFunction*>(&out));
				return out != nullptr;
			};
			all &= fn("xrGetVulkanGraphicsRequirements2KHR", a.get_requirements) &&
				   fn("xrCreateVulkanInstanceKHR", a.create_vk_instance) &&
				   fn("xrGetVulkanGraphicsDevice2KHR", a.get_vk_device) && fn("xrCreateVulkanDeviceKHR", a.create_vk_device);
			if (x.has_refresh)
				fn("xrEnumerateDisplayRefreshRatesFB", a.enumerate_refresh), fn("xrGetDisplayRefreshRateFB", a.get_refresh);
			return all;
		}

		// ---- the hooks: the runtime makes PCSX2's instance and device ----
		VkResult HookInstance(const VkInstanceCreateInfo* info, VkInstance* out)
		{
			XrVulkanInstanceCreateInfoKHR ci{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
			ci.systemId = x.system;
			ci.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
			ci.vulkanCreateInfo = info;
			VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
			const XrResult r = a.create_vk_instance(x.instance, &ci, out, &vr);
			std::fprintf(stderr, "[openxr] Vulkan instance from the runtime: %s, VkResult %d\n", XR_SUCCEEDED(r) ? "ok" : "failed",
				static_cast<int>(vr));
			return XR_SUCCEEDED(r) ? vr : VK_ERROR_INITIALIZATION_FAILED;
		}
		VkPhysicalDevice HookPhysical(VkInstance instance)
		{
			XrVulkanGraphicsDeviceGetInfoKHR gi{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
			gi.systemId = x.system;
			gi.vulkanInstance = instance;
			VkPhysicalDevice pd = VK_NULL_HANDLE;
			Ok(a.get_vk_device(x.instance, &gi, &pd), "xrGetVulkanGraphicsDevice2KHR");
			return pd;
		}
		VkResult HookDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, VkDevice* out)
		{
			XrVulkanDeviceCreateInfoKHR di{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
			di.systemId = x.system;
			di.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
			di.vulkanPhysicalDevice = physical;
			di.vulkanCreateInfo = info;
			VkResult vr = VK_ERROR_INITIALIZATION_FAILED;
			const XrResult r = a.create_vk_device(x.instance, &di, out, &vr);
			std::fprintf(stderr, "[openxr] Vulkan device from the runtime: %s, VkResult %d (%u extensions from PCSX2)\n",
				XR_SUCCEEDED(r) ? "ok" : "failed", static_cast<int>(vr), info->enabledExtensionCount);
			return XR_SUCCEEDED(r) ? vr : VK_ERROR_INITIALIZATION_FAILED;
		}
		const vk::Hooks s_hooks{HookInstance, HookPhysical, HookDevice};

		void DestroyInstance()
		{
			if (x.instance && a.xrDestroyInstance)
				a.xrDestroyInstance(x.instance);
			x.instance = XR_NULL_HANDLE;
		}

		bool CreateInstance()
		{
			uint32_t n = 0;
			if (XR_FAILED(a.xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr)))
				return false;
			std::vector<XrExtensionProperties> ext(n, {XR_TYPE_EXTENSION_PROPERTIES});
			a.xrEnumerateInstanceExtensionProperties(nullptr, n, &n, ext.data());
			const auto offered = [&](const char* name) {
				for (const auto& e : ext)
					if (!std::strcmp(e.extensionName, name))
						return true;
				return false;
			};
			if (!offered(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME))
			{
				std::fprintf(stderr, "[openxr] the runtime has no XR_KHR_vulkan_enable2; the game runs flat\n");
				return false;
			}
			std::vector<const char*> on{XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
			x.has_refresh = offered(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
			if (x.has_refresh)
				on.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
			// The Frame's controllers (not in the pinned headers: the name is the runtime's).
			x.has_frame_profile = offered("XR_VALVE_frame_controller_interaction");
			if (x.has_frame_profile)
				on.push_back("XR_VALVE_frame_controller_interaction");
			else
				std::fprintf(stderr, "[openxr] the runtime has no XR_VALVE_frame_controller_interaction: no controller actions\n");
			// Eye gaze, for foveation that follows it (gaze_foveation, with foveation on).
			const bool gaze_offered = offered(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
			x.has_gaze = gaze_offered && GazeFoveation() && Foveation() > 0;
			if (x.has_gaze)
				on.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
			const bool has_timespec = x.has_gaze && offered("XR_KHR_convert_timespec_time");
			if (has_timespec)
				on.push_back("XR_KHR_convert_timespec_time");
			std::fprintf(stderr, "[openxr] %s %s%s\n", XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME, gaze_offered ? "offered" : "not offered",
				x.has_gaze ? ", enabled for gaze-steered foveation" : gaze_offered ? ", not enabled (gaze_foveation or foveation off)" : ": foveation stays fixed");
			XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
			std::snprintf(ci.applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE, "God Hand Frame VR");
			std::snprintf(ci.applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE, "GHR");
			ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
			ci.enabledExtensionCount = static_cast<uint32_t>(on.size());
			ci.enabledExtensionNames = on.data();
			if (!Ok(a.xrCreateInstance(&ci, &x.instance), "xrCreateInstance"))
				return false;
			if (!LoadInstanceFunctions())
			{
				std::fprintf(stderr, "[openxr] the runtime is missing a function this build uses\n");
				return false;
			}
			if (has_timespec)
				a.gipa(x.instance, "xrConvertTimespecTimeToTimeKHR", reinterpret_cast<PFN_xrVoidFunction*>(&a.convert_timespec));
			XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
			a.xrGetInstanceProperties(x.instance, &props);
			std::fprintf(stderr, "[openxr] runtime %s %u.%u.%u, %u extensions offered, refresh %d\n", props.runtimeName,
				static_cast<unsigned>(XR_VERSION_MAJOR(props.runtimeVersion)), static_cast<unsigned>(XR_VERSION_MINOR(props.runtimeVersion)),
				static_cast<unsigned>(XR_VERSION_PATCH(props.runtimeVersion)), n, static_cast<int>(x.has_refresh));
			XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
			si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
			if (!Ok(a.xrGetSystem(x.instance, &si, &x.system), "xrGetSystem"))
				return false;
			if (x.has_gaze)
			{
				XrSystemEyeGazeInteractionPropertiesEXT gp{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
				XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
				sp.next = &gp;
				const bool got = XR_SUCCEEDED(a.xrGetSystemProperties(x.instance, x.system, &sp));
				std::fprintf(stderr, "[openxr] system %s: eye gaze interaction %s\n", sp.systemName,
					!got ? "unknown (xrGetSystemProperties failed)" : gp.supportsEyeGazeInteraction ? "supported" : "not supported");
				if (got && !gp.supportsEyeGazeInteraction)
					x.has_gaze = false;
			}
			XrGraphicsRequirementsVulkan2KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
			return Ok(a.get_requirements(x.instance, x.system, &req), "xrGetVulkanGraphicsRequirements2KHR");
		}

		bool CreateSession(GSDeviceVK* dev)
		{
			x.device = dev->GetDevice();
			x.physical = dev->GetPhysicalDevice();
			const uint32_t family = dev->GetGraphicsQueueFamilyIndex();
			vkGetDeviceQueue(x.device, family, 0, &x.queue);
			XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
			binding.instance = dev->GetVulkanInstance();
			binding.physicalDevice = dev->GetPhysicalDevice();
			binding.device = x.device;
			binding.queueFamilyIndex = family;
			binding.queueIndex = 0;
			XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
			ci.next = &binding;
			ci.systemId = x.system;
			if (!Ok(a.xrCreateSession(x.instance, &ci, &x.session), "xrCreateSession"))
				return false;
			std::fprintf(stderr, "[openxr] session on PCSX2's Vulkan device (%s, queue family %u)\n", dev->GetName().c_str(), family);
			XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
			rs.poseInReferenceSpace.orientation.w = 1;
			rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
			if (!Ok(a.xrCreateReferenceSpace(x.session, &rs, &x.play), "LOCAL space"))
				return false;
			rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
			Ok(a.xrCreateReferenceSpace(x.session, &rs, &x.view), "VIEW space");
			if (a.enumerate_refresh && a.get_refresh)
			{
				uint32_t rn = 0;
				a.enumerate_refresh(x.session, 0, &rn, nullptr);
				std::vector<float> rates(rn);
				a.enumerate_refresh(x.session, rn, &rn, rates.data());
				float cur = 0;
				a.get_refresh(x.session, &cur);
				std::string t;
				for (float r : rates)
					t += " " + std::to_string(static_cast<int>(std::lround(r)));
				std::fprintf(stderr, "[openxr] refresh offered:%s Hz; current %.1f Hz (set per app before launch)\n", t.c_str(), cur);
			}
			return true;
		}

		bool CreateSwapchains()
		{
			uint32_t n = 0;
			a.xrEnumerateSwapchainFormats(x.session, 0, &n, nullptr);
			std::vector<int64_t> formats(n);
			a.xrEnumerateSwapchainFormats(x.session, n, &n, formats.data());
			std::string list;
			for (const int64_t f : formats)
				list += " " + std::to_string(f);
			// The eye pictures are RGBA8 holding gamma-encoded colour: a UNORM swapchain takes them as they are, and an
			// sRGB one through a UNORM view (mutable format), so nothing is encoded twice.
			bool mutable_view = false;
			for (const int64_t f : formats)
				if (f == VK_FORMAT_R8G8B8A8_UNORM)
					x.format = f;
			if (!x.format)
				for (const int64_t f : formats)
					if (f == VK_FORMAT_R8G8B8A8_SRGB)
						x.format = f, mutable_view = true;
			std::fprintf(stderr, "[openxr] swapchain formats:%s; using %lld%s\n", list.c_str(), static_cast<long long>(x.format),
				mutable_view ? " (sRGB, written through a UNORM view)" : "");
			if (!x.format)
				return false;
			uint32_t vn = 0;
			a.xrEnumerateViewConfigurationViews(x.instance, x.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vn, nullptr);
			std::vector<XrViewConfigurationView> vcv(vn, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
			a.xrEnumerateViewConfigurationViews(x.instance, x.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vn, &vn, vcv.data());
			if (vn < 2)
				return false;
			// resolution_scale = auto: about 2160 px per eye, clamped to the runtime's limit (settings-standard.md 9).
			const int target = std::clamp(std::atoi(Env("PS2X_VR_EYE_SIZE", "2160")), 512, 4096);
			x.w = x.h = static_cast<uint32_t>(std::min<int>(target, static_cast<int>(std::min(vcv[0].maxImageRectWidth, vcv[0].maxImageRectHeight))));
			std::fprintf(stderr, "[openxr] eyes %ux%u (the runtime recommends %ux%u, at most %ux%u)\n", x.w, x.h,
				vcv[0].recommendedImageRectWidth, vcv[0].recommendedImageRectHeight, vcv[0].maxImageRectWidth, vcv[0].maxImageRectHeight);
			for (int e = 0; e < 2; e++)
			{
				XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
				ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT |
								XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
								(mutable_view ? XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT : 0);
				ci.format = x.format;
				ci.sampleCount = 1;
				ci.width = x.w;
				ci.height = x.h;
				ci.faceCount = ci.arraySize = ci.mipCount = 1;
				if (!Ok(a.xrCreateSwapchain(x.session, &ci, &x.eyes[e].chain), "xrCreateSwapchain"))
					return false;
				uint32_t in = 0;
				a.xrEnumerateSwapchainImages(x.eyes[e].chain, 0, &in, nullptr);
				std::vector<XrSwapchainImageVulkan2KHR> imgs(in, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
				a.xrEnumerateSwapchainImages(x.eyes[e].chain, in, &in, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
				for (const auto& img : imgs)
				{
					std::unique_ptr<GSTextureVK> t = GSTextureVK::Adopt(img.image, GSTexture::RenderTarget,
						GSTexture::Format::Color, static_cast<int>(x.w), static_cast<int>(x.h), 1, VK_FORMAT_R8G8B8A8_UNORM);
					if (!t)
						return false;
					x.eyes[e].images.push_back(std::move(t));
				}
				std::fprintf(stderr, "[openxr] eye %d: %u swapchain images\n", e, in);
			}
			{
				XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
				ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
								(mutable_view ? XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT : 0);
				ci.format = x.format;
				ci.sampleCount = 1;
				ci.width = kFadeCell * (kFadeLevels + 1);
				ci.height = kFadeCell;
				ci.faceCount = ci.arraySize = ci.mipCount = 1;
				if (Ok(a.xrCreateSwapchain(x.session, &ci, &x.fade.chain), "xrCreateSwapchain (fade)"))
				{
					uint32_t in = 0;
					a.xrEnumerateSwapchainImages(x.fade.chain, 0, &in, nullptr);
					std::vector<XrSwapchainImageVulkan2KHR> imgs(in, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
					a.xrEnumerateSwapchainImages(x.fade.chain, in, &in, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
					for (const auto& img : imgs)
						if (auto t = GSTextureVK::Adopt(img.image, GSTexture::RenderTarget, GSTexture::Format::Color,
								static_cast<int>(ci.width), static_cast<int>(ci.height), 1, VK_FORMAT_R8G8B8A8_UNORM))
							x.fade.images.push_back(std::move(t));
					if (x.fade.images.size() != in)
					{
						x.fade.images.clear();
						a.xrDestroySwapchain(x.fade.chain);
						x.fade.chain = XR_NULL_HANDLE;
					}
				}
			}
			VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
			fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
			for (VkFence& f : x.fences)
				if (vkCreateFence(x.device, &fi, nullptr, &f) != VK_SUCCESS)
					return false;
			return true;
		}

		void Recentre(XrTime t)
		{
			XrSpace local = XR_NULL_HANDLE;
			XrReferenceSpaceCreateInfo plain{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
			plain.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
			plain.poseInReferenceSpace.orientation.w = 1;
			if (XR_FAILED(a.xrCreateReferenceSpace(x.session, &plain, &local)))
				return;
			XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
			if (XR_SUCCEEDED(a.xrLocateSpace(x.view, local, t, &head)) && (head.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
				(head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
			{
				const XrQuaternionf q = head.pose.orientation;
				// The head's forward (-z), flattened, as a yaw about +y.
				const double fx = -2.0 * (q.x * q.z + q.y * q.w), fz = -(1.0 - 2.0 * (q.x * q.x + q.y * q.y));
				const double yaw = std::atan2(-fx, -fz);
				XrReferenceSpaceCreateInfo ci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
				ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
				ci.poseInReferenceSpace.orientation = {0, static_cast<float>(std::sin(yaw / 2)), 0, static_cast<float>(std::cos(yaw / 2))};
				ci.poseInReferenceSpace.position = head.pose.position;
				XrSpace next = XR_NULL_HANDLE;
				if (XR_SUCCEEDED(a.xrCreateReferenceSpace(x.session, &ci, &next)))
				{
					a.xrDestroySpace(x.play);
					x.play = next;
					NoteRecentred();
					std::fprintf(stderr, "[vr] recentred: yaw %.1f deg, head at %.2f %.2f %.2f\n", yaw * 57.2958, head.pose.position.x,
						head.pose.position.y, head.pose.position.z);
				}
			}
			a.xrDestroySpace(local);
		}

		// ---- the controllers as one gamepad (docs/VR_ARCHITECTURE.md, Controls) ----
		// GHR's own pad layout on the Frame profile: the right controller's A, B, X, Y are the face buttons, the left's
		// D-pad the D-pad, View Back (Select), Menu Start, bumpers the shoulders (L1, R1), triggers the triggers (L2,
		// R2), sticks and their clicks. Grips aren't bound. Paired controls are one action with a subaction path per hand
		// to keep the count low. Bits and axes as Stereo.h's Pad.
		enum PadBit
		{
			kSouth = 0, kEast = 1, kWest = 2, kNorth = 3, kBack = 4, kStart = 6, kLStick = 7, kRStick = 8,
			kLShoulder = 9, kRShoulder = 10, kUp = 11, kDown = 12, kLeft = 13, kRight = 14,
			// arming bits for the analog controls (Pad never carries these)
			kArmLStick = 16, kArmRStick = 17, kArmLT = 18, kArmRT = 19
		};

		struct PadRaw
		{
			uint32_t buttons = 0;
			float axes[6] = {};
		};

		struct PadActions
		{
			XrActionSet set = XR_NULL_HANDLE;
			XrPath hands[2] = {XR_NULL_PATH, XR_NULL_PATH};
			XrAction stick = XR_NULL_HANDLE, stick_click = XR_NULL_HANDLE, bumper = XR_NULL_HANDLE, trigger = XR_NULL_HANDLE,
					 haptic = XR_NULL_HANDLE;                                                                                // per hand
			XrAction a = XR_NULL_HANDLE, b = XR_NULL_HANDLE, x = XR_NULL_HANDLE, y = XR_NULL_HANDLE, menu = XR_NULL_HANDLE; // right
			XrAction up = XR_NULL_HANDLE, down = XR_NULL_HANDLE, left = XR_NULL_HANDLE, right = XR_NULL_HANDLE,
					 view = XR_NULL_HANDLE; // left
			bool attached = false;
			double attached_at = -1;
		} g_act;

		// Written by the eye thread, taken by the game's input thread.
		std::mutex g_pad_mutex;
		Pad g_pad_out;
		float g_rumble[2] = {}; // large, small (the game's motors on pad 1)

		// The eye thread's own.
		struct PadLoop
		{
			bool live = false;
			uint32_t armed = 0; // controls seen released since input went live: a held one doesn't act until let go
			uint32_t last_buttons = 0;
			int last_axes[6] = {};
			int logged = 0;
			float sent[2] = {};
			double sent_at[2] = {};
			bool profiles_logged = false;
			// PS2X_VR_PAD_SCRIPT (diagnostic): scripted action values in place of the controllers'
			std::string script;
			double script_check = 0;
			struct Step
			{
				PadRaw raw;
				double seconds = 0;
				std::string text;
			};
			std::vector<Step> steps;
			size_t step = 0;
			double step_at = 0;
		} g_pl;

		XrPath ToPath(const char* s)
		{
			XrPath p = XR_NULL_PATH;
			a.xrStringToPath(x.instance, s, &p);
			return p;
		}

		bool MakeAction(XrAction& out, const char* name, const char* loc, XrActionType type, bool hands)
		{
			XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
			ci.actionType = type;
			std::snprintf(ci.actionName, sizeof(ci.actionName), "%s", name);
			std::snprintf(ci.localizedActionName, sizeof(ci.localizedActionName), "%s", loc);
			if (hands)
			{
				ci.countSubactionPaths = 2;
				ci.subactionPaths = g_act.hands;
			}
			return Ok(a.xrCreateAction(g_act.set, &ci, &out), name);
		}

		bool Suggest(const std::vector<std::pair<XrAction, const char*>>& binds, const char* what)
		{
			std::vector<XrActionSuggestedBinding> list;
			for (const auto& [act, path] : binds)
				list.push_back({act, ToPath(path)});
			XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
			s.interactionProfile = ToPath("/interaction_profiles/valve/frame_controller_valve");
			s.suggestedBindings = list.data();
			s.countSuggestedBindings = static_cast<uint32_t>(list.size());
			const XrResult r = a.xrSuggestInteractionProfileBindings(x.instance, &s);
			char name[XR_MAX_RESULT_STRING_SIZE] = {};
			if (XR_FAILED(a.xrResultToString(x.instance, r, name)))
				std::snprintf(name, sizeof(name), "%d", static_cast<int>(r));
			std::fprintf(stderr, "[openxr] suggest /interaction_profiles/valve/frame_controller_valve (%zu bindings, %s): %s\n", list.size(),
				what, name);
			return XR_SUCCEEDED(r);
		}

		// XR_EXT_eye_gaze_interaction: its own action set with the gaze pose, attached with the controllers' (attach works
		// once per session), a space for the pose, and the eye thread's sample state.
		struct GazeActions
		{
			XrActionSet set = XR_NULL_HANDLE;
			XrAction pose = XR_NULL_HANDLE;
			XrSpace space = XR_NULL_HANDLE;
			bool attached = false;
			// The light noise filter (eye thread): the last filtered tangents per eye.
			bool filtered = false;
			float ftx[2] = {}, fty[2] = {};
			bool last_valid = false;
			int logged = 0;
			// Since the last summary line.
			uint64_t frames = 0, valid = 0, aged = 0;
			double age_ms = 0, age_max = 0, log_at = 0;
			// With XR_KHR_convert_timespec_time: how far ahead the display time is from now, and how old the sample is now.
			uint64_t timed_now = 0;
			double ahead_ms = 0, behind_ms = 0;
		} g_gz;

		// PS2X_VR_GAZE_TEST (diagnostic, environment only): a made-up gaze in place of the tracker's, for unattended runs
		// (nobody wearing means no gaze). "<x>,<y>": fixed, degrees right and up of the head's forward (as tangents of a
		// picture plane). "wander[:<ax>,<ay>[:<dwell>]]": fixations at pseudo-random points within +-ax, +-ay degrees
		// (default 35, 30), dwell seconds each (0.5), jumping between them like saccades, with 0.3 degrees of jitter.
		// "sweep[:<ax>,<ay>[:<period>]]": a smooth path across +-ax, +-ay (35, 30) over period seconds (4) across, and
		// 1.618 times that up and down. "off": no valid gaze. "file:<path>": one of those read from the file, and again
		// whenever it changes (lost until it's there). PS2X_VR_GAZE_TEST_DROP="<at>:<for>[,<at>:<for>...]": the gaze is
		// invalid for those windows (seconds since the session started).
		struct GazeTest
		{
			int mode = 0; // 0 off, 1 fixed, 2 wander, 3 sweep, 4 lost ("off" in a file)
			float x = 0, y = 0, ax = 35, ay = 30, t = 0.5f;
			std::vector<std::pair<double, double>> drops;
			double t0 = 0;
			std::string file, spec; // "file:<path>": the spec is read from there, and again whenever it changes
			double checked = 0;
		} g_gzt;

		void ParseGazeSpec(const std::string& v)
		{
			g_gzt.mode = 0;
			g_gzt.ax = 35;
			g_gzt.ay = 30;
			const auto args = [&](size_t from, float defT) {
				g_gzt.t = defT;
				if (from < v.size())
					std::sscanf(v.c_str() + from, ":%f,%f:%f", &g_gzt.ax, &g_gzt.ay, &g_gzt.t);
			};
			if (v.rfind("wander", 0) == 0)
				g_gzt.mode = 2, args(6, 0.5f);
			else if (v.rfind("sweep", 0) == 0)
				g_gzt.mode = 3, args(5, 4.0f);
			else if (v.rfind("off", 0) == 0)
				g_gzt.mode = 4;
			else if (std::sscanf(v.c_str(), "%f,%f", &g_gzt.x, &g_gzt.y) == 2)
				g_gzt.mode = 1;
			g_gzt.spec = v;
		}

		// Eye thread: a file spec that changed since the last look (every 0.25 s).
		void PollGazeFile()
		{
			const double now = NowS();
			if (g_gzt.file.empty() || now - g_gzt.checked < 0.25)
				return;
			g_gzt.checked = now;
			std::FILE* f = std::fopen(g_gzt.file.c_str(), "rb");
			if (!f)
				return;
			char buf[128] = {};
			const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
			std::fclose(f);
			std::string v(buf, n);
			while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' '))
				v.pop_back();
			if (v != g_gzt.spec)
			{
				ParseGazeSpec(v);
				std::fprintf(stderr, "[vr-gaze] injected gaze now %s (mode %d)\n", v.c_str(), g_gzt.mode);
			}
		}

		void ParseGazeTest()
		{
			g_gzt = GazeTest{};
			const std::string v = Env("PS2X_VR_GAZE_TEST", "");
			if (v.empty() || v == "0")
				return;
			g_gzt.t0 = NowS();
			if (v.rfind("file:", 0) == 0)
			{
				g_gzt.file = v.substr(5);
				g_gzt.mode = 4; // lost until the file says otherwise
				g_gzt.spec = "off";
			}
			else
				ParseGazeSpec(v);
			const std::string d = Env("PS2X_VR_GAZE_TEST_DROP", "");
			for (size_t p = 0; p < d.size();)
			{
				double at = 0, len = 0;
				if (std::sscanf(d.c_str() + p, "%lf:%lf", &at, &len) == 2)
					g_gzt.drops.push_back({at, len});
				const size_t c = d.find(',', p);
				p = c == std::string::npos ? d.size() : c + 1;
			}
			std::fprintf(stderr, "[vr-gaze] injected gaze (diagnostic): %s, %zu dropout window(s)\n", v.c_str(), g_gzt.drops.size());
		}

		// The injected gaze at time t: false inside a dropout window. Degrees right and up.
		bool InjectedGaze(double t, double& dx, double& dy)
		{
			const double s = t - g_gzt.t0;
			if (g_gzt.mode == 4)
				return false;
			for (const auto& [at, len] : g_gzt.drops)
				if (s >= at && s < at + len)
					return false;
			const auto hash = [](uint64_t k) {
				k ^= k >> 33;
				k *= 0xff51afd7ed558ccdull;
				k ^= k >> 33;
				k *= 0xc4ceb9fe1a85ec53ull;
				k ^= k >> 33;
				return static_cast<double>(k & 0xFFFFFF) / static_cast<double>(0xFFFFFF); // 0..1
			};
			if (g_gzt.mode == 1)
			{
				dx = g_gzt.x;
				dy = g_gzt.y;
			}
			else if (g_gzt.mode == 2)
			{
				const uint64_t k = static_cast<uint64_t>(std::max(0.0, s) / std::max(0.05f, g_gzt.t));
				dx = (2 * hash(k * 2 + 1) - 1) * g_gzt.ax;
				dy = (2 * hash(k * 2 + 2) - 1) * g_gzt.ay;
				const uint64_t j = static_cast<uint64_t>(s * 90.0);
				dx += (hash(j * 2 + 77) - 0.5) * 0.6;
				dy += (hash(j * 2 + 78) - 0.5) * 0.6;
			}
			else
			{
				const double w = 2 * 3.14159265358979 * s / std::max(0.2f, g_gzt.t);
				dx = g_gzt.ax * std::sin(w);
				dy = g_gzt.ay * std::sin(w / 1.618);
			}
			return true;
		}

		// v rotated by q (or by its inverse).
		void Rotate(const XrQuaternionf& q, const double v[3], double out[3], bool inverse)
		{
			const double qx = inverse ? -q.x : q.x, qy = inverse ? -q.y : q.y, qz = inverse ? -q.z : q.z, qw = q.w;
			const double tx = 2 * (qy * v[2] - qz * v[1]), ty = 2 * (qz * v[0] - qx * v[2]), tz = 2 * (qx * v[1] - qy * v[0]);
			out[0] = v[0] + qw * tx + (qy * tz - qz * ty);
			out[1] = v[1] + qw * ty + (qz * tx - qx * tz);
			out[2] = v[2] + qw * tz + (qx * ty - qy * tx);
		}

		// Eye thread, with each frame's eye views: where the eyes look at display time t (0: no time to locate at, the
		// paced standby frames), as each eye's picture tangents. The tracker's gaze pose is located in the same space as
		// the views. Its direction goes into each eye's own frame, ignoring vergence (the eyes' different positions).
		// Light noise filtering: a one-pole filter per frame (0.6 of the way to each new sample), skipped for jumps over
		// 4 degrees (saccades) so it doesn't add lag where it matters.
		Gaze ReadGaze(const XrView views[2], XrTime t)
		{
			Gaze g;
			GazeActions& z = g_gz;
			double dir[3] = {0, 0, -1}; // in the views' space
			bool valid = false;
			double age = -1;
			PollGazeFile();
			if (g_gzt.mode)
			{
				double dx = 0, dy = 0;
				valid = InjectedGaze(NowS(), dx, dy);
				const double h[3] = {std::tan(dx * 3.14159265358979 / 180.0), std::tan(dy * 3.14159265358979 / 180.0), -1.0};
				Rotate(views[0].pose.orientation, h, dir, false);
				g.injected = true;
			}
			else if (z.attached && t)
			{
				XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
				XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
				gi.action = z.pose;
				XrEyeGazeSampleTimeEXT st{XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT};
				XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
				loc.next = &st;
				if (XR_SUCCEEDED(a.xrGetActionStatePose(x.session, &gi, &ps)) && ps.isActive &&
					XR_SUCCEEDED(a.xrLocateSpace(z.space, x.play, t, &loc)) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
					(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT))
				{
					const double f[3] = {0, 0, -1};
					Rotate(loc.pose.orientation, f, dir, false);
					valid = true;
					if (st.time > 0)
					{
						age = static_cast<double>(t - st.time) * 1e-6;
						timespec ts{};
						XrTime now_xr = 0;
						if (a.convert_timespec && clock_gettime(CLOCK_MONOTONIC, &ts) == 0 &&
							XR_SUCCEEDED(a.convert_timespec(x.instance, &ts, &now_xr)) && now_xr > 0)
						{
							z.timed_now++;
							z.ahead_ms += static_cast<double>(t - now_xr) * 1e-6;
							z.behind_ms += static_cast<double>(now_xr - st.time) * 1e-6;
						}
					}
				}
			}
			if (valid)
			{
				for (int e = 0; e < 2; e++)
				{
					double d[3];
					Rotate(views[e].pose.orientation, dir, d, true);
					if (!(-d[2] > 0.2))
					{
						valid = false;
						break;
					}
					g.tx[e] = static_cast<float>(d[0] / -d[2]);
					g.ty[e] = static_cast<float>(d[1] / -d[2]);
				}
			}
			g.valid = valid;
			if (valid)
			{
				const double jump = z.filtered ? std::hypot(std::atan(g.tx[0]) - std::atan(z.ftx[0]), std::atan(g.ty[0]) - std::atan(z.fty[0])) : 1.0;
				for (int e = 0; e < 2; e++)
				{
					if (z.filtered && jump < 4.0 / 57.29578)
					{
						z.ftx[e] += 0.6f * (g.tx[e] - z.ftx[e]);
						z.fty[e] += 0.6f * (g.ty[e] - z.fty[e]);
					}
					else
					{
						z.ftx[e] = g.tx[e];
						z.fty[e] = g.ty[e];
					}
					g.tx[e] = z.ftx[e];
					g.ty[e] = z.fty[e];
				}
			}
			z.filtered = valid;
			// The log: changes of validity (the first 40), and every 10 s how often it was valid and how old the samples were.
			const double now = NowS();
			z.frames++;
			z.valid += valid;
			if (age >= 0)
			{
				z.aged++;
				z.age_ms += age;
				z.age_max = std::max(z.age_max, age);
			}
			if (valid != z.last_valid && z.logged < 40)
			{
				z.logged++;
				std::fprintf(stderr, "[vr-gaze] gaze %s%s (left eye %.1f, %.1f degrees)\n", valid ? "valid" : "lost", g.injected ? " (injected)" : "",
					std::atan(g.tx[0]) * 57.29578, std::atan(g.ty[0]) * 57.29578);
			}
			z.last_valid = valid;
			if (now - z.log_at > 10.0)
			{
				if (z.log_at > 0 && (z.attached || g_gzt.mode))
					std::fprintf(stderr, "[vr-gaze] last %.0f s: gaze valid in %llu of %llu eye frames%s; sample age %.1f ms average, %.1f max (%llu samples timed): "
										 "the display time %.1f ms ahead of now, the sample %.1f ms old now (%llu)\n",
						now - z.log_at, static_cast<unsigned long long>(z.valid), static_cast<unsigned long long>(z.frames),
						g_gzt.mode ? " (injected)" : "", z.aged ? z.age_ms / z.aged : 0.0, z.age_max, static_cast<unsigned long long>(z.aged),
						z.timed_now ? z.ahead_ms / z.timed_now : 0.0, z.timed_now ? z.behind_ms / z.timed_now : 0.0, static_cast<unsigned long long>(z.timed_now));
				z.log_at = now;
				z.frames = z.valid = z.aged = z.timed_now = 0;
				z.age_ms = z.age_max = z.ahead_ms = z.behind_ms = 0;
			}
			return g;
		}

		bool MakePadActions();
		bool MakeGazeActions();

		// After the session is made, before the eye thread: the gaze's action set (when the extension's on) and the
		// controllers', attached together once.
		void CreatePadActions()
		{
			const bool pad = x.has_frame_profile && MakePadActions();
			const bool gaze = x.has_gaze && MakeGazeActions();
			XrActionSet sets[2];
			uint32_t n = 0;
			if (pad)
				sets[n++] = g_act.set;
			if (gaze)
				sets[n++] = g_gz.set;
			if (!n)
				return;
			XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
			at.countActionSets = n;
			at.actionSets = sets;
			const bool attached = Ok(a.xrAttachSessionActionSets(x.session, &at), "xrAttachSessionActionSets");
			g_act.attached = pad && attached;
			g_act.attached_at = NowS();
			if (x.has_frame_profile)
				std::fprintf(stderr, "[openxr] controller actions %s\n", g_act.attached ? "attached: the controllers are the first gamepad" : "unavailable");
			if (gaze && attached)
			{
				XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
				sci.action = g_gz.pose;
				sci.poseInActionSpace.orientation.w = 1;
				g_gz.attached = Ok(a.xrCreateActionSpace(x.session, &sci, &g_gz.space), "xrCreateActionSpace (eye gaze)");
			}
			if (x.has_gaze)
				std::fprintf(stderr, "[openxr] eye gaze action %s\n", g_gz.attached ? "attached: foveation follows the gaze while it's valid" : "unavailable: fixed foveation");
		}

		bool MakeGazeActions()
		{
			XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
			std::snprintf(si.actionSetName, sizeof(si.actionSetName), "gaze");
			std::snprintf(si.localizedActionSetName, sizeof(si.localizedActionSetName), "Eye Gaze");
			si.priority = 0;
			if (!Ok(a.xrCreateActionSet(x.instance, &si, &g_gz.set), "xrCreateActionSet (eye gaze)"))
				return false;
			XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
			ci.actionType = XR_ACTION_TYPE_POSE_INPUT;
			std::snprintf(ci.actionName, sizeof(ci.actionName), "gaze");
			std::snprintf(ci.localizedActionName, sizeof(ci.localizedActionName), "Eye Gaze");
			if (!Ok(a.xrCreateAction(g_gz.set, &ci, &g_gz.pose), "xrCreateAction (eye gaze)"))
				return false;
			XrActionSuggestedBinding b{g_gz.pose, ToPath("/user/eyes_ext/input/gaze_ext/pose")};
			XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
			s.interactionProfile = ToPath("/interaction_profiles/ext/eye_gaze_interaction");
			s.suggestedBindings = &b;
			s.countSuggestedBindings = 1;
			return Ok(a.xrSuggestInteractionProfileBindings(x.instance, &s), "suggest /interaction_profiles/ext/eye_gaze_interaction");
		}

		// The Frame profile's controller actions and bindings (attached by CreatePadActions).
		bool MakePadActions()
		{
			XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
			std::snprintf(si.actionSetName, sizeof(si.actionSetName), "gamepad");
			std::snprintf(si.localizedActionSetName, sizeof(si.localizedActionSetName), "Gamepad");
			if (!Ok(a.xrCreateActionSet(x.instance, &si, &g_act.set), "xrCreateActionSet"))
				return false;
			g_act.hands[0] = ToPath("/user/hand/left");
			g_act.hands[1] = ToPath("/user/hand/right");
			const XrActionType B = XR_ACTION_TYPE_BOOLEAN_INPUT, F = XR_ACTION_TYPE_FLOAT_INPUT, V = XR_ACTION_TYPE_VECTOR2F_INPUT;
			const bool made = MakeAction(g_act.stick, "stick", "Sticks", V, true) &&
							  MakeAction(g_act.stick_click, "stick_click", "Stick Clicks (L3, R3)", B, true) &&
							  MakeAction(g_act.bumper, "bumper", "Bumpers (L1, R1)", B, true) &&
							  MakeAction(g_act.trigger, "trigger", "Triggers (L2, R2)", F, true) &&
							  MakeAction(g_act.haptic, "rumble", "Rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT, true) &&
							  MakeAction(g_act.a, "cross", "Cross", B, false) && MakeAction(g_act.b, "circle", "Circle", B, false) &&
							  MakeAction(g_act.x, "square", "Square", B, false) && MakeAction(g_act.y, "triangle", "Triangle", B, false) &&
							  MakeAction(g_act.menu, "start", "Start", B, false) &&
							  MakeAction(g_act.view, "select", "Select (Hold to Recentre)", B, false) &&
							  MakeAction(g_act.up, "dpad_up", "D-Pad Up", B, false) && MakeAction(g_act.down, "dpad_down", "D-Pad Down", B, false) &&
							  MakeAction(g_act.left, "dpad_left", "D-Pad Left", B, false) &&
							  MakeAction(g_act.right, "dpad_right", "D-Pad Right", B, false);
			if (!made)
			{
				std::fprintf(stderr, "[openxr] controller actions unavailable (an action wasn't made)\n");
				return false;
			}
			// Every path here is in tools/steam_frame/check_xr_bindings.py's component list for the Frame profile.
			std::vector<std::pair<XrAction, const char*>> binds = {
				{g_act.stick, "/user/hand/left/input/thumbstick"},
				{g_act.stick, "/user/hand/right/input/thumbstick"},
				{g_act.bumper, "/user/hand/left/input/bumper/click"},
				{g_act.bumper, "/user/hand/right/input/bumper/click"},
				{g_act.trigger, "/user/hand/left/input/trigger/value"},
				{g_act.trigger, "/user/hand/right/input/trigger/value"},
				{g_act.haptic, "/user/hand/left/output/haptic"},
				{g_act.haptic, "/user/hand/right/output/haptic"},
				{g_act.a, "/user/hand/right/input/a/click"},
				{g_act.b, "/user/hand/right/input/b/click"},
				{g_act.x, "/user/hand/right/input/x/click"},
				{g_act.y, "/user/hand/right/input/y/click"},
				{g_act.menu, "/user/hand/right/input/menu/click"},
				{g_act.view, "/user/hand/left/input/view/click"},
				{g_act.up, "/user/hand/left/input/dpad_up/click"},
				{g_act.down, "/user/hand/left/input/dpad_down/click"},
				{g_act.left, "/user/hand/left/input/dpad_left/click"},
				{g_act.right, "/user/hand/left/input/dpad_right/click"},
			};
			auto clicks = binds;
			clicks.push_back({g_act.stick_click, "/user/hand/left/input/thumbstick/click"});
			clicks.push_back({g_act.stick_click, "/user/hand/right/input/thumbstick/click"});
			// One path the profile lacks refuses the whole profile: without the stick clicks if they're the trouble.
			if (!Suggest(clicks, "with the stick clicks") && !Suggest(binds, "without the stick clicks"))
			{
				std::fprintf(stderr, "[openxr] controller actions unavailable (the Frame profile refused)\n");
				return false;
			}
			return true;
		}

		void DestroyPadActions()
		{
			if (g_gz.space)
				a.xrDestroySpace(g_gz.space);
			if (g_gz.set)
				a.xrDestroyActionSet(g_gz.set);
			g_gz = GazeActions{};
			if (g_act.set)
				a.xrDestroyActionSet(g_act.set);
			g_act = PadActions{};
			g_pl = PadLoop{};
			std::lock_guard<std::mutex> lock(g_pad_mutex);
			g_pad_out = Pad{};
			g_rumble[0] = g_rumble[1] = 0;
		}

		void LogProfiles(const char* why)
		{
			if (!g_act.attached)
				return;
			std::string line;
			for (int h = 0; h < 2; h++)
			{
				XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
				char name[XR_MAX_PATH_LENGTH] = "none";
				uint32_t n = 0;
				const XrResult r = a.xrGetCurrentInteractionProfile(x.session, g_act.hands[h], &st);
				if (XR_FAILED(r))
					std::snprintf(name, sizeof(name), "error %d", static_cast<int>(r));
				else if (st.interactionProfile != XR_NULL_PATH)
					a.xrPathToString(x.instance, st.interactionProfile, sizeof(name), &n, name);
				line += h == 0 ? " left " : ", right ";
				line += name;
			}
			std::fprintf(stderr, "[openxr] active interaction profile (%s):%s\n", why, line.c_str());
		}

		// PS2X_VR_PAD_SCRIPT=<file> (diagnostic): when the file appears the eye thread reads it, deletes it and plays it
		// as the controllers' action values, through the same snapshot as real presses. Tokens are <controls>:<ms>, the
		// controls joined by '+': a b x y lb rb lt rt ls rs view menu up down left right, and lx= ly= rx= ry= with a
		// value (OpenXR's sign: y up positive). "wait:<ms>" holds nothing.
		bool ParseStep(const std::string& token, PadLoop::Step& step)
		{
			const size_t colon = token.rfind(':');
			const std::string controls = colon == std::string::npos ? token : token.substr(0, colon);
			step.seconds = (colon == std::string::npos ? 200.0 : std::atof(token.c_str() + colon + 1)) / 1000.0;
			step.text = token;
			if (controls == "wait")
				return true;
			size_t at = 0;
			while (at <= controls.size())
			{
				const size_t plus = std::min(controls.find('+', at), controls.size());
				const std::string c = controls.substr(at, plus - at);
				at = plus + 1;
				const size_t eq = c.find('=');
				const std::string name = c.substr(0, eq);
				const float v = eq == std::string::npos ? 1.0f : static_cast<float>(std::atof(c.c_str() + eq + 1));
				static const std::pair<const char*, int> kButtons[] = {{"a", kSouth}, {"b", kEast}, {"x", kWest}, {"y", kNorth},
					{"view", kBack}, {"menu", kStart}, {"ls", kLStick}, {"rs", kRStick}, {"lb", kLShoulder}, {"rb", kRShoulder},
					{"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight}};
				bool known = false;
				for (const auto& [n, bit] : kButtons)
					if (name == n)
						step.raw.buttons |= 1u << bit, known = true;
				if (name == "lx") step.raw.axes[0] = v, known = true;
				if (name == "ly") step.raw.axes[1] = -v, known = true;
				if (name == "rx") step.raw.axes[2] = v, known = true;
				if (name == "ry") step.raw.axes[3] = -v, known = true;
				if (name == "lt") step.raw.axes[4] = v, known = true;
				if (name == "rt") step.raw.axes[5] = v, known = true;
				if (!known)
					return false;
			}
			return true;
		}

		// The scripted step now, if a script plays.
		const PadRaw* ScriptStep(double now)
		{
			PadLoop& p = g_pl;
			if (p.script.empty())
				return nullptr;
			if (p.step >= p.steps.size() && now - p.script_check > 0.25)
			{
				p.script_check = now;
				if (FILE* f = std::fopen(p.script.c_str(), "r"))
				{
					std::string text;
					char buf[512];
					size_t n;
					while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
						text.append(buf, n);
					std::fclose(f);
					std::remove(p.script.c_str());
					p.steps.clear();
					p.step = 0;
					size_t at = 0;
					while ((at = text.find_first_not_of(" \t\r\n", at)) != std::string::npos)
					{
						const size_t end = std::min(text.find_first_of(" \t\r\n", at), text.size());
						PadLoop::Step s;
						if (ParseStep(text.substr(at, end - at), s))
							p.steps.push_back(s);
						else
							std::fprintf(stderr, "[vr-pad] script: unknown step %s\n", text.substr(at, end - at).c_str());
						at = end;
					}
					p.step_at = now;
					std::fprintf(stderr, "[vr-pad] script: %zu steps\n", p.steps.size());
				}
			}
			while (p.step < p.steps.size() && now - p.step_at >= p.steps[p.step].seconds)
			{
				p.step_at += p.steps[p.step].seconds;
				p.step++;
			}
			if (p.step >= p.steps.size())
				return nullptr;
			return &p.steps[p.step].raw;
		}

		void ReadActions(PadRaw& raw)
		{
			XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
			const auto boolean = [&](XrAction act, int hand) {
				gi.action = act;
				gi.subactionPath = hand >= 0 ? g_act.hands[hand] : XR_NULL_PATH;
				XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
				return XR_SUCCEEDED(a.xrGetActionStateBoolean(x.session, &gi, &s)) && s.isActive && s.currentState;
			};
			const auto scalar = [&](XrAction act, int hand) {
				gi.action = act;
				gi.subactionPath = g_act.hands[hand];
				XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
				return XR_SUCCEEDED(a.xrGetActionStateFloat(x.session, &gi, &s)) && s.isActive ? s.currentState : 0.0f;
			};
			const auto vec = [&](int hand, float& vx, float& vy) {
				gi.action = g_act.stick;
				gi.subactionPath = g_act.hands[hand];
				XrActionStateVector2f s{XR_TYPE_ACTION_STATE_VECTOR2F};
				if (XR_SUCCEEDED(a.xrGetActionStateVector2f(x.session, &gi, &s)) && s.isActive)
					vx = s.currentState.x, vy = -s.currentState.y; // the game's y is down
			};
			const std::pair<XrAction, int> rightButtons[] = {{g_act.a, kSouth}, {g_act.b, kEast}, {g_act.x, kWest}, {g_act.y, kNorth},
				{g_act.menu, kStart}};
			const std::pair<XrAction, int> leftButtons[] = {{g_act.view, kBack}, {g_act.up, kUp}, {g_act.down, kDown}, {g_act.left, kLeft},
				{g_act.right, kRight}};
			for (const auto& [act, bit] : rightButtons)
				raw.buttons |= boolean(act, -1) ? 1u << bit : 0u;
			for (const auto& [act, bit] : leftButtons)
				raw.buttons |= boolean(act, -1) ? 1u << bit : 0u;
			raw.buttons |= boolean(g_act.stick_click, 0) ? 1u << kLStick : 0u;
			raw.buttons |= boolean(g_act.stick_click, 1) ? 1u << kRStick : 0u;
			raw.buttons |= boolean(g_act.bumper, 0) ? 1u << kLShoulder : 0u;
			raw.buttons |= boolean(g_act.bumper, 1) ? 1u << kRShoulder : 0u;
			vec(0, raw.axes[0], raw.axes[1]);
			vec(1, raw.axes[2], raw.axes[3]);
			raw.axes[4] = std::clamp(scalar(g_act.trigger, 0), 0.0f, 1.0f);
			raw.axes[5] = std::clamp(scalar(g_act.trigger, 1), 0.0f, 1.0f);
		}

		void Haptic(int hand, float amplitude)
		{
			XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
			hi.action = g_act.haptic;
			hi.subactionPath = g_act.hands[hand];
			if (amplitude <= 0)
			{
				a.xrStopHapticFeedback(x.session, &hi);
				return;
			}
			XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
			v.amplitude = std::min(amplitude, 1.0f);
			v.duration = 150'000'000; // refreshed while it runs, so it stops by itself if we do
			v.frequency = XR_FREQUENCY_UNSPECIFIED;
			a.xrApplyHapticFeedback(x.session, &hi, reinterpret_cast<const XrHapticBaseHeader*>(&v));
		}

		// Eye thread, each frame after xrWaitFrame: sync the actions, gate them, publish the snapshot, drive the haptics.
		void SyncPad()
		{
			if (!g_act.attached)
			{
				// No controllers: the gaze alone, while input is live.
				if (g_gz.attached && (x.state.load() == XR_SESSION_STATE_FOCUSED || x.force))
				{
					XrActiveActionSet gs{g_gz.set, XR_NULL_PATH};
					XrActionsSyncInfo gi{XR_TYPE_ACTIONS_SYNC_INFO};
					gi.countActiveActionSets = 1;
					gi.activeActionSets = &gs;
					a.xrSyncActions(x.session, &gi);
				}
				return;
			}
			PadLoop& p = g_pl;
			const double now = NowS();
			if (!p.profiles_logged && now - g_act.attached_at > 2.0)
			{
				p.profiles_logged = true;
				LogProfiles("2 s after attaching");
			}
			const bool focused = x.state.load() == XR_SESSION_STATE_FOCUSED;
			const bool live = focused || x.force;
			if (live != p.live)
			{
				p.live = live;
				p.armed = 0;
				std::fprintf(stderr, "[vr-pad] %s\n", live ? "controllers live as the first gamepad" : "not focused: controller input ignored");
			}
			PadRaw raw;
			XrActiveActionSet as[2] = {{g_act.set, XR_NULL_PATH}, {g_gz.set, XR_NULL_PATH}};
			XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
			si.countActiveActionSets = g_gz.attached ? 2 : 1; // the gaze syncs with the controllers, in one call
			si.activeActionSets = as;
			if (live && a.xrSyncActions(x.session, &si) == XR_SUCCESS)
				ReadActions(raw);
			if (const PadRaw* s = ScriptStep(now); s && live)
			{
				raw.buttons |= s->buttons;
				for (int i = 0; i < 6; i++)
					if (s->axes[i] != 0)
						raw.axes[i] = s->axes[i];
			}
			// A control acts only once it has been seen released since input went live (focus back, the session's
			// start): a button held through the system menu doesn't press, a pushed stick doesn't walk.
			Pad out;
			out.live = live;
			if (live)
			{
				for (int b = 0; b <= kRight; b++)
					if (!(raw.buttons & (1u << b)))
						p.armed |= 1u << b;
				if (std::hypot(raw.axes[0], raw.axes[1]) < 0.3f)
					p.armed |= 1u << kArmLStick;
				if (std::hypot(raw.axes[2], raw.axes[3]) < 0.3f)
					p.armed |= 1u << kArmRStick;
				if (raw.axes[4] < 0.15f)
					p.armed |= 1u << kArmLT;
				if (raw.axes[5] < 0.15f)
					p.armed |= 1u << kArmRT;
				out.buttons = raw.buttons & p.armed & 0xFFFFu;
				const int arm[6] = {kArmLStick, kArmLStick, kArmRStick, kArmRStick, kArmLT, kArmRT};
				for (int i = 0; i < 6; i++)
					out.axes[i] = (p.armed & (1u << arm[i])) ? std::clamp(raw.axes[i], i >= 4 ? 0.0f : -1.0f, 1.0f) : 0.0f;
			}
			// The log: every change while a script plays, the first 60 otherwise (a wear test's presses).
			int coarse[6];
			for (int i = 0; i < 6; i++)
				coarse[i] = static_cast<int>(std::lround(out.axes[i] * 4));
			if ((out.buttons != p.last_buttons || !std::equal(coarse, coarse + 6, p.last_axes)) && (!p.script.empty() || p.logged < 60))
			{
				p.logged++;
				std::fprintf(stderr, "[vr-pad] buttons 0x%04x sticks %.2f %.2f %.2f %.2f triggers %.2f %.2f\n", out.buttons, out.axes[0],
					out.axes[1], out.axes[2], out.axes[3], out.axes[4], out.axes[5]);
			}
			p.last_buttons = out.buttons;
			std::copy(coarse, coarse + 6, p.last_axes);
			float rumble[2];
			{
				std::lock_guard<std::mutex> lock(g_pad_mutex);
				g_pad_out = out;
				rumble[0] = g_rumble[0];
				rumble[1] = g_rumble[1];
			}
			// The game's motors (and the recentre buzz) on the controllers: large on the left, small on the right.
			for (int h = 0; h < 2; h++)
			{
				const float want = live ? rumble[h] : 0.0f;
				if (want > 0.02f)
				{
					if (std::fabs(want - p.sent[h]) > 0.02f || now - p.sent_at[h] > 0.05)
					{
						Haptic(h, want);
						p.sent[h] = want;
						p.sent_at[h] = now;
					}
				}
				else if (p.sent[h] > 0)
				{
					Haptic(h, 0);
					p.sent[h] = 0;
				}
			}
		}

		// Visible or focused means the headset is on someone's head: unworn runs, forced or not, stay SYNCHRONIZED (3)
		// the whole run (every round 7 run); round 8's went 4 then 5 when the user put it on. A test run must never play
		// into a wearer's hands: the script stops now and the game quits cleanly (main.cpp's guard, through Hold() == 2).
		void TripTestGuard(int state, const char* why)
		{
			if (x.test_settings.empty() || x.worn_test)
				return;
			x.worn_test = true;
			g_pl.steps.clear();
			g_pl.script.clear();
			for (int i = 0; i < 3; i++)
				std::fprintf(stderr, "[vr] SAFETY: session state %d (someone is wearing the headset%s) during a test run (%s): scripted input stopped, the game quits\n",
					state, why, x.test_settings.c_str());
			std::fflush(stderr);
		}

		void PollEvents()
		{
			XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
			while (a.xrPollEvent(x.instance, &ev) == XR_SUCCESS)
			{
				if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
				{
					const auto* sc = reinterpret_cast<const XrEventDataSessionStateChanged*>(&ev);
					x.state = sc->state;
					std::fprintf(stderr, "[vr] session state %d\n", static_cast<int>(sc->state));
					if (sc->state == XR_SESSION_STATE_READY)
					{
						XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
						bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
						if (Ok(a.xrBeginSession(x.session, &bi), "xrBeginSession"))
							x.running = true;
					}
					else if (sc->state == XR_SESSION_STATE_STOPPING)
					{
						a.xrEndSession(x.session);
						x.running = false;
					}
					else if (sc->state == XR_SESSION_STATE_EXITING || sc->state == XR_SESSION_STATE_LOSS_PENDING)
					{
						x.running = false;
						x.quit = true;
					}
					if (sc->state == XR_SESSION_STATE_VISIBLE || sc->state == XR_SESSION_STATE_FOCUSED)
						TripTestGuard(static_cast<int>(sc->state), "");
					if (sc->state == XR_SESSION_STATE_FOCUSED)
						x.focused_since = NowS();
					else
						x.focused_since = -1;
				}
				else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED)
					LogProfiles("changed");
				else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING)
					x.recentre_pending = true; // a system recentre: take it the same way
				else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING)
					x.quit = true;
				ev = {XR_TYPE_EVENT_DATA_BUFFER};
			}
			// PS2X_VR_GUARD_SELFTEST=<s> (diagnostic): trips the guard that long after the session starts, as if someone
			// put the headset on, to check the whole path unattended.
			if (x.guard_selftest_at > 0 && NowS() >= x.guard_selftest_at)
			{
				x.guard_selftest_at = 0;
				TripTestGuard(XR_SESSION_STATE_FOCUSED, ": the guard's self-test");
			}
		}

		// PS2X_VR_HEAD_PATH=1 (round 15, forced runs only): a scripted head for the world-steadiness measure, in a 30 s
		// cycle from the session's start: 4 s still; 12 s of smooth turning, yaw 40 degrees either way every 4 s (63
		// degrees a second at the middle) with pitch 12 degrees either way every 5.3 s; 12 s of sharp turns, 0.3 s each
		// (minimum-jerk, 50 to 80 degrees: 310 to 500 degrees a second at the peak) with 1.2 s held between; 2 s still.
		// Degrees, yaw left positive, pitch up.
		void HeadPath(double t, double& yaw, double& pitch)
		{
			const double c = std::fmod(std::max(0.0, t), 30.0);
			yaw = pitch = 0;
			if (c >= 4.0 && c < 16.0)
			{
				const double u = c - 4.0;
				yaw = 40.0 * std::sin(2.0 * 3.14159265358979 * u / 4.0);
				pitch = 12.0 * std::sin(2.0 * 3.14159265358979 * u / 5.3);
			}
			else if (c >= 16.0 && c < 28.0)
			{
				static const double stops[] = {0, 50, -30, 40, -40, 20, -30, 30, 0};
				const double u = c - 16.0;
				const int k = std::min(7, static_cast<int>(u / 1.5));
				const double v = std::clamp((u - 1.5 * k) / 0.3, 0.0, 1.0);
				const double s = v * v * v * (10.0 - 15.0 * v + 6.0 * v * v);
				yaw = stops[k] + (stops[k + 1] - stops[k]) * s;
			}
		}

		// The synthetic head of a forced (standby) run: yaw about +y and pitch about +x, the eyes the IPD apart.
		void Synthetic(XrView views[2], double t)
		{
			double yaw = x.diag_yaw, pitchDeg = x.diag_pitch;
			if (x.swing_deg > 0 && x.swing_s > 0)
				yaw += x.swing_deg * std::sin(2.0 * 3.14159265358979 * t / x.swing_s);
			if (x.head_path)
			{
				if (x.head_path_t0 < 0)
					x.head_path_t0 = t;
				double hy, hp;
				HeadPath(t - x.head_path_t0, hy, hp);
				yaw += hy;
				pitchDeg += hp;
			}
			const double y = yaw * 3.14159265358979 / 180.0, p = pitchDeg * 3.14159265358979 / 180.0;
			// q = yaw(y) * pitch(p)
			const double cy = std::cos(y / 2), sy = std::sin(y / 2), cp = std::cos(p / 2), sp = std::sin(p / 2);
			const XrQuaternionf q{static_cast<float>(cy * sp), static_cast<float>(sy * cp), static_cast<float>(-sy * sp), static_cast<float>(cy * cp)};
			for (int e = 0; e < 2; e++)
			{
				const double off = (e == 0 ? -0.032 : 0.032);
				// the eye offset along the head's right axis
				const double rx = 1 - 2.0 * (q.y * q.y + q.z * q.z), ry = 2.0 * (q.x * q.y + q.w * q.z), rz = 2.0 * (q.x * q.z - q.w * q.y);
				views[e].pose.orientation = q;
				views[e].pose.position = {static_cast<float>(rx * off), static_cast<float>(ry * off), static_cast<float>(rz * off)};
				if (!(views[e].fov.angleRight > views[e].fov.angleLeft))
					views[e].fov = {e == 0 ? -1.028f : -0.885f, e == 0 ? 0.885f : 1.028f, 0.864f, -1.048f}; // the Frame's, platform.md
			}
		}

		// PS2X_VR_FORCE_HZ=<hz> with PS2X_VR_FORCE_RENDER=1: in standby the runtime's xrWaitFrame returns every 100 ms, so
		// a forced run never has the eye thread's worn rate. After each standby frame this paces PS2X_VR_FORCE_HZ_SPAN
		// seconds (default 2) of eye frames from our own clock. Each does what a worn frame does on our side (the eyes for
		// the next field, the newest pair's fence waited outside the lock), and in place of xrBeginFrame/xrEndFrame
		// submits a stand-in for the compositor under the queue lock: both eyes' pictures copied once at the eye size
		// (about the reads and writes of compositing two layers). PS2X_VR_FORCE_HOLD_MS holds the lock that much longer
		// per frame, as the runtime's calls do. It doesn't have the compositor's real work, its timing or the runtime's
		// own waits.
		struct Paced
		{
			float hz = 0, span = 2, hold_ms = 0;
			bool ready = false;
			VkImage img[4] = {};
			VkDeviceMemory mem = VK_NULL_HANDLE;
			VkCommandPool pool = VK_NULL_HANDLE;
			VkCommandBuffer cmd = VK_NULL_HANDLE;
			VkFence fence = VK_NULL_HANDLE;
			VkQueryPool query = VK_NULL_HANDLE;
			double tick_ns = 1;
			bool pending = false, first = true;
		} g_paced;

		void PacedDestroy()
		{
			Paced& p = g_paced;
			if (!x.device)
				return;
			if (p.fence && p.pending)
				vkWaitForFences(x.device, 1, &p.fence, VK_TRUE, 1'000'000'000ull);
			for (VkImage& i : p.img)
				if (i)
					vkDestroyImage(x.device, i, nullptr), i = VK_NULL_HANDLE;
			if (p.mem)
				vkFreeMemory(x.device, p.mem, nullptr), p.mem = VK_NULL_HANDLE;
			if (p.pool)
				vkDestroyCommandPool(x.device, p.pool, nullptr), p.pool = VK_NULL_HANDLE;
			if (p.fence)
				vkDestroyFence(x.device, p.fence, nullptr), p.fence = VK_NULL_HANDLE;
			if (p.query)
				vkDestroyQueryPool(x.device, p.query, nullptr), p.query = VK_NULL_HANDLE;
			p.ready = p.pending = false;
			p.first = true;
		}

		bool PacedCreate(uint32_t family)
		{
			Paced& p = g_paced;
			VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
			ic.imageType = VK_IMAGE_TYPE_2D;
			ic.format = VK_FORMAT_R8G8B8A8_UNORM;
			ic.extent = {x.w, x.h, 1};
			ic.mipLevels = ic.arrayLayers = 1;
			ic.samples = VK_SAMPLE_COUNT_1_BIT;
			ic.tiling = VK_IMAGE_TILING_OPTIMAL;
			ic.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
			for (VkImage& i : p.img)
				if (vkCreateImage(x.device, &ic, nullptr, &i) != VK_SUCCESS)
					return false;
			VkMemoryRequirements req{};
			vkGetImageMemoryRequirements(x.device, p.img[0], &req);
			const VkDeviceSize stride = (req.size + req.alignment - 1) / req.alignment * req.alignment;
			VkPhysicalDeviceMemoryProperties mp{};
			vkGetPhysicalDeviceMemoryProperties(x.physical, &mp);
			uint32_t type = UINT32_MAX;
			for (uint32_t t = 0; t < mp.memoryTypeCount && type == UINT32_MAX; t++)
				if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
					type = t;
			if (type == UINT32_MAX)
				return false;
			VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
			ai.allocationSize = stride * 4;
			ai.memoryTypeIndex = type;
			if (vkAllocateMemory(x.device, &ai, nullptr, &p.mem) != VK_SUCCESS)
				return false;
			for (int i = 0; i < 4; i++)
				vkBindImageMemory(x.device, p.img[i], p.mem, stride * i);
			VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
			pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
			pc.queueFamilyIndex = family;
			if (vkCreateCommandPool(x.device, &pc, nullptr, &p.pool) != VK_SUCCESS)
				return false;
			VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
			cb.commandPool = p.pool;
			cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			cb.commandBufferCount = 1;
			if (vkAllocateCommandBuffers(x.device, &cb, &p.cmd) != VK_SUCCESS)
				return false;
			VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
			if (vkCreateFence(x.device, &fi, nullptr, &p.fence) != VK_SUCCESS)
				return false;
			VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
			qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
			qi.queryCount = 2;
			if (vkCreateQueryPool(x.device, &qi, nullptr, &p.query) != VK_SUCCESS)
				return false;
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(x.physical, &props);
			p.tick_ns = props.limits.timestampPeriod;
			p.ready = true;
			return true;
		}

		// One stand-in for the compositor's work: both eyes' pictures copied once. Its GPU time is read back next time.
		// Returns the time the queue lock was held.
		double PacedSubmit()
		{
			Paced& p = g_paced;
			if (p.pending)
			{
				vkWaitForFences(x.device, 1, &p.fence, VK_TRUE, 100'000'000ull); // outside the lock, as the eye fence
				uint64_t ts[2] = {};
				if (vkGetQueryPoolResults(x.device, p.query, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
				{
					std::lock_guard<std::mutex> lock(x.perf_mutex);
					x.standin_gpu_s += static_cast<double>(ts[1] - ts[0]) * p.tick_ns * 1e-9;
				}
				vkResetFences(x.device, 1, &p.fence);
				p.pending = false;
			}
			VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
			bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			vkBeginCommandBuffer(p.cmd, &bi);
			vkCmdResetQueryPool(p.cmd, p.query, 0, 2);
			VkImageMemoryBarrier b[4];
			for (int i = 0; i < 4; i++)
			{
				b[i] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
				b[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				b[i].dstAccessMask = (i < 2) ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
				b[i].oldLayout = (i < 2 && !p.first) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
				b[i].newLayout = (i < 2) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b[i].image = p.img[i];
				b[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			}
			p.first = false;
			vkCmdPipelineBarrier(p.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 4, b);
			vkCmdWriteTimestamp(p.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, p.query, 0);
			VkImageCopy c{};
			c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			c.extent = {x.w, x.h, 1};
			for (int e = 0; e < 2; e++)
				vkCmdCopyImage(p.cmd, p.img[e], VK_IMAGE_LAYOUT_GENERAL, p.img[2 + e], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
			vkCmdWriteTimestamp(p.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, p.query, 1);
			vkEndCommandBuffer(p.cmd);
			VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
			si.commandBufferCount = 1;
			si.pCommandBuffers = &p.cmd;
			double held;
			{
				std::lock_guard<std::mutex> lock(vk::QueueMutex());
				const double h0 = NowS();
				vkQueueSubmit(x.queue, 1, &si, p.fence);
				if (p.hold_ms > 0)
					std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>(p.hold_ms * 1000)));
				held = NowS() - h0;
			}
			p.pending = true;
			return held;
		}

		// Paced eye frames until the next standby frame (PS2X_VR_FORCE_HZ), counted in [vr-perf] as frames.
		void PacedFrames(const XrView standby[2], double& last_cpu)
		{
			const double period = 1.0 / g_paced.hz, until = NowS() + g_paced.span;
			double next = NowS() + period;
			while (NowS() < until && !x.quit)
			{
				const double now = NowS();
				if (now < next)
					std::this_thread::sleep_for(std::chrono::duration<double>(next - now));
				const double p0 = NowS();
				next += period;
				if (next < p0)
					next = p0 + period;
				// A worn frame syncs the controllers after xrWaitFrame; so does each paced one, so a pad script steps at
				// the paced rate and the full 2 s span works with it (round 9 had to shorten the span to 0.1 s).
				SyncPad();
				XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
				for (int e = 0; e < 2; e++)
					v[e].fov = standby[e].fov;
				Synthetic(v, p0);
				EyePose eyes[2];
				for (int e = 0; e < 2; e++)
				{
					const XrPosef& q = v[e].pose;
					eyes[e] = EyePose{{q.orientation.x, q.orientation.y, q.orientation.z, q.orientation.w}, {q.position.x, q.position.y, q.position.z},
						std::tan(v[e].fov.angleLeft), std::tan(v[e].fov.angleRight), std::tan(v[e].fov.angleUp), std::tan(v[e].fov.angleDown)};
				}
				const Gaze gaze = ReadGaze(v, 0); // standby: nothing to locate the tracker at (an injected gaze still works)
				SetEyes(eyes, &gaze);
				Pair pair;
				{
					std::lock_guard<std::mutex> lock(x.pair_mutex);
					pair = x.pair;
					x.pair.fence_waited = true;
				}
				double gpu_wait = 0;
				if (pair.valid && !pair.fence_waited && pair.fence)
				{
					const double g0 = NowS();
					vkWaitForFences(x.device, 1, &pair.fence, VK_TRUE, 100'000'000ull);
					gpu_wait = NowS() - g0;
				}
				const double held = PacedSubmit();
				if (SteadyOn())
				{
					const float o[4] = {v[0].pose.orientation.x, v[0].pose.orientation.y, v[0].pose.orientation.z, v[0].pose.orientation.w};
					SteadyLayer(pair.valid ? pair.serial : 0, pair.valid && !pair.fence_waited, NowS(), o);
				}
				const double cpu = ThreadS();
				std::lock_guard<std::mutex> lock(x.perf_mutex);
				x.frames++;
				x.paced++;
				x.submitted += pair.valid;
				x.fresh += pair.valid && !pair.fence_waited;
				x.gpu_wait_s += gpu_wait;
				x.hold_s += held;
				x.hold_max = std::max(x.hold_max, held);
				x.cpu_s += cpu - last_cpu;
				last_cpu = cpu;
			}
		}

		void Loop()
		{
			pthread_setname_np(pthread_self(), "VREyes");
			double last_cpu = ThreadS();
			bool requested_exit = false;
			double quit_at = 0;
			x.perf_since = NowS();
			while (true)
			{
				PollEvents();
				if (x.quit && !requested_exit)
				{
					requested_exit = true;
					quit_at = NowS();
					if (x.running)
						a.xrRequestExitSession(x.session);
				}
				if (requested_exit && (!x.running || NowS() - quit_at > 2))
					break;
				if (!x.running)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
					continue;
				}
				const double t0 = NowS();
				XrFrameState fs{XR_TYPE_FRAME_STATE};
				if (!Ok(a.xrWaitFrame(x.session, nullptr, &fs), "xrWaitFrame"))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
					continue;
				}
				const double t_waited = NowS();
				SyncPad();
				const bool render = fs.shouldRender || x.force;
				x.should_render = render;
				// Where the eyes will be: for the next field's reconstruction and the game camera's steering.
				XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
				XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
				li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
				li.displayTime = fs.predictedDisplayTime;
				li.space = x.play;
				XrViewState vs{XR_TYPE_VIEW_STATE};
				uint32_t vn = 0;
				const bool located = XR_SUCCEEDED(a.xrLocateViews(x.session, &li, &vs, 2, &vn, views)) && vn == 2 &&
									 (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
				if (!fs.shouldRender && x.force)
					Synthetic(views, t0);
				if (render && (located || x.force))
				{
					EyePose eyes[2];
					for (int e = 0; e < 2; e++)
					{
						const XrPosef& p = views[e].pose;
						eyes[e] = EyePose{{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w},
							{p.position.x, p.position.y, p.position.z}, std::tan(views[e].fov.angleLeft), std::tan(views[e].fov.angleRight),
							std::tan(views[e].fov.angleUp), std::tan(views[e].fov.angleDown)};
					}
					// The gaze at the same display time as the views the field is drawn with.
					const Gaze gaze = ReadGaze(views, fs.predictedDisplayTime);
					SetEyes(eyes, &gaze);
				}
				// The pair to show, and its copies' GPU work waited for here, outside the queue lock.
				Pair pair;
				{
					std::lock_guard<std::mutex> lock(x.pair_mutex);
					pair = x.pair;
					x.pair.fence_waited = true;
				}
				double gpu_wait = 0;
				if (pair.valid && !pair.fence_waited && pair.fence)
				{
					const double g0 = NowS();
					vkWaitForFences(x.device, 1, &pair.fence, VK_TRUE, 100'000'000ull);
					gpu_wait = NowS() - g0;
				}
				const double b0 = NowS();
				if (!Ok(Queued([&] { return a.xrBeginFrame(x.session, nullptr); }), "xrBeginFrame"))
					continue;
				const double hold_begin = NowS() - b0;
				// Recentre once the headset is really in view (0.4 s of focus), on a system recentre, and on the View hold.
				if (x.recentre_request.exchange(false))
					x.recentre_pending = true;
				if (x.recentre_pending && fs.shouldRender && x.focused_since > 0 && NowS() - x.focused_since > 0.4)
				{
					x.recentre_pending = false;
					Recentre(fs.predictedDisplayTime);
				}
				XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
				XrCompositionLayerProjectionView cv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
				XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION}, screen{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
				XrCompositionLayerQuad fade{XR_TYPE_COMPOSITION_LAYER_QUAD}, menu{XR_TYPE_COMPOSITION_LAYER_QUAD};
				const XrCompositionLayerBaseHeader* layers[4] = {};
				uint32_t layerCount = 0;
				const bool fadeOk = x.fade_ready.load(std::memory_order_acquire);
				const auto cell = [](int k) { return XrRect2Di{{k * kFadeCell + kFadeCell / 4, kFadeCell / 4}, {kFadeCell / 2, kFadeCell / 2}}; };
				const bool cinema = (pair.scene == CinemaScene || pair.scene == CinemaEnding) && fadeOk;
				const bool menuLayer = pair.scene == MenuScene && fadeOk;
				const bool submit = render && pair.valid;
				if (submit)
				{
					// The eyes' own views: the eye pictures, or in the cinema the black surround (the opaque fade cell).
					for (int e = 0; e < 2; e++)
					{
						const EyePose& p = pair.pose[e];
						pv[e].pose.orientation = {p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3]};
						pv[e].pose.position = {p.position[0], p.position[1], p.position[2]};
						pv[e].fov = {std::atan(p.tan_left), std::atan(p.tan_right), std::atan(p.tan_up), std::atan(p.tan_down)};
						pv[e].subImage.swapchain = (cinema || menuLayer) ? x.fade.chain : x.eyes[e].chain;
						pv[e].subImage.imageRect = (cinema || menuLayer) ? cell(kFadeLevels) : XrRect2Di{{0, 0}, {static_cast<int32_t>(x.w), static_cast<int32_t>(x.h)}};
					}
					layer.space = x.play;
					layer.viewCount = 2;
					layer.views = pv;
					layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer);
					// The cinema: each eye's picture is its view of the screen, a rectangle cinema_distance ahead in the
					// recentred space, so the view's pose is the screen's (facing back along +z) at the eye, and its
					// fov the screen's corners from there. The compositor puts it on that rectangle exactly.
					if (cinema)
					{
						const CinemaScreen c = Cinema();
						const double hw = 0.5 * c.width, hh = 0.5 * c.width * c.aspect;
						bool ok = true;
						for (int e = 0; e < 2; e++)
						{
							const EyePose& p = pair.pose[e];
							const double dz = c.distance + p.position[2];
							ok &= dz > 0.2;
							cv[e].pose.orientation = {0, 0, 0, 1};
							cv[e].pose.position = {p.position[0], p.position[1], p.position[2]};
							cv[e].fov = {static_cast<float>(std::atan((-hw - p.position[0]) / dz)), static_cast<float>(std::atan((hw - p.position[0]) / dz)),
								static_cast<float>(std::atan((hh - p.position[1]) / dz)), static_cast<float>(std::atan((-hh - p.position[1]) / dz))};
							cv[e].subImage.swapchain = x.eyes[e].chain;
							cv[e].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(x.w), static_cast<int32_t>(x.h)}};
						}
						if (ok)
						{
							screen.space = x.play;
							screen.viewCount = 2;
							screen.views = cv;
							layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&screen);
						}
						static double logged = -100;
						if (NowS() - logged > 5 || x.shown_cinema != 1)
						{
							logged = NowS();
							std::fprintf(stderr, "[vr] cinema layer: eyes at %.3f %.3f %.3f / %.3f %.3f %.3f, fov L %.2f %.2f %.2f %.2f R %.2f %.2f %.2f %.2f (deg)\n",
								cv[0].pose.position.x, cv[0].pose.position.y, cv[0].pose.position.z, cv[1].pose.position.x, cv[1].pose.position.y,
								cv[1].pose.position.z, cv[0].fov.angleLeft * 57.2958, cv[0].fov.angleRight * 57.2958, cv[0].fov.angleUp * 57.2958,
								cv[0].fov.angleDown * 57.2958, cv[1].fov.angleLeft * 57.2958, cv[1].fov.angleRight * 57.2958,
								cv[1].fov.angleUp * 57.2958, cv[1].fov.angleDown * 57.2958);
							std::fprintf(stderr, "[vr] cinema screen: %.2f x %.2f m at %.2f m (%.3f:1)\n", 2 * hw, 2 * hh, c.distance, hw / hh);
						}
					}
					// A full-screen menu (round 15): the game's flat picture on a quad where the menu was placed, over the black
					// surround, so the compositor draws the plane itself and it holds still in the room whatever the head does.
					// Both eyes' pictures are the same flat one; the left's is shown.
					if (menuLayer)
					{
						const MenuQuad& q = pair.menu;
						menu.layerFlags = 0;
						menu.space = x.play;
						menu.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
						menu.subImage.swapchain = x.eyes[0].chain;
						menu.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(x.w), static_cast<int32_t>(x.h)}};
						menu.pose.orientation = {0, std::sin(0.5f * q.yaw), 0, std::cos(0.5f * q.yaw)};
						menu.pose.position = {q.pos[0], q.pos[1], q.pos[2]};
						menu.size = {q.width, q.height};
						layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&menu);
						static double logged = -100;
						if (NowS() - logged > 5 || x.shown_menu != 1)
						{
							logged = NowS();
							std::fprintf(stderr, "[vr] menu layer: %.2f x %.2f m at %.3f %.3f %.3f, turned %.1f deg" "\n", q.width, q.height, q.pos[0], q.pos[1],
								q.pos[2], q.yaw * 57.2958);
						}
					}
					x.shown_menu = menuLayer ? 1 : 0;
					// Every change between the cinema and gameplay goes through black: in at once on the switch (the
					// field's picture is already the new scene's), held 0.08 s, then up over 0.25 s; out over the
					// cinema's hold before gameplay (CinemaEnding). Darkening is immediate, brightening rate-limited.
					const double now = NowS();
					const int isCinema = (pair.scene == CinemaScene || pair.scene == CinemaEnding) ? 1 : 0;
					if (x.shown_cinema >= 0 && isCinema != x.shown_cinema)
						x.switch_at = now;
					x.shown_cinema = isCinema;
					double target = (x.switch_at >= 0 && now - x.switch_at < 0.08) ? 1.0 : 0.0;
					if (pair.scene == CinemaEnding)
					{
						if (x.ending_since < 0)
							x.ending_since = now;
						target = std::max(target, std::clamp((now - x.ending_since) / 0.12, 0.0, 1.0));
					}
					else
						x.ending_since = -1;
					const double dt = std::clamp(now - x.black_at, 0.0, 0.1);
					x.black_at = now;
					x.black = target >= x.black ? target : std::max(target, x.black - dt / 0.25);
					const int level = static_cast<int>(std::lround(x.black * kFadeLevels));
					if (level > 0 && fadeOk)
					{
						// Over the whole view, 1 m ahead in view space (the eyes' fov is under 2 on any tangent).
						fade.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
						fade.space = x.view;
						fade.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
						fade.subImage.swapchain = x.fade.chain;
						fade.subImage.imageRect = cell(std::min(level, kFadeLevels));
						fade.pose.orientation = {0, 0, 0, 1};
						fade.pose.position = {0, 0, -1};
						fade.size = {4, 4};
						layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&fade);
					}
				}
				XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
				ei.displayTime = fs.predictedDisplayTime;
				ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
				ei.layerCount = submit ? layerCount : 0;
				ei.layers = submit ? layers : nullptr;
				const double e0 = NowS();
				Ok(Queued([&] { return a.xrEndFrame(x.session, &ei); }), "xrEndFrame");
				const double hold = hold_begin + (NowS() - e0);
				if (SteadyOn())
				{
					const float o[4] = {views[0].pose.orientation.x, views[0].pose.orientation.y, views[0].pose.orientation.z, views[0].pose.orientation.w};
					SteadyLayer(submit ? pair.serial : 0, submit && !pair.fence_waited, NowS(), o);
				}
				const double cpu = ThreadS();
				{
					std::lock_guard<std::mutex> lock(x.perf_mutex);
					x.frames++;
					x.submitted += submit;
					x.fresh += submit && !pair.fence_waited;
					if (x.last_display && fs.predictedDisplayPeriod > 0)
					{
						const long steps = std::lround(static_cast<double>(fs.predictedDisplayTime - x.last_display) / static_cast<double>(fs.predictedDisplayPeriod));
						x.missed += static_cast<uint64_t>(std::max(0L, steps - 1));
					}
					x.last_display = fs.predictedDisplayTime;
					x.period_ms = fs.predictedDisplayPeriod * 1e-6;
					x.wait_s += t_waited - t0;
					x.gpu_wait_s += gpu_wait;
					x.hold_s += hold;
					x.hold_max = std::max(x.hold_max, hold);
					x.cpu_s += cpu - last_cpu;
					last_cpu = cpu;
				}
				if (g_paced.ready && x.force && !fs.shouldRender)
					PacedFrames(views, last_cpu); // outside perf_mutex: it takes it per frame
			}
			std::fprintf(stderr, "[vr] eye thread ends\n");
		}
	}

	void BeforeDevice()
	{
		if (!On() || x.instance || std::strcmp(Env("PS2X_VR_XR", "1"), "0") == 0)
			return;
		if (!a.lib && !LoadLoader())
			return;
		if (!CreateInstance())
		{
			DestroyInstance();
			std::fprintf(stderr, "[openxr] no headset; the game runs flat\n");
			return;
		}
		vk::SetHooks(&s_hooks);
	}

	void AfterOpen()
	{
		vk::SetHooks(nullptr);
		if (!x.instance || x.session)
			return;
		GSDeviceVK* dev = (g_gs_device && g_gs_device->GetRenderAPI() == RenderAPI::Vulkan) ? GSDeviceVK::GetInstance() : nullptr;
		if (!dev)
		{
			std::fprintf(stderr, "[openxr] the GS isn't on Vulkan; the game runs flat\n");
			DestroyInstance();
			return;
		}
		// Diagnostic: lets a sampler outside the game's container (eu-stack) attach, with Yama's ptrace_scope 1.
		if (std::atoi(Env("PS2X_VR_PTRACE", "0")) != 0)
			prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
		x.force = std::atoi(Env("PS2X_VR_FORCE_RENDER", "0")) != 0;
		x.test_settings.clear();
		x.worn_test = false;
		for (const char* name : {"PS2X_VR_FORCE_RENDER", "PS2X_VR_FORCE_HZ", "PS2X_VR_PAD_SCRIPT", "PS2X_VR_DUMP", "PS2X_VR_DIAG_YAW",
				 "PS2X_VR_DIAG_PITCH", "PS2X_VR_DIAG_SWING", "PS2X_VR_GAZE_TEST", "PS2X_VR_HEAD_PATH", "PS2X_VR_STEADY", "KAMITE_CHEATS", "KAMITE_ROOM_JUMP", "GHR_RUN_SECONDS"})
		{
			const char* v = std::getenv(name);
			if (v && *v && std::strcmp(v, "0") != 0)
				x.test_settings += (x.test_settings.empty() ? "" : " ") + std::string(name);
		}
		{
			const double after = std::atof(Env("PS2X_VR_GUARD_SELFTEST", "0"));
			x.guard_selftest_at = after > 0 ? NowS() + after : 0;
		}
		if (!x.test_settings.empty())
			std::fprintf(stderr, "[vr] test run (%s): it quits if the headset is worn\n", x.test_settings.c_str());
		x.diag_yaw = static_cast<float>(std::atof(Env("PS2X_VR_DIAG_YAW", "0")));
		x.diag_pitch = static_cast<float>(std::atof(Env("PS2X_VR_DIAG_PITCH", "0")));
		std::sscanf(Env("PS2X_VR_DIAG_SWING", "0:0"), "%f:%f", &x.swing_deg, &x.swing_s);
		x.head_path = x.force && std::atoi(Env("PS2X_VR_HEAD_PATH", "0")) != 0;
		x.head_path_t0 = -1;
		if (x.head_path)
			std::fprintf(stderr, "[vr] scripted head path (PS2X_VR_HEAD_PATH): 4 s still, 12 s smooth, 12 s sharp turns, 2 s still, repeating" "\n");
		if (!CreateSession(dev) || !CreateSwapchains())
		{
			std::fprintf(stderr, "[openxr] the headset didn't start; the game runs flat\n");
			Stop();
			return;
		}
		CreatePadActions();
		ParseGazeTest();
		g_pl.script = Env("PS2X_VR_PAD_SCRIPT", "");

		if (!g_pl.script.empty())
			std::fprintf(stderr, "[vr-pad] scripted controller input (diagnostic) from %s\n", g_pl.script.c_str());
		g_paced.hz = static_cast<float>(std::atof(Env("PS2X_VR_FORCE_HZ", "0")));
		g_paced.span = std::clamp(static_cast<float>(std::atof(Env("PS2X_VR_FORCE_HZ_SPAN", "2"))), 0.1f, 10.0f);
		g_paced.hold_ms = std::clamp(static_cast<float>(std::atof(Env("PS2X_VR_FORCE_HOLD_MS", "0"))), 0.0f, 20.0f);
		if (x.force && g_paced.hz >= 10 && g_paced.hz <= 144)
		{
			if (PacedCreate(dev->GetGraphicsQueueFamilyIndex()))
				std::fprintf(stderr, "[vr] paced eye frames (diagnostic): %.0f Hz for %.1f s after each standby frame, compositor stand-in %ux%u x2, lock hold +%.1f ms\n",
					g_paced.hz, g_paced.span, x.w, x.h, g_paced.hold_ms);
			else
				PacedDestroy();
		}
		vk::SetQueueLock(true);
		x.quit = false;
		x.thread = std::thread(Loop);
		if (x.force)
			std::fprintf(stderr, "[vr] forced render (diagnostic run): eyes in standby from a synthetic head (yaw %.0f, pitch %.0f, swing %.0f deg over %.1f s), the game keeps running\n",
				x.diag_yaw, x.diag_pitch, x.swing_deg, x.swing_s);
	}

	void Stop()
	{
		vk::SetHooks(nullptr);
		if (x.thread.joinable())
		{
			x.quit = true;
			x.thread.join();
		}
		if (x.device)
		{
			std::lock_guard<std::mutex> lock(vk::QueueMutex());
			vkDeviceWaitIdle(x.device);
		}
		PacedDestroy();
		for (Eye* e : {&x.eyes[0], &x.eyes[1], &x.fade})
		{
			e->images.clear(); // the views only: the runtime owns the images
			if (e->chain)
				a.xrDestroySwapchain(e->chain);
			e->chain = XR_NULL_HANDLE;
		}
		x.fade_ready = false;
		x.fade_filling = false;
		x.shown_cinema = -1;
		x.switch_at = x.ending_since = -1;
		x.black = 0;
		for (VkFence& f : x.fences)
		{
			if (f)
				vkDestroyFence(x.device, f, nullptr);
			f = VK_NULL_HANDLE;
		}
		x.pair = Pair{};
		x.pending = false;
		if (x.view)
			a.xrDestroySpace(x.view);
		if (x.play)
			a.xrDestroySpace(x.play);
		x.view = x.play = XR_NULL_HANDLE;
		DestroyPadActions();
		if (x.session)
			a.xrDestroySession(x.session);
		x.session = XR_NULL_HANDLE;
		x.running = false;
		vk::SetQueueLock(false);
		DestroyInstance();
		x.device = VK_NULL_HANDLE;
		x.recentre_pending = true;
	}

	bool Active() { return x.session && x.running.load(); }
	int Hold()
	{
		if (x.worn_test.load())
			return 2;
		if (!x.session || x.force || x.quit.load())
			return -1;
		return x.state.load() == XR_SESSION_STATE_FOCUSED ? 0 : 1;
	}
	void RequestRecentre()
	{
		if (x.session)
			x.recentre_request = true;
	}
	bool TakePad(Pad& out, float large, float small)
	{
		out = Pad{};
		if (!x.session)
			return false;
		std::lock_guard<std::mutex> lock(g_pad_mutex);
		g_rumble[0] = std::clamp(large, 0.0f, 1.0f);
		g_rumble[1] = std::clamp(small, 0.0f, 1.0f);
		// Focus can go while the eye thread isn't syncing (the session stopping): released then, whatever it last saw.
		if (x.running.load() && (x.state.load() == XR_SESSION_STATE_FOCUSED || x.force))
			out = g_pad_out;
		return true;
	}
}

namespace pcsx2gs::stereo::vk
{
	bool SkipFlatPresent()
	{
		static const bool mirror = std::atoi(xr::Env("PS2X_VR_MIRROR", "0")) != 0;
		return !mirror && xr::x.session && xr::x.running.load(std::memory_order_relaxed) && xr::x.should_render.load(std::memory_order_relaxed);
	}
}

namespace pcsx2gs::stereo::xr
{
	void SubmitEyes(GSTexture* const eyes[2], const int src[4], const EyePose used[2], int scene, uint32_t serial)
	{
		if (!x.session || !x.running || !x.should_render || !eyes[0] || !eyes[1] || !g_gs_device)
			return;
		const double t0 = NowS();
		GSDeviceVK* dev = GSDeviceVK::GetInstance();
		// The fade cells, once: black, alpha k / 32 in cell k. Released after the present's submit (AfterPresent).
		if (x.fade.chain && !x.fade_filling && !x.fade_ready.load(std::memory_order_relaxed))
		{
			uint32_t fi = 0;
			XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
			if (Ok(Queued([&] { return a.xrAcquireSwapchainImage(x.fade.chain, &ai, &fi); }), "xrAcquireSwapchainImage (fade)"))
			{
				XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
				wi.timeout = 50'000'000;
				a.xrWaitSwapchainImage(x.fade.chain, &wi);
				GSTextureVK* img = x.fade.images[fi].get();
				img->OverrideImageLayout(GSTextureVK::Layout::ColorAttachment);
				const int w = kFadeCell * (kFadeLevels + 1);
				std::vector<uint32_t> px(static_cast<size_t>(w) * kFadeCell);
				for (int y = 0; y < kFadeCell; y++)
					for (int xx = 0; xx < w; xx++)
						px[static_cast<size_t>(y) * w + xx] = static_cast<uint32_t>(std::lround(255.0 * (xx / kFadeCell) / kFadeLevels)) << 24;
				img->Update(GSVector4i(0, 0, w, kFadeCell), px.data(), w * 4);
				img->TransitionToLayout(GSTextureVK::Layout::ColorAttachment);
				x.fade_filling = true;
			}
		}
		uint32_t idx[2] = {};
		for (int e = 0; e < 2; e++)
		{
			XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
			std::optional<vk::Timed> acquired(std::in_place, vk::T::XrAcquire);
			const bool got = Ok(Queued([&] { return a.xrAcquireSwapchainImage(x.eyes[e].chain, &ai, &idx[e]); }), "xrAcquireSwapchainImage");
			acquired.reset();
			if (!got)
			{
				if (e == 1)
				{
					XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
					Queued([&] { return a.xrReleaseSwapchainImage(x.eyes[0].chain, &ri); });
				}
				return;
			}
			XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
			wi.timeout = 50'000'000; // 50 ms
			const vk::Timed waited(vk::T::XrWait);
			a.xrWaitSwapchainImage(x.eyes[e].chain, &wi);
		}
		const vk::Timed copied(vk::T::EyeCopy);
		for (int e = 0; e < 2; e++)
		{
			GSTextureVK* img = x.eyes[e].images[idx[e]].get();
			img->OverrideImageLayout(GSTextureVK::Layout::ColorAttachment); // as the runtime hands it over
			const float tw = static_cast<float>(eyes[e]->GetWidth()), th = static_cast<float>(eyes[e]->GetHeight());
			const GSVector4 s(src[0] / tw, src[1] / th, src[2] / tw, src[3] / th);
			g_gs_device->StretchRect(eyes[e], s, img, GSVector4(0.0f, 0.0f, static_cast<float>(x.w), static_cast<float>(x.h)),
				ShaderConvert::COPY, Filter::Biln);
			img->TransitionToLayout(GSTextureVK::Layout::ColorAttachment);
		}
		// The copies go to the queue with the field's present (GSvsync, right after this); AfterPresent releases the images.
		x.pending = true;
		x.pending_counter = dev->GetCurrentFenceCounter();
		x.pending_pose[0] = used[0];
		x.pending_pose[1] = used[1];
		x.pending_scene = scene;
		x.pending_serial = serial;
		if (scene == MenuScene)
			x.pending_menu = FieldMenuQuad();
		std::lock_guard<std::mutex> lock(x.perf_mutex);
		x.copy_s += NowS() - t0;
	}

	void AfterPresent()
	{
		if (!x.pending || !g_gs_device)
			return;
		x.pending = false;
		const double t0 = NowS();
		GSDeviceVK* dev = GSDeviceVK::GetInstance();
		if (dev->GetCurrentFenceCounter() == x.pending_counter) // the present didn't submit: submit now
			dev->ExecuteCommandBuffer(false);
		const EyePose* used = x.pending_pose;
		VkFence fence = x.fences[x.fence_next];
		x.fence_next = (x.fence_next + 1) % 3;
		vkWaitForFences(x.device, 1, &fence, VK_TRUE, 100'000'000ull); // three fields back: long done
		vkResetFences(x.device, 1, &fence);
		{
			std::lock_guard<std::mutex> lock(vk::QueueMutex());
			vkQueueSubmit(x.queue, 0, nullptr, fence); // signals once everything before it is done
		}
		for (int e = 0; e < 2; e++)
		{
			XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
			const vk::Timed released(vk::T::XrRelease);
			Queued([&] { return a.xrReleaseSwapchainImage(x.eyes[e].chain, &ri); });
		}
		if (x.fade_filling)
		{
			XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
			if (Ok(Queued([&] { return a.xrReleaseSwapchainImage(x.fade.chain, &ri); }), "xrReleaseSwapchainImage (fade)"))
				x.fade_ready.store(true, std::memory_order_release);
			x.fade_filling = false;
		}
		{
			std::lock_guard<std::mutex> lock(x.pair_mutex);
			x.pair.valid = true;
			x.pair.scene = x.pending_scene;
			x.pair.pose[0] = used[0];
			x.pair.pose[1] = used[1];
			x.pair.fence = fence;
			x.pair.fence_waited = false;
			x.pair.serial = x.pending_serial;
			x.pair.menu = x.pending_menu;
		}
		std::lock_guard<std::mutex> lock(x.perf_mutex);
		x.copy_s += NowS() - t0;
	}

	bool TakePerf(Perf& p)
	{
		if (!x.session)
			return false;
		const double qwait = vk::TakeQueueWait();
		std::lock_guard<std::mutex> lock(x.perf_mutex);
		const double now = NowS(), dt = now - x.perf_since;
		const double n = x.frames ? static_cast<double>(x.frames) : 1.0;
		p = Perf{dt, dt > 0 ? x.frames / dt : 0.0, x.frames, x.missed, x.submitted, x.fresh, x.wait_s * 1e3 / n,
			x.gpu_wait_s * 1e3 / n, x.cpu_s * 1e3 / n, x.copy_s * 1e3, x.w, x.h, x.period_ms, x.state.load(), x.should_render.load(),
			x.hold_s * 1e3 / n, x.hold_max * 1e3, qwait * 1e3, x.paced, x.paced ? x.standin_gpu_s * 1e3 / static_cast<double>(x.paced) : 0.0};
		x.perf_since = now;
		x.frames = x.missed = x.submitted = x.fresh = x.paced = 0;
		x.standin_gpu_s = 0;
		x.wait_s = x.gpu_wait_s = x.cpu_s = x.copy_s = x.hold_s = x.hold_max = 0;
		return true;
	}
}

#else // no headset on this platform: the stereo pass still runs with its fixed test eyes

namespace pcsx2gs::stereo::xr
{
	void BeforeDevice() {}
	void AfterOpen() {}
	void Stop() {}
	bool Active() { return false; }
	int Hold() { return -1; }
	void RequestRecentre() {}
	bool TakePad(Pad& out, float, float)
	{
		out = Pad{};
		return false;
	}
}
namespace pcsx2gs::stereo::vk
{
	bool SkipFlatPresent() { return false; }
}
namespace pcsx2gs::stereo::xr
{
	void SubmitEyes(GSTexture* const[2], const int[4], const EyePose[2], int, uint32_t) {}
	void AfterPresent() {}
	bool TakePerf(Perf&) { return false; }
}

#endif
