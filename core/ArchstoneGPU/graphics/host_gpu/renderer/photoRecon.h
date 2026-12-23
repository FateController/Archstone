#pragma once
// [photo-recon] (Claude 22/12) Diagnostic : enregistre ce que recoit la reconstruction (couleur, vecteurs, profondeur) et l'ancienne
// sortie, pendant 6 images de suite, dans ARCHSTONE_PHOTO_DIR. Declenche par « photo=N » (acb-image.txt) quand N change. Eteint sans dossier.
#include <atomic>
namespace Libs::Graphics::PhotoRecon {
inline std::atomic<int> g_restantes {0};
inline std::atomic<int> g_numero {0};
inline std::atomic<int> g_ui {0};   // [ui-trace]
inline std::atomic<int> g_cumul {1};   // [cumul-menu]
inline void Regler(int n) { if (n != 0 && g_numero.exchange(n) != n) g_restantes.store(6); }
}
