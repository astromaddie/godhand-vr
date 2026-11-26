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
// - Diagnostics (environment, one-shot diag.env): PS2X_VR_FORCE_RENDER=1 draws in standby from a synthetic head
//   (PS2X_VR_DIAG_YAW / PS2X_VR_DIAG_PITCH degrees, PS2X_VR_DIAG_SWING=<degrees>:<seconds> swings the yaw) and keeps the
//   game running; PS2X_VR_XR=0 keeps the headset off.
#include "Stereo.h"
#include "StereoVK.h"

#include <atomic>
#include <mutex>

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

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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
	X(xrEndFrame) X(xrLocateViews) X(xrLocateSpace) X(xrResultToString) X(xrEnumerateEnvironmentBlendModes)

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
		} a;

		struct Eye
		{
			XrSwapchain chain = XR_NULL_HANDLE;
			std::vector<std::unique_ptr<GSTextureVK>> images;
		};

		struct Pair // a field's eye pictures, released and ready to show
		{
			bool valid = false;
			EyePose pose[2];
			VkFence fence = VK_NULL_HANDLE; // signalled once the copies into the swapchain images are done
			bool fence_waited = true;
		};

		struct Host
		{
			XrInstance instance = XR_NULL_HANDLE;
			XrSystemId system = XR_NULL_SYSTEM_ID;
			XrSession session = XR_NULL_HANDLE;
			XrSpace play = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
			std::atomic<int> state{XR_SESSION_STATE_UNKNOWN};
			std::atomic<bool> running{false}, quit{false}, should_render{false};
			bool has_refresh = false;
			Eye eyes[2];
			uint32_t w = 0, h = 0;
			int64_t format = 0;
			VkDevice device = VK_NULL_HANDLE;
			VkQueue queue = VK_NULL_HANDLE;
			std::thread thread;
			bool force = false;
			float diag_yaw = 0, diag_pitch = 0, swing_deg = 0, swing_s = 0;
			// The pair the eye thread shows (written by the GS thread, both under pair_mutex).
			std::mutex pair_mutex;
			Pair pair;
			bool pending = false; // eye copies recorded, waiting for the present's submit
			uint64_t pending_counter = 0;
			EyePose pending_pose[2];
			VkFence fences[3] = {};
			int fence_next = 0;
			// recentre
			bool recentre_pending = true;
			double focused_since = -1;
			// [vr-perf] (eye thread, under perf_mutex)
			std::mutex perf_mutex;
			double perf_since = 0;
			uint64_t frames = 0, missed = 0, submitted = 0, fresh = 0;
			double wait_s = 0, gpu_wait_s = 0, cpu_s = 0, copy_s = 0;
			double hold_s = 0, hold_max = 0; // the queue lock held by xrBeginFrame and xrEndFrame
			double period_ms = 0;
			int64_t last_display = 0;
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
			XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
			a.xrGetInstanceProperties(x.instance, &props);
			std::fprintf(stderr, "[openxr] runtime %s %u.%u.%u, %u extensions offered, refresh %d\n", props.runtimeName,
				static_cast<unsigned>(XR_VERSION_MAJOR(props.runtimeVersion)), static_cast<unsigned>(XR_VERSION_MINOR(props.runtimeVersion)),
				static_cast<unsigned>(XR_VERSION_PATCH(props.runtimeVersion)), n, static_cast<int>(x.has_refresh));
			XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
			si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
			if (!Ok(a.xrGetSystem(x.instance, &si, &x.system), "xrGetSystem"))
				return false;
			XrGraphicsRequirementsVulkan2KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
			return Ok(a.get_requirements(x.instance, x.system, &req), "xrGetVulkanGraphicsRequirements2KHR");
		}

		bool CreateSession(GSDeviceVK* dev)
		{
			x.device = dev->GetDevice();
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
					std::fprintf(stderr, "[vr] recentred: yaw %.1f deg, head at %.2f %.2f %.2f\n", yaw * 57.2958, head.pose.position.x,
						head.pose.position.y, head.pose.position.z);
				}
			}
			a.xrDestroySpace(local);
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
					if (sc->state == XR_SESSION_STATE_FOCUSED)
						x.focused_since = NowS();
					else
						x.focused_since = -1;
				}
				else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING)
					x.recentre_pending = true; // a system recentre: take it the same way
				else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING)
					x.quit = true;
				ev = {XR_TYPE_EVENT_DATA_BUFFER};
			}
		}

		// The synthetic head of a forced (standby) run: yaw about +y and pitch about +x, the eyes the IPD apart.
		void Synthetic(XrView views[2], double t)
		{
			double yaw = x.diag_yaw;
			if (x.swing_deg > 0 && x.swing_s > 0)
				yaw += x.swing_deg * std::sin(2.0 * 3.14159265358979 * t / x.swing_s);
			const double y = yaw * 3.14159265358979 / 180.0, p = x.diag_pitch * 3.14159265358979 / 180.0;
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
					SetEyes(eyes);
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
				// Recentre once the headset is really in view (0.4 s of focus), and on a system recentre.
				if (x.recentre_pending && fs.shouldRender && x.focused_since > 0 && NowS() - x.focused_since > 0.4)
				{
					x.recentre_pending = false;
					Recentre(fs.predictedDisplayTime);
				}
				XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
				XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
				const bool submit = render && pair.valid;
				if (submit)
				{
					for (int e = 0; e < 2; e++)
					{
						const EyePose& p = pair.pose[e];
						pv[e].pose.orientation = {p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3]};
						pv[e].pose.position = {p.position[0], p.position[1], p.position[2]};
						pv[e].fov = {std::atan(p.tan_left), std::atan(p.tan_right), std::atan(p.tan_up), std::atan(p.tan_down)};
						pv[e].subImage.swapchain = x.eyes[e].chain;
						pv[e].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(x.w), static_cast<int32_t>(x.h)}};
					}
					layer.space = x.play;
					layer.viewCount = 2;
					layer.views = pv;
				}
				const XrCompositionLayerBaseHeader* layers[] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer)};
				XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
				ei.displayTime = fs.predictedDisplayTime;
				ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
				ei.layerCount = submit ? 1 : 0;
				ei.layers = submit ? layers : nullptr;
				const double e0 = NowS();
				Ok(Queued([&] { return a.xrEndFrame(x.session, &ei); }), "xrEndFrame");
				const double hold = hold_begin + (NowS() - e0);
				const double cpu = ThreadS();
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
		x.force = std::atoi(Env("PS2X_VR_FORCE_RENDER", "0")) != 0;
		x.diag_yaw = static_cast<float>(std::atof(Env("PS2X_VR_DIAG_YAW", "0")));
		x.diag_pitch = static_cast<float>(std::atof(Env("PS2X_VR_DIAG_PITCH", "0")));
		std::sscanf(Env("PS2X_VR_DIAG_SWING", "0:0"), "%f:%f", &x.swing_deg, &x.swing_s);
		if (!CreateSession(dev) || !CreateSwapchains())
		{
			std::fprintf(stderr, "[openxr] the headset didn't start; the game runs flat\n");
			Stop();
			return;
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
		for (Eye& e : x.eyes)
		{
			e.images.clear(); // the views only: the runtime owns the images
			if (e.chain)
				a.xrDestroySwapchain(e.chain);
			e.chain = XR_NULL_HANDLE;
		}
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

	void SubmitEyes(GSTexture* const eyes[2], const int src[4], const EyePose used[2])
	{
		if (!x.session || !x.running || !x.should_render || !eyes[0] || !eyes[1] || !g_gs_device)
			return;
		const double t0 = NowS();
		GSDeviceVK* dev = GSDeviceVK::GetInstance();
		uint32_t idx[2] = {};
		for (int e = 0; e < 2; e++)
		{
			XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
			if (!Ok(Queued([&] { return a.xrAcquireSwapchainImage(x.eyes[e].chain, &ai, &idx[e]); }), "xrAcquireSwapchainImage"))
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
			a.xrWaitSwapchainImage(x.eyes[e].chain, &wi);
		}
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
			Queued([&] { return a.xrReleaseSwapchainImage(x.eyes[e].chain, &ri); });
		}
		{
			std::lock_guard<std::mutex> lock(x.pair_mutex);
			x.pair.valid = true;
			x.pair.pose[0] = used[0];
			x.pair.pose[1] = used[1];
			x.pair.fence = fence;
			x.pair.fence_waited = false;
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
			x.hold_s * 1e3 / n, x.hold_max * 1e3, qwait * 1e3};
		x.perf_since = now;
		x.frames = x.missed = x.submitted = x.fresh = 0;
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
	void SubmitEyes(GSTexture* const[2], const int[4], const EyePose[2]) {}
	void AfterPresent() {}
	bool TakePerf(Perf&) { return false; }
}

#endif
