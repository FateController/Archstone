#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_FRAMEGEN_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_FRAMEGEN_H_
// [gen-images] Generation d'images FSR 3 (FidelityFX SDK 1.1.4, MIT) : une image entre deux images du jeu.
// Entrees du jeu : profondeur et vecteurs de mouvement lus par son anticrenelage temporel (TAA), comme ArchGPU (GPL-2).
// APS5_FRAMEGEN=1 ou fg=1 en direct. 0/absent = inerte.

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <chrono>
#include <cstdint>

namespace Libs::Graphics {
class CommandBuffer;
class RenderContext;
}

namespace Libs::Graphics::ImageGen {

struct Inputs {
	VulkanImage depth, motion;
	bool        valid = false;
};

[[nodiscard]] bool Enabled() noexcept;
void               Set(int value) noexcept;   // levier de test (fg=) : prioritaire sur le reglage du joueur
void               Poll() noexcept;            // fil d'affichage : reglage du joueur (F2, lanceur) lu dans APS5_FG_VOULU
[[nodiscard]] int  Mode() noexcept;            // 1 = complet ; mesures : 2 = copie des entrees seule, 3 = + calcul sans affichage

// Fil d'execution. Le TAA passe toujours par le chemin lent (liaisons connues) quand la generation est active.
[[nodiscard]] bool IsTaaAddress(uint64_t cs_address) noexcept;
[[nodiscard]] bool IsTaaHash(uint64_t shader_hash) noexcept;
void NoteTaaAddress(uint64_t cs_address) noexcept;   // retenue meme generation eteinte, pour pouvoir l'allumer en jeu
void OnReconstruction(RenderContext& context, ImageId depth, uint64_t depth_address, ImageId motion, uint64_t motion_address) noexcept;
void OnTaa(RenderContext& context, uint64_t cs_address, ImageId depth, uint64_t depth_address, ImageId motion, uint64_t motion_address) noexcept;
// Au flip : copie les entrees de cette image (verrou du rendu tenu).
void PrepareInputs(GraphicContext& graphics, RenderContext& context, CommandBuffer& command, Inputs& inputs);

// Fil d'affichage. color : en lecture de shader ; output : etat general. Faux : rien a montrer.
[[nodiscard]] bool Interpolate(GraphicContext& graphics, vk::CommandBuffer command, const VulkanImage& color,
                               const Inputs& inputs, const VulkanImage& output, int index = 1, int count = 1);
// [dlss-g] reglage 12 a 16 = DLSS x2 a x6. Rend le nombre d'images a fabriquer entre deux images du jeu.
[[nodiscard]] int  Count(GraphicContext& graphics);
[[nodiscard]] int  DlssMax(GraphicContext& graphics);   // 0 : carte ou fichier absent
[[nodiscard]] bool DlssInterpolate(GraphicContext& graphics, vk::CommandBuffer command, const VulkanImage& color, const Inputs& inputs,
                                   const VulkanImage& output, int index, int count);
void DlssReset() noexcept;
[[nodiscard]] bool Adaptative() noexcept;   // [gen-adapt] reglage 20 (DLSS, FSR sans carte RTX 40 / 50) ou 21 (FSR)
void WaitUntil(std::chrono::steady_clock::time_point when) noexcept;
void NoteShown(bool generated) noexcept;
void NoteBreak() noexcept;   // image sans entrees (menu, chargement) : l'historique repart de zero

}   // namespace Libs::Graphics::ImageGen

#endif
