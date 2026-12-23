#pragma once

// Optional diagnostic bridge. No interposition, frame submission or NGX fallback.
#include <sl.h>
#include <sl_dlss.h>
#include <sl_helpers_vk.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>

namespace Libs::Graphics {
class StreamlineVulkan {
	HMODULE module = nullptr;
	PFun_slShutdown* shutdown = nullptr;
	PFun_slSetVulkanInfo* setInfo = nullptr;
	PFun_slGetFeatureFunction* getFunction = nullptr;
	sl::FeatureRequirements requirements{};
	std::wstring packaged;
	const wchar_t* directory = APS5_SL_DIR;
	sl::Feature feature = sl::kFeatureDLSS;

	template<class F>
	F* resolve(const char* name) {
		auto* fn = reinterpret_cast<F*>(GetProcAddress(module, name));
		if (!fn) fprintf(stderr, "[sl] missing export %s\n", name);
		return fn;
	}

	bool check(const char* stage, sl::Result result) {
		fprintf(stderr, "[sl] %s=%d\n", stage, int(result));
		return result == sl::Result::eOk;
	}

public:
	struct FrameApi {
		PFun_slGetNewFrameToken* token{};
		PFun_slSetConstants* constants{};
		PFun_slEvaluateFeature* evaluate{};
		PFun_slFreeResources* release{};
		PFun_slDLSSSetOptions* options{};
		PFun_slDLSSGetOptimalSettings* settings{};
	} frame;
	bool ready() const { return frame.options != nullptr; }
	bool active() const { return shutdown != nullptr; }

	void stop() {
		frame = {};
		if (shutdown) check("shutdown", shutdown());
		shutdown = nullptr;
		setInfo = nullptr;
		getFunction = nullptr;
		requirements = sl::FeatureRequirements{};
		if (module) FreeLibrary(module);
		module = nullptr;
	}

	void start() {
		const auto* flag = std::getenv("APS5_SL_VULKAN");
		if (!flag || strcmp(flag, "1") || module) return;
		// Optional driver initialization probe. Keep the library for the process lifetime.
		if (const auto* early=std::getenv("ARCHSTONE_CUDA_INIT"); early && !strcmp(early,"1")) {
			static HMODULE cuda=LoadLibraryExW(L"nvcuda.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
			using Init=int (WINAPI*)(unsigned);
			auto initCuda=cuda ? reinterpret_cast<Init>(GetProcAddress(cuda,"cuInit")) : nullptr;
			fprintf(stderr,"[sl] early cuInit=%d\n",initCuda?initCuda(0):-1);
		}
		// A self-contained test copy can opt into its own SDK runtime.
		const char* local = std::getenv("APS5_SL_LOCAL");
		if (local && !strcmp(local, "1")) {
			wchar_t path[32768]{};
			const DWORD size = GetModuleFileNameW(nullptr, path, 32768);
			if (!size || size >= 32768) return;
			packaged.assign(path, size);
			const auto end = packaged.find_last_of(L"\\/");
			if (end == std::wstring::npos) return;
			packaged.resize(end+1);
			packaged += L"streamline";
			directory = packaged.c_str();
		}
		module = LoadLibraryExW((std::wstring(directory) + L"/sl.interposer.dll").c_str(), nullptr,
		                        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!module) {
			fprintf(stderr, "[sl] load failed %lu\n", GetLastError());
			return;
		}
		auto init = resolve<PFun_slInit>("slInit");
		auto finish = resolve<PFun_slShutdown>("slShutdown");
		auto query = resolve<PFun_slGetFeatureRequirements>("slGetFeatureRequirements");
		setInfo = resolve<PFun_slSetVulkanInfo>("slSetVulkanInfo");
		getFunction = resolve<PFun_slGetFeatureFunction>("slGetFeatureFunction");
		if (!init || !finish || !query || !setInfo || !getFunction) return stop();
		sl::Preferences p{};
		p.pathsToPlugins = &directory;
		p.numPathsToPlugins = 1;
		p.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
		p.projectId = "a10e2777-9818-4681-b625-25d71ae45d72";
		p.engineVersion = "1.0";
		p.renderAPI = sl::RenderAPI::eVulkan;
		p.featuresToLoad = &feature;
		p.numFeaturesToLoad = 1;
		if (!check("init", init(p, sl::kSDKVersion))) return stop();
		shutdown = finish;
		if (!check("requirements", query(feature, requirements))) return stop();
		const auto& r = requirements;
		if (r.vkNumGraphicsQueuesRequired || r.vkNumComputeQueuesRequired ||
		    r.vkNumOpticalFlowQueuesRequired || r.vkNumFeatures13) {
			fprintf(stderr, "[sl] unsupported extra queues or Vulkan 1.3 features\n");
			return stop();
		}
		for (unsigned i = 0; i < r.vkNumFeatures12; ++i) {
			const char* n = r.vkFeatures12[i];
			if (strcmp(n, "descriptorIndexing") && strcmp(n, "timelineSemaphore") && strcmp(n, "bufferDeviceAddress")) {
				fprintf(stderr, "[sl] unsupported Vulkan feature %s\n", n);
				return stop();
			}
		}
	}

	template<class Available>
	void append(bool device, std::vector<const char*>& names, Available available) {
		if (!active()) return;
		const auto& r = requirements;
		auto list = device ? r.vkDeviceExtensions : r.vkInstanceExtensions;
		auto count = device ? r.vkNumDeviceExtensions : r.vkNumInstanceExtensions;
		const auto before = names.size();
		for (unsigned i = 0; i < count; ++i) {
			const char* name = list[i];
			// The SDK lists both mutually exclusive variants. Use KHR as in sl-qualite.
			if (device && !strcmp(name, "VK_EXT_buffer_device_address")) continue;
			bool present = false;
			for (auto existing: names) present |= !strcmp(existing, name);
			if (present) continue;
			if (!available(name)) {
				fprintf(stderr, "[sl] unavailable %s\n", name);
				names.resize(before);
				return stop();
			}
			names.push_back(name);
		}
	}

	void bind(VkInstance instance, VkPhysicalDevice gpu, VkDevice device, uint32_t family) {
		if (!active()) return;
		sl::VulkanInfo info{};
		info.instance = instance;
		info.physicalDevice = gpu;
		info.device = device;
		info.computeQueueFamily = info.graphicsQueueFamily = family;
		if (!check("slSetVulkanInfo", setInfo(info))) return stop();
		void* fn = nullptr;
		if (!check("getSettings", getFunction(feature, "slDLSSGetOptimalSettings", fn)) || !fn) return stop();
		sl::DLSSOptions options{};
		options.mode = sl::DLSSMode::eMaxQuality;
		options.outputWidth = 2560;
		options.outputHeight = 1440;
		sl::DLSSOptimalSettings settings{};
		if (!check("quality", reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(fn)(options, settings)) ||
		    !settings.optimalRenderWidth || !settings.optimalRenderHeight) return stop();
		fprintf(stderr, "[sl] settings probe: Quality %ux%u -> 2560x1440, no evaluation\n",
		        settings.optimalRenderWidth, settings.optimalRenderHeight);
		const auto* enable = std::getenv("APS5_SL_EVALUATE");
		if (!enable || strcmp(enable, "1")) return;
		frame.settings = reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(fn);
		frame.token = resolve<PFun_slGetNewFrameToken>("slGetNewFrameToken");
		frame.constants = resolve<PFun_slSetConstants>("slSetConstants");
		frame.evaluate = resolve<PFun_slEvaluateFeature>("slEvaluateFeature");
		frame.release = resolve<PFun_slFreeResources>("slFreeResources");
		fn = nullptr;
		if (!frame.token || !frame.constants || !frame.evaluate || !frame.release ||
		    !check("getOptions", getFunction(feature, "slDLSSSetOptions", fn)) || !fn) return stop();
		frame.options = reinterpret_cast<PFun_slDLSSSetOptions*>(fn);
	}
};
} // namespace Libs::Graphics
