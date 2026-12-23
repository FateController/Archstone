#include "graphics/host_gpu/renderer/upscaler/upscaler.h"

#include "graphics/host_gpu/renderer/upscaler/fsr.h"
#include "../../../../../ModesUpscaling.hpp"
#include <atomic>
#include <cstdio>

extern "C" {
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
__declspec(dllimport) int __stdcall SetEnvironmentVariableA(const char*, const char*);
}
namespace Libs::Graphics::Upscaler {
// Read once per request. Deferred Vulkan work uses the captured choice.
static thread_local bool selected_fsr = false;
static thread_local int selected_mode = 0;
static thread_local int selected_preset = 0;
static thread_local bool selected_native = false;
static constexpr int kFsrBase = 16;   // [modes] un mode FSR ne se confond jamais avec un mode DLSS
static int ReadChoice(const char* key, int count) {
	char v[4] {};
	return GetEnvironmentVariableA(key, v, sizeof(v)) == 1 && v[0] >= '0' && v[0] < '0' + count ? v[0] - '0' : 0;
}
// Reperes de repli (hot-switch) : un moteur en echec n'est pas reessaye pour eviter les aller-retours infinis.
static std::atomic<bool> g_dlss_failed{false}, g_fsr_failed{false};
bool HotSwitch() {
	static const bool on = [] {
		char v[4] {};
		return GetEnvironmentVariableA("ARCHSTONE_HOT_SWITCH", v, sizeof(v)) == 1 && v[0] == '1';
	}();
	return on;
}
bool NativeRequested() { return selected_native; }
int RequestedMode() { return selected_mode; }
int RequestedPreset() { return selected_preset; }
// Apply a fallback on the next request, before bindings are checked for
// FSR. Never reuse the failing command's DLSS bindings for FSR.
void DlssFailed() {
    char choice[4] {};
    if (HotSwitch()) {
        g_dlss_failed = true;
        // Ne jamais ecraser un choix "natif" fait par le joueur avec une commande DLSS en retard.
        if (GetEnvironmentVariableA("APS5_UPSCALER_CHOICE", choice, sizeof(choice)) == 1 && choice[0] == '2') return;
        const bool next_fsr = Fsr::Enabled() && !g_fsr_failed;
        if (SetEnvironmentVariableA("APS5_UPSCALER_CHOICE", next_fsr ? "1" : "2"))
            std::fprintf(stderr, "[hot-switch] DLSS en echec, repli sur %s\n", next_fsr ? "FSR" : "natif (lineaire)");
        return;
    }
    if (!Fsr::Enabled()) return;
    if (GetEnvironmentVariableA("APS5_UPSCALER_CHOICE", choice, sizeof(choice)) == 1 && choice[0] == '1') return;
    if (SetEnvironmentVariableA("APS5_UPSCALER_CHOICE", "1"))
        std::fprintf(stderr, "[upscaler] DLSS failed, requesting FSR next frame\n");
}

void FsrFailed() {
	if (!HotSwitch()) return;
	g_fsr_failed = true;
	char choice[4] {};
	// Seul un FSR actuellement choisi peut declencher le repli (commande en retard apres un changement = ignoree).
	if (GetEnvironmentVariableA("APS5_UPSCALER_CHOICE", choice, sizeof(choice)) == 1 && choice[0] != '1') return;
	const bool next_dlss = !g_dlss_failed && (StreamlineEnabled() || Dlss::Capabilities());
	if (SetEnvironmentVariableA("APS5_UPSCALER_CHOICE", next_dlss ? "0" : "2"))
		std::fprintf(stderr, "[hot-switch] FSR en echec, repli sur %s\n", next_dlss ? "DLSS" : "natif (lineaire)");
}

// [depart-taa] (Fate, 22/12 22h19) Partie lancee en TAA : la reconstruction ne tourne pas, donc rien n'annoncait au menu que DLSS et FSR
// sont prets. F1 cachait leurs options et refusait le changement.
void PublishAvailability() {
	const bool both = (StreamlineEnabled() || Dlss::Capabilities()) && Fsr::Enabled();
	static std::atomic<int> published{-1};
	if (published.exchange(int(both)) == int(both)) return;
	SetEnvironmentVariableA("APS5_UPSCALER_BOTH", both ? "1" : nullptr);
	std::fprintf(stderr, "[upscaler] changement en jeu %s\n", both ? "possible : DLSS et FSR prets" : "indisponible");
}

void PollSelection() {
	const bool dlss = StreamlineEnabled() || Dlss::Capabilities();
	const bool both = dlss && Fsr::Enabled();
	PublishAvailability();
	char choice[4] {};
	static thread_local int previous = -1;
	selected_fsr = Fsr::Enabled() && (!both ||
	    (GetEnvironmentVariableA("APS5_UPSCALER_CHOICE", choice, sizeof(choice)) == 1 && choice[0] == '1'));
	selected_native = HotSwitch() && GetEnvironmentVariableA("APS5_UPSCALER_CHOICE", choice, sizeof(choice)) == 1 && choice[0] == '2';
	if (selected_native) selected_fsr = false;
	selected_mode = selected_preset = 0;
	if (!selected_native && !selected_fsr && StreamlineEnabled()) {
		selected_mode   = ReadChoice("APS5_SL_MODE", ModesUpscaling::Nombre);
		selected_preset = ReadChoice("APS5_DLSS_PRESET", ModesUpscaling::NombreModeles);
	} else if (selected_fsr) {
		selected_mode = kFsrBase + ReadChoice("APS5_FSR_MODE", ModesUpscaling::Nombre);
	}
    const int active = selected_native ? 3 : selected_fsr ? 1 : dlss ? 2 : 0;
    if (previous != active) {
        std::fprintf(stderr, "[upscaler] selection=%s dual=%d\n", active == 1 ? "FSR" : active == 2 ? "DLSS" : active == 3 ? "native" : "none", int(both));
        previous = active;
    }
}
bool UseFsr() { return selected_fsr; }
namespace {

class DlssFeature final: public Feature {
public:
	explicit DlssFeature(Dlss::Feature* feature): m_feature(feature) {}
	~DlssFeature() override { Dlss::ReleaseFeature(m_feature); }

	bool Evaluate(vk::CommandBuffer command, const Pssr::Request& request, Dlss::Inputs& inputs,
	              bool reset) override {
		return Dlss::Evaluate(command, m_feature, request, inputs, reset);
	}

private:
	Dlss::Feature* m_feature;
};

class FsrFeature final: public Feature {
public:
	explicit FsrFeature(Fsr::Context* context): m_context(context) {}
	~FsrFeature() override { Fsr::ReleaseContext(m_context); }

	bool Evaluate(vk::CommandBuffer command, const Pssr::Request& request, Dlss::Inputs& inputs,
	              bool reset) override {
		return Fsr::Evaluate(command, m_context, request, inputs, reset);
	}

private:
	Fsr::Context* m_context;
};

}

bool Enabled() {
	return StreamlineEnabled() || Dlss::Capabilities() != nullptr || Fsr::Enabled();
}

std::optional<Dlss::Creation> Choose(const Pssr::Request& request, const Dlss::Inputs& inputs) {
	if (selected_native) return std::nullopt;
	if (UseFsr()) {
		auto creation = Fsr::Choose(request, inputs);
		if (creation) {
			creation->use_fsr        = true;
			creation->requested_mode = selected_mode;
			// [modes] la taille demandee est publiee pour le menu, qui la fait appliquer comme pour le DLSS
			const int  mode   = selected_mode - kFsrBase;
			const auto target = ModesUpscaling::SeizeNeuf(inputs.output.width, inputs.output.height) ? ModesUpscaling::HauteurFsr(mode, inputs.output.height) : 0u;
			char       text[32] {};
			if (mode != 0 && ModesUpscaling::HauteurPermise(target) && target != request.height) std::snprintf(text, sizeof(text), "%d/%u", mode, target);
			SetEnvironmentVariableA("APS5_FSR_PENDING", text[0] != 0 ? text : nullptr);
			const char active[2] {static_cast<char>('0' + (mode != 0 && target == request.height ? mode : 0)), 0};
			SetEnvironmentVariableA("APS5_FSR_ACTIVE", active);
		}
		return creation;
	}
	if (StreamlineEnabled()) {
		auto creation = ChooseStreamline(request, inputs);
		if (!creation) DlssFailed();
		return creation;
	}
	auto* caps = Dlss::Capabilities();
	auto creation = caps ? Dlss::Choose(*caps, request, inputs) : std::nullopt;
    if (!creation && caps) DlssFailed();
    return creation;
}

std::unique_ptr<Feature> Create(vk::CommandBuffer command, const Dlss::Creation& creation) {
	if (creation.use_fsr) {
		auto* context = Fsr::CreateContext(creation);
		return context != nullptr ? std::make_unique<FsrFeature>(context) : nullptr;
	}
	if (StreamlineEnabled()) return CreateStreamline(creation);
	auto* feature = Dlss::CreateFeature(command, creation);
	return feature != nullptr ? std::make_unique<DlssFeature>(feature) : nullptr;
}

}
