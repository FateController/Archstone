#pragma once

#include "graphics/host_gpu/renderer/upscaler/ngxLock.h"
#include "StreamlineVulkan.hpp"
#include "graphics/host_gpu/renderer/upscaler/upscaler.h"
#include "graphics/guest_gpu/temporalLevers.h"   // (Claude 20/12)
#include "../../../../ModesUpscaling.hpp"
#include <cmath>

namespace Libs::Graphics::Upscaler {

inline bool ValidFrame(const Pssr::Request& r, const Dlss::Inputs& in) {
	if (!r.width || !r.height || r.width > in.output.width || r.height > in.output.height ||
	    !std::isfinite(r.pre_exposure) || (r.flags & Pssr::kSpatialOnly)) return false;
	for (int axis = 0; axis < 2; ++axis)
		if (!std::isfinite(r.jitter[axis]) || !std::isfinite(r.motion_scale[axis])) return false;
	const Dlss::Resource* images[] = {&in.color, &in.depth, &in.motion, &in.output, in.exposure};
	for (int i = 0; i < 5; ++i) {
		if (i == 4 && !in.exposure) break;
		const auto& image = *images[i];
		const auto& range = image.range;
		if (!image.image || !image.view || !image.width || !image.height || !image.format ||
		    range.baseMipLevel || range.baseArrayLayer || range.layerCount != 1 || range.levelCount != 1 ||
		    (i != 3 && image.image == in.output.image) ||
		    !(in.metadata[i].usage & (i == 3 ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT))) return false;
		if (i < 3 && (r.x > image.width || r.width > image.width - r.x ||
		              r.y > image.height || r.height > image.height - r.y)) return false;
	}
	return true;
}

inline constexpr sl::DLSSMode menuModes[] = {sl::DLSSMode::eOff, sl::DLSSMode::eDLAA,
    sl::DLSSMode::eMaxQuality, sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance,
    sl::DLSSMode::eUltraPerformance, sl::DLSSMode::eMaxQuality};   // [modes] 6 = Ultra qualite, voir ModesUpscaling.hpp
static_assert(sizeof(menuModes) / sizeof(menuModes[0]) == ModesUpscaling::Nombre);
// [trainee] (Claude 21/12) « Recommande » = K partout. Le choix de NVIDIA (M en Performance, L en Ultra performance) coute 3 a 5 ms
// de plus par image sur la RTX 5060 Ti, et L laisse une trainee dans l'essai hors jeu (trainees-2112). L et M restent au menu.
inline sl::DLSSPreset MenuPreset(int choice) {
	return choice == ModesUpscaling::L ? sl::DLSSPreset::ePresetL :
	       choice == ModesUpscaling::M ? sl::DLSSPreset::ePresetM : sl::DLSSPreset::ePresetK;
}
inline int ActiveMode(const Dlss::Creation& c) {   // ce qui tourne vraiment, pour le menu
	const bool ultra = c.mode == int32_t(sl::DLSSMode::eMaxQuality) && c.max_height == ModesUpscaling::HauteurUltraQualite(c.output_height);
	if (ultra) return ModesUpscaling::UltraQualite;
	for (int i = 1; i < ModesUpscaling::UltraQualite; ++i)
		if (c.mode == int32_t(menuModes[i])) return i;
	return 0;
}
inline std::optional<Dlss::Creation> PickMode(const StreamlineVulkan::FrameApi& api,
                                              const Pssr::Request& r, const Dlss::Inputs& in,
                                              int wanted = 0, uint32_t* target = nullptr, int preset = 0) {
	if (target) *target = 0;
	if (wanted < 0 || wanted >= ModesUpscaling::Nombre) return std::nullopt;
	if (!ValidFrame(r, in)) return std::nullopt;
	using Mode = sl::DLSSMode;
	std::optional<Dlss::Creation> best;
	double distance = 1e30;
	for (auto mode: {Mode::eDLAA, Mode::eMaxQuality, Mode::eBalanced, Mode::eMaxPerformance, Mode::eUltraPerformance}) {
		sl::DLSSOptions opt{};
		opt.mode = mode;
		opt.outputWidth = in.output.width;
		opt.outputHeight = in.output.height;
		sl::DLSSOptimalSettings s{};
		if (api.settings(opt, s) != sl::Result::eOk || !s.optimalRenderWidth || !s.optimalRenderHeight) continue;
		const bool preferred = wanted && mode == menuModes[wanted];
		// Ultra performance n'accepte qu'une taille (853x480 vers 1440p) ; le jeu arrondit la largeur a 8 pixels (856).
		const uint32_t slack = mode == Mode::eUltraPerformance ? 4u : 0u;
		const uint32_t aim   = wanted == ModesUpscaling::UltraQualite ? ModesUpscaling::HauteurUltraQualite(in.output.height) : s.optimalRenderHeight;
		if (preferred && target && ModesUpscaling::HauteurPermise(aim) &&
		    ModesUpscaling::SeizeNeuf(in.output.width, in.output.height)) {
			const auto aligned = ModesUpscaling::Largeur(aim);
			if (aligned + slack >= s.renderWidthMin && aligned <= s.renderWidthMax + slack &&
			    aim >= s.renderHeightMin && aim <= s.renderHeightMax)
				*target = aim;
		}
		if ((mode == Mode::eDLAA && (r.width != opt.outputWidth || r.height != opt.outputHeight)) ||
		    r.width + slack < s.renderWidthMin || r.width > s.renderWidthMax + slack ||
		    r.height < s.renderHeightMin || r.height > s.renderHeightMax) continue;
		const double delta = preferred ? -1.0 : std::abs(double(r.width) - s.optimalRenderWidth) +
		                     std::abs(double(r.height) - s.optimalRenderHeight);
		if (delta >= distance) continue;
		distance = delta;
		best = Dlss::Creation{opt.outputWidth, opt.outputHeight, r.flags & Dlss::FIXED_FLAGS,
		                      int32_t(mode), r.width, r.height, r.width, r.height, false, wanted, preset};
	}
	return best;
}

class StreamlineFeature final: public Feature {
	StreamlineVulkan::FrameApi& api;
	const sl::ViewportHandle viewport;
	const Dlss::Creation creation;
	bool allocated = false;

	static bool ok(const char* stage, sl::Result result) {
		if (result == sl::Result::eOk) return true;
		fprintf(stderr, "[sl] %s failed: %d\n", stage, int(result));
		return false;
	}

public:
	StreamlineFeature(StreamlineVulkan::FrameApi& functions, uint32_t id, const Dlss::Creation& config)
	    : api(functions), viewport(id), creation(config) {}
	~StreamlineFeature() override {
		// RenderExecutor releases this object after the recorded work has completed.
		if (allocated && api.release) ok("release", api.release(sl::kFeatureDLSS, viewport));
	}

	bool Evaluate(vk::CommandBuffer command, const Pssr::Request& r, Dlss::Inputs& in, bool reset) override {
		if (!command || !api.options || !ValidFrame(r, in) || r.width != creation.min_width ||
		    r.height != creation.min_height || in.output.width != creation.output_width ||
		    in.output.height != creation.output_height || (r.flags & Dlss::FIXED_FLAGS) != creation.flags) return false;
		sl::DLSSOptions options{};
		options.mode = static_cast<sl::DLSSMode>(creation.mode);
		options.outputWidth = in.output.width;
		options.outputHeight = in.output.height;
		options.dlaaPreset = options.qualityPreset = options.balancedPreset = options.performancePreset =
		    options.ultraPerformancePreset = options.ultraQualityPreset = MenuPreset(creation.requested_preset);   // [modes]
		options.preExposure = r.pre_exposure > 0 ? r.pre_exposure : 1.0f;
		options.useAutoExposure = (r.flags & Pssr::kAutoExposure) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		const unsigned exposure_lever = Pssr::DlssExposure();   // 1 (defaut) : couleur lineaire, exposition auto ; 2 : LDR, diagnostic seulement
		if (exposure_lever == 1) { options.useAutoExposure = sl::Boolean::eTrue; options.preExposure = 1.0f; }
		if (exposure_lever == 2) { options.useAutoExposure = sl::Boolean::eFalse; options.preExposure = 1.0f; options.colorBuffersHDR = sl::Boolean::eFalse; }
		sl::FrameToken* token = nullptr;
		if (!ok("token", api.token(token, nullptr)) || !token ||
		    !ok("options", api.options(viewport, options))) return false;
		sl::Constants c{};
		c.depthInverted = (r.flags & Pssr::kReverseDepth) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		c.cameraMotionIncluded = sl::Boolean::eTrue;
		c.motionVectors3D = sl::Boolean::eFalse;
		c.motionVectorsJittered = Pssr::MvJitteredDlss() ? sl::Boolean::eTrue : sl::Boolean::eFalse;   // (Claude 20/12)
		c.reset = (reset || !allocated || (r.flags & Pssr::kReset)) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		c.jitterOffset = {r.jitter[0], r.jitter[1]};
		// PSSR scales convert to pixels. Streamline expects normalized displacements.
		c.mvecScale = {r.motion_scale[0] / r.width, r.motion_scale[1] / r.height};
		if (!ok("constants", api.constants(c, *token, viewport))) return false;

		const Dlss::Resource* source[] = {&in.color, &in.depth, &in.motion, &in.output, in.exposure};
		const sl::BufferType kinds[] = {sl::kBufferTypeScalingInputColor, sl::kBufferTypeDepth,
		                                sl::kBufferTypeMotionVectors, sl::kBufferTypeScalingOutputColor,
		                                sl::kBufferTypeExposure};
		sl::Resource images[5]{};
		sl::ResourceTag tags[5]{};
		const sl::BaseStructure* args[6] = {&viewport};
		const unsigned count = (in.exposure && exposure_lever == 0) ? 5 : 4;   // (Claude 20/12) sans texture d'exposition aux leviers 1 et 2
		for (unsigned i = 0; i < count; ++i) {
			const auto& src = *source[i];
			auto& dst = images[i];
			dst.type = sl::ResourceType::eTex2d;
			dst.native = reinterpret_cast<void*>(src.image);
			dst.view = reinterpret_cast<void*>(src.view);
			dst.state = VK_IMAGE_LAYOUT_GENERAL;
			dst.width = src.width;
			dst.height = src.height;
			dst.nativeFormat = src.format;
			dst.mipLevels = dst.arrayLayers = 1;
			dst.usage = in.metadata[i].usage;
			dst.flags = in.metadata[i].flags;
			const sl::Extent rect{r.y, r.x, r.width, r.height};
			tags[i] = sl::ResourceTag(&dst, kinds[i], sl::eValidUntilEvaluate, i < 3 ? &rect : nullptr);
			args[i + 1] = &tags[i];
		}
		const bool first = !allocated;
		allocated = true;
		const std::lock_guard ngx_lock(Libs::Graphics::NgxMutex());   // [dlss-g]
		const bool success = ok("evaluate", api.evaluate(sl::kFeatureDLSS, *token, args, count + 1,
		          reinterpret_cast<sl::CommandBuffer*>(VkCommandBuffer(command))));
		if (first && success) {
			char mode[] = "0";
			mode[0] = char('0' + ActiveMode(creation));
			char model[] = "0";
			model[0] = char('0' + creation.requested_preset);
			SetEnvironmentVariableA("APS5_DLSS_PRESET_ACTIVE", model);
			SetEnvironmentVariableA("APS5_SL_ACTIVE", mode);
			std::fprintf(stderr, "[sl-frame] evaluated menuMode=%s modele=%s input=%ux%u output=%ux%u\n",
			             mode, creation.requested_preset == ModesUpscaling::K ? "K" : creation.requested_preset == ModesUpscaling::L ? "L" :
			             creation.requested_preset == ModesUpscaling::M ? "M" : "recommande", r.width, r.height, in.output.width, in.output.height);
			SetEnvironmentVariableA("APS5_SL_READY", "1");
		}
		return success;
	}
};
} // namespace Libs::Graphics::Upscaler
