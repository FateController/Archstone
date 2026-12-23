#pragma once
// [avant] (Claude 22/12) Positions de l'image precedente des maillages animes (personnage).
// Chaque piece animee n'a que DEUX tampons de sommets qui s'echangent a chaque image : celui de l'image N-1 sert de
// « position precedente » a l'image N (vecteurs de mouvement), puis le jeu le reecrit pour l'image N+1. Le port lit la memoire
// au moment d'executer : si le jeu a deja reecrit, le vecteur est faux. On garde donc une copie des positions de chaque image et
// on la donne comme position precedente a l'image suivante. Fil d'execution seulement.
// Levier « avant= » : 0 = comme avant, 1 = copie donnee a la carte, 2 = compter sans rien changer. Defaut ARCHSTONE_AVANT, sinon 0 : INUTILE
// pour le personnage, dont les positions sont ecrites par la carte (visite 3 du 22/12, aucune piece reconnue).
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
namespace Libs::Graphics::PositionsAvant {
inline std::atomic<int> g_mode {[] { const char* v = std::getenv("ARCHSTONE_AVANT"); return v != nullptr ? std::atoi(v) : 0; }()};
inline void Regler(int v) {
	if (g_mode.exchange(v) != v) { std::fprintf(stderr, "[avant] mode %d\n", v); std::fflush(stderr); }
}
struct Piece {
	std::vector<uint8_t> donnees;
	uint64_t             image    = 0;   // image dont ce sont les positions actuelles
	uint64_t             comparee = 0;
};
struct Compte { uint64_t images = 0, paires = 0, sans = 0, justes = 0, reecrites = 0; double mm = 0; };
struct Etat {
	std::mutex                             verrou;
	std::unordered_map<uint64_t, Piece>    pieces;
	uint64_t                               image = 1;
	Compte                                 c;
	// Positions actuelles « cur » (lues maintenant) ; rend les positions a donner pour « prev », ou nullptr = ne rien changer.
	const uint8_t* Paire(uint64_t cur, const uint8_t* cur_mem, uint64_t prev, const uint8_t* prev_mem, uint64_t taille, int mode) {
		auto& a = pieces[cur];
		if (a.image != image) {
			a.donnees.assign(cur_mem, cur_mem + taille);
			a.image = image;
		}
		c.paires++;
		const auto it = pieces.find(prev);
		if (it == pieces.end() || it->second.image + 1 != image || it->second.donnees.size() != taille) { c.sans++; return nullptr; }
		auto& b = it->second;
		if (b.comparee != image) {
			b.comparee = image;
			if (std::memcmp(b.donnees.data(), prev_mem, taille) == 0) { c.justes++; }
			else {
				c.reecrites++;
				float x[3], y[3]; double s = 0; uint64_t n = 0;
				for (uint64_t o = 0; o + 12 <= taille; o += 12 * 16) {
					std::memcpy(x, b.donnees.data() + o, 12); std::memcpy(y, prev_mem + o, 12);
					const double d = std::sqrt((x[0]-y[0])*(x[0]-y[0]) + (x[1]-y[1])*(x[1]-y[1]) + (x[2]-y[2])*(x[2]-y[2]));
					if (d < 10.0) { s += d; n++; }
				}
				if (n != 0) c.mm += 1000.0 * s / double(n);
			}
		}
		return mode == 1 ? b.donnees.data() : nullptr;
	}
	void ImageSuivante() {
		image++;
		if (image % 600 == 0) { std::erase_if(pieces, [this](const auto& p) { return p.second.image + 600 < image; }); }
		if (++c.images < 300) return;
		if (c.paires != 0) {
			std::fprintf(stderr, "[avant] mode=%d images=%llu dessins=%llu | pieces : justes %llu, reecrites trop tot %llu (ecart %.2f mm) | dessins sans copie %llu\n", g_mode.load(),
			             (unsigned long long)c.images, (unsigned long long)c.paires, (unsigned long long)c.justes, (unsigned long long)c.reecrites,
			             c.reecrites ? c.mm / double(c.reecrites) : 0.0, (unsigned long long)c.sans);
			std::fflush(stderr);
		}
		c = {};
	}
};
inline Etat g_etat;
inline void ImageSuivante() { std::lock_guard l(g_etat.verrou); g_etat.ImageSuivante(); }
constexpr uint64_t kTailleMax = 0x100000;
// Cache = BufferCache, Memoire(adresse, taille) = lecture directe. Rend le decalage dans le tampon de flux, ou UINT64_MAX.
template <class Cache, class Memoire, class Flux>
uint64_t Donner(Cache& cache, Memoire&& memoire, Flux& flux, uint64_t cur, uint64_t prev, uint64_t taille) {
	const int mode = g_mode.load(std::memory_order_relaxed);
	if (mode == 0 || cur == prev || cur == 0 || prev == 0 || taille < 12 || taille > kTailleMax) return UINT64_MAX;
	if (cache.IsRegionGpuModified(cur, taille) || cache.IsRegionGpuModified(prev, taille)) return UINT64_MAX;
	const auto* a = static_cast<const uint8_t*>(memoire(cur, taille));
	const auto* b = static_cast<const uint8_t*>(memoire(prev, taille));
	if (a == nullptr || b == nullptr) return UINT64_MAX;
	std::lock_guard l(g_etat.verrou);
	const uint8_t* bon = g_etat.Paire(cur, a, prev, b, taille, mode);
	if (bon == nullptr) return UINT64_MAX;
	auto [mapped, offset] = flux.Map(taille, 256, false);
	if (mapped == nullptr) return UINT64_MAX;
	std::memcpy(mapped, bon, taille);
	flux.Commit();
	return offset;
}
}
