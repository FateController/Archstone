#include "graphics/host_gpu/renderer/upscaler/frameGen.h"

#include "common/assert.h"
#include "graphics/host_gpu/renderer/upscaler/genAdaptative.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <memory>

extern "C" {   // sans windows.h : ses macros cassent les en-tetes du moteur
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char* name, char* buffer, unsigned long size);
__declspec(dllimport) int __stdcall           SetEnvironmentVariableA(const char* name, const char* value);
}

extern "C" {
void arch_ffx_vkGetPhysicalDeviceFeatures(VkPhysicalDevice device, VkPhysicalDeviceFeatures* features) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures(device, features);
}
void arch_ffx_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice device, VkPhysicalDeviceFeatures2* features) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures2(device, features);
}
void arch_ffx_vkGetPhysicalDeviceProperties(VkPhysicalDevice device, VkPhysicalDeviceProperties* properties) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties(device, properties);
}
void arch_ffx_vkGetPhysicalDeviceProperties2(VkPhysicalDevice device, VkPhysicalDeviceProperties2* properties) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties2(device, properties);
}
void arch_ffx_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice device, VkPhysicalDeviceMemoryProperties* properties) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceMemoryProperties(device, properties);
}
VkResult arch_ffx_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice device, const char* layer, uint32_t* count,
                                                       VkExtensionProperties* properties) {
	return VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumerateDeviceExtensionProperties(device, layer, count, properties);
}
PFN_vkVoidFunction arch_ffx_vkGetDeviceProcAddr(VkDevice device, const char* name) {
	return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(device, name);
}
}

namespace Libs::Graphics::ImageGen {
namespace {

// Shader TAA de la 1.07 et de la 1.05 (memes ressources) : image 1 = profondeur, image 3 = mouvement.
constexpr uint64_t TaaHashes[] = {0xa44e580f4f0cfb2bull, 0x934a6e1197b99148ull, 0x8f52cca9ea3ba4fcull, 0x24833fd640b75708ull};   // 4e : TAA choisi en jeu depuis DLSS ou FSR (partie menu2) ;   // 3e : empreinte de notre moteur (partie 210)

std::atomic<int> g_on {[] {
	const char* v = std::getenv("APS5_FRAMEGEN");
	return v != nullptr ? std::atoi(v) : 0;
}()};
std::atomic<bool>     g_test_lever {std::getenv("APS5_FRAMEGEN") != nullptr && std::atoi(std::getenv("APS5_FRAMEGEN")) != 0};   // "0" laisse la main au joueur
std::atomic<uint64_t> g_taa_address {0};
struct Sources {
	ImageId  depth, motion;
	uint64_t depth_address = 0, motion_address = 0;
	const RenderContext* owner = nullptr;
	uint64_t depth_epoch = 0, motion_epoch = 0;
	bool     valid = false;
} g_sources;   // fil d'execution
std::atomic<uint64_t> g_flips {0}, g_flips_inputs {0}, g_shown_gen {0}, g_shown_real {0};
std::atomic<uint64_t> g_hud_gen {0}, g_hud_real {0};
std::atomic<uint64_t> g_adapt_images {0};   // [gen-adapt] vraies images montrees

double LireEnv(const char* nom) {
	char       texte[16] {};
	const auto n = GetEnvironmentVariableA(nom, texte, sizeof(texte));
	return n > 0 && n < sizeof(texte) ? std::atof(texte) : 0.0;
}
// Fil d'affichage. Rend le multiplicateur du moment ; publie la limite que le jeu lui-meme doit suivre.
int NiveauAdaptatif(int max) {
	using Clock = std::chrono::steady_clock;
	static Adaptatif  decision;
	static auto       debut = Clock::now(), dernier = debut;
	static int        plafond = -1;
	const auto        now     = Clock::now();
	const double      duree   = std::chrono::duration<double>(now - dernier).count();
	if (duree < 0.5) { return std::min(decision.Actuel(), max); }
	dernier = now;
	const double images = double(g_adapt_images.exchange(0)) / duree;
	if (duree > 2.0 || images < 5.0) { return std::min(decision.Actuel(), max); }   // chargement, pause, reprise
	const double dort   = std::clamp(LireEnv("APS5_FG_DORT") / 100.0, 0.0, 0.9);   // part du temps ou la limite fait attendre le jeu
	const double limite = LireEnv("APS5_FG_LIMITE"), ecran = LireEnv("APS5_FG_ECRAN");
	const double cible  = limite > 0.0 ? limite : (ecran > 0.0 ? ecran : 60.0);
	const int    avant  = decision.Actuel();
	const int    n      = decision.Decider(images / (1.0 - dort), cible, max, std::chrono::duration<double>(now - debut).count());
	const int    voulu  = static_cast<int>(limite + 0.5);   // le jeu ne suit que la limite du joueur, jamais une part (regle de Fate, 22/12 21h00)
	if (voulu != plafond) {
		plafond = voulu;
		char texte[16];
		std::snprintf(texte, sizeof(texte), "%d", voulu);
		SetEnvironmentVariableA("APS5_FG_PLAFOND", texte);
	}
	if (n != avant) {
		std::fprintf(stderr, "[gen-adapt] x%d -> x%d : jeu %.1f/s (libre %.1f), cible %.0f, limite du jeu %d\n", avant, n, images, images / (1.0 - dort), cible, voulu);
		std::fflush(stderr);
	}
	return n;
}

bool DepthFormat(vk::Format f) {
	return f == vk::Format::eD16Unorm || f == vk::Format::eD32Sfloat || f == vk::Format::eD16UnormS8Uint ||
	       f == vk::Format::eD24UnormS8Uint || f == vk::Format::eD32SfloatS8Uint || f == vk::Format::eX8D24UnormPack32;
}
bool StencilFormat(vk::Format f) {
	return f == vk::Format::eD16UnormS8Uint || f == vk::Format::eD24UnormS8Uint || f == vk::Format::eD32SfloatS8Uint;
}

bool Configure(GraphicContext& graphics, VulkanImage& image, const VulkanImage& source) {
	if (image.image != nullptr && image.format == source.format && image.extent.width == source.extent.width &&
	    image.extent.height == source.extent.height) {
		return true;
	}
	if (image.image != nullptr) { graphics.DeleteImage(image); }
	vk::ImageCreateInfo create {};
	create.imageType     = vk::ImageType::e2D;
	create.extent        = vk::Extent3D {source.extent.width, source.extent.height, 1};
	create.mipLevels     = 1;
	create.arrayLayers   = 1;
	create.format        = source.format;
	create.tiling        = vk::ImageTiling::eOptimal;
	create.initialLayout = vk::ImageLayout::eUndefined;
	create.usage         = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
	create.sharingMode   = vk::SharingMode::eExclusive;
	create.samples       = vk::SampleCountFlagBits::e1;
	return graphics.CreateImage(create, image);
}

void Transition(const CommandRecorder& command, VulkanImage& image, vk::ImageAspectFlags aspect, vk::ImageLayout layout,
                vk::AccessFlags2 access) {
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.srcAccessMask       = image.state.access_mask;
	barrier.dstStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.dstAccessMask       = access;
	barrier.oldLayout           = image.state.layout;
	barrier.newLayout           = layout;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image               = image.image;
	barrier.subresourceRange    = {aspect, 0, 1, 0, 1};
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
	image.state = {vk::PipelineStageFlagBits2::eAllCommands, access, layout};
}

void CopyInto(CommandRecorder command, Image& source, VulkanImage& target) {
	const vk::ImageAspectFlagBits aspect = DepthFormat(target.format) ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor;
	vk::ImageAspectFlags          whole  = aspect;
	if (StencilFormat(target.format)) { whole |= vk::ImageAspectFlagBits::eStencil; }
	source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {}, command);
	Transition(command, target, whole, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageCopy copy {};
	copy.srcSubresource = {aspect, 0, 0, 1};
	copy.dstSubresource = {aspect, 0, 0, 1};
	copy.extent         = target.extent;
	command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal, target.image,
	                  vk::ImageLayout::eTransferDstOptimal, copy);
	Transition(command, target, whole, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
}

FfxResource ToResource(const VulkanImage& image, const wchar_t* name, bool written) {
	VkImageCreateInfo info {};
	info.sType             = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	info.imageType         = VK_IMAGE_TYPE_2D;
	info.format            = static_cast<VkFormat>(image.format);
	info.extent            = {image.extent.width, image.extent.height, 1};
	info.mipLevels         = 1;
	info.arrayLayers       = 1;
	info.samples           = VK_SAMPLE_COUNT_1_BIT;
	info.usage             = static_cast<VkImageUsageFlags>(image.usage);
	const auto description = ffxGetImageResourceDescriptionVK(static_cast<VkImage>(image.image), info,
	                                                          written ? FFX_RESOURCE_USAGE_UAV : FFX_RESOURCE_USAGE_READ_ONLY);
	return ffxGetResourceVK(static_cast<VkImage>(image.image), description, name,
	                        written ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_COMPUTE_READ);
}

struct AlignedFree {
	void operator()(void* memory) const { _aligned_free(memory); }
};

#define APS5_FG_CHECK(call)                                                                                            \
	do {                                                                                                               \
		if (const FfxErrorCode e = (call); e != FFX_OK) {                                                              \
			std::fprintf(stderr, "[gen-images] %s a echoue (0x%x) : generation coupee\n", #call, (unsigned)e);         \
			std::fflush(stderr);                                                                                       \
			failed = true;                                                                                             \
			return false;                                                                                              \
		}                                                                                                              \
	} while (false)

struct Interpolator {
	VkDeviceContext                       device_context {};
	std::unique_ptr<uint8_t, AlignedFree> scratch;
	FfxInterface                          b {};
	alignas(64) FfxOpticalflowContext        optical_flow {};
	alignas(64) FfxFrameInterpolationContext interpolation {};
	uint32_t            shared_context = 0;
	FfxResourceInternal flow_vectors {}, scene_change {}, dilated_depth {}, dilated_motion {}, previous_depth {};
	bool                created = false, failed = false, reset = true;
	vk::Extent2D        display {}, render {};
	vk::Format          format   = vk::Format::eUndefined;
	uint64_t            frame_id = 0;
	std::chrono::steady_clock::time_point last {};

	void Destroy(GraphicContext& graphics) {
		if (!created) { return; }
		{
			Common::LockGuard lock(graphics.queue_mutex);
			(void)graphics.device.waitIdle();
		}
		for (auto* r: {&flow_vectors, &scene_change, &dilated_depth, &dilated_motion, &previous_depth}) { b.fpDestroyResource(&b, *r, shared_context); }
		b.fpDestroyBackendContext(&b, shared_context);
		ffxFrameInterpolationContextDestroy(&interpolation);
		ffxOpticalflowContextDestroy(&optical_flow);
		created = false;
	}

	bool Create(GraphicContext& graphics, const VulkanImage& color, const Inputs& inputs) {
		display = vk::Extent2D {color.extent.width, color.extent.height};
		render  = vk::Extent2D {inputs.motion.extent.width, inputs.motion.extent.height};
		format  = color.format;
		device_context.vkDevice         = static_cast<VkDevice>(graphics.device);
		device_context.vkPhysicalDevice = static_cast<VkPhysicalDevice>(graphics.physical_device);
		device_context.vkDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
		const size_t size = (ffxGetScratchMemorySizeVK(device_context.vkPhysicalDevice, 3) + 63) & ~size_t {63};
		scratch.reset(static_cast<uint8_t*>(_aligned_malloc(size, 64)));
		if (!scratch) { failed = true; return false; }
		std::memset(scratch.get(), 0, size);
		APS5_FG_CHECK(ffxGetInterfaceVK(&b, ffxGetDeviceVK(&device_context), scratch.get(), size, 3));
		FfxOpticalflowContextDescription flow {};
		flow.backendInterface = b;
		flow.resolution       = {display.width, display.height};
		APS5_FG_CHECK(ffxOpticalflowContextCreate(&optical_flow, &flow));
		FfxFrameInterpolationContextDescription d {};
		d.flags            = FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INFINITE;
		d.maxRenderSize    = {render.width, render.height};
		d.displaySize      = {display.width, display.height};
		d.backBufferFormat = ffxGetSurfaceFormatVK(static_cast<VkFormat>(format));
		d.previousInterpolationSourceFormat = d.backBufferFormat;
		d.backendInterface                  = b;
		APS5_FG_CHECK(ffxFrameInterpolationContextCreate(&interpolation, &d));
		APS5_FG_CHECK(b.fpCreateBackendContext(&b, FFX_EFFECT_SHAREDRESOURCES, nullptr, &shared_context));
		FfxOpticalflowSharedResourceDescriptions fr {};
		APS5_FG_CHECK(ffxOpticalflowGetSharedResourceDescriptions(&optical_flow, &fr));
		APS5_FG_CHECK(b.fpCreateResource(&b, &fr.opticalFlowVector, shared_context, &flow_vectors));
		APS5_FG_CHECK(b.fpCreateResource(&b, &fr.opticalFlowSCD, shared_context, &scene_change));
		FfxFrameInterpolationSharedResourceDescriptions r {};
		APS5_FG_CHECK(ffxFrameInterpolationGetSharedResourceDescriptions(&interpolation, &r));
		APS5_FG_CHECK(b.fpCreateResource(&b, &r.dilatedDepth, shared_context, &dilated_depth));
		APS5_FG_CHECK(b.fpCreateResource(&b, &r.dilatedMotionVectors, shared_context, &dilated_motion));
		APS5_FG_CHECK(b.fpCreateResource(&b, &r.reconstructedPrevNearestDepth, shared_context, &previous_depth));
		created = true;
		reset   = true;
		std::fprintf(stderr, "[gen-images] FSR 3 pret : image %ux%u format %d, profondeur et mouvement %ux%u\n", display.width, display.height,
		             static_cast<int>(format), render.width, render.height);
		std::fflush(stderr);
		return true;
	}

	bool Record(GraphicContext& graphics, vk::CommandBuffer command, const VulkanImage& color, const Inputs& inputs, const VulkanImage& output) {
		if (failed) { return false; }
		const vk::Extent2D d {color.extent.width, color.extent.height}, r {inputs.motion.extent.width, inputs.motion.extent.height};
		if (created && (display != d || render != r || format != color.format)) { Destroy(graphics); }
		if (!created && !Create(graphics, color, inputs)) { return false; }
		const auto now = std::chrono::steady_clock::now();
		float      ms  = std::chrono::duration<float, std::milli>(now - last).count();
		last           = now;
		if (ms > 150.0f) { reset = true; }
		if (ms < 2.0f || ms > 150.0f) { ms = 18.0f; }
		constexpr float near_plane = 0.1f, fov_y = 0.75f;
		const auto list           = ffxGetCommandListVK(static_cast<VkCommandBuffer>(command));
		const auto c              = ToResource(color, L"FgColor", false);
		const auto target         = ToResource(output, L"FgOutput", true);
		const auto flow_vector    = b.fpGetResource(&b, flow_vectors);
		const auto flow_scd       = b.fpGetResource(&b, scene_change);
		const auto depth_dilated  = b.fpGetResource(&b, dilated_depth);
		const auto motion_dilated = b.fpGetResource(&b, dilated_motion);
		const auto depth_previous = b.fpGetResource(&b, previous_depth);

		FfxFrameInterpolationPrepareDescription p {};
		p.commandList             = list;
		p.renderSize              = {r.width, r.height};
		p.jitterOffset            = {0.0f, 0.0f};
		// Vecteurs du jeu : le long du mouvement, en UV ; FSR veut des pixels vers la position precedente.
		p.motionVectorScale       = {-static_cast<float>(r.width), -static_cast<float>(r.height)};
		p.frameTimeDelta          = ms;
		p.cameraNear              = near_plane;
		p.cameraFar               = FLT_MAX;
		p.viewSpaceToMetersFactor = 1.0f;
		p.cameraFovAngleVertical  = fov_y;
		p.depth                   = ToResource(inputs.depth, L"FgDepth", false);
		p.motionVectors           = ToResource(inputs.motion, L"FgMotion", false);
		p.frameID                 = frame_id;
		p.dilatedDepth            = depth_dilated;
		p.dilatedMotionVectors    = motion_dilated;
		p.reconstructedPrevDepth  = depth_previous;
		APS5_FG_CHECK(ffxFrameInterpolationPrepare(&interpolation, &p));

		FfxOpticalflowDispatchDescription flow {};
		flow.commandList                = list;
		flow.color                      = c;
		flow.opticalFlowVector          = flow_vector;
		flow.opticalFlowSCD             = flow_scd;
		flow.reset                      = reset;
		flow.backbufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
		flow.minMaxLuminance            = {0.0f, 1.0f};
		APS5_FG_CHECK(ffxOpticalflowContextDispatch(&optical_flow, &flow));

		FfxFrameInterpolationDispatchDescription i {};
		i.commandList                     = list;
		i.displaySize                     = {d.width, d.height};
		i.renderSize                      = {r.width, r.height};
		i.currentBackBuffer               = c;
		i.output                          = target;
		i.interpolationRect               = {0, 0, static_cast<int32_t>(d.width), static_cast<int32_t>(d.height)};
		i.opticalFlowVector               = flow_vector;
		i.opticalFlowSceneChangeDetection = flow_scd;
		i.opticalFlowBufferSize           = {flow_vector.description.width, flow_vector.description.height};
		i.opticalFlowScale                = {1.0f / static_cast<float>(d.width), 1.0f / static_cast<float>(d.height)};
		i.opticalFlowBlockSize            = 8;
		i.cameraNear                      = near_plane;
		i.cameraFar                       = FLT_MAX;
		i.cameraFovAngleVertical          = fov_y;
		i.viewSpaceToMetersFactor         = 1.0f;
		i.frameTimeDelta                  = ms;
		i.reset                           = reset;
		i.backBufferTransferFunction      = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
		i.minMaxLuminance[0]              = 0.0f;
		i.minMaxLuminance[1]              = 1.0f;
		i.frameID                         = frame_id;
		i.dilatedDepth                    = depth_dilated;
		i.dilatedMotionVectors            = motion_dilated;
		i.reconstructedPrevDepth          = depth_previous;
		APS5_FG_CHECK(ffxFrameInterpolationDispatch(&interpolation, &i));
		++frame_id;
		const bool made = !reset;
		reset           = false;
		return made;
	}
};

Interpolator& The() {
	static auto* interpolator = new Interpolator;   // gardé pour la vie du processus, comme l'appareil Vulkan
	return *interpolator;
}

}   // namespace

bool Enabled() noexcept { return g_on.load(std::memory_order_relaxed) != 0; }
bool Adaptative() noexcept { return Mode() >= 20; }
int  Mode() noexcept { return g_on.load(std::memory_order_relaxed); }
void NoteTaaAddress(uint64_t cs_address) noexcept {
	if (g_taa_address.load(std::memory_order_relaxed) != cs_address) { g_taa_address.store(cs_address, std::memory_order_relaxed); }
}
void Poll() noexcept {
	static int count = 0;
	if (++count % 12 != 0) { return; }
	char       text[8] {};
	const auto size = GetEnvironmentVariableA("APS5_FG_VOULU", text, sizeof(text));
	if (!g_test_lever.load() && size > 0 && size < sizeof(text)) {
		const int asked = std::atoi(text);
		const int value = (asked >= 12 && asked <= 16) || asked == 20 || asked == 21 ? asked : (asked != 0 ? 1 : 0);
		if (g_on.exchange(value) != value) { std::fprintf(stderr, "[gen-images] reglage du joueur %d\n", value); std::fflush(stderr); }
	}
	// compteur de l'ecran : images affichees par seconde, vide quand rien n'est genere
	static auto     last = std::chrono::steady_clock::now();
	const double    seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - last).count();
	if (seconds < 0.9) { return; }
	last = std::chrono::steady_clock::now();
	const auto generated = g_hud_gen.exchange(0), real = g_hud_real.exchange(0);
	// Publish the two rates from one presentation window as one snapshot.
	char rates[48];
	std::snprintf(rates, sizeof(rates), "%.0f %.0f", double(real) / seconds, double(generated) / seconds);
	SetEnvironmentVariableA("APS5_FG_RATES", rates);
	if (generated == 0) {
		SetEnvironmentVariableA("APS5_FG_AFFICHEES", "0");
	} else {
		char shown[32];
		std::snprintf(shown, sizeof(shown), "%.0f", double(generated + real) / seconds);
		SetEnvironmentVariableA("APS5_FG_AFFICHEES", shown);
	}
}
void Set(int value) noexcept {
	g_test_lever = true;
	if (g_on.exchange(value) != value) { std::fprintf(stderr, "[gen-images] reglage %d\n", value); std::fflush(stderr); }
}

bool IsTaaAddress(uint64_t a) noexcept { return a != 0 && g_taa_address.load(std::memory_order_relaxed) == a; }
bool IsTaaHash(uint64_t h) noexcept { return h == TaaHashes[0] || h == TaaHashes[1] || h == TaaHashes[2] || h == TaaHashes[3]; }

void OnTaa(RenderContext& context, uint64_t cs_address, ImageId depth, uint64_t depth_address, ImageId motion, uint64_t motion_address) noexcept {
	if (g_taa_address.exchange(cs_address) != cs_address) {
		std::fprintf(stderr, "[gen-images] TAA trouve : cs=%llx profondeur=%llx mouvement=%llx\n", (unsigned long long)cs_address,
		             (unsigned long long)depth_address, (unsigned long long)motion_address);
		std::fflush(stderr);
	}
	OnReconstruction(context,depth,depth_address,motion,motion_address);
}

void OnReconstruction(RenderContext& context, ImageId depth, uint64_t depth_address, ImageId motion, uint64_t motion_address) noexcept {
	const auto& cache = context.GetTextureCache();
	const auto de = cache.RegistrationEpoch(depth);
	const auto me = cache.RegistrationEpoch(motion);
	g_sources = {depth, motion, depth_address, motion_address, &context, de, me, de != 0 && me != 0};
}

void PrepareInputs(GraphicContext& graphics, RenderContext& context, CommandBuffer& command, Inputs& inputs) {
	inputs.valid       = false;
	const auto sources = g_sources;
	g_sources.valid    = false;
	g_flips.fetch_add(1, std::memory_order_relaxed);
	if (!sources.valid || sources.depth_address == 0 || sources.motion_address == 0) { return; }
	auto& cache  = context.GetTextureCache();
	// A new target can reuse both a slot and its address between TAA and presentation.
	if (sources.owner != &context || cache.RegistrationEpoch(sources.depth) != sources.depth_epoch ||
	    cache.RegistrationEpoch(sources.motion) != sources.motion_epoch) { return; }
	auto& depth  = cache.GetImage(sources.depth);
	auto& motion = cache.GetImage(sources.motion);
	static int dit = 0;
	if (dit < 3) {
		dit++;
		std::fprintf(stderr, "[gen-images] sources : profondeur %ux%u format %d, mouvement %ux%u format %d\n", depth.backing.extent.width,
		             depth.backing.extent.height, (int)depth.backing.format, motion.backing.extent.width, motion.backing.extent.height, (int)motion.backing.format);
		std::fflush(stderr);
	}
	if (depth.info.data.address != sources.depth_address || motion.info.data.address != sources.motion_address ||
	    depth.backing.extent.width != motion.backing.extent.width || depth.backing.extent.height != motion.backing.extent.height ||
	    !DepthFormat(depth.backing.format) || DepthFormat(motion.backing.format)) {
		return;
	}
	if (!Configure(graphics, inputs.depth, depth.backing) || !Configure(graphics, inputs.motion, motion.backing)) { return; }
	context.GetCommandScheduler().AcbForceGraphics();
	command.EndRendering();
	auto recorder = command.Handle();
	CopyInto(recorder, depth, inputs.depth);
	CopyInto(recorder, motion, inputs.motion);
	inputs.valid = true;
	g_flips_inputs.fetch_add(1, std::memory_order_relaxed);
}

bool Interpolate(GraphicContext& graphics, vk::CommandBuffer command, const VulkanImage& color, const Inputs& inputs, const VulkanImage& output, int index, int count) {
	if (!inputs.valid) { return false; }
	if (Mode() >= 12 && Mode() != 21 && DlssMax(graphics) > 0) { return DlssInterpolate(graphics, command, color, inputs, output, index, count); }
	return index == 1 && The().Record(graphics, command, color, inputs, output);
}

int Count(GraphicContext& graphics) {
	const int max = DlssMax(graphics), mode = Mode();
	if (mode >= 20) { return NiveauAdaptatif(mode == 20 && max > 0 ? max + 1 : 2) - 1; }   // [gen-adapt] 0 = rien a generer en ce moment
	return mode >= 12 && max > 0 ? std::min(mode - 11, max) : 1;
}

void NoteBreak() noexcept { The().reset = true; DlssReset(); }

void NoteShown(bool generated) noexcept {
	(generated ? g_shown_gen : g_shown_real).fetch_add(1, std::memory_order_relaxed);
	(generated ? g_hud_gen : g_hud_real).fetch_add(1, std::memory_order_relaxed);
	if (!generated) { g_adapt_images.fetch_add(1, std::memory_order_relaxed); }
	static std::atomic<int64_t> next {0};
	const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	int64_t       n   = next.load();
	if (now < n || !next.compare_exchange_strong(n, now + 10000)) { return; }
	const auto g = g_shown_gen.exchange(0), r = g_shown_real.exchange(0), f = g_flips.exchange(0), i = g_flips_inputs.exchange(0);
	if (n != 0) {
		std::fprintf(stderr, "[gen-images] 10s affichees=%.1f/s (jeu=%.1f generees=%.1f) ; images du jeu=%llu avec entrees=%llu\n", double(g + r) / 10.0,
		             double(r) / 10.0, double(g) / 10.0, (unsigned long long)f, (unsigned long long)i);
		std::fflush(stderr);
	}
}

}   // namespace Libs::Graphics::ImageGen
