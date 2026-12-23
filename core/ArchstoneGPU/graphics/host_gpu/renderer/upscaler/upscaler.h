#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_UPSCALER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_UPSCALER_H_

#include "graphics/host_gpu/renderer/upscaler/dlss.h"

#include <memory>

namespace Libs::Graphics::Upscaler {
void PollSelection();
void PublishAvailability();   // [depart-taa] une fois par image affichee, meme quand le jeu utilise son TAA
void DlssFailed();
bool UseFsr();
// ARCHSTONE_HOT_SWITCH=1 : changement a chaud (DLSS/FSR/natif) sans redemarrer. Defaut : ancien comportement.
bool HotSwitch();
// Choix '2' (APS5_UPSCALER_CHOICE) : aucun traitement DLSS/FSR, passe lineaire (hot-switch seulement).
bool NativeRequested();
void FsrFailed();
bool StreamlineEnabled();
int RequestedMode();
int RequestedPreset();   // [modes]

class Feature {
public:
	virtual ~Feature()                                                    = default;
	[[nodiscard]] virtual bool Evaluate(vk::CommandBuffer command, const Pssr::Request& request,
	                                    Dlss::Inputs& inputs, bool reset) = 0;
};

std::optional<Dlss::Creation> ChooseStreamline(const Pssr::Request&, const Dlss::Inputs&);
std::unique_ptr<Feature> CreateStreamline(const Dlss::Creation&);
[[nodiscard]] bool                          Enabled();
[[nodiscard]] std::optional<Dlss::Creation> Choose(const Pssr::Request& request,
                                                   const Dlss::Inputs&  inputs);
[[nodiscard]] std::unique_ptr<Feature> Create(vk::CommandBuffer     command,
                                              const Dlss::Creation& creation);

}

#endif
