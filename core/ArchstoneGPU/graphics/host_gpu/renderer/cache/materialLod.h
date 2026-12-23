#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include "../../../../../ModesUpscaling.hpp"

namespace Libs::Graphics {
// Only confirmed 3D sizes. Window size and requested menu values are not inputs.
class MaterialLod {
public:
    MaterialLod(uint32_t initial, const char* override_text) : fixed(override_text && *override_text) {
        if (fixed) {
            bias = std::clamp(std::strtof(override_text, nullptr), -4.0f, 4.0f);
        } else {
            Set(initial);
        }
    }
    bool Observe(uint32_t w, uint32_t h) {
        // [modes] toute taille 16:9 que le menu peut poser, avec sa largeur arrondie (avant : 7 tailles, donc textures trop
        // floues en Qualite 960 et Equilibre 835).
        if (fixed || !ModesUpscaling::HauteurPermise(h) || w != ((h * 16u / 9u + 4u) / 8u) * 8u) return false;
        return Set(h);
    }
    float Sortie() const { return static_cast<float>(sortie); }   // [sortie-direct] celle qui entre dans Key()
    bool SetChoice(uint32_t value) {
        if (value > 9 || choice == value) return false;
        choice = value;
        return true;
    }
    bool SetQuality(uint32_t value) {
        if (value > 2 || quality == value) return false;
        quality = value;
        return true;
    }
    float MinLod(float low, float high) const {
        return quality && low < high ? std::min(low + float(quality), high) : low;
    }
    uint32_t Key() const { return key | (choice << 12u) | (quality << 21u) | ((sortie / 20u) << 24u); }
    // [double-finesse] (Claude 22/12) Lancement DLSS / FSR : le jeu regle deja la finesse de ses textures (VA 0x9e4970 : log2(3D / sortie) - 0,5)
    // et le port ajoutait la sienne en plus. De plus il croit sortir en 2160 alors que la sortie est en 1440. En Performance :
    // -3,1 au lieu de -1,5, d'ou un scintillement au sol. On garde le reglage du jeu, ramene a la vraie sortie.
    float Total(float jeu, bool pro, float sortie) const {
        if (!pro) return jeu + Bias();
        return (jeu < -0.4f ? std::min(jeu + std::log2(2160.0f / sortie), 0.0f) + Cran() : jeu);   // [finesse-2212] surfaces 3D seulement
    }
    float Bias() const {
        return std::clamp(bias + Cran(), -4.0f, 4.0f);
    }
    // [finesse-2212] (Fate, 22/12 14h27) Les anciens crans (jusqu'a -1) depassaient le conseil de NVIDIA et AMD, log2(3D / sortie) - 1 : scintillement.
    // Le jeu demande deja log2(3D / sortie) - 0,5 : « Tres nette » s'arrete donc a -0,5 de plus, pile au conseil. 9 (ancien « desactive ») = Auto.
    float Cran() const {
        constexpr float crans[10] {0.0f, -0.5f, -0.25f, -0.25f, -0.25f, 0.25f, 0.25f, 0.25f, 0.5f, 0.0f};
        return crans[choice <= 9 ? choice : 0];
    }
private:
    uint32_t Base() const { return std::min(sortie, 1440u); }   // [sortie] une sortie plus petite que 1440p garde la finesse de sa taille
    bool Set(uint32_t height) {
        const uint32_t avant = std::exchange(sortie, ModesUpscaling::Sortie());
        const uint32_t next = height && height < Base() ? height : 0;
        if (key == next && avant == sortie) return false;
        key = next;
        bias = key ? static_cast<float>(std::log2(double(key) / double(Base()))) : 0.0f;
        return true;
    }
    uint32_t choice = 0, quality = 0;
    uint32_t sortie = ModesUpscaling::Sortie();
    bool fixed;
    uint32_t key = 0;
    float bias = 0.0f;
};
}
