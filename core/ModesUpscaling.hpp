#pragma once
// [modes] Modes de reconstruction, communs au moteur et au menu (Claude, 21/12, accord Fate 21h53).
// Le numero est celui de sl-mode.txt / APS5_SL_MODE et fsr-mode.txt / APS5_FSR_MODE : 0 a 4 existaient deja.
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
#endif

namespace ModesUpscaling {
enum : int { Auto = 0, Natif, Qualite, Equilibre, Performance, UltraPerformance, UltraQualite, Nombre };
inline constexpr int kOrdre[Nombre] = {Auto, UltraPerformance, Performance, Equilibre, Qualite, UltraQualite, Natif};   // ordre du menu : vers la droite, toujours plus net (Fate, 22/12 13h31)
inline constexpr uint32_t kHauteurMin = 160, kHauteurMax = 2160;   // [sortie] Ultra performance vers 480p = 160

inline constexpr int Suivant(int mode, int pas) {
	int i = 0;
	for (int k = 0; k < Nombre; k++) if (kOrdre[k] == mode) i = k;
	return kOrdre[(((i + pas) % Nombre) + Nombre) % Nombre];
}
inline constexpr uint32_t Largeur(uint32_t h) { return ((h * 16u / 9u + 4u) / 8u) * 8u; }   // meme calcul que RenderSizeAtLoad.cpp
// [sortie] (Claude 22/12, demande de Fate 11h50) taille de l'image finale, choisie au lancement : 480 a 2160, en 16:9. Defaut 4K (celle du jeu).
// [sortie-direct] (Fate, 22/12 22h06 « comme tous les jeux ») relue a chaque appel : elle change en pleine partie (RenderSizeAtLoad.cpp).
inline uint32_t Sortie() {
#ifdef _WIN32
	char       v[16] {};
	const auto n = GetEnvironmentVariableA("ARCHSTONE_PRO_OUTPUT", v, sizeof(v));
	const auto h = n == 0 || n >= sizeof(v) ? 0ul : std::strtoul(v, nullptr, 10);
#else
	const char* v = std::getenv("ARCHSTONE_PRO_OUTPUT");
	const auto  h = v == nullptr ? 0ul : std::strtoul(v, nullptr, 10);
#endif
	return h >= 480 && h <= 2160 && h % 2 == 0 ? static_cast<uint32_t>(h) : 2160u;
}
// une sortie comme 1368x768 n'est pas exactement 16:9 (largeur arrondie a 8)
inline constexpr bool SeizeNeuf(uint64_t w, uint64_t h) { return w * 9 == h * 16 || (h != 0 && w == Largeur(static_cast<uint32_t>(h))); }
// Hauteur 3D visee par FSR pour une sortie donnee ; rapports d'AMD, plus 1,3 pour Ultra qualite. 0 : pas de demande.
inline constexpr uint32_t HauteurFsr(int mode, uint32_t sortie) {
	const uint32_t r = mode == Natif ? 10 : mode == UltraQualite ? 13 : mode == Qualite ? 15 : mode == Equilibre ? 17 : mode == Performance ? 20 : mode == UltraPerformance ? 30 : 0;
	return r == 0 ? 0 : (sortie * 10u + r / 2u) / r;
}
// NVIDIA ne fournit pas « Ultra qualite » : c'est le mode Qualite avec une image d'entree plus grande (1/1,3), permise par sa plage.
inline constexpr uint32_t HauteurUltraQualite(uint32_t sortie) { return HauteurFsr(UltraQualite, sortie); }
inline constexpr bool HauteurPermise(uint32_t h) { return h >= kHauteurMin && h <= kHauteurMax; }
// Modeles DLSS du menu : 0 recommande par NVIDIA selon le mode, sinon K, L ou M.
enum : int { Recommande = 0, K, L, M, NombreModeles };
}   // namespace ModesUpscaling
