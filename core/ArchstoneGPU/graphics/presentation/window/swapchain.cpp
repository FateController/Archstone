#include "common/assert.h"
#include "graphics/renderDiagnostics.h"
#include "common/waitSite.h"   // [wait-site] levier 44
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "gpu_blit_shaders/gpu_blit_fs_triangle_spv.h"
#include "gpu_blit_shaders/gpu_fsr_easu_spv.h"
#include "gpu_blit_shaders/gpu_fsr_rcas_spv.h"
#include "gpu_blit_shaders/gpu_cmaa2_spv.h"
#include "gpu_blit_shaders/gpu_video_out_overlay_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "prx/libSceAgcDriver/Execution/include/UpscaleMode.hpp"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/upscaler/upscaler.h"
#include "graphics/host_gpu/renderer/upscaler/frameGen.h"   // [gen-images]
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/openxrHeadset.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/precompileNotice.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window/windowInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <thread>
#include <memory>
#include <vector>
#include <vulkan/vk_platform.h>

#include <vk_mem_alloc.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
namespace Libs::Graphics {

// [direct-2212] Synchronisation verticale changee dans le menu, sans redemarrer : 0 = reglage du lancement, 1 fifo, 2 mailbox, 3 immediate.
static std::atomic<int> g_live_present {0};
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char* name, char* buffer, unsigned long size);
static Config::PresentMode LivePresentMode() {
	switch (g_live_present.load(std::memory_order_relaxed)) {
		case 1: return Config::PresentMode::Fifo;
		case 2: return Config::PresentMode::Mailbox;
		case 3: return Config::PresentMode::Immediate;
		default: return Config::GetPresentMode();
	}
}
static bool PollPresentMode() {   // une lecture toutes les 30 images
	static int count = 0;
	if (++count % 30 != 0) { return false; }
	char       text[4] {};
	const auto n    = GetEnvironmentVariableA("APS5_PRESENT_LIVE", text, sizeof(text));
	const int  want = n == 1 && text[0] >= '1' && text[0] <= '3' ? text[0] - '0' : 0;
	if (want == g_live_present.load(std::memory_order_relaxed)) { return false; }
	const auto before = LivePresentMode();
	g_live_present    = want;
	if (LivePresentMode() == before) { return false; }
	std::fprintf(stderr, "[direct] synchronisation verticale : mode %d\n", want);
	std::fflush(stderr);
	return true;
}

struct Presenter::Frame {
	VulkanImage   image;
	vk::ImageView view         = nullptr;
	uint64_t      present_tick = 0;
	bool          busy         = false;
	uint32_t      source_flags = 0;
	bool          blank        = false;
	ImageGen::Inputs gen;               // [gen-images] profondeur et mouvement de cette image
	bool             gen_used = false;  // deja montree (rafraichissement) : ne pas regenerer

	void Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format);
	void Transit(CommandRecorder command, vk::ImageLayout layout, vk::AccessFlags2 access);
	void CopyFrom(CommandBuffer& command, Image& source);
	void Clear(CommandBuffer& command, const vk::ClearColorValue& color);
};

class FramePool final {
public:
	FramePool(WindowContext& window, CommandScheduler& scheduler)
	    : m_window(window), m_scheduler(scheduler) {}
	~FramePool() {
		{
			Common::WaitSiteScope wait_site(17);   // [wait-site] levier 44
			m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
		}
		for (auto& frame: m_frames) {
			m_window.graphic_ctx.device.destroyImageView(frame->view, nullptr);
			if (frame->image.image != nullptr) {
				m_window.graphic_ctx.DeleteImage(frame->image);
			}
		}
	}
	ARCH_CLASS_NO_COPY(FramePool);

	void Initialize(uint32_t count, vk::Format format) {
		Common::LockGuard lock(m_mutex);
		m_format = format;
		m_frames.reserve(count);
		m_free.reserve(count);
		for (uint32_t i = 0; i < count; i++) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
	}

	void SetFormat(vk::Format format) {
		Common::LockGuard lock(m_mutex);
		m_format = format;
	}

	vk::Format GetFormat() {
		Common::LockGuard lock(m_mutex);
		return m_format;
	}

	Presenter::Frame* Acquire(vk::Extent2D extent, vk::Format format) {
		m_mutex.Lock();
		if (m_free.empty()) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
		const auto compatible = std::ranges::find_if(m_free, [&](const auto* frame) {
			return frame->image.extent.width == extent.width &&
			       frame->image.extent.height == extent.height && frame->image.format == format;
		});
		auto*      frame      = compatible == m_free.end() ? m_free.back() : *compatible;
		if (compatible != m_free.end()) {
			*compatible = m_free.back();
		}
		m_free.pop_back();
		frame->busy = true;
		m_mutex.Unlock();

		{
			Common::WaitSiteScope wait_site(18);   // [wait-site] levier 44
			m_scheduler.Wait(frame->present_tick);
		}
		return frame;
	}

	void Release(Presenter::Frame* frame) {
		Common::LockGuard lock(m_mutex);
		if (!frame->busy) {
			EXIT("prepared frame was released twice\n");
		}
		frame->busy = false;
		m_free.push_back(frame);
	}

private:
	WindowContext&                                 m_window;
	CommandScheduler&                              m_scheduler;
	Common::Mutex                                  m_mutex;
	std::vector<std::unique_ptr<Presenter::Frame>> m_frames;
	std::vector<Presenter::Frame*>                 m_free;
	vk::Format                                     m_format = vk::Format::eUndefined;
};

void Presenter::Frame::Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format) {
	if (extent.width == 0 || extent.height == 0 || format == vk::Format::eUndefined) {
		EXIT("unsupported prepared frame, extent=%ux%u format=%d\n", extent.width, extent.height,
		     static_cast<int>(format));
	}
	auto&      dst        = image;
	const bool compatible = dst.image != nullptr && dst.extent.width == extent.width &&
	                        dst.extent.height == extent.height && dst.format == format;
	if (compatible) {
		return;
	}

	const auto features = graphics.GetFormatProperties(format).optimalTilingFeatures;
	const auto required =
	    vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
	    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferSrc |
	    vk::FormatFeatureFlagBits::eTransferDst;
	if ((features & required) != required) {
		EXIT("prepared presentation format lacks optimal blit support: format=%d features=0x%x\n",
		     static_cast<int>(format), static_cast<vk::FormatFeatureFlags::MaskType>(features));
	}

	if (dst.image != nullptr) {
		graphics.device.destroyImageView(view, nullptr);
		view = nullptr;
		graphics.DeleteImage(dst);
	}

	vk::ImageCreateInfo create {};
	create.sType         = vk::StructureType::eImageCreateInfo;
	create.imageType     = vk::ImageType::e2D;
	create.extent        = {extent.width, extent.height, 1};
	create.mipLevels     = 1;
	create.arrayLayers   = 1;
	create.format        = format;
	create.tiling        = vk::ImageTiling::eOptimal;
	create.initialLayout = vk::ImageLayout::eUndefined;
	create.usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
	               vk::ImageUsageFlagBits::eSampled;
	create.sharingMode = vk::SharingMode::eExclusive;
	create.samples     = vk::SampleCountFlagBits::e1;
	if (!graphics.CreateImage(create, dst)) {
		EXIT("failed to allocate prepared presentation image, extent=%ux%u format=%d\n",
		     extent.width, extent.height, static_cast<int>(format));
	}
}

void Presenter::Frame::Transit(CommandRecorder command, vk::ImageLayout layout,
                               vk::AccessFlags2 access) {
	const auto     stage  = access == vk::AccessFlagBits2::eTransferRead ||
	                                access == vk::AccessFlagBits2::eTransferWrite
	                            ? vk::PipelineStageFlagBits2::eTransfer
	                            : vk::PipelineStageFlagBits2::eAllCommands;
	constexpr auto writes = vk::AccessFlagBits2::eTransferWrite |
	                        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eMemoryWrite;
	if (image.state.layout == layout && image.state.access_mask == access &&
	    !static_cast<bool>(image.state.access_mask & writes)) {
		return;
	}
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask                    = image.state.pl_stage;
	barrier.srcAccessMask                   = image.state.access_mask;
	barrier.dstStageMask                    = stage;
	barrier.dstAccessMask                   = access;
	barrier.oldLayout                       = image.state.layout;
	barrier.newLayout                       = layout;
	barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.image                           = image.image;
	barrier.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	barrier.subresourceRange.baseMipLevel   = 0;
	barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
	image.state = {stage, access, layout};
}

void Presenter::Frame::CopyFrom(CommandBuffer& command_buffer, Image& source) {
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {},
	               command);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageCopy copy {};
	copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, source.backing.layers};
	copy.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, image.layers};
	copy.extent         = {std::min(source.backing.extent.width, image.extent.width),
	                       std::min(source.backing.extent.height, image.extent.height), 1};
	EXIT_IF(copy.srcSubresource.layerCount != copy.dstSubresource.layerCount);
	command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal, image.image,
	                  vk::ImageLayout::eTransferDstOptimal, copy);
}

void Presenter::Frame::Clear(CommandBuffer& command_buffer, const vk::ClearColorValue& color) {
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	command.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, &color, 1, &range);
}

namespace {

// [fix-gel] Aucune attente non bornee sur le chemin de presentation.
//  - drain : budget unique consomme a chaque reconfiguration de swapchain.
//  - acquire : plafond d'attente d'une image presentable.
constexpr uint64_t kDrainBudgetNs   = 250ull * 1000ull * 1000ull;
constexpr uint64_t kAcquireTimeoutNs = 1000ull * 1000ull * 1000ull;

}  // namespace

class Swapchain final {
public:
	enum class Status : uint8_t { Success, Recreate, SurfaceLost, Skipped };

	explicit Swapchain(WindowContext& window): m_window(window) {}
	~Swapchain();
	ARCH_CLASS_NO_COPY(Swapchain);

	// [fix-gel] old_swapchain : la generation precedente est cedee a vkCreateSwapchainKHR au
	// lieu d'etre detruite avant (c'est cette cession qui rend l'image en vol a DXGI).
	void                 Create(vk::SwapchainKHR old_swapchain = nullptr);
	void                 Recreate(bool surface_lost = false);
	// [fix-gel] libere les generations deja drainees ; ne bloque pas (appele a chaque image)
	void                 ReclaimDeferred() { ReclaimRetired(false); }
	[[nodiscard]] bool   NeedsResize() const;
	[[nodiscard]] Status AcquireNextImage(CommandScheduler& scheduler);
	[[nodiscard]] bool   PrepareSystemOverlay();
	void     RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
	                               const Presenter::Layer& overlay, bool draw_system_overlay);
	uint64_t Submit(CommandScheduler& scheduler);
	[[nodiscard]] Status Present();

	[[nodiscard]] uint32_t ImageCount() const noexcept {
		return static_cast<uint32_t>(m_images.size());
	}
	[[nodiscard]] vk::Format Format() const noexcept { return m_format; }
	[[nodiscard]] vk::Extent2D GameExtent(const vk::Extent3D& source) const;   // [gen-images] taille du jeu a l'ecran
	[[nodiscard]] bool IsHdrSupported() const noexcept { return m_hdr_supported.load(); }
	bool SetHdr(bool hdr) {
		const bool changed = m_hdr_active != (hdr && IsHdrSupported());
		m_hdr_requested = hdr;
		return changed;
	}

private:
	vk::SurfaceFormatKHR SelectFormat();
	void Destroy();
	// [fix-gel] destruction differee d'une generation (voir Recreate) : rien n'est detruit
	// tant que la valeur timeline de son dernier batch n'est pas atteinte.
	struct Retired;
	void RetireCurrent();
	void ReclaimRetired(bool budgeted);
	void ReleaseRetired(Retired& retired);
	void EnsureFsrPipelines();
	void DrawFsr(vk::CommandBuffer command, Presenter::Frame* source,
	             const vk::Rect2D& game_rect);
	void DrawRcasNative(vk::CommandBuffer command, Presenter::Frame* source,
	                    const vk::Rect2D& game_rect);
	void DrawCmaa2(vk::CommandBuffer command, Presenter::Frame* source,
	               const vk::Rect2D& game_rect);
	void DrawLayer(vk::CommandBuffer command, const Presenter::Layer& layer,
	               const vk::Rect2D& rect);

	WindowContext&   m_window;
	vk::SwapchainKHR m_handle = nullptr;
	vk::Format       m_format = vk::Format::eUndefined;
	bool m_probeEnabled = false, m_probeTaken = false;
	unsigned m_probeFrame = 0;
	vk::DeviceSize m_probeOffset = 0;
	vk::DeviceSize m_probeBytes = 0;
	VkBuffer m_probeBuffer = VK_NULL_HANDLE;
	VmaAllocation m_probeAllocation = nullptr;
	std::filesystem::path m_probeDir;
	std::atomic_bool m_hdr_supported {false};
	bool             m_hdr_requested = false;
	bool             m_hdr_active    = false;
	vk::Extent2D     m_extent {};
	vk::Extent2D                   m_window_extent {};
	std::vector<vk::Image>         m_images;
	std::vector<vk::ImageView>     m_image_views;
	std::vector<vk::Semaphore>     m_image_acquired;
	std::vector<uint64_t>          m_image_acquired_ticks;
	std::vector<vk::Semaphore>     m_render_complete;
	// [fix-gel] generations en attente de drain, et semaphores orphelins (detruits a l'arret)
	std::vector<vk::Semaphore> m_orphan_semaphores;
	CommandScheduler*          m_scheduler        = nullptr;
	uint64_t                   m_last_submit_tick = 0;
	uint32_t                   m_acquire_timeouts = 0;
	std::unique_ptr<SystemOverlay> m_system_overlay;
	struct UpscaleSlot {
		VulkanImage   image {};
		vk::ImageView view = nullptr;
	};

	vk::DescriptorSetLayout        m_overlay_descriptors = nullptr;
	vk::PipelineLayout             m_overlay_layout      = nullptr;
	vk::Pipeline                   m_overlay_pipeline    = nullptr;
	vk::Sampler                    m_overlay_sampler     = nullptr;
	AgcDriver::UpscaleMode                    m_upscale_mode {};
	std::vector<std::unique_ptr<UpscaleSlot>> m_upscale_slots;
	vk::DescriptorSetLayout        m_fsr_descriptors     = nullptr;
	vk::PipelineLayout             m_easu_layout         = nullptr;
	vk::Pipeline                   m_easu_pipeline       = nullptr;
	vk::PipelineLayout             m_rcas_layout         = nullptr;
	vk::Pipeline                   m_rcas_pipeline       = nullptr;
	vk::PipelineLayout             m_cmaa2_layout        = nullptr;
	vk::Pipeline                   m_cmaa2_pipeline      = nullptr;
	vk::Sampler                    m_fsr_sampler         = nullptr;
	// [fix-gel] Tout ce qui appartient a une generation de swapchain et que le GPU peut encore
	// referencer : handle, vues, semaphores ET pipelines (recompiles car lies au format).
	struct Retired {
		vk::SwapchainKHR                          handle = nullptr;
		std::vector<vk::ImageView>                views;
		std::vector<vk::Semaphore>                image_acquired;
		std::vector<vk::Semaphore>                render_complete;
		std::unique_ptr<SystemOverlay>            system_overlay;
		std::vector<std::unique_ptr<UpscaleSlot>> upscale_slots;
		vk::DescriptorSetLayout overlay_descriptors = nullptr;
		vk::PipelineLayout      overlay_layout      = nullptr;
		vk::Pipeline            overlay_pipeline    = nullptr;
		vk::Sampler             overlay_sampler     = nullptr;
		vk::DescriptorSetLayout fsr_descriptors     = nullptr;
		vk::PipelineLayout      easu_layout         = nullptr;
		vk::Pipeline            easu_pipeline       = nullptr;
		vk::PipelineLayout      rcas_layout         = nullptr;
		vk::Pipeline            rcas_pipeline       = nullptr;
		vk::PipelineLayout      cmaa2_layout        = nullptr;
		vk::Pipeline            cmaa2_pipeline      = nullptr;
		vk::Sampler             fsr_sampler         = nullptr;
		uint64_t                last_tick           = 0;
	};
	std::vector<Retired>           m_retired;
	uint32_t                       m_image_index         = 0;
	uint32_t                       m_frame_index         = 0;
};

struct Presenter::Impl {
	explicit Impl(WindowContext& owner)
	    : renderer(*owner.render_context), window(owner), swapchain(owner),
	      present_scheduler(renderer, owner.graphic_ctx), frames(owner, present_scheduler) {
#if defined(ARCHPC_ARCH)
		if (owner.surface == nullptr) {
			return;
		}
#endif
		swapchain.Create();
		frames.Initialize(swapchain.ImageCount(), swapchain.Format());
	}

	void RecoverSwapchain(Swapchain::Status status) {
		LOGF("Recovering Vulkan swapchain%s\n",
		     status == Swapchain::Status::SurfaceLost ? " and surface" : "");
		Common::DebugCounters::Add(Common::DebugCounters::Counter::SwapchainRecreations);
		swapchain.Recreate(status == Swapchain::Status::SurfaceLost);
		frames.SetFormat(swapchain.Format());
	}

	Image& ResolveSurface(const ImageInfo& info) {
		TextureCache::ImageDesc desc {};
		desc.info                  = info;
		desc.view_info.format      = info.pixel_format;
		desc.view_info.type        = vk::ImageViewType::e2D;
		desc.view_info.aspect      = vk::ImageAspectFlagBits::eColor;
		desc.view_info.base_level  = 0;
		desc.view_info.level_count = 1;
		desc.view_info.base_layer  = 0;
		desc.view_info.layer_count = 1;
		desc.view_info.usage       = vk::ImageUsageFlagBits::eTransferSrc;
		desc.type                  = TextureCache::BindingType::VideoOut;

		auto&      cache      = renderer.GetTextureCache();
		const auto image_id   = cache.FindImage(desc);
		auto&      image      = cache.GetImage(image_id);
		image.usage.video_out = true;
		cache.UpdateImage(image_id);
		return image;
	}
	void Present();
	void PresentOnce();   // [gen-images] une image a l'ecran
	[[nodiscard]] bool Generate(Frame& frame, int index = 1, int count = 1);
	Frame                                 generated;
	Frame                                 scaled;        // [gen-images] image du jeu ramenee a la taille de l'ecran
	vk::Extent2D                          gen_extent {}, gen_wanted {};
	std::chrono::steady_clock::time_point gen_wanted_since {};
	[[nodiscard]] bool MakeGenImage(Frame& target, vk::Extent2D extent, vk::Format format);
	std::chrono::steady_clock::time_point last_game_frame {};
	double                                game_frame_ms = 0.0;

	RenderContext&        renderer;
	WindowContext&        window;
	Swapchain             swapchain;
	CommandScheduler      present_scheduler;
	FramePool             frames;
	Common::Mutex         present_mutex;
	std::array<Layer, 2>  layers {};
	std::atomic<uint64_t> presented_overlay_revision {0};
};

vk::SurfaceFormatKHR Swapchain::SelectFormat() {
	const auto& formats    = m_window.surface_capabilities.formats;
	auto&       graphics   = m_window.graphic_ctx;
	const auto  hdr_format = std::ranges::find_if(formats, [&](const auto& candidate) {
		return candidate.colorSpace == vk::ColorSpaceKHR::eHdr10St2084EXT &&
		       IsHdrSwapchainFormat(candidate.format) &&
		       static_cast<bool>(
		           graphics.GetFormatProperties(candidate.format).optimalTilingFeatures &
		           vk::FormatFeatureFlagBits::eBlitDst);
	});
	m_hdr_supported        = Config::HdrEnabled() && hdr_format != formats.end();
	m_hdr_active           = m_hdr_requested && IsHdrSupported();
	if (m_hdr_active) {
		return *hdr_format;
	}
	if (Config::HdrEnabled() && !IsHdrSupported()) {
		LOGF("HDR10 surface unavailable; using SDR output\n");
	}
	if (formats.size() == 1 && formats.front().format == vk::Format::eUndefined) {
		return {vk::Format::eR8G8B8A8Unorm, vk::ColorSpaceKHR::eSrgbNonlinear};
	}
	for (const auto& candidate: formats) {
		if (candidate.colorSpace != vk::ColorSpaceKHR::eSrgbNonlinear) {
			continue;
		}
		switch (candidate.format) {
			case vk::Format::eB8G8R8A8Unorm:
			case vk::Format::eR8G8B8A8Unorm: return candidate;
			default: break;
		}
	}
	EXIT("no supported UNORM swapchain format\n");
}

void Swapchain::Create(vk::SwapchainKHR old_swapchain) {
	auto& graphics = m_window.graphic_ctx;
	EXIT_IF(graphics.device == nullptr);
	EXIT_IF(m_window.surface == nullptr);

	{
		Common::LockGuard lock(m_window.mutex);
		m_window_extent = {graphics.screen_width, graphics.screen_height};
	}
	EXIT_IF(m_window_extent.width == 0);
	EXIT_IF(m_window_extent.height == 0);
	m_window.RefreshSurfaceCapabilities();
	const auto& surface = m_window.surface_capabilities;
	EXIT_NOT_IMPLEMENTED(surface.formats.empty());

	m_extent = surface.capabilities.currentExtent;
	if (m_extent.width == std::numeric_limits<uint32_t>::max()) {
		m_extent.width =
		    std::clamp(m_window_extent.width, surface.capabilities.minImageExtent.width,
		               surface.capabilities.maxImageExtent.width);
		m_extent.height =
		    std::clamp(m_window_extent.height, surface.capabilities.minImageExtent.height,
		               surface.capabilities.maxImageExtent.height);
	}
	uint32_t image_count = surface.capabilities.minImageCount + 1;
	if (surface.capabilities.maxImageCount != 0) {
		image_count = std::min(image_count, surface.capabilities.maxImageCount);
	}
	const auto transform =
	    surface.capabilities.supportedTransforms & vk::SurfaceTransformFlagBitsKHR::eIdentity
	        ? vk::SurfaceTransformFlagBitsKHR::eIdentity
	        : surface.capabilities.currentTransform;
	const auto composite =
	    surface.capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque
	        ? vk::CompositeAlphaFlagBitsKHR::eOpaque
	        : vk::CompositeAlphaFlagBitsKHR::eInherit;

	const auto format = SelectFormat();
	m_format                      = format.format;
	const auto swapchain_features = graphics.GetFormatProperties(m_format).optimalTilingFeatures;
	if (!static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eBlitDst)) {
		EXIT("swapchain format cannot be a blit destination: format=%d\n",
		     static_cast<int>(m_format));
	}
	if (m_extent.width == 0 || m_extent.height == 0) {
		return;
	}

	vk::SwapchainCreateInfoKHR create_info {};
	create_info.sType            = vk::StructureType::eSwapchainCreateInfoKHR;
	create_info.surface          = m_window.surface;
	create_info.minImageCount    = image_count;
	create_info.imageFormat      = format.format;
	create_info.imageColorSpace  = format.colorSpace;
	create_info.imageExtent      = m_extent;
	create_info.imageArrayLayers = 1;
	create_info.imageUsage =
	    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst;
	if (const char* dir = std::getenv("APS5_NATIVE_PROBE_DIR"); dir && *dir &&
	    (surface.capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eTransferSrc)) {
		m_probeDir = dir;
		m_probeEnabled = true;
		create_info.imageUsage |= vk::ImageUsageFlagBits::eTransferSrc;
	} else {
		m_probeEnabled = false;
	}
	create_info.imageSharingMode = vk::SharingMode::eExclusive;
	create_info.preTransform     = transform;
	create_info.compositeAlpha   = composite;
	switch (LivePresentMode()) {
		case Config::PresentMode::Mailbox:
			create_info.presentMode = vk::PresentModeKHR::eMailbox;
			break;
		case Config::PresentMode::Immediate:
			create_info.presentMode = vk::PresentModeKHR::eImmediate;
			break;
		case Config::PresentMode::Fifo:
		default: create_info.presentMode = vk::PresentModeKHR::eFifo; break;
	}
	if (std::find(surface.present_modes.begin(), surface.present_modes.end(),
	              create_info.presentMode) == surface.present_modes.end()) {
		LOGF("warning: requested present mode is unavailable; falling back to Fifo\n");
		create_info.presentMode = vk::PresentModeKHR::eFifo;
	}
	create_info.clipped = VK_TRUE;
	// [fix-gel] Cession de l'ancienne swapchain au pilote. C'est CETTE ligne qui rend l'image
	// encore detenue par la file de flip DXGI, donc qui debloque la presentation lors d'un
	// changement de taille. Elle doit rester avant tout drain (voir Recreate()).
	create_info.oldSwapchain = old_swapchain;
	RequireVulkanSuccess(graphics.device.createSwapchainKHR(&create_info, nullptr, &m_handle),
	                     "vkCreateSwapchainKHR");
	EXIT_IF(m_handle == nullptr);
	LOGF("Vulkan presentation: %s\n", m_hdr_active ? "HDR10 (PQ)" : "SDR");
	m_upscale_mode = AgcDriver::SelectUpscaleMode(std::getenv("ARCHPC_UPSCALE"),
	                                              std::getenv("ARCHPC_FSR_SHARPNESS"));
	if (m_upscale_mode.fsr) {
		LOGF("[present] ARCHPC_UPSCALE=fsr: FSR 1 EASU and RCAS when the window is larger than the "
		     "display buffer, the normal scaler otherwise; RCAS sharpness %.2f\n",
		     static_cast<double>(m_upscale_mode.sharpness));
	} else if (m_upscale_mode.cmaa2) {
		LOGF("[present] ARCHPC_UPSCALE=cmaa2: Intel CMAA2 conservative morphological anti-aliasing "
		     "at native 1:1 resolution\n");
	} else if (m_upscale_mode.rcas) {
		LOGF("[present] ARCHPC_UPSCALE=rcas: 1:1 native RCAS contrast-adaptive sharpening; "
		     "RCAS sharpness %.2f\n",
		     static_cast<double>(m_upscale_mode.sharpness));
	}

	m_images = EnumerateVulkan<vk::Image>(
	    "vkGetSwapchainImagesKHR", [&](uint32_t* count, vk::Image* images) {
		    return graphics.device.getSwapchainImagesKHR(m_handle, count, images);
	    });
	EXIT_NOT_IMPLEMENTED(m_images.empty());

	m_image_views.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		vk::ImageViewCreateInfo view {};
		view.sType                           = vk::StructureType::eImageViewCreateInfo;
		view.image                           = m_images[i];
		view.viewType                        = vk::ImageViewType::e2D;
		view.format                          = m_format;
		view.components                      = {};
		view.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
		view.subresourceRange.baseArrayLayer = 0;
		view.subresourceRange.baseMipLevel   = 0;
		view.subresourceRange.layerCount     = 1;
		view.subresourceRange.levelCount     = 1;
		RequireVulkanSuccess(graphics.device.createImageView(&view, nullptr, &m_image_views[i]),
		                     "vkCreateImageView");
		EXIT_IF(m_image_views[i] == nullptr);
	}

	vk::SemaphoreCreateInfo semaphore_info {};
	semaphore_info.sType = vk::StructureType::eSemaphoreCreateInfo;
	m_image_acquired.resize(m_images.size());
	m_image_acquired_ticks.assign(m_images.size(), 0);
	m_render_complete.resize(m_images.size());
	m_upscale_slots.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_image_acquired[i]),
		    "create swapchain image-acquired semaphore");
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_render_complete[i]),
		    "create swapchain render-complete semaphore");
	}
}

Swapchain::~Swapchain() {
	Destroy();
}

// [fix-gel] Libere une generation retriee. Precondition stricte : la valeur timeline du dernier
// batch de cette generation a ete atteinte (drain). Sans cette precondition, detruire un pipeline
// ou une image encore referencee par le GPU est un usage-after-free -- c'est exactement ce que
// provoquait le retrait sec du waitIdle.
void Swapchain::ReleaseRetired(Retired& retired) {
	auto& graphics = m_window.graphic_ctx;
	if (retired.system_overlay != nullptr) {
		retired.system_overlay->ReleaseVulkan();
		retired.system_overlay.reset();
	}
	graphics.device.destroyPipeline(retired.overlay_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(retired.overlay_layout, nullptr);
	graphics.device.destroyDescriptorSetLayout(retired.overlay_descriptors, nullptr);
	graphics.device.destroySampler(retired.overlay_sampler, nullptr);
	graphics.device.destroyPipeline(retired.easu_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(retired.easu_layout, nullptr);
	graphics.device.destroyPipeline(retired.rcas_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(retired.rcas_layout, nullptr);
	graphics.device.destroyPipeline(retired.cmaa2_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(retired.cmaa2_layout, nullptr);
	graphics.device.destroyDescriptorSetLayout(retired.fsr_descriptors, nullptr);
	graphics.device.destroySampler(retired.fsr_sampler, nullptr);
	for (auto& slot: retired.upscale_slots) {
		if (slot != nullptr) {
			if (slot->view != nullptr) {
				graphics.device.destroyImageView(slot->view, nullptr);
				slot->view = nullptr;
			}
			if (slot->image.image != nullptr) {
				graphics.DeleteImage(slot->image);
			}
		}
	}
	retired.upscale_slots.clear();
	for (const auto view: retired.views) {
		if (view != nullptr) {
			graphics.device.destroyImageView(view, nullptr);
		}
	}
	retired.views.clear();
	if (retired.handle != nullptr) {
		graphics.device.destroySwapchainKHR(retired.handle, nullptr);
		retired.handle = nullptr;
	}
	// Les semaphores ne sont pas detruits ici : un vkQueuePresentKHR peut encore les attendre
	// dans le moteur de presentation, et aucune API ne permet de savoir quand il a fini. Ils
	// partent a l'arret, apres un waitIdle complet (voir Destroy).
	for (const auto semaphore: retired.image_acquired) {
		if (semaphore != nullptr) {
			m_orphan_semaphores.push_back(semaphore);
		}
	}
	for (const auto semaphore: retired.render_complete) {
		if (semaphore != nullptr) {
			m_orphan_semaphores.push_back(semaphore);
		}
	}
	retired.image_acquired.clear();
	retired.render_complete.clear();
}

// [fix-gel] Detache la generation courante sans rien detruire : elle part en attente de drain.
void Swapchain::RetireCurrent() {
	if (m_handle == nullptr) {
		return;
	}
	Retired retired;
	retired.handle             = m_handle;
	retired.last_tick          = m_last_submit_tick;
	retired.views              = std::move(m_image_views);
	retired.image_acquired     = std::move(m_image_acquired);
	retired.render_complete    = std::move(m_render_complete);
	retired.system_overlay     = std::move(m_system_overlay);
	retired.upscale_slots      = std::move(m_upscale_slots);
	retired.overlay_descriptors = m_overlay_descriptors;
	retired.overlay_layout      = m_overlay_layout;
	retired.overlay_pipeline    = m_overlay_pipeline;
	retired.overlay_sampler     = m_overlay_sampler;
	retired.fsr_descriptors     = m_fsr_descriptors;
	retired.easu_layout         = m_easu_layout;
	retired.easu_pipeline       = m_easu_pipeline;
	retired.rcas_layout         = m_rcas_layout;
	retired.rcas_pipeline       = m_rcas_pipeline;
	retired.cmaa2_layout        = m_cmaa2_layout;
	retired.cmaa2_pipeline      = m_cmaa2_pipeline;
	retired.fsr_sampler         = m_fsr_sampler;
	m_retired.push_back(std::move(retired));

	m_handle              = nullptr;
	m_overlay_pipeline    = nullptr;
	m_overlay_layout      = nullptr;
	m_overlay_descriptors = nullptr;
	m_overlay_sampler     = nullptr;
	m_easu_pipeline       = nullptr;
	m_easu_layout         = nullptr;
	m_rcas_pipeline       = nullptr;
	m_rcas_layout         = nullptr;
	m_cmaa2_pipeline      = nullptr;
	m_cmaa2_layout        = nullptr;
	m_fsr_descriptors     = nullptr;
	m_fsr_sampler         = nullptr;
	m_upscale_slots.clear();
	m_system_overlay.reset();
	m_format           = vk::Format::eUndefined;
	m_extent           = {};
	m_window_extent    = {};
	m_frame_index      = 0;
	m_last_submit_tick = 0;
	m_acquire_timeouts = 0;
	m_images.clear();
	m_image_views.clear();
	m_image_acquired.clear();
	m_image_acquired_ticks.clear();
	m_render_complete.clear();
}

// [fix-gel] Drain BORNE : une seule attente, plafonnee a kDrainBudgetNs, et jamais sous
// queue_mutex (vkWaitSemaphores n'en a pas besoin). Ce qui n'est pas draine reste en attente et
// sera libere au prochain appel non budgete (ReclaimDeferred, appele a chaque image).
void Swapchain::ReclaimRetired(bool budgeted) {
	if (m_retired.empty() || m_scheduler == nullptr) {
		return;
	}
	auto&       graphics = m_window.graphic_ctx;
	vk::Semaphore timeline = m_scheduler->GetMasterSemaphore().Handle();
	if (timeline == nullptr) {
		return;
	}
	for (size_t index = 0; index < m_retired.size();) {
		auto&      retired = m_retired[index];
		bool       drained = true;
		if (retired.last_tick != 0) {
			uint64_t   value = 0;
			const auto read  = graphics.device.getSemaphoreCounterValue(timeline, &value);
			drained          = read == vk::Result::eSuccess && value >= retired.last_tick;
			if (!drained && budgeted) {
				vk::SemaphoreWaitInfo wait {};
				wait.semaphoreCount = 1;
				wait.pSemaphores    = &timeline;
				wait.pValues        = &retired.last_tick;
				drained = graphics.device.waitSemaphores(&wait, kDrainBudgetNs) ==
				          vk::Result::eSuccess;
				budgeted = false;   // un seul budget consomme par reconfiguration
			}
		}
		if (!drained) {
			++index;
			continue;
		}
		ReleaseRetired(retired);
		m_retired.erase(m_retired.begin() + static_cast<std::ptrdiff_t>(index));
	}
}

void Swapchain::Destroy() {
	auto& graphics = m_window.graphic_ctx;
	const bool pending = m_handle != nullptr || !m_image_acquired.empty() ||
	                     !m_render_complete.empty() || !m_image_views.empty() ||
	                     !m_retired.empty() || !m_orphan_semaphores.empty();
	if (!pending) {
		return;
	}
	// Arret complet : la seule attente non bornee qui reste, et elle est sans risque ici (plus
	// aucune image a presenter, donc plus rien ne peut dependre de la file de flip).
	{
		Common::LockGuard queue_lock(graphics.queue_mutex);
		RequireVulkanSuccess(graphics.queue.waitIdle(), "wait for swapchain queue");
	}
	RetireCurrent();
	for (auto& retired: m_retired) {
		ReleaseRetired(retired);
	}
	m_retired.clear();
	for (const auto semaphore: m_orphan_semaphores) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	m_orphan_semaphores.clear();
	m_format           = vk::Format::eUndefined;
	m_last_submit_tick = 0;
}

void Swapchain::Recreate(bool surface_lost) {
	// [fix-gel] ORDRE IMPOSE par la preuve du gel du 27/11 :
	//   1. liberer ce qui est deja draine (strictement non bloquant) ;
	//   2. detacher la generation courante SANS rien detruire ;
	//   3. creer la nouvelle swapchain en cedant l'ancienne (oldSwapchain) : le pilote rend
	//      l'image encore presentee a DXGI et la file de flip repart ;
	//   4. seulement apres, drain borne puis destruction differee.
	// L'ancien code faisait l'inverse : vkQueueWaitIdle sous present_mutex ET sous queue_mutex
	// AVANT toute recreation. L'image ne pouvait donc jamais etre retiree, et le fil de
	// presentation -- le seul qui pompe SDL -- restait bloque.
	ReclaimRetired(false);
	RetireCurrent();
	if (surface_lost) {
#if defined(__APPLE__)
		EXIT_IF(!SDL_RunOnMainThread(
		    [](void* window) { static_cast<WindowContext*>(window)->RecreateSurface(); }, &m_window,
		    true));
#else
		m_window.RecreateSurface();
#endif
	}
	Create(m_retired.empty() ? nullptr : m_retired.back().handle);
	ReclaimRetired(true);
}

bool Swapchain::NeedsResize() const {
	Common::LockGuard lock(m_window.mutex);
	return m_handle == nullptr || m_window_extent.width != m_window.graphic_ctx.screen_width ||
	       m_window_extent.height != m_window.graphic_ctx.screen_height;
}

Swapchain::Status Swapchain::AcquireNextImage(CommandScheduler& scheduler) {
	m_scheduler = &scheduler;
	{
		Common::WaitSiteScope wait_site(19);   // [wait-site] levier 44
		scheduler.Wait(m_image_acquired_ticks[m_frame_index]);
	}
	if (m_handle == nullptr) {
		return Status::Recreate;
	}
	// [fix-gel] Attente bornee cote noyau : avec UINT64_MAX, un handle de latence DXGI qui ne
	// rend pas la main sur changement de taille bloquait le fil de presentation indefiniment.
	const auto result = [this] {
		const ArchDiagnostics::LongWait acquireTime("image_acquire");
		return m_window.graphic_ctx.device.acquireNextImageKHR(
		    m_handle, kAcquireTimeoutNs, m_image_acquired[m_frame_index], nullptr, &m_image_index);
	}();
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eTimeout:
			// Rien n'est acquis : on saute l'image plutot que de recreer en boucle (fenetre
			// minimisee ou occluse). Trois expirations consecutives forcent la recreation.
			LOGF("vkAcquireNextImageKHR timed out after 1 s\n");
			if (++m_acquire_timeouts >= 3) {
				m_acquire_timeouts = 0;
				return Status::Recreate;
			}
			return Status::Skipped;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorUnknown:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorUnknown\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default: EXIT("vkAcquireNextImageKHR failed: %s\n", vk::to_string(result).c_str());
	}
	m_acquire_timeouts = 0;
	return Status::Success;
}

bool Swapchain::PrepareSystemOverlay() {
	if (m_system_overlay == nullptr) {
		m_system_overlay = std::make_unique<SystemOverlay>(m_window.graphic_ctx);
	}
	return m_system_overlay->PrepareFrame(m_extent, m_format, ImageCount());
}

static vk::Rect2D FitAspect(const vk::Extent3D& source, const vk::Extent2D& target) {
	const uint64_t src_w = std::max(source.width, 1u);
	const uint64_t src_h = std::max(source.height, 1u);
	uint32_t       w     = target.width;
	uint32_t       h     = target.height;
	if (src_w * h > src_h * w) {
		h = std::max<uint32_t>(1, static_cast<uint32_t>(src_h * w / src_w));
	} else {
		w = std::max<uint32_t>(1, static_cast<uint32_t>(src_w * h / src_h));
	}
	return {{static_cast<int32_t>((target.width - w) / 2),
	         static_cast<int32_t>((target.height - h) / 2)},
	        {w, h}};
}

vk::Extent2D Swapchain::GameExtent(const vk::Extent3D& source) const {
	return Config::StretchEnabled() ? m_extent : FitAspect(source, m_extent).extent;
}

void Swapchain::EnsureFsrPipelines() {
	auto device = m_window.graphic_ctx.device;
	if (m_easu_pipeline != nullptr) {
		return;
	}
	vk::SamplerCreateInfo sampler {};
	sampler.magFilter    = vk::Filter::eNearest;
	sampler.minFilter    = vk::Filter::eNearest;
	sampler.mipmapMode   = vk::SamplerMipmapMode::eNearest;
	sampler.addressModeU = vk::SamplerAddressMode::eClampToEdge;
	sampler.addressModeV = vk::SamplerAddressMode::eClampToEdge;
	sampler.addressModeW = vk::SamplerAddressMode::eClampToEdge;
	RequireVulkanSuccess(device.createSampler(&sampler, nullptr, &m_fsr_sampler),
	                     "create FSR sampler");

	const vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eCombinedImageSampler,
	                                              1, vk::ShaderStageFlagBits::eFragment};
	vk::DescriptorSetLayoutCreateInfo    descriptors {};
	descriptors.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	descriptors.bindingCount = 1;
	descriptors.pBindings    = &binding;
	RequireVulkanSuccess(
	    device.createDescriptorSetLayout(&descriptors, nullptr, &m_fsr_descriptors),
	    "create FSR descriptor layout");

	struct EasuParameters {
		float source_w;
		float source_h;
		float output_w;
		float output_h;
	};
	struct RcasParameters {
		int32_t x;
		int32_t y;
		int32_t width;
		int32_t height;
		float   sharpness;
	};

	const vk::PushConstantRange easu_push {vk::ShaderStageFlagBits::eFragment, 0,
	                                       sizeof(EasuParameters)};
	vk::PipelineLayoutCreateInfo easu_layout {};
	easu_layout.setLayoutCount         = 1;
	easu_layout.pSetLayouts            = &m_fsr_descriptors;
	easu_layout.pushConstantRangeCount = 1;
	easu_layout.pPushConstantRanges    = &easu_push;
	RequireVulkanSuccess(device.createPipelineLayout(&easu_layout, nullptr, &m_easu_layout),
	                     "create FSR EASU pipeline layout");

	const vk::PushConstantRange rcas_push {vk::ShaderStageFlagBits::eFragment, 0,
	                                       sizeof(RcasParameters)};
	vk::PipelineLayoutCreateInfo rcas_layout {};
	rcas_layout.setLayoutCount         = 1;
	rcas_layout.pSetLayouts            = &m_fsr_descriptors;
	rcas_layout.pushConstantRangeCount = 1;
	rcas_layout.pPushConstantRanges    = &rcas_push;
	RequireVulkanSuccess(device.createPipelineLayout(&rcas_layout, nullptr, &m_rcas_layout),
	                     "create FSR RCAS pipeline layout");

	struct Cmaa2Parameters {
		int32_t x;
		int32_t y;
		int32_t width;
		int32_t height;
	};

	const vk::PushConstantRange cmaa2_push {vk::ShaderStageFlagBits::eFragment, 0,
	                                        sizeof(Cmaa2Parameters)};
	vk::PipelineLayoutCreateInfo cmaa2_layout {};
	cmaa2_layout.setLayoutCount         = 1;
	cmaa2_layout.pSetLayouts            = &m_fsr_descriptors;
	cmaa2_layout.pushConstantRangeCount = 1;
	cmaa2_layout.pPushConstantRanges    = &cmaa2_push;
	RequireVulkanSuccess(device.createPipelineLayout(&cmaa2_layout, nullptr, &m_cmaa2_layout),
	                     "create CMAA2 pipeline layout");

	const auto vertex         = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, device);
	const auto easu_fragment  = CompileSPV(GPU_FSR_EASU_SPV, device);
	const auto rcas_fragment  = CompileSPV(GPU_FSR_RCAS_SPV, device);
	const auto cmaa2_fragment = CompileSPV(GPU_CMAA2_SPV, device);

	vk::PipelineVertexInputStateCreateInfo   vertex_input {};
	vk::PipelineInputAssemblyStateCreateInfo assembly {};
	assembly.topology = vk::PrimitiveTopology::eTriangleList;
	vk::PipelineViewportStateCreateInfo viewport {};
	viewport.viewportCount = 1;
	viewport.scissorCount  = 1;
	vk::PipelineRasterizationStateCreateInfo rasterization {};
	rasterization.lineWidth = 1.0f;
	vk::PipelineMultisampleStateCreateInfo multisample {};
	multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
	vk::PipelineColorBlendAttachmentState attachment {};
	attachment.blendEnable    = VK_FALSE;
	attachment.colorWriteMask = vk::ColorComponentFlagBits::eR |
	                            vk::ColorComponentFlagBits::eG |
	                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
	vk::PipelineColorBlendStateCreateInfo blend {};
	blend.attachmentCount = 1;
	blend.pAttachments    = &attachment;
	const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
	vk::PipelineDynamicStateCreateInfo dynamic {};
	dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
	dynamic.pDynamicStates    = dynamic_states.data();
	vk::PipelineRenderingCreateInfo rendering {};
	rendering.colorAttachmentCount    = 1;
	rendering.pColorAttachmentFormats = &m_format;

	vk::GraphicsPipelineCreateInfo create {};
	create.pNext               = &rendering;
	create.pVertexInputState   = &vertex_input;
	create.pInputAssemblyState = &assembly;
	create.pViewportState      = &viewport;
	create.pRasterizationState = &rasterization;
	create.pMultisampleState   = &multisample;
	create.pColorBlendState    = &blend;
	create.pDynamicState       = &dynamic;

	std::array<vk::PipelineShaderStageCreateInfo, 2> easu_stages {};
	easu_stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
	easu_stages[0].module = vertex;
	easu_stages[0].pName  = "main";
	easu_stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
	easu_stages[1].module = easu_fragment;
	easu_stages[1].pName  = "main";
	create.stageCount     = static_cast<uint32_t>(easu_stages.size());
	create.pStages        = easu_stages.data();
	create.layout         = m_easu_layout;
	RequireVulkanSuccess(
	    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &m_easu_pipeline),
	    "create FSR EASU pipeline");

	std::array<vk::PipelineShaderStageCreateInfo, 2> rcas_stages {};
	rcas_stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
	rcas_stages[0].module = vertex;
	rcas_stages[0].pName  = "main";
	rcas_stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
	rcas_stages[1].module = rcas_fragment;
	rcas_stages[1].pName  = "main";
	create.stageCount     = static_cast<uint32_t>(rcas_stages.size());
	create.pStages        = rcas_stages.data();
	create.layout         = m_rcas_layout;
	RequireVulkanSuccess(
	    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &m_rcas_pipeline),
	    "create FSR RCAS pipeline");

	std::array<vk::PipelineShaderStageCreateInfo, 2> cmaa2_stages {};
	cmaa2_stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
	cmaa2_stages[0].module = vertex;
	cmaa2_stages[0].pName  = "main";
	cmaa2_stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
	cmaa2_stages[1].module = cmaa2_fragment;
	cmaa2_stages[1].pName  = "main";
	create.stageCount      = static_cast<uint32_t>(cmaa2_stages.size());
	create.pStages         = cmaa2_stages.data();
	create.layout          = m_cmaa2_layout;
	RequireVulkanSuccess(
	    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &m_cmaa2_pipeline),
	    "create CMAA2 pipeline");

	device.destroyShaderModule(cmaa2_fragment, nullptr);
	device.destroyShaderModule(rcas_fragment, nullptr);
	device.destroyShaderModule(easu_fragment, nullptr);
	device.destroyShaderModule(vertex, nullptr);
}

void Swapchain::DrawFsr(vk::CommandBuffer command, Presenter::Frame* source,
                        const vk::Rect2D& game_rect) {
	auto& graphics = m_window.graphic_ctx;
	auto  device   = graphics.device;
	EnsureFsrPipelines();

	if (source->view == nullptr) {
		vk::ImageViewCreateInfo view_info {};
		view_info.image            = source->image.image;
		view_info.viewType         = vk::ImageViewType::e2D;
		view_info.format           = source->image.format;
		view_info.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view_info, nullptr, &source->view),
		                     "create video-out source image view for FSR");
	}

	if (m_upscale_slots.size() <= m_frame_index) {
		m_upscale_slots.resize(std::max<size_t>(m_images.size(), m_frame_index + 1));
	}
	if (m_upscale_slots[m_frame_index] == nullptr) {
		m_upscale_slots[m_frame_index] = std::make_unique<UpscaleSlot>();
	}
	auto& slot = *m_upscale_slots[m_frame_index];

	if (slot.image.image != nullptr &&
	    (slot.image.extent.width != game_rect.extent.width ||
	     slot.image.extent.height != game_rect.extent.height ||
	     slot.image.format != m_format)) {
		device.destroyImageView(slot.view, nullptr);
		slot.view = nullptr;
		graphics.DeleteImage(slot.image);
	}
	if (slot.image.image == nullptr) {
		vk::ImageCreateInfo create {};
		create.sType         = vk::StructureType::eImageCreateInfo;
		create.imageType     = vk::ImageType::e2D;
		create.extent        = {game_rect.extent.width, game_rect.extent.height, 1};
		create.mipLevels     = 1;
		create.arrayLayers   = 1;
		create.format        = m_format;
		create.tiling        = vk::ImageTiling::eOptimal;
		create.initialLayout = vk::ImageLayout::eUndefined;
		create.usage =
		    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled;
		create.sharingMode   = vk::SharingMode::eExclusive;
		create.samples       = vk::SampleCountFlagBits::e1;
		if (!graphics.CreateImage(create, slot.image)) {
			EXIT("failed to allocate FSR upscale intermediate image\n");
		}
		vk::ImageViewCreateInfo view_info {};
		view_info.image            = slot.image.image;
		view_info.viewType         = vk::ImageViewType::e2D;
		view_info.format           = m_format;
		view_info.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view_info, nullptr, &slot.view),
		                     "create FSR upscale intermediate image view");
	}

	vk::ImageMemoryBarrier to_upscale_color {};
	to_upscale_color.sType               = vk::StructureType::eImageMemoryBarrier;
	to_upscale_color.dstAccessMask       = vk::AccessFlagBits::eColorAttachmentWrite;
	to_upscale_color.oldLayout           = vk::ImageLayout::eUndefined;
	to_upscale_color.newLayout           = vk::ImageLayout::eColorAttachmentOptimal;
	to_upscale_color.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_upscale_color.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_upscale_color.image               = slot.image.image;
	to_upscale_color.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_upscale_color.subresourceRange.baseMipLevel   = 0;
	to_upscale_color.subresourceRange.levelCount     = 1;
	to_upscale_color.subresourceRange.baseArrayLayer = 0;
	to_upscale_color.subresourceRange.layerCount     = 1;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
	                        vk::PipelineStageFlagBits::eColorAttachmentOutput,
	                        vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
	                        &to_upscale_color);

	vk::RenderingAttachmentInfo easu_attachment {};
	easu_attachment.imageView   = slot.view;
	easu_attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	easu_attachment.loadOp      = vk::AttachmentLoadOp::eDontCare;
	easu_attachment.storeOp     = vk::AttachmentStoreOp::eStore;

	vk::RenderingInfo easu_rendering {};
	easu_rendering.renderArea.extent    = game_rect.extent;
	easu_rendering.layerCount           = 1;
	easu_rendering.colorAttachmentCount = 1;
	easu_rendering.pColorAttachments    = &easu_attachment;
	command.beginRendering(&easu_rendering);

	const vk::Viewport easu_viewport {0.0f, 0.0f,
	                                  static_cast<float>(game_rect.extent.width),
	                                  static_cast<float>(game_rect.extent.height),
	                                  0.0f, 1.0f};
	const vk::Rect2D easu_scissor {{0, 0}, game_rect.extent};
	command.setViewport(0, 1, &easu_viewport);
	command.setScissor(0, 1, &easu_scissor);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_easu_pipeline);

	const vk::DescriptorImageInfo easu_source_desc {
	    m_fsr_sampler, source->view, vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet easu_write {};
	easu_write.dstBinding      = 0;
	easu_write.descriptorCount = 1;
	easu_write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	easu_write.pImageInfo      = &easu_source_desc;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_easu_layout, 0, 1,
	                             &easu_write);

	const struct {
		float source_w;
		float source_h;
		float output_w;
		float output_h;
	} easu_params {
		static_cast<float>(source->image.extent.width),
		static_cast<float>(source->image.extent.height),
		static_cast<float>(game_rect.extent.width),
		static_cast<float>(game_rect.extent.height)
	};
	command.pushConstants(m_easu_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(easu_params), &easu_params);
	command.draw(3, 1, 0, 0);
	command.endRendering();

	vk::ImageMemoryBarrier to_upscale_read {};
	to_upscale_read.sType               = vk::StructureType::eImageMemoryBarrier;
	to_upscale_read.srcAccessMask       = vk::AccessFlagBits::eColorAttachmentWrite;
	to_upscale_read.dstAccessMask       = vk::AccessFlagBits::eShaderRead;
	to_upscale_read.oldLayout           = vk::ImageLayout::eColorAttachmentOptimal;
	to_upscale_read.newLayout           = vk::ImageLayout::eShaderReadOnlyOptimal;
	to_upscale_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_upscale_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_upscale_read.image               = slot.image.image;
	to_upscale_read.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_upscale_read.subresourceRange.baseMipLevel   = 0;
	to_upscale_read.subresourceRange.levelCount     = 1;
	to_upscale_read.subresourceRange.baseArrayLayer = 0;
	to_upscale_read.subresourceRange.layerCount     = 1;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
	                        vk::PipelineStageFlagBits::eFragmentShader,
	                        vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
	                        &to_upscale_read);

	vk::RenderingAttachmentInfo rcas_attachment {};
	rcas_attachment.imageView   = m_image_views[m_image_index];
	rcas_attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	rcas_attachment.loadOp      = (game_rect.extent == m_extent)
	                                  ? vk::AttachmentLoadOp::eDontCare
	                                  : vk::AttachmentLoadOp::eLoad;
	rcas_attachment.storeOp     = vk::AttachmentStoreOp::eStore;

	vk::RenderingInfo rcas_rendering {};
	rcas_rendering.renderArea.extent    = m_extent;
	rcas_rendering.layerCount           = 1;
	rcas_rendering.colorAttachmentCount = 1;
	rcas_rendering.pColorAttachments    = &rcas_attachment;
	command.beginRendering(&rcas_rendering);

	const vk::Viewport rcas_viewport {0.0f, 0.0f,
	                                  static_cast<float>(m_extent.width),
	                                  static_cast<float>(m_extent.height),
	                                  0.0f, 1.0f};
	command.setViewport(0, 1, &rcas_viewport);
	command.setScissor(0, 1, &game_rect);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_rcas_pipeline);

	const vk::DescriptorImageInfo rcas_source_desc {
	    m_fsr_sampler, slot.view, vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet rcas_write {};
	rcas_write.dstBinding      = 0;
	rcas_write.descriptorCount = 1;
	rcas_write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	rcas_write.pImageInfo      = &rcas_source_desc;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_rcas_layout, 0, 1,
	                             &rcas_write);

	const struct {
		int32_t x;
		int32_t y;
		int32_t width;
		int32_t height;
		float   sharpness;
	} rcas_params {
		game_rect.offset.x,
		game_rect.offset.y,
		static_cast<int32_t>(game_rect.extent.width),
		static_cast<int32_t>(game_rect.extent.height),
		m_upscale_mode.sharpness
	};
	command.pushConstants(m_rcas_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(rcas_params), &rcas_params);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

void Swapchain::DrawRcasNative(vk::CommandBuffer command, Presenter::Frame* source,
                               const vk::Rect2D& game_rect) {
	auto& graphics = m_window.graphic_ctx;
	auto  device   = graphics.device;
	EnsureFsrPipelines();

	if (source->view == nullptr) {
		vk::ImageViewCreateInfo view_info {};
		view_info.image            = source->image.image;
		view_info.viewType         = vk::ImageViewType::e2D;
		view_info.format           = source->image.format;
		view_info.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view_info, nullptr, &source->view),
		                     "create video-out source image view for native RCAS");
	}

	vk::RenderingAttachmentInfo rcas_attachment {};
	rcas_attachment.imageView   = m_image_views[m_image_index];
	rcas_attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	rcas_attachment.loadOp      = (game_rect.extent == m_extent)
	                                  ? vk::AttachmentLoadOp::eDontCare
	                                  : vk::AttachmentLoadOp::eLoad;
	rcas_attachment.storeOp     = vk::AttachmentStoreOp::eStore;

	vk::RenderingInfo rcas_rendering {};
	rcas_rendering.renderArea.extent    = m_extent;
	rcas_rendering.layerCount           = 1;
	rcas_rendering.colorAttachmentCount = 1;
	rcas_rendering.pColorAttachments    = &rcas_attachment;
	command.beginRendering(&rcas_rendering);

	const vk::Viewport rcas_viewport {0.0f, 0.0f,
	                                  static_cast<float>(m_extent.width),
	                                  static_cast<float>(m_extent.height),
	                                  0.0f, 1.0f};
	command.setViewport(0, 1, &rcas_viewport);
	command.setScissor(0, 1, &game_rect);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_rcas_pipeline);

	const vk::DescriptorImageInfo rcas_source_desc {
	    m_fsr_sampler, source->view, vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet rcas_write {};
	rcas_write.dstBinding      = 0;
	rcas_write.descriptorCount = 1;
	rcas_write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	rcas_write.pImageInfo      = &rcas_source_desc;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_rcas_layout, 0, 1,
	                             &rcas_write);

	const struct {
		int32_t x;
		int32_t y;
		int32_t width;
		int32_t height;
		float   sharpness;
	} rcas_params {
		game_rect.offset.x,
		game_rect.offset.y,
		static_cast<int32_t>(game_rect.extent.width),
		static_cast<int32_t>(game_rect.extent.height),
		m_upscale_mode.sharpness
	};
	command.pushConstants(m_rcas_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(rcas_params), &rcas_params);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

void Swapchain::DrawCmaa2(vk::CommandBuffer command, Presenter::Frame* source,
                          const vk::Rect2D& game_rect) {
	auto& graphics = m_window.graphic_ctx;
	auto  device   = graphics.device;
	EnsureFsrPipelines();

	if (source->view == nullptr) {
		vk::ImageViewCreateInfo view_info {};
		view_info.image            = source->image.image;
		view_info.viewType         = vk::ImageViewType::e2D;
		view_info.format           = source->image.format;
		view_info.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view_info, nullptr, &source->view),
		                     "create video-out source image view for CMAA2");
	}

	vk::RenderingAttachmentInfo cmaa2_attachment {};
	cmaa2_attachment.imageView   = m_image_views[m_image_index];
	cmaa2_attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	cmaa2_attachment.loadOp      = (game_rect.extent == m_extent)
	                                   ? vk::AttachmentLoadOp::eDontCare
	                                   : vk::AttachmentLoadOp::eLoad;
	cmaa2_attachment.storeOp     = vk::AttachmentStoreOp::eStore;

	vk::RenderingInfo cmaa2_rendering {};
	cmaa2_rendering.renderArea.extent    = m_extent;
	cmaa2_rendering.layerCount           = 1;
	cmaa2_rendering.colorAttachmentCount = 1;
	cmaa2_rendering.pColorAttachments    = &cmaa2_attachment;
	command.beginRendering(&cmaa2_rendering);

	const vk::Viewport cmaa2_viewport {0.0f, 0.0f,
	                                   static_cast<float>(m_extent.width),
	                                   static_cast<float>(m_extent.height),
	                                   0.0f, 1.0f};
	command.setViewport(0, 1, &cmaa2_viewport);
	command.setScissor(0, 1, &game_rect);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_cmaa2_pipeline);

	const vk::DescriptorImageInfo cmaa2_source_desc {
	    m_fsr_sampler, source->view, vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet cmaa2_write {};
	cmaa2_write.dstBinding      = 0;
	cmaa2_write.descriptorCount = 1;
	cmaa2_write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	cmaa2_write.pImageInfo      = &cmaa2_source_desc;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_cmaa2_layout, 0, 1,
	                             &cmaa2_write);

	const struct {
		int32_t x;
		int32_t y;
		int32_t width;
		int32_t height;
	} cmaa2_params {
		game_rect.offset.x,
		game_rect.offset.y,
		static_cast<int32_t>(game_rect.extent.width),
		static_cast<int32_t>(game_rect.extent.height)
	};
	command.pushConstants(m_cmaa2_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(cmaa2_params), &cmaa2_params);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

void Swapchain::DrawLayer(vk::CommandBuffer command, const Presenter::Layer& layer,
                          const vk::Rect2D& rect) {
	auto device = m_window.graphic_ctx.device;
	if (m_overlay_pipeline == nullptr) {
		vk::SamplerCreateInfo sampler {};
		sampler.magFilter    = vk::Filter::eLinear;
		sampler.minFilter    = vk::Filter::eLinear;
		sampler.addressModeU = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeV = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		RequireVulkanSuccess(device.createSampler(&sampler, nullptr, &m_overlay_sampler),
		                     "create video-out overlay sampler");
		const vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eCombinedImageSampler,
		                                              1, vk::ShaderStageFlagBits::eFragment};
		vk::DescriptorSetLayoutCreateInfo    descriptors {};
		descriptors.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		descriptors.bindingCount = 1;
		descriptors.pBindings    = &binding;
		RequireVulkanSuccess(
		    device.createDescriptorSetLayout(&descriptors, nullptr, &m_overlay_descriptors),
		    "create video-out overlay descriptor layout");
		const vk::PushConstantRange alpha {vk::ShaderStageFlagBits::eFragment, 0, sizeof(uint32_t)};
		vk::PipelineLayoutCreateInfo layout {};
		layout.setLayoutCount         = 1;
		layout.pSetLayouts            = &m_overlay_descriptors;
		layout.pushConstantRangeCount = 1;
		layout.pPushConstantRanges    = &alpha;
		RequireVulkanSuccess(device.createPipelineLayout(&layout, nullptr, &m_overlay_layout),
		                     "create video-out overlay pipeline layout");
		const auto vertex   = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, device);
		const auto fragment = CompileSPV(GPU_VIDEO_OUT_OVERLAY_SPV, device);
		std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
		stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
		stages[0].module = vertex;
		stages[0].pName  = "main";
		stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
		stages[1].module = fragment;
		stages[1].pName  = "main";
		vk::PipelineVertexInputStateCreateInfo   vertex_input {};
		vk::PipelineInputAssemblyStateCreateInfo assembly {};
		assembly.topology = vk::PrimitiveTopology::eTriangleList;
		vk::PipelineViewportStateCreateInfo viewport {};
		viewport.viewportCount = 1;
		viewport.scissorCount  = 1;
		vk::PipelineRasterizationStateCreateInfo rasterization {};
		rasterization.lineWidth = 1.0f;
		vk::PipelineMultisampleStateCreateInfo multisample {};
		multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
		vk::PipelineColorBlendAttachmentState attachment {};
		attachment.blendEnable         = VK_TRUE;
		attachment.srcColorBlendFactor = vk::BlendFactor::eOne;
		attachment.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.srcAlphaBlendFactor = vk::BlendFactor::eOne;
		attachment.dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.colorWriteMask = vk::ColorComponentFlagBits::eR |
		                            vk::ColorComponentFlagBits::eG |
		                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
		vk::PipelineColorBlendStateCreateInfo blend {};
		blend.attachmentCount = 1;
		blend.pAttachments    = &attachment;
		const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
		vk::PipelineDynamicStateCreateInfo dynamic {};
		dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
		dynamic.pDynamicStates    = dynamic_states.data();
		vk::PipelineRenderingCreateInfo rendering {};
		rendering.colorAttachmentCount    = 1;
		rendering.pColorAttachmentFormats = &m_format;
		vk::GraphicsPipelineCreateInfo create {};
		create.pNext               = &rendering;
		create.stageCount          = static_cast<uint32_t>(stages.size());
		create.pStages             = stages.data();
		create.pVertexInputState   = &vertex_input;
		create.pInputAssemblyState = &assembly;
		create.pViewportState      = &viewport;
		create.pRasterizationState = &rasterization;
		create.pMultisampleState   = &multisample;
		create.pColorBlendState    = &blend;
		create.pDynamicState       = &dynamic;
		create.layout              = m_overlay_layout;
		RequireVulkanSuccess(
		    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &m_overlay_pipeline),
		    "create video-out overlay pipeline");
		device.destroyShaderModule(fragment, nullptr);
		device.destroyShaderModule(vertex, nullptr);
	}
	auto& frame = *layer.frame;
	if (frame.view == nullptr) {
		vk::ImageViewCreateInfo view {};
		view.image            = frame.image.image;
		view.viewType         = vk::ImageViewType::e2D;
		view.format           = frame.image.format;
		view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view, nullptr, &frame.view),
		                     "create video-out overlay image view");
	}
	const vk::DescriptorImageInfo image {m_overlay_sampler, frame.view,
	                                     vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet        write {};
	write.dstBinding      = 0;
	write.descriptorCount = 1;
	write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	write.pImageInfo      = &image;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_overlay_layout, 0, 1, &write);
	const uint32_t flags = (layer.premultiplied_alpha ? 1u : 0u) | (m_hdr_active ? 2u : 0u) |
	                       frame.source_flags | (layer.bus == 0 ? 16u : 0u);
	command.pushConstants(m_overlay_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(flags), &flags);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_overlay_pipeline);
	vk::RenderingAttachmentInfo attachment {};
	attachment.imageView   = m_image_views[m_image_index];
	attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	attachment.loadOp      = vk::AttachmentLoadOp::eLoad;
	attachment.storeOp     = vk::AttachmentStoreOp::eStore;
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = m_extent;
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	command.beginRendering(&rendering);
	const vk::Viewport viewport {static_cast<float>(rect.offset.x),
	                             static_cast<float>(rect.offset.y),
	                             static_cast<float>(rect.extent.width),
	                             static_cast<float>(rect.extent.height),
	                             0.0f,
	                             1.0f};
	command.setViewport(0, 1, &viewport);
	command.setScissor(0, 1, &rect);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

void Swapchain::RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
                                      const Presenter::Layer& overlay, bool draw_system_overlay) {
	command.InvalidateDynamicState();
	auto       vk_command      = command.Handle();
	const bool convert_source =
	    source != nullptr && VideoOutSourceNeedsDraw(source->source_flags, m_hdr_active);
	const auto* aspect_source = source != nullptr ? source : overlay.frame;
	const auto  game_rect     = !Config::StretchEnabled() && aspect_source != nullptr
	                               ? FitAspect(aspect_source->image.extent, m_extent)
	                               : vk::Rect2D {{0, 0}, m_extent};
	const bool  upscaled      = m_upscale_mode.fsr && source != nullptr && !convert_source &&
	                            (game_rect.extent.width > source->image.extent.width ||
	                             game_rect.extent.height > source->image.extent.height);
	const bool native_1_1 = source != nullptr && !convert_source &&
	                        game_rect.extent.width == source->image.extent.width &&
	                        game_rect.extent.height == source->image.extent.height;
	const bool native_rcas     = m_upscale_mode.rcas && native_1_1;
	const bool native_cmaa2    = m_upscale_mode.cmaa2 && native_1_1;
	const bool filter_source   = upscaled || native_rcas || native_cmaa2;
	const bool blit_source     = source != nullptr && !convert_source && !filter_source;
	const bool draw_overlay    = overlay.frame != nullptr;
	const bool draw_attachment =
	    convert_source || draw_overlay || draw_system_overlay || filter_source;
	if (blit_source) {
		source->Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal,
		                vk::AccessFlagBits2::eTransferRead);
	}
	if (convert_source || filter_source) {
		source->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                vk::AccessFlagBits2::eShaderRead);
	}
	if (draw_overlay) {
		overlay.frame->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                       vk::AccessFlagBits2::eShaderRead);
	}

	vk::ImageMemoryBarrier to_transfer {};
	to_transfer.sType                           = vk::StructureType::eImageMemoryBarrier;
	to_transfer.dstAccessMask                   = vk::AccessFlagBits::eTransferWrite;
	to_transfer.oldLayout                       = vk::ImageLayout::eUndefined;
	to_transfer.newLayout                       = vk::ImageLayout::eTransferDstOptimal;
	to_transfer.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.image                           = m_images[m_image_index];
	to_transfer.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_transfer.subresourceRange.baseMipLevel   = 0;
	to_transfer.subresourceRange.levelCount     = 1;
	to_transfer.subresourceRange.baseArrayLayer = 0;
	to_transfer.subresourceRange.layerCount     = 1;
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 0,
	                           nullptr, 0, nullptr, 1, &to_transfer);

	if (source == nullptr || game_rect.extent != m_extent) {
		const vk::ClearColorValue black {};
		vk_command.clearColorImage(m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal,
		                           &black, 1, &to_transfer.subresourceRange);
		if (blit_source) {
			vk::ImageMemoryBarrier after_clear = to_transfer;
			after_clear.srcAccessMask          = vk::AccessFlagBits::eTransferWrite;
			after_clear.oldLayout              = vk::ImageLayout::eTransferDstOptimal;
			vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
			                           vk::PipelineStageFlagBits::eTransfer,
			                           vk::DependencyFlags {}, 0, nullptr, 0, nullptr, 1,
			                           &after_clear);
		}
	}
	if (blit_source) {
		vk::ImageBlit region {};
		region.srcSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.srcSubresource.mipLevel       = 0;
		region.srcSubresource.baseArrayLayer = 0;
		region.srcSubresource.layerCount     = 1;
		region.srcOffsets[1].x               = static_cast<int>(source->image.extent.width);
		region.srcOffsets[1].y               = static_cast<int>(source->image.extent.height);
		region.srcOffsets[1].z               = 1;
		region.dstSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.dstSubresource.mipLevel       = 0;
		region.dstSubresource.baseArrayLayer = 0;
		region.dstSubresource.layerCount     = 1;
		region.dstOffsets[0].x = game_rect.offset.x;
		region.dstOffsets[0].y = game_rect.offset.y;
		region.dstOffsets[1].x = game_rect.offset.x + static_cast<int>(game_rect.extent.width);
		region.dstOffsets[1].y = game_rect.offset.y + static_cast<int>(game_rect.extent.height);
		region.dstOffsets[1].z               = 1;
		vk_command.blitImage(source->image.image, vk::ImageLayout::eTransferSrcOptimal,
		                     m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, 1,
		                     &region, vk::Filter::eLinear);
	}

	vk::ImageMemoryBarrier to_present {};
	to_present.sType               = vk::StructureType::eImageMemoryBarrier;
	to_present.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	to_present.dstAccessMask       = draw_attachment ? vk::AccessFlagBits::eColorAttachmentRead |
	                                                       vk::AccessFlagBits::eColorAttachmentWrite
	                                                 : vk::AccessFlagBits::eMemoryRead;
	to_present.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	to_present.newLayout           = draw_attachment ? vk::ImageLayout::eColorAttachmentOptimal
	                                                 : vk::ImageLayout::ePresentSrcKHR;
	to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.image               = m_images[m_image_index];
	to_present.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_present.subresourceRange.baseMipLevel   = 0;
	to_present.subresourceRange.levelCount     = 1;
	to_present.subresourceRange.baseArrayLayer = 0;
	to_present.subresourceRange.layerCount     = 1;
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           draw_attachment ? vk::PipelineStageFlagBits::eColorAttachmentOutput
	                                           : vk::PipelineStageFlagBits::eAllCommands,
	                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
	                           &to_present);
	if (draw_attachment) {
		to_present.srcAccessMask      = vk::AccessFlagBits::eColorAttachmentWrite;
		to_present.oldLayout          = vk::ImageLayout::eColorAttachmentOptimal;
		const auto attachment_barrier = [&] {
			vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
			                           vk::PipelineStageFlagBits::eColorAttachmentOutput,
			                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
			                           &to_present);
		};
		if (upscaled) {
			DrawFsr(vk_command.Direct(), source, game_rect);
			if (draw_overlay || draw_system_overlay) {
				attachment_barrier();
			}
		} else if (native_rcas) {
			DrawRcasNative(vk_command.Direct(), source, game_rect);
			if (draw_overlay || draw_system_overlay) {
				attachment_barrier();
			}
		} else if (native_cmaa2) {
			DrawCmaa2(vk_command.Direct(), source, game_rect);
			if (draw_overlay || draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (convert_source) {
			DrawLayer(vk_command.Direct(), {source, 0, false}, game_rect);
			if (draw_overlay || draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (draw_overlay) {
			DrawLayer(vk_command.Direct(), overlay, game_rect);
			if (draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (draw_system_overlay) {
			m_system_overlay->Record(vk_command.Direct(), m_image_views[m_image_index]);
		}
		to_present.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
		to_present.newLayout     = vk::ImageLayout::ePresentSrcKHR;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
		                           vk::PipelineStageFlagBits::eAllCommands,
		                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
		                           &to_present);
	}
	// One readback of the composited swapchain image, before queue presentation.
	if (m_probeEnabled && !m_probeTaken && source && (++m_probeFrame % 16 == 0)) {
		std::error_code ec;
		if (!std::filesystem::exists(m_probeDir / "capture.request", ec)) return;
		m_probeTaken = true;
		if (m_format != vk::Format::eB8G8R8A8Unorm && m_format != vk::Format::eB8G8R8A8Srgb &&
		    m_format != vk::Format::eR8G8B8A8Unorm && m_format != vk::Format::eR8G8B8A8Srgb &&
		    m_format != vk::Format::eA2B10G10R10UnormPack32 && m_format != vk::Format::eA2R10G10B10UnormPack32) {
			std::fprintf(stderr,"[capture-native] unsupported format=%d\n",int(m_format));
			return;
		}
		VkBufferCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		info.size = VkDeviceSize(m_extent.width)*m_extent.height*4;
		const auto input = source->image.extent;
		const auto format = source->image.format;
		const bool wide = format == vk::Format::eR16G16B16A16Sfloat;
		m_probeOffset = info.size;
		if (!wide && format!=vk::Format::eA2B10G10R10UnormPack32 && format!=vk::Format::eA2R10G10B10UnormPack32 &&
		    format!=vk::Format::eB8G8R8A8Unorm && format!=vk::Format::eR8G8B8A8Unorm) return;
		m_probeBytes = VkDeviceSize(input.width)*input.height*(wide ? 8 : 4);
		info.size += m_probeBytes;
		info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		VmaAllocationCreateInfo memory{};
		memory.usage = VMA_MEMORY_USAGE_AUTO;
		memory.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
		if (vmaCreateBuffer(m_window.graphic_ctx.allocator, &info, &memory, &m_probeBuffer,
		                    &m_probeAllocation, nullptr) != VK_SUCCESS) return;
		auto barrier = to_present;
		barrier.oldLayout = vk::ImageLayout::ePresentSrcKHR;
		barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
		barrier.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eTransferRead;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eTransfer,
		                           {},0,nullptr,0,nullptr,1,&barrier);
		vk::BufferImageCopy region{};
		region.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eColor;
		region.imageSubresource.layerCount = 1;
		region.imageExtent = vk::Extent3D(m_extent.width,m_extent.height,1);
		vk_command.Direct().copyImageToBuffer(barrier.image,barrier.newLayout,vk::Buffer(m_probeBuffer),1,&region);
		source->Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
		region.bufferOffset = m_probeOffset;
		region.imageExtent = vk::Extent3D(input.width,input.height,1);
		vk_command.Direct().copyImageToBuffer(source->image.image,vk::ImageLayout::eTransferSrcOptimal,
		                                      vk::Buffer(m_probeBuffer),1,&region);
		std::fprintf(stderr,"[capture-source] %ux%u format=%d\n",input.width,input.height,int(format));
		std::swap(barrier.oldLayout,barrier.newLayout);
		barrier.srcAccessMask = vk::AccessFlagBits::eTransferRead;
		barrier.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
		vk::MemoryBarrier host{};
		host.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		host.dstAccessMask = vk::AccessFlagBits::eHostRead;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
		                           vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost,
		                           {},1,&host,0,nullptr,1,&barrier);
	}
}

uint64_t Swapchain::Submit(CommandScheduler& scheduler) {
	SubmitInfo submit;
	submit.AddWait(m_image_acquired[m_frame_index], 1, vk::PipelineStageFlagBits::eTransfer);
	submit.AddSignal(m_render_complete[m_image_index]);
	const auto tick                       = scheduler.Submit(submit);
	m_image_acquired_ticks[m_frame_index] = tick;
	// [fix-gel] point de drain : la valeur timeline que doit atteindre cette generation avant
	// que ses vues, ses pipelines et son handle puissent etre detruits.
	m_last_submit_tick = tick;
	m_scheduler        = &scheduler;
	if (m_probeBuffer) {
		scheduler.Wait(tick);
		auto allocator = m_window.graphic_ctx.allocator;
		void* bytes = nullptr;
		if (vmaMapMemory(allocator, m_probeAllocation, &bytes) == VK_SUCCESS) {
			if (vmaInvalidateAllocation(allocator, m_probeAllocation, 0, VK_WHOLE_SIZE) == VK_SUCCESS) {
				if (auto* f = std::fopen((m_probeDir / "present.raw").string().c_str(), "wb")) {
					if (auto* in = std::fopen((m_probeDir / "source.raw").string().c_str(),"wb")) {
						std::fwrite(static_cast<unsigned char*>(bytes)+m_probeOffset,1,m_probeBytes,in);
						std::fclose(in);
					}
					const auto n = std::fwrite(bytes, 4, size_t(m_extent.width)*m_extent.height, f);
					std::fclose(f);
					std::fprintf(stderr, "[capture-native] %ux%u format=%d pixels=%zu\n", m_extent.width,
					             m_extent.height, int(m_format), n);
				}
			}
			vmaUnmapMemory(allocator, m_probeAllocation);
		}
		vmaDestroyBuffer(allocator, m_probeBuffer, m_probeAllocation);
		m_probeBuffer = VK_NULL_HANDLE;
		m_probeAllocation = nullptr;
	}
	return tick;
}

Swapchain::Status Swapchain::Present() {
	const auto         ready = m_render_complete[m_image_index];
	vk::PresentInfoKHR present {};
	present.sType              = vk::StructureType::ePresentInfoKHR;
	present.swapchainCount     = 1;
	present.pSwapchains        = &m_handle;
	present.pImageIndices      = &m_image_index;
	present.pWaitSemaphores    = &ready;
	present.waitSemaphoreCount = 1;

	vk::Result result;
	{
		// Includes contention for the queue. Log only after unlocking it.
		ArchDiagnostics::PauseRing::FrameNo().fetch_add(1, std::memory_order_relaxed);   // [pause-ring]
		const ArchDiagnostics::LongWait presentTime("present_queue");
		Common::LockGuard lock(m_window.graphic_ctx.queue_mutex);
		result = m_window.graphic_ctx.queue.presentKHR(&present);
	}
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default: EXIT("vkQueuePresentKHR failed: %s\n", vk::to_string(result).c_str());
	}
	m_frame_index = (m_frame_index + 1u) % static_cast<uint32_t>(m_images.size());
	return Status::Success;
}

Presenter::Presenter(WindowContext& window): m_impl(std::make_unique<Impl>(window)) {}

Presenter::~Presenter() = default;

#if defined(ARCHPC_ARCH)
void Presenter::AttachSurface() {
	Common::LockGuard lock(m_impl->present_mutex);
	EXIT_IF(m_impl->window.surface == nullptr || m_impl->swapchain.ImageCount() != 0);
	m_impl->swapchain.Create();
	m_impl->frames.Initialize(m_impl->swapchain.ImageCount(), m_impl->swapchain.Format());
}
#endif

Presenter::Frame& Presenter::PrepareFrame(CommandBuffer& buffer, const ImageInfo& info,
                                          uint64_t video_out_format, bool headset) {
	ARCH_PROFILER_FUNCTION();
	EXIT_IF(buffer.IsInvalid());
	auto frame_format = info.pixel_format;
	switch (frame_format) {
		case vk::Format::eR8G8B8A8Srgb: frame_format = vk::Format::eR8G8B8A8Unorm; break;
		case vk::Format::eB8G8R8A8Srgb: frame_format = vk::Format::eB8G8R8A8Unorm; break;
		default: break;
	}
	auto* frame = m_impl->frames.Acquire({info.extent.width, info.extent.height}, frame_format);
	frame->source_flags = VideoOutSourceFlags(video_out_format);
	frame->blank        = false;
	Common::LockGuard render_lock(m_impl->renderer.GetMutex());
	auto&             image = m_impl->ResolveSurface(info);
	if (image.backing.format == vk::Format::eUndefined) {
		EXIT("unsupported presentation source, image=%p\n", static_cast<const void*>(&image));
	}
	frame->Configure(m_impl->window.graphic_ctx,
	                 {image.backing.extent.width, image.backing.extent.height}, frame_format);
	frame->CopyFrom(buffer, image);
	frame->gen_used  = false;
	frame->gen.valid = false;
	if (ImageGen::Enabled() && (frame->source_flags & 4u) == 0) {   // [gen-images]
		ImageGen::PrepareInputs(m_impl->window.graphic_ctx, m_impl->renderer, buffer, frame->gen);
	}
	if (headset) {
		frame->Transit(buffer.Handle(), vk::ImageLayout::eTransferSrcOptimal,
		               vk::AccessFlagBits2::eTransferRead);
		Vr::OpenXrQueueEyeSource(buffer, frame->image);
	}
	return *frame;
}

Presenter::Frame& Presenter::PrepareBlankFrame(uint32_t width, uint32_t height, bool opaque,
                                               CommandBuffer* producer) {
	ARCH_PROFILER_FUNCTION();
	auto              format = m_impl->frames.GetFormat();
	auto*             frame  = m_impl->frames.Acquire({width, height}, format);
	frame->source_flags = 0;
	frame->blank        = true;
	frame->gen.valid    = false;   // [gen-images]
	frame->Configure(m_impl->window.graphic_ctx, {width, height}, format);
	vk::ClearColorValue clear {};
	clear.float32[3] = opaque ? 1.0f : 0.0f;
	if (producer != nullptr) {
		EXIT_IF(producer->IsInvalid());
		frame->Clear(*producer, clear);
	} else {
		Common::LockGuard lock(m_impl->present_mutex);
		auto& command = m_impl->present_scheduler.BeginCommand();
		frame->Clear(command, clear);
		frame->present_tick = m_impl->present_scheduler.Submit();
	}
	return *frame;
}

bool Presenter::PresentLastFrame() {
	Common::LockGuard lock(m_impl->present_mutex);
	if (m_impl->layers[0].frame == nullptr && m_impl->layers[1].frame == nullptr) {
		return false;
	}
	m_impl->Present();
	return true;
}

bool Presenter::IsHdrSupported() const noexcept {
	return m_impl->swapchain.IsHdrSupported();
}

bool Presenter::NeedsSystemOverlayRefresh() const noexcept {
	const auto visual = GetSystemOverlayVisualState();
	return visual.active ||
	       visual.revision != m_impl->presented_overlay_revision.load(std::memory_order_acquire);
}

RenderContext& Presenter::Renderer() const noexcept {
	return m_impl->renderer;
}

void Presenter::Present(Frame& frame) {
	const Layer layer {&frame, 0, false};
	Present(std::span(&layer, 1));
}

void Presenter::Present(std::span<const Layer> layers) {
	Common::LockGuard lock(m_impl->present_mutex);
	for (const auto& layer: layers) {
		EXIT_IF(layer.bus < 0 || layer.bus >= static_cast<int>(m_impl->layers.size()));
		auto& previous = m_impl->layers[layer.bus];
		if (previous.frame != nullptr) {
			m_impl->frames.Release(previous.frame);
		}
		previous = layer;
	}
	m_impl->Present();
}

void Presenter::ClearLayer(int bus) {
	if (static_cast<size_t>(bus) >= m_impl->layers.size()) {
		return;
	}
	Common::LockGuard lock(m_impl->present_mutex);
	auto& layer = m_impl->layers[bus];
	if (layer.frame != nullptr) {
		m_impl->frames.Release(layer.frame);
		layer = {};
	}
}

bool Presenter::Impl::MakeGenImage(Frame& target, vk::Extent2D extent, vk::Format format) {
	auto& graphics = window.graphic_ctx;
	auto& out      = target.image;
	if (out.image != nullptr && out.extent.width == extent.width && out.extent.height == extent.height && out.format == format) { return true; }
	present_scheduler.Wait(target.present_tick);
	if (target.view != nullptr) { graphics.device.destroyImageView(target.view, nullptr); target.view = nullptr; }
	if (out.image != nullptr) { graphics.DeleteImage(out); }
	if (!(graphics.GetFormatProperties(format).optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage)) { return false; }
	vk::ImageCreateInfo create {};
	create.imageType     = vk::ImageType::e2D;
	create.extent        = vk::Extent3D {extent.width, extent.height, 1};
	create.mipLevels     = 1;
	create.arrayLayers   = 1;
	create.format        = format;
	create.tiling        = vk::ImageTiling::eOptimal;
	create.initialLayout = vk::ImageLayout::eUndefined;
	create.usage         = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled |
	               vk::ImageUsageFlagBits::eStorage;
	create.sharingMode = vk::SharingMode::eExclusive;
	create.samples     = vk::SampleCountFlagBits::e1;
	return graphics.CreateImage(create, out);
}

// [gen-images] fabrique dans `generated` l'image entre la precedente et `frame`, a la taille montree a l'ecran :
// une image 4K reduite ensuite a 1440p coutait 2,25 fois trop de pixels.
bool Presenter::Impl::Generate(Frame& frame, int index, int count) {
	auto&        graphics = window.graphic_ctx;
	const auto   now      = std::chrono::steady_clock::now();
	const auto   source   = frame.image.extent;
	vk::Extent2D wanted   = swapchain.GameExtent(source);
	if (wanted.width >= source.width || wanted.height >= source.height) { wanted = vk::Extent2D {source.width, source.height}; }
	if (wanted.width < 320 || wanted.height < 180) { return false; }
	if (wanted != gen_wanted) {   // fenetre en cours de changement : on attend qu'elle se pose
		gen_wanted       = wanted;
		gen_wanted_since = gen_extent.width == 0 ? std::chrono::steady_clock::time_point {} : now;
	}
	if (gen_wanted != gen_extent) {
		if (now - gen_wanted_since < std::chrono::milliseconds(400)) { return false; }
		gen_extent = gen_wanted;
	}
	const bool reduce = gen_extent.width != source.width || gen_extent.height != source.height;
	if (!MakeGenImage(generated, gen_extent, frame.image.format) || (reduce && !MakeGenImage(scaled, gen_extent, frame.image.format))) { return false; }
	generated.source_flags = frame.source_flags;
	generated.blank        = false;
	auto& command          = present_scheduler.BeginCommand();
	if (reduce && index == 1) {
		frame.Transit(command.Handle(), vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
		scaled.Transit(command.Handle(), vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
		vk::ImageBlit blit {};
		blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		blit.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		blit.srcOffsets[1]  = vk::Offset3D {static_cast<int32_t>(source.width), static_cast<int32_t>(source.height), 1};
		blit.dstOffsets[1]  = vk::Offset3D {static_cast<int32_t>(gen_extent.width), static_cast<int32_t>(gen_extent.height), 1};
		command.Handle().Direct().blitImage(frame.image.image, vk::ImageLayout::eTransferSrcOptimal, scaled.image.image,
		                                    vk::ImageLayout::eTransferDstOptimal, 1, &blit, vk::Filter::eLinear);
		scaled.Transit(command.Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
	} else if (!reduce) {
		frame.Transit(command.Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
	}
	generated.Transit(command.Handle(), vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
	const bool made = ImageGen::Interpolate(graphics, command.Handle().Direct(), reduce ? scaled.image : frame.image, frame.gen, generated.image, index, count);
	const auto tick = present_scheduler.Submit();
	frame.present_tick     = tick;
	generated.present_tick = tick;
	if (reduce) { scaled.present_tick = tick; }
	return made;
}

void Presenter::Impl::Present() {
	static const bool timing = [] {
		const char* v = std::getenv("ARCHSTONE_FRAME_TIMES");
		return v && v[0] == '1';
	}();
	if (timing) {
		using Clock = std::chrono::steady_clock;
		static thread_local auto last = Clock::now();
		static thread_local std::array<double, 240> times{};
		static thread_local size_t count = 0;
		const auto now = Clock::now();
		const auto delta = std::chrono::duration<double, std::milli>(now - last).count();
		if (delta >= 50.0) {
			auto us = [](auto t) {
				return static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::microseconds>(
				    t.time_since_epoch()).count());
			};
			std::fprintf(stderr,"[frame-stall] stage=present kind=0 start_us=%llu end_us=%llu\n", us(last), us(now));
		}
		last = now;
		if (delta > 0.1 && count < times.size()) times[count++] = delta;
		if (count == times.size()) {
			std::sort(times.begin(),times.end());
			std::fprintf(stderr,"[frame-times] n=240 p50=%.2f p95=%.2f p99=%.2f max=%.2f over50=%d\n",
			    times[119],times[227],times[237],times.back(),
			    int(times.end()-std::upper_bound(times.begin(),times.end(),50.0)));
			count = 0;
		}
	}
	ImageGen::Poll();
	Upscaler::PublishAvailability();   // [depart-taa]
	const int gen_count = ImageGen::Count(window.graphic_ctx);   // [dlss-g] 1 (FSR) a 5 (DLSS x6)
	auto* frame = layers[0].frame;
	if (!ImageGen::Enabled() || frame == nullptr || frame->gen_used || swapchain.ImageCount() == 0) {
		PresentOnce();
		return;
	}
	frame->gen_used = true;
	if (frame->blank || !frame->gen.valid) {
		ImageGen::NoteBreak();
		PresentOnce();
		ImageGen::NoteShown(false);
		return;
	}
	if (const int mode = ImageGen::Mode(); mode == 2 || mode == 3) {   // [gen-images] decoupe du cout
		if (mode == 3) { (void)Generate(*frame); }
		PresentOnce();
		ImageGen::NoteShown(false);
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	if (last_game_frame != std::chrono::steady_clock::time_point {}) {
		const double ms = std::chrono::duration<double, std::milli>(now - last_game_frame).count();
		if (ms > 4.0 && ms < 60.0) { game_frame_ms = game_frame_ms <= 0.0 ? ms : game_frame_ms * 0.85 + ms * 0.15; }
	}
	last_game_frame = now;
	const double step = std::min(game_frame_ms, 34.0) / (gen_count + 1);   // toutes les images a intervalle egal, la vraie en dernier
	for (int index = 1; index <= gen_count; index++) {
		if (!Generate(*frame, index, gen_count)) { break; }
		layers[0].frame = &generated;
		PresentOnce();
		layers[0].frame = frame;
		ImageGen::NoteShown(true);
		ImageGen::WaitUntil(now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(step * index)));
	}
	PresentOnce();
	ImageGen::NoteShown(false);
}

void Presenter::Impl::PresentOnce() {
	ARCH_PROFILER_FUNCTION();
	using Common::DebugCounters::Counter;
	using Common::DebugCounters::ScopedTimer;
	ScopedTimer present_time(Counter::PresentNs);

	const auto overlay_visual = GetSystemOverlayVisualState();
	const auto* main_frame = layers[0].frame;
	const bool hdr_changed = main_frame != nullptr && !main_frame->blank &&
	                         swapchain.SetHdr((main_frame->source_flags & 4u) != 0);
	// [fix-gel] libere les generations deja drainees : strictement non bloquant, une fois par image
	swapchain.ReclaimDeferred();
	if (PollPresentMode() || hdr_changed || swapchain.NeedsResize()) {
		RecoverSwapchain(Swapchain::Status::Recreate);
	}
	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		if (swapchain.ImageCount() == 0) {
			return;
		}
		auto status = [&] {
			ScopedTimer acquire_time(Counter::PresentAcquireNs);
			return swapchain.AcquireNextImage(present_scheduler);
		}();
		if (status != Swapchain::Status::Success) {
			// [fix-gel] rien n'a ete acquis : inutile de recreer, on saute cette image
			if (status == Swapchain::Status::Skipped) {
				Common::DebugCounters::Add(Counter::DroppedPresents);
				return;
			}
			RecoverSwapchain(status);
			continue;
		}
		auto&      command = present_scheduler.BeginCommand();
		const bool draw_system_overlay = [&] {
			ScopedTimer overlay_time(Counter::OverlayNs);
			return (overlay_visual.active || PerformanceOverlayEnabled() ||
			        ManifestProgressVisible()) &&
			       swapchain.PrepareSystemOverlay();
		}();
		swapchain.RecordPresentCommands(command, layers[0].frame, layers[1],
		                                draw_system_overlay);
		const auto tick = swapchain.Submit(present_scheduler);
		for (const auto& layer: layers) {
			if (layer.frame != nullptr) {
				layer.frame->present_tick = tick;
			}
		}
		status = swapchain.Present();
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}

		presented_overlay_revision.store(overlay_visual.revision, std::memory_order_release);
		window.loop.presented_frames.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	LOGF("Vulkan presentation retry exhausted; dropping frame\n");
	Common::DebugCounters::Add(Common::DebugCounters::Counter::DroppedPresents);
}

void Presenter::Discard(Frame& frame) {
	m_impl->frames.Release(&frame);
}

WindowContext::WindowContext() = default;

}
