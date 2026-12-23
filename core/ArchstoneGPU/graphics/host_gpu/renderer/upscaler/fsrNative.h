#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_FSRNATIVE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_FSRNATIVE_H_
// [fsr-upscaling] FSR 3.1 Upscaling compile dans le moteur (FidelityFX SDK 1.1.4, MIT) : aucun fichier externe.
// Le mode PS5 Pro du jeu fournit couleur, profondeur, mouvement, exposition et decalage (Pssr::Request).

#include "graphics/host_gpu/renderer/upscaler/dlss.h"

namespace Libs::Graphics::FsrNative {

struct Context;

[[nodiscard]] Context* Create(const GraphicContext& graphics, const Dlss::Creation& creation);
[[nodiscard]] bool     Evaluate(vk::CommandBuffer command, Context* context, const Pssr::Request& request, const Dlss::Inputs& inputs, bool reset);
void                   Release(Context* context);

} // namespace Libs::Graphics::FsrNative

#endif
