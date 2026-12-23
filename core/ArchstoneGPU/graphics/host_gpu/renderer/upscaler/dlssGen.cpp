// [dlss-g] Generation d'images DLSS x2 a x6, branchee sur le fil d'affichage (voir frameGen.cpp et swapchain.cpp).
#include "graphics/host_gpu/renderer/upscaler/dlssGen.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/upscaler/frameGen.h"
#include "graphics/host_gpu/renderer/upscaler/ngxLock.h"

#include <chrono>
#include <vector>

namespace Libs::Graphics::ImageGen {
namespace {

struct View { VkImage image; VkFormat format; uint32_t width, height; VkImageView view; };
std::vector<View>  g_views;
DlssGen::Generator g_generator;
bool               g_reset = true;

VkImageView ViewOf(GraphicContext& graphics, const VulkanImage& image, VkImageAspectFlags aspect) {
	const auto handle = static_cast<VkImage>(image.image);
	const auto format = static_cast<VkFormat>(image.format);
	for (const auto& v: g_views) {
		if (v.image == handle && v.format == format && v.width == image.extent.width && v.height == image.extent.height) { return v.view; }
	}
	vk::ImageViewCreateInfo create {};
	create.image            = image.image;
	create.viewType         = vk::ImageViewType::e2D;
	create.format           = image.format;
	create.subresourceRange = {static_cast<vk::ImageAspectFlags>(aspect), 0, 1, 0, 1};
	vk::ImageView view      = nullptr;
	if (graphics.device.createImageView(&create, nullptr, &view) != vk::Result::eSuccess) { return nullptr; }
	g_views.push_back({handle, format, image.extent.width, image.extent.height, static_cast<VkImageView>(view)});
	return static_cast<VkImageView>(view);
}

Dlss::Resource Describe(GraphicContext& graphics, const VulkanImage& image, bool depth, bool written) {
	const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
	return {ViewOf(graphics, image, aspect), static_cast<VkImage>(image.image), {aspect, 0, 1, 0, 1}, static_cast<VkFormat>(image.format),
	        image.extent.width, image.extent.height, 0, static_cast<uint8_t>(written ? 1 : 0)};
}

}   // namespace

int DlssMax(GraphicContext& graphics) {
	static const int max = [&] {
		wchar_t     path[2048] {};
		std::wstring folder;
		if (const wchar_t* forced = _wgetenv(L"APS5_DLSSG_DIR"); forced != nullptr && *forced != 0) {
			folder = forced;
		} else {
			const DWORD n = GetModuleFileNameW(nullptr, path, 2048);
			folder.assign(path, n);
			folder.resize(folder.find_last_of(L"\\/") + 1);
			folder += L"streamline";
		}
		int found = 0;
		if (graphics.physical_device_properties.vendorID == 0x10de && GetFileAttributesW((folder + L"\\nvngx_dlssg.dll").c_str()) != INVALID_FILE_ATTRIBUTES) {
			const std::lock_guard lock(NgxMutex());
			found = g_generator.Start(static_cast<VkInstance>(graphics.instance), static_cast<VkPhysicalDevice>(graphics.physical_device), static_cast<VkDevice>(graphics.device),
			                          VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr, VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, folder);
		}
		char text[8];
		std::snprintf(text, sizeof(text), "%d", found);
		SetEnvironmentVariableA("APS5_FG_DLSS_MAX", text);   // le menu ne montre que ce que la carte sait faire
		return found;
	}();
	return g_generator.Failed() ? 0 : max;
}

void DlssReset() noexcept { g_reset = true; }

bool DlssInterpolate(GraphicContext& graphics, vk::CommandBuffer command, const VulkanImage& color, const Inputs& inputs, const VulkanImage& output, int index, int count) {
	const auto now = std::chrono::steady_clock::now();
	static std::chrono::steady_clock::time_point last {};
	if (now - last > std::chrono::milliseconds(150)) { g_reset = true; }
	last = now;
	const std::lock_guard lock(NgxMutex());
	const auto            raw = static_cast<VkCommandBuffer>(command);
	const auto            fmt = static_cast<VkFormat>(color.format);
	if (!g_generator.Matches(color.extent.width, color.extent.height, fmt, inputs.motion.extent.width, inputs.motion.extent.height)) {
		{
			Common::LockGuard queue(graphics.queue_mutex);
			(void)graphics.device.waitIdle();
		}
		g_generator.Release();
		for (const auto& v: g_views) { graphics.device.destroyImageView(vk::ImageView(v.view), nullptr); }
		g_views.clear();
		g_reset = true;
		(void)g_generator.Create(raw, color.extent.width, color.extent.height, fmt, inputs.motion.extent.width, inputs.motion.extent.height);
		return false;   // la premiere image generee attend l'image suivante
	}
	static bool          first = true;   // remise a zero : valable pour toute la serie de cette image
	if (index == 1) { first = g_reset; g_reset = false; }
	DlssGen::Generator::Frame frame;
	frame.color           = Describe(graphics, color, false, false);
	frame.depth           = Describe(graphics, inputs.depth, true, false);
	frame.motion          = Describe(graphics, inputs.motion, false, false);
	frame.output          = Describe(graphics, output, false, true);
	frame.motion_scale[0] = -static_cast<float>(inputs.motion.extent.width);
	frame.motion_scale[1] = -static_cast<float>(inputs.motion.extent.height);
	frame.count           = static_cast<unsigned>(count);
	frame.index           = static_cast<unsigned>(index);
	frame.reset           = first;
	return g_generator.Evaluate(raw, frame) && !first;
}

// Attente precise : a x6 les images sont espacees de moins de 3 ms, le sommeil ordinaire de Windows est trop grossier.
void WaitUntil(std::chrono::steady_clock::time_point when) noexcept {
	static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* haute resolution */, TIMER_ALL_ACCESS);
	const auto    left  = when - std::chrono::steady_clock::now();
	const auto    ns    = std::chrono::duration_cast<std::chrono::nanoseconds>(left).count();
	if (ns <= 0) { return; }
	if (timer != nullptr && ns > 700000) {
		LARGE_INTEGER due;
		due.QuadPart = -((ns - 500000) / 100);
		if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(timer, 100); }
	}
	while (std::chrono::steady_clock::now() < when) { YieldProcessor(); }
}

}   // namespace Libs::Graphics::ImageGen
