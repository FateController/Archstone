#pragma once
#include <algorithm>
#include <cstdint>

namespace Libs::Graphics {
// [textures] Filtrage anisotrope du menu F1 (ARCH_ANISO : 0 Jeu, 1 2x, 2 4x, 3 8x, 4 16x).
// Regle de Longshot 4.2.0 (vk_draw.cpp) : max(demande du jeu, reglage), seulement pour un filtre lineaire avec mips.
// Exclus : comparaison de profondeur (ombres), coordonnees non normalisees, filtres sans mips ou max_lod = 0
// (images plein ecran). Mode strict : seulement les filtres ou le jeu demande deja l'anisotrope.
struct MaterialAniso {
    static constexpr int kChoices = 5;
    static uint32_t LevelFromChoice(int choice) { return choice >= 1 && choice <= 4 ? 1u << choice : 0u; }
    static bool Eligible(bool linear_min, bool has_mips, float max_lod, bool depth_compare, bool unnormalized,
                         bool game_aniso, bool strict) {
        return linear_min && has_mips && max_lod > 0.0f && !depth_compare && !unnormalized && (game_aniso || !strict);
    }
    struct Result {
        bool  enable;
        float max;
    };
    // level 0 (Jeu) ou filtre exclu : exactement la demande du jeu, comme avant.
    static Result Choose(bool game_enable, float game_ratio, uint32_t level, bool eligible, float device_max) {
        if (level == 0 || !eligible) return {game_enable, game_ratio};
        const float wanted = std::max(game_enable ? game_ratio : 1.0f, static_cast<float>(level));
        return {true, std::clamp(wanted, 1.0f, std::max(1.0f, device_max))};
    }
};
}
