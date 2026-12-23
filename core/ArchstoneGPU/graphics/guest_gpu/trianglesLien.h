#pragma once
// [triangles] Reglage doIndexBufferCulling du JEU, bascule en direct (Claude, 21/12, accord Fate 19h32).
// triangles=1 : comme d'origine (la carte trie les triangles un par un, shader 2489ba100) ; triangles=0 : tri coupe.
// Champ absent du fichier APS5_ACB_LIVE = rien n'est touche. Le jeu recopie ses reglages globaux (0x2f13b40) a chaque image,
// et lit celui-ci une seule fois par vue (0xa0d6ff) : un seul octet a changer. Refus si le programme n'est pas celui attendu.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

namespace TriLien {

constexpr uint64_t kReglages = 0x2f13b40, kPointeur = 0x26d22f0, kLecture = 0xa0d6ff, kOption = 0xcaa;
constexpr uint32_t kTaille   = 0x3b72000;   // SizeOfImage de DSRemake.exe
constexpr uint8_t  kCode[7]  = {0x80, 0xb9, 0xaa, 0x0c, 0x00, 0x00, 0x01};   // cmp byte ptr [rcx+0xcaa], 1

// image = debut du programme en memoire. Rend l'octet du reglage, ou nullptr avec la raison.
inline uint8_t* Trouver(uint8_t* image, const char** raison) {
	uint32_t pe = 0, taille = 0;
	if (image == nullptr || image[0] != 'M' || image[1] != 'Z') { *raison = "pas un programme"; return nullptr; }
	std::memcpy(&pe, image + 0x3c, 4);
	if (pe > 0x1000) { *raison = "entete inattendu"; return nullptr; }
	std::memcpy(&taille, image + pe + 24 + 56, 4);
	if (taille != kTaille) { *raison = "taille du programme differente"; return nullptr; }
	uint8_t* jeu = image + 0x10000;   // adresse 0 de l'eboot
	if (std::memcmp(jeu + kLecture, kCode, sizeof(kCode)) != 0) { *raison = "code du jeu different"; return nullptr; }
	uint64_t objet = 0;
	std::memcpy(&objet, jeu + kPointeur, 8);
	if (objet != reinterpret_cast<uint64_t>(jeu + kReglages)) { *raison = "reglages ailleurs"; return nullptr; }
	uint8_t* o = jeu + kReglages + kOption;
	if (*o > 1) { *raison = "valeur inattendue"; return nullptr; }
	return o;
}

inline void Regler(int n, uint8_t* image) {
	const char* raison = "";
	uint8_t*    o      = n == 0 || n == 1 ? Trouver(image, &raison) : (raison = "valeur demandee invalide", nullptr);
	if (o == nullptr) { std::fprintf(stderr, "[triangles] REFUS %s\n", raison); return; }
	const int avant = std::atomic_ref<uint8_t>(*o).exchange(static_cast<uint8_t>(n));
	std::fprintf(stderr, "[triangles] tri=%d (avant %d)\n", n, avant);
}
#ifdef _WIN32
inline void Regler(int n) { Regler(n, reinterpret_cast<uint8_t*>(::GetModuleHandleW(nullptr))); }
#endif

}   // namespace TriLien
