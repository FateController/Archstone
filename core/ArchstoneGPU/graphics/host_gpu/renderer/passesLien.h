#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PASSESLIEN_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PASSESLIEN_H_
// [passes] Claude 23/12 : enregistre l'ordre exact des operations de quelques images (dessins, calculs, rappels), leurs etats de profondeur,
// et les images et tampons lus ou ecrits. Lecture seule, eteint par defaut ; passes=N enregistre N images puis ecrit un fichier.
// [prepasse] prepasse=1 : saute les dessins en profondeur seule du decor (sauf ceux dont le programme de pixels peut trouer) ; 2 : tous.
// C'est une MESURE DE PLAFOND, l'image est fausse. Fil d'execution seulement.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace Libs::Graphics::Passes {
struct Fiche {
	uint64_t z = 0, htile = 0, couleurs[8] {}, vs = 0, ps = 0, cs = 0, index = 0, args = 0;   // 15
	uint64_t images[32] {};         // bit 63 : ecriture ; bit 62 : cible du dessin
	uint64_t tampons[16][2] {};     // adresse (bit 63 : ecriture), taille
	uint64_t memo_adresse[4] {};
	uint32_t image = 0, seq = 0, duree_ns = 0, masque = 0, masque_ps = 0, nindex = 0, ninst = 0, premier_index = 0;
	int32_t  base_vertex = 0;
	uint32_t premiere_instance = 0, enregs = 0, largeur = 0, hauteur = 0, groupes[3] {};   // 16
	uint32_t enreg[16][5] {};
	uint32_t sgpr_vs[32] {}, sgpr_ps[32] {};
	uint8_t  memo[4][256] {};
	float    vue[6] {};
	uint8_t  genre = 0, file = 0, z_actif = 0, z_ecrit = 0, z_fonc = 0, z_vue_lecture = 0, stencil = 0, efface = 0;
	uint8_t  troue = 0, z_export = 0, z_ordre = 0, faces = 0, decale = 0, melange = 0, nimages = 0, ntampons = 0;
	uint8_t  saute = 0, attente = 0, sync = 0, z_format = 0, tranche = 0, a2m = 0, bornes = 0, reste = 0;
};
inline Fiche*           g_fiche = nullptr;   // operation en cours d'enregistrement
inline std::thread::id  g_fil;               // le fil d'execution
inline std::atomic<int> g_prepasse {0};

inline bool Actif() noexcept { return g_fiche != nullptr; }
inline void Image(uint64_t adresse, bool ecriture, bool cible = false) noexcept {
	auto* f = g_fiche;
	if (f == nullptr || adresse == 0) return;
	const uint64_t marque = uint64_t {ecriture} << 63u | uint64_t {cible} << 62u;
	for (uint32_t i = 0; i < f->nimages; ++i)
		if ((f->images[i] & 0x3fffffffffffffffull) == adresse) { f->images[i] |= marque; return; }
	if (f->nimages < 32) f->images[f->nimages++] = adresse | marque;
	else f->reste = 1;
}
inline void Tampon(uint64_t adresse, uint64_t taille, bool ecriture) noexcept {
	auto* f = g_fiche;
	if (f == nullptr || adresse == 0) return;
	for (uint32_t i = 0; i < f->ntampons; ++i)
		if ((f->tampons[i][0] & 0x7fffffffffffffffull) == adresse && f->tampons[i][1] == taille) { f->tampons[i][0] |= uint64_t {ecriture} << 63u; return; }
	if (f->ntampons < 16) {
		f->tampons[f->ntampons][0]   = adresse | uint64_t {ecriture} << 63u;
		f->tampons[f->ntampons++][1] = taille;
	} else f->reste = 1;
}
}   // namespace Libs::Graphics::Passes
#endif
