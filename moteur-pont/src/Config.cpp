// [greffe2] reglages du moteur : ceux de leur propre lanceur se lisent dans l'environnement (KYTY_...), ici le minimum
#include "prx/libSceAgcDriver/ArchstoneBridge/src/Runtime.hpp"
#include "prx/libSceVideoOut/include/VblankSchedule.hpp"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "local/local-platform.h"
#include "local/weave.h"
#include <cstdio>
#include <cstdlib>
#include <mutex>
namespace KytyShim {
static bool Vrai(const char* n) { const char* v = std::getenv(n); return v != nullptr && v[0] == '1'; }
static std::uint32_t Nombre(const char* n, std::uint32_t d) { const char* v = std::getenv(n); return v != nullptr && *v != 0 ? static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10)) : d; }
void StartRuntime() {
	static std::once_flag f;
	std::call_once(f, [] {
		Config::ConfigOptions o;
		o.screen_width  = Nombre("KYTY_SCREEN_WIDTH", 1920);
		o.screen_height = Nombre("KYTY_SCREEN_HEIGHT", 1080);
		o.gpu_index     = static_cast<std::int32_t>(Nombre("KYTY_GPU", static_cast<std::uint32_t>(-1)));
		o.present_mode  = Vrai("KYTY_FIFO") ? Config::PresentMode::Fifo : Config::PresentMode::Mailbox;
		o.hdr_enabled   = Vrai("KYTY_HDR");
		o.vulkan_validation_enabled = Vrai("KYTY_VULKAN_VALIDATION");
		if (const auto hz = VideoOutVblank::ConfiguredVblankHz()) o.vblank_frequency = *hz;
		LocalPlatform::SetPlanHeapDefault(Weave::Predicted());   // comme leur main()
		Config::Initialize();
		Config::Load(o);
		std::fprintf(stderr, "[greffe2] moteur KytyPS5-DSW v20261221 (GPL-2.0), ecran %ux%u\n", o.screen_width, o.screen_height);
	});
}
void ReportNativeRayTracing(const Libs::Graphics::GraphicContext&) {}
void RouteInterrupts(Libs::Graphics::RenderContext& r) {
	r.AddInterruptEq(InterruptRoute, GraphicsInterruptEvent);
	for (int e = FirstComputeInterruptEvent; e < FirstComputeInterruptEvent + ComputeInterruptEvents; ++e) r.AddInterruptEq(InterruptRoute, e);
}
}
