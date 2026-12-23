#pragma once
// [reglages] Reglages internes du JEU changes en direct, pour mesurer ce que chacun coute (Claude, 21/12, accord Fate 20h13).
// Champ reglages=10d:0,929:0 (decalage hexadecimal : valeur) du fichier APS5_ACB_LIVE ; reglages=- remet tout a l'origine.
// Champ absent = rien n'est touche. Liste blanche : seulement des octets 0/1 relus dans le code du jeu. Memes refus que [triangles].
#include "trianglesLien.h"

#include <cstdlib>

namespace RegLien {

struct Reglage { uint32_t ou; const char* nom; int origine; };   // origine : -1 = jamais touche
inline Reglage g_liste[] = {
	{0x10d, "r_enableAmbientShadowingOcclusionCull", -1}, {0x7b8, "GIEnableAsync", -1}, {0x7ec, "GIEnableUpdates", -1},
	{0x85c, "r_windSimEnable", -1}, {0x929, "r_waterEnableSim", -1}, {0x8b8, "particleEnableAsyncCompute", -1},
	{0x96d, "r_tessellationEnableTriangleOcclusion", -1}, {0x96e, "r_tessellationEnableBackfaceCulling", -1},
	{0x9f6, "r_enableVirtualGeometryOcclusion", -1}, {0xc45, "r_EnableTwoPassSkirtRendering", -1},
	{0xca0, "enableAsyncCompute", -1}, {0xcf2, "r_collisionEnableGpuBroadphase", -1},
};

inline void Regler(const char* texte, uint8_t* image) {
	const char* raison = "";
	uint8_t*    tri    = TriLien::Trouver(image, &raison);   // memes controles : programme, code, objet des reglages
	if (tri == nullptr) { std::fprintf(stderr, "[reglages] REFUS %s\n", raison); return; }
	uint8_t* base = tri - TriLien::kOption;
	int      voulu[std::size(g_liste)];
	for (auto& v: voulu) { v = -1; }
	for (const char* t = texte; *t != 0 && *t != '\n' && *t != '\r' && *t != '-';) {
		char*      fin = nullptr;
		const auto ou  = std::strtoul(t, &fin, 16);
		if (fin == t || *fin != ':' || (fin[1] != '0' && fin[1] != '1')) { std::fprintf(stderr, "[reglages] REFUS texte illisible\n"); return; }
		size_t k = 0;
		while (k < std::size(g_liste) && g_liste[k].ou != ou) { k++; }
		if (k == std::size(g_liste)) { std::fprintf(stderr, "[reglages] REFUS %lx hors liste\n", ou); return; }
		voulu[k] = fin[1] - '0';
		t        = fin + 2;
		if (*t == ',') { t++; }
	}
	for (size_t k = 0; k < std::size(g_liste); k++) {
		auto&                    r = g_liste[k];
		std::atomic_ref<uint8_t> o(base[r.ou]);
		const int                avant = o.load();
		if (voulu[k] < 0) {
			if (r.origine >= 0 && avant != r.origine) { o.store(static_cast<uint8_t>(r.origine)); std::fprintf(stderr, "[reglages] %s remis a %d\n", r.nom, r.origine); }
			continue;
		}
		if (avant > 1) { std::fprintf(stderr, "[reglages] REFUS %s valeur inattendue %d\n", r.nom, avant); continue; }
		if (r.origine < 0) { r.origine = avant; }
		if (avant != voulu[k]) { o.store(static_cast<uint8_t>(voulu[k])); }
		std::fprintf(stderr, "[reglages] %s=%d (avant %d, origine %d)\n", r.nom, voulu[k], avant, r.origine);
	}
}
#ifdef _WIN32
inline void Regler(const char* texte) { Regler(texte, reinterpret_cast<uint8_t*>(::GetModuleHandleW(nullptr))); }
#endif

}   // namespace RegLien
