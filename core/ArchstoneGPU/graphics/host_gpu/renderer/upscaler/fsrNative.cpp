#include "graphics/guest_gpu/temporalLevers.h"   // (Claude 20/12)
#include "graphics/host_gpu/renderer/DepthConvention.hpp"
#include "graphics/host_gpu/renderer/upscaler/fsrNative.h"

#include "graphics/host_gpu/graphicContext.h"

#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/ffx_fsr3upscaler.h>

#include <algorithm>

#include <cfloat>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <memory>

extern "C" {
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
__declspec(dllimport) int __stdcall SetEnvironmentVariableA(const char*, const char*);
}

#include "../../../../../FsrLive.hpp"
namespace Libs::Graphics::FsrNative {

namespace {

struct AlignedFree {
	void operator()(void* memory) const { _aligned_free(memory); }
};
} // namespace

struct Context {
	VkDeviceContext                       device {};
	std::unique_ptr<uint8_t, AlignedFree> scratch;
	FfxInterface                          backend {};
	alignas(64) FfxFsr3UpscalerContext    upscaler {};
	uint32_t                              shared = 0;
	FfxResourceInternal                   depth {}, motion {}, previous {};
	bool                                  has_upscaler = false, has_shared = false;
	bool                                  dispatch_logged = false;
	float                                 sharpness = 0.0f;
	std::chrono::steady_clock::time_point poll_after {};
	int                                   resources    = 0;
	Dlss::Creation                        creation {};
	std::chrono::steady_clock::time_point last {};
};

namespace {

void Say(const char* what, unsigned code) {
	std::fprintf(stderr, "[fsr-upscaling] %s (0x%x)\n", what, code);
	std::fflush(stderr);
}

FfxResource Describe(const Dlss::Resource* resource, const wchar_t* name, bool written) {
	if (resource == nullptr || resource->image == VK_NULL_HANDLE) { return {}; }
	VkImageCreateInfo info {};
	info.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	info.imageType   = VK_IMAGE_TYPE_2D;
	info.format      = resource->format;
	info.extent      = {resource->width, resource->height, 1};
	info.mipLevels   = 1;
	info.arrayLayers = 1;
	info.samples     = VK_SAMPLE_COUNT_1_BIT;
	info.usage       = VK_IMAGE_USAGE_SAMPLED_BIT | (written ? VK_IMAGE_USAGE_STORAGE_BIT : 0u);
	const auto description = ffxGetImageResourceDescriptionVK(resource->image, info, written ? FFX_RESOURCE_USAGE_UAV : FFX_RESOURCE_USAGE_READ_ONLY);
	// l'appelant laisse toutes les images en disposition generale
	return ffxGetResourceVK(resource->image, description, name, FFX_RESOURCE_STATE_UNORDERED_ACCESS);
}

float Sharpness() {
	static const float value = [] {
		const char* text = std::getenv("ARCH_FSR_SHARPNESS");
		return text != nullptr ? std::clamp(std::strtof(text, nullptr), 0.0f, 1.0f) : 0.3f;
	}();
	return value;
}

} // namespace

void Release(Context* c) {
	if (c == nullptr) { return; }
	if (c->dispatch_logged) { FsrLive::ContextChanged(false); }
	if (c->resources > 0) { c->backend.fpDestroyResource(&c->backend, c->depth, c->shared); }
	if (c->resources > 1) { c->backend.fpDestroyResource(&c->backend, c->motion, c->shared); }
	if (c->resources > 2) { c->backend.fpDestroyResource(&c->backend, c->previous, c->shared); }
	if (c->has_shared) { c->backend.fpDestroyBackendContext(&c->backend, c->shared); }
	if (c->has_upscaler) { (void)ffxFsr3UpscalerContextDestroy(&c->upscaler); }
	delete c;
}

Context* Create(const GraphicContext& graphics, const Dlss::Creation& creation) {
	auto* c                    = new Context;
	c->creation                = creation;
	c->device.vkDevice         = static_cast<VkDevice>(graphics.device);
	c->device.vkPhysicalDevice = static_cast<VkPhysicalDevice>(graphics.physical_device);
	c->device.vkDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
	const size_t size = (ffxGetScratchMemorySizeVK(c->device.vkPhysicalDevice, 2) + 63) & ~size_t {63};
	c->scratch.reset(static_cast<uint8_t*>(_aligned_malloc(size, 64)));
	const auto fail = [&](const char* what, FfxErrorCode code) {
		Say(what, static_cast<unsigned>(code));
		Release(c);
		return static_cast<Context*>(nullptr);
	};
	if (!c->scratch) { return fail("memoire insuffisante", 0); }
	std::memset(c->scratch.get(), 0, size);
	if (const auto e = ffxGetInterfaceVK(&c->backend, ffxGetDeviceVK(&c->device), c->scratch.get(), size, 2); e != FFX_OK) { return fail("interface refusee", e); }
	FfxFsr3UpscalerContextDescription d {};
	d.flags = FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
	if ((creation.flags & Pssr::kReverseDepth) != 0) { d.flags |= FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED | FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE; }
	if ((creation.flags & Pssr::kAutoExposure) != 0) { d.flags |= FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE; }
	if (Pssr::MvJittered() != 0) { d.flags |= FFX_FSR3UPSCALER_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION; }   // (Claude 20/12)
	d.maxRenderSize    = {creation.max_width, creation.max_height};
	d.maxUpscaleSize   = {creation.output_width, creation.output_height};
	d.backendInterface = c->backend;
	if (const auto e = ffxFsr3UpscalerContextCreate(&c->upscaler, &d); e != FFX_OK) { return fail("creation refusee", e); }
	c->has_upscaler = true;
	if (const auto e = c->backend.fpCreateBackendContext(&c->backend, FFX_EFFECT_SHAREDRESOURCES, nullptr, &c->shared); e != FFX_OK) { return fail("ressources partagees refusees", e); }
	c->has_shared = true;
	FfxFsr3UpscalerSharedResourceDescriptions r {};
	if (const auto e = ffxFsr3UpscalerGetSharedResourceDescriptions(&c->upscaler, &r); e != FFX_OK) { return fail("descriptions refusees", e); }
	if (const auto e = c->backend.fpCreateResource(&c->backend, &r.dilatedDepth, c->shared, &c->depth); e != FFX_OK) { return fail("profondeur refusee", e); }
	c->resources = 1;
	if (const auto e = c->backend.fpCreateResource(&c->backend, &r.dilatedMotionVectors, c->shared, &c->motion); e != FFX_OK) { return fail("mouvement refuse", e); }
	c->resources = 2;
	if (const auto e = c->backend.fpCreateResource(&c->backend, &r.reconstructedPrevNearestDepth, c->shared, &c->previous); e != FFX_OK) { return fail("profondeur precedente refusee", e); }
	c->resources = 3;
	std::fprintf(stderr, "[fsr-upscaling] FSR 3.1 pret : %ux%u vers %ux%u, nettete %.2f\n", creation.max_width, creation.max_height, creation.output_width,
	             creation.output_height, static_cast<double>(Sharpness()));
	std::fflush(stderr);
	return c;
}

bool Evaluate(vk::CommandBuffer command, Context* c, const Pssr::Request& request, const Dlss::Inputs& inputs, bool reset) {
	const auto now = std::chrono::steady_clock::now();
	float      ms  = std::chrono::duration<float, std::milli>(now - c->last).count();
	c->last        = now;
	if (ms < 1.0f || ms > 200.0f) { ms = 20.0f; }
	FfxFsr3UpscalerDispatchDescription d {};
	d.commandList                   = ffxGetCommandListVK(static_cast<VkCommandBuffer>(command));
	d.color                         = Describe(&inputs.color, L"FsrColor", false);
	d.depth                         = Describe(&inputs.depth, L"FsrDepth", false);
	d.motionVectors                 = Describe(&inputs.motion, L"FsrMotion", false);
	d.exposure                      = Describe(inputs.exposure, L"FsrExposure", false);
	d.output                        = Describe(&inputs.output, L"FsrOutput", true);
	d.dilatedDepth                  = c->backend.fpGetResource(&c->backend, c->depth);
	d.dilatedMotionVectors          = c->backend.fpGetResource(&c->backend, c->motion);
	d.reconstructedPrevNearestDepth = c->backend.fpGetResource(&c->backend, c->previous);
	d.jitterOffset                  = {request.jitter[0], request.jitter[1]};
	d.motionVectorScale             = {request.motion_scale[0], request.motion_scale[1]};
	d.renderSize                    = {request.width, request.height};
	d.upscaleSize                   = {inputs.output.width, inputs.output.height};
	if (now >= c->poll_after) {
		c->poll_after = now + std::chrono::milliseconds(100);
		c->sharpness = FsrLive::Sharpness(Sharpness());
	}
	d.sharpness                     = c->sharpness;
	d.enableSharpening              = d.sharpness > 0.0f;
	d.frameTimeDelta                = ms;
	d.preExposure                   = request.pre_exposure > 0.0f ? request.pre_exposure : 1.0f;
	d.reset                         = reset;

    const auto planes = ArchDepth::planes((request.flags & Pssr::kReverseDepth) != 0, FLT_MAX);
    d.cameraNear = planes.nearClip;
    d.cameraFar = planes.farClip;
	d.cameraFovAngleVertical        = 0.75f;
	d.viewSpaceToMetersFactor       = 1.0f;
	if (const auto e = ffxFsr3UpscalerContextDispatch(&c->upscaler, &d); e != FFX_OK) {
		Say("calcul refuse", static_cast<unsigned>(e));
		return false;
	}
	if (!c->dispatch_logged) {
		c->dispatch_logged = true;
		FsrLive::ContextChanged(true, d.sharpness);
		std::fprintf(stderr, "[fsr-upscaling] commande acceptee : %ux%u vers %ux%u, nettete %.2f\n",
		             d.renderSize.width, d.renderSize.height, d.upscaleSize.width, d.upscaleSize.height,
		             static_cast<double>(d.sharpness));
		std::fflush(stderr);
	}
	return true;
}

} // namespace Libs::Graphics::FsrNative
