#pragma once
// [decal] Raccord entre decalquesCpu.h et le moteur (Claude, 21/12, accord Fate 21h21). Inclus par graphicsRun.cpp seulement.
// Champ decal=N du fichier APS5_ACB_LIVE. 0 ou absent : inerte. 1 : calcule et compare au resultat de la carte, ne change rien.
// 3 : comme 2, et les pages partagees au debut et a la fin du tampon des transparences sont rendues aussi : le jeu lisait un
//     mot range juste a cote et attendait la carte pour rien (DSRemake+0xaeabc4, 2,3 ms/img en rotation).
// 2 : la carte fait toujours son calcul (il ecrit aussi la transparence des decalques), mais le jeu recoit le masque du
// processeur et n'attend plus. Demande vis=2 (pyramide d'obstacles). Le moindre doute = chemin d'origine pour ce masque.
#include "decalquesCpu.h"
#include "visibiliteLien.h"

namespace Libs::Graphics::Decal {

using namespace ::Decal;
enum class Suite : int { Rien = 0, Rendre, Inutile };

inline std::atomic<int> g_mode {0};
inline std::atomic<u32> g_reprises {0};   // passages de 0 a actif
inline void Regler(int n) {
	if (n < 0 || n > 3) n = 0;
	const int avant = g_mode.load();
	if (avant == 0 && n != 0) g_reprises.fetch_add(1);
	if (g_mode.exchange(n) != n) { std::fprintf(stderr, "[decal] mode=%d\n", n); std::fflush(stderr); }
}
inline bool Actif() { return g_mode.load(std::memory_order_relaxed) != 0; }

// Tout ce qui suit n'est touche que par le fil d'execution.
struct Etat {
	Suiveur             s;
	Masque              courant;
	std::vector<Masque> a_juger;
	u64                 numero = 0, t0 = 0;
	int                 mode = 0, exemples = 0;
	u32                 reprise = 0;
	struct { u64 images = 0, masques = 0, vides = 0, rendus = 0, voisins = 0, en_vol = 0, us = 0, compares = 0, exacts = 0, non_lus = 0, manquants = 0, en_trop = 0, testes = 0, relief = 0, visibles = 0, bords = 0, bords_voisins = 0, bords_vol = 0, alpha = 0, alpha_faux = 0, alpha_un = 0, alpha_non_lus = 0, relus = 0, autres = 0; } b;
	std::vector<std::pair<u64, u32>> listes;   // tampons deja annonces
	u32                              tour = 0;
	std::map<std::string, u64> refus;
};
inline Etat& E() { static Etat* e = new Etat; return *e; }

inline void Bilan(Etat& e) {
	const auto n = std::max<u64>(e.b.masques, 1);
	std::fprintf(stderr, "[decal] mode=%d images=%llu masques=%llu vides=%llu | calcul %.1f us/masque, champ %llu relief %llu visibles %llu | rendus au jeu %llu, voisin %llu, en vol %llu", e.mode,
	             (unsigned long long)e.b.images, (unsigned long long)e.b.masques, (unsigned long long)e.b.vides, static_cast<double>(e.b.us) / static_cast<double>(n), (unsigned long long)(e.b.testes / n),
	             (unsigned long long)(e.b.relief / n), (unsigned long long)(e.b.visibles / n), (unsigned long long)e.b.rendus, (unsigned long long)e.b.voisins, (unsigned long long)e.b.en_vol);
	if (e.b.compares != 0 || e.b.non_lus != 0) {
		std::fprintf(stderr, " | compares %llu exacts %llu non lus %llu, decalques manquants %llu en trop %llu", (unsigned long long)e.b.compares, (unsigned long long)e.b.exacts, (unsigned long long)e.b.non_lus,
		             (unsigned long long)e.b.manquants, (unsigned long long)e.b.en_trop);
	}
	if (e.mode == 3) std::fprintf(stderr, " | bords rendus %llu, voisin %llu, en vol %llu", (unsigned long long)e.b.bords, (unsigned long long)e.b.bords_voisins, (unsigned long long)e.b.bords_vol);
	if (e.b.alpha + e.b.alpha_non_lus != 0) {
		std::fprintf(stderr, " | transparences comparees %llu, a 1 pres %llu, fausses %llu, non lues %llu ; tampons relus %llu, autres octets changes %llu", (unsigned long long)e.b.alpha, (unsigned long long)e.b.alpha_un, (unsigned long long)e.b.alpha_faux,
		             (unsigned long long)e.b.alpha_non_lus, (unsigned long long)e.b.relus, (unsigned long long)e.b.autres);
	}
	for (const auto& [r, c]: e.refus) std::fprintf(stderr, " | refus %llu x %s", (unsigned long long)c, r.c_str());
	std::fputc('\n', stderr);
	std::fflush(stderr);
	e.b = {};
	e.refus.clear();
	e.t0 = Us();
}

// Les masques de l'image precedente : le jeu les a relus, la copie du processeur est donc celle de la carte.
inline void Juger(Etat& e, RenderContext& r) {
	const bool forcer = (++e.tour % 30u) == 0;   // relire la carte coute une attente : une image sur trente, en comparaison seulement
	for (const auto& m: e.a_juger) {
		if (m.fiches != 0 && !m.alpha.empty()) {
			if (forcer) {   // au passage : la carte ne change-t-elle vraiment que l'octet 0 du mot +108 ?
				const u64       l = kFiche * m.n_fiches;
				const u8*       b = static_cast<const u8*>(LibKernel::Memory::FindBackingPointer(m.fiches, l));
				std::vector<u8> avant;
				if (b != nullptr) avant.assign(b, b + l);
				r.GetBufferCache().ReadMemory(m.fiches, l, false, false);
				for (u64 i = 0; b != nullptr && i < l; i++) if (i % kFiche != kAlpha && b[i] != avant[i]) e.b.autres++;
				e.b.relus++;
			}
			for (const auto& [i, y]: m.alpha) {
				const u64 a = m.fiches + kFiche * i + kAlpha;
				const u8* p = r.GetBufferCache().HasGpuOwnedBytes(a, 4) ? nullptr : static_cast<const u8*>(LibKernel::Memory::FindBackingPointer(a, 4));
				if (p == nullptr) { e.b.alpha_non_lus++; continue; }
				const int d = std::abs(static_cast<int>(p[0]) - static_cast<int>(y));
				e.b.alpha++;
				e.b.alpha_un += d == 1 ? 1 : 0;
				e.b.alpha_faux += d > 1 ? 1 : 0;
				if (d != 0 && e.exemples < 12) { e.exemples++; std::fprintf(stderr, "[decal-ecart] transparence %llx decalque %u : carte %u processeur %u base %u\n", (unsigned long long)m.fiches, i, p[0], y, p[2]); }
			}
		}
		const u64 n = m.v.size() * 4u;
		const u8* p = r.GetBufferCache().HasGpuOwnedBytes(m.a, n) ? nullptr : static_cast<const u8*>(LibKernel::Memory::FindBackingPointer(m.a, n));
		if (p == nullptr) { e.b.non_lus++; continue; }
		u64 manque = 0, trop = 0;
		for (size_t i = 0; i < m.v.size(); i++) {
			u32 w;
			std::memcpy(&w, p + 4 * i, 4);
			manque += static_cast<u64>(__builtin_popcount(w & ~m.v[i]));
			trop += static_cast<u64>(__builtin_popcount(m.v[i] & ~w));
			if (w != m.v[i] && e.exemples < 12) {
				e.exemples++;
				std::fprintf(stderr, "[decal-ecart] %llx mot %zu : carte %08x processeur %08x\n", (unsigned long long)m.a, i, w, m.v[i]);
			}
		}
		e.b.compares++;
		e.b.exacts += manque + trop == 0 ? 1 : 0;
		e.b.manquants += manque;
		e.b.en_trop += trop;
	}
	e.a_juger.clear();
}

inline Suite Avant(RenderContext& r, u64 cs, const u32* ud, u32 gx, u32 gy, u32 gz) {
	auto& e = E();
	if (e.s.acces.direct == nullptr) {
		static RenderContext* rendu = &r;
		e.s.acces.direct            = [](u64 a, u64 n) { return static_cast<const u8*>(LibKernel::Memory::FindBackingPointer(a, n)); };
		e.s.acces.carte             = [](u64 a, u64 n) { return rendu->GetBufferCache().HasGpuOwnedBytes(a, n); };
	}
	if (const u32 n = g_reprises.load(std::memory_order_relaxed); n != e.reprise) { e.reprise = n; e.s.Oublier(); }
	const Genre g = e.s.Reconnaitre(cs);
	if (g == Genre::Rien) return Suite::Rien;
	if (g == Genre::Copie) { e.s.Copier(ud); return Suite::Rien; }
	const int mode = g_mode.load(std::memory_order_relaxed);
	if (mode != e.mode) {
		if (e.b.masques != 0) Bilan(e);
		e.mode = mode;
		e.a_juger.clear();
		e.t0 = Us();
	}
	if (gy != 1 || gz != 1) return Suite::Rien;
	if (gx == 0) {   // aucun decalque : le calcul ne fait rien, mais le moteur noterait 4 octets ecrits a cote du masque
		e.b.vides++;
		return mode >= 2 ? Suite::Inutile : Suite::Rien;
	}
	const u64 t0 = Us();
	const auto& t = VisLien::g_courant;
	const Calc::Pyramide* pyr = nullptr;
	if (t != nullptr && t->mode == 2 && t->etat.load(std::memory_order_acquire) == 1 && t->fini.load(std::memory_order_acquire) && t->numero == VisLien::g_dernier.load(std::memory_order_acquire)) {
		pyr = static_cast<const Calc::Pyramide*>(t->pyramide);
		if (t->numero != e.numero) {   // premier masque d'une nouvelle image
			e.numero = t->numero;
			e.b.images++;
			Juger(e, r);
			if (Us() - e.t0 > 5000000) Bilan(e);
		}
	}
	e.courant = e.s.Calculer(ud, gx, pyr, t != nullptr ? t->adr_pyramide : 0);
	e.b.masques++;
	e.b.us += Us() - t0;
	if (e.courant.refus != nullptr) { e.refus[e.courant.refus]++; return Suite::Rien; }
	e.b.testes += e.courant.champ; e.b.relief += e.courant.relief; e.b.visibles += e.courant.visibles;
	if (e.courant.fiches != 0 && e.listes.size() < 16 && std::find(e.listes.begin(), e.listes.end(), std::pair {e.courant.fiches, e.courant.n_fiches}) == e.listes.end()) {
		e.listes.emplace_back(e.courant.fiches, e.courant.n_fiches);
		std::fprintf(stderr, "[decal] liste %llx a %llx, %u decalques\n", (unsigned long long)e.courant.fiches, (unsigned long long)(e.courant.fiches + kFiche * e.courant.n_fiches), e.courant.n_fiches);
	}
	if (mode == 1) { if (e.a_juger.size() < 8) e.a_juger.push_back(std::move(e.courant)); return Suite::Rien; }
	return Suite::Rendre;
}

// Juste apres l'enregistrement du calcul de la carte : meme resultat, donne tout de suite au jeu.
inline void Apres(RenderContext& r) {
	auto&     e = E();
	const u64 n = e.courant.v.size() * 4u;
	if (!LibKernel::Memory::TryWriteBacking(e.courant.a, e.courant.v.data(), n)) { e.refus["ecriture"]++; return; }
	switch (r.GetBufferCache().RendreAuProcesseur(e.courant.a, n)) {
		case 0: e.b.rendus++; break;
		case 1: e.b.voisins++; break;
		default: e.b.en_vol++; break;
	}
	if (e.mode != 3 || e.courant.fiches == 0) return;
	// Seules la premiere et la derniere page du tampon sont partagees avec d'autres donnees ; le milieu reste a la carte.
	constexpr u64 kPage = 4096;
	const u64     a = e.courant.fiches, z = a + kFiche * e.courant.n_fiches, p0 = a & ~(kPage - 1), p1 = (z - 1) & ~(kPage - 1);
	for (const u64 p: {p0, p1}) {
		if (p >= a && p + kPage <= z) continue;   // page entierement au tampon
		const u64 d = std::max(p, a), f = std::min(p + kPage, z);
		bool      bon = true;
		for (const auto& [i, y]: e.courant.alpha) {
			const u64 w = a + kFiche * i + kAlpha;
			if (w >= d && w < f && !LibKernel::Memory::TryWriteBacking(w, &y, 1)) bon = false;
		}
		if (!bon) { e.refus["ecriture transparence"]++; continue; }
		switch (r.GetBufferCache().RendreAuProcesseur(d, f - d)) {
			case 0: e.b.bords++; break;
			case 1: e.b.bords_voisins++; break;
			default: e.b.bords_vol++; break;
		}
		if (p0 == p1) break;
	}
}

}   // namespace Libs::Graphics::Decal
