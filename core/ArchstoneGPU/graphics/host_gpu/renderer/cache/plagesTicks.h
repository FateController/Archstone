#pragma once
// [nuit] Plages d'adresses disjointes et triees, rangees par blocs contigus. Remplace std::map pour les suivis d'ecriture :
// ces listes gardent des dizaines de milliers de plages et sont lues plusieurs fois par dessin.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace Libs::Graphics {
class PlagesTicks {
public:
	static constexpr uint32_t Taille = 64;
	struct Bloc {
		uint32_t n = 0;
		uint64_t debut[Taille];
		uint64_t fin[Taille];
		uint64_t tick[Taille];
	};
	struct Ou {
		size_t   b = 0;
		uint32_t i = 0;
	};
	[[nodiscard]] bool Fini(Ou o) const { return o.b >= m_blocs.size(); }
	[[nodiscard]] uint64_t Debut(Ou o) const { return m_blocs[o.b]->debut[o.i]; }
	uint64_t&              Fin(Ou o) { return m_blocs[o.b]->fin[o.i]; }
	[[nodiscard]] uint64_t Fin(Ou o) const { return m_blocs[o.b]->fin[o.i]; }
	uint64_t&              Tick(Ou o) { return m_blocs[o.b]->tick[o.i]; }
	[[nodiscard]] uint64_t Tick(Ou o) const { return m_blocs[o.b]->tick[o.i]; }
	void Suivant(Ou& o) const {
		if (++o.i >= m_blocs[o.b]->n) { ++o.b; o.i = 0; }
	}
	// Premiere plage qui peut toucher begin : la derniere commencant a begin ou avant, sinon la premiere apres.
	[[nodiscard]] Ou Depart(uint64_t begin) const {
		const size_t k = static_cast<size_t>(std::upper_bound(m_premiers.begin(), m_premiers.end(), begin) - m_premiers.begin());
		if (k == 0) { return {0, 0}; }
		const auto& bloc = *m_blocs[k - 1];
		return {k - 1, static_cast<uint32_t>(std::upper_bound(bloc.debut, bloc.debut + bloc.n, begin) - bloc.debut) - 1};
	}
	[[nodiscard]] size_t Nombre() const { size_t n = 0; for (const auto& b: m_blocs) { n += b->n; } return n; }

	void Assign(uint64_t begin, uint64_t end, uint64_t tick) {
		if (m_blocs.empty()) { Inserer({0, 0}, begin, end, tick); return; }
		Ou o = Depart(begin);
		if (Debut(o) == begin && Fin(o) == end) { Tick(o) = tick; return; }
		if (Debut(o) < begin) {
			const uint64_t fin = Fin(o), vieux = Tick(o);
			if (fin > begin) {
				Fin(o) = begin;
				Suivant(o);
				if (fin > end) {   // la plage entouree se coupe en trois
					o = Inserer(o, end, fin, vieux);
					Inserer(o, begin, end, tick);
					return;
				}
			} else {
				Suivant(o);
			}
		}
		// o : premiere plage qui commence a begin ou apres. La premiere recouverte est reutilisee sur place.
		bool pose = false;
		while (!Fini(o) && Debut(o) < end) {
			const uint64_t fin = Fin(o), vieux = Tick(o);
			if (fin > end) {
				if (!pose) {
					Deplacer(o, end);
					Inserer(o, begin, end, tick);
					return;
				}
				Deplacer(o, end);
				return;
			}
			(void)vieux;
			if (!pose) {
				Deplacer(o, begin);
				Fin(o) = end; Tick(o) = tick;
				pose = true;
				Suivant(o);
			} else {
				o = Effacer(o);
			}
		}
		if (!pose) { Inserer(o, begin, end, tick); }
	}

private:
	void Deplacer(Ou o, uint64_t debut) {
		m_blocs[o.b]->debut[o.i] = debut;
		if (o.i == 0) { m_premiers[o.b] = debut; }
	}
	static void Copier(Bloc& d, uint32_t vers, const Bloc& s, uint32_t de, uint32_t n) {
		std::memmove(d.debut + vers, s.debut + de, n * 8ull);
		std::memmove(d.fin + vers, s.fin + de, n * 8ull);
		std::memmove(d.tick + vers, s.tick + de, n * 8ull);
	}
	Ou Inserer(Ou o, uint64_t begin, uint64_t end, uint64_t tick) {   // avant o ; rend la place prise
		if (m_blocs.empty()) {
			m_blocs.push_back(std::make_unique<Bloc>());
			m_premiers.push_back(begin);
			o = {0, 0};
		} else if (o.i == 0 && o.b > 0) {   // fin du bloc precedent
			--o.b;
			o.i = m_blocs[o.b]->n;
		}
		if (m_blocs[o.b]->n == Taille) {
			auto  neuf  = std::make_unique<Bloc>();
			auto& plein = *m_blocs[o.b];
			const uint32_t garde = o.i == Taille ? Taille - 4 : Taille / 2;
			neuf->n = Taille - garde;
			Copier(*neuf, 0, plein, garde, neuf->n);
			plein.n = garde;
			m_premiers.insert(m_premiers.begin() + static_cast<ptrdiff_t>(o.b) + 1, neuf->debut[0]);
			m_blocs.insert(m_blocs.begin() + static_cast<ptrdiff_t>(o.b) + 1, std::move(neuf));
			if (o.i > garde) { ++o.b; o.i -= garde; }
		}
		auto& bloc = *m_blocs[o.b];
		Copier(bloc, o.i + 1, bloc, o.i, bloc.n - o.i);
		++bloc.n;
		bloc.debut[o.i] = begin; bloc.fin[o.i] = end; bloc.tick[o.i] = tick;
		if (o.i == 0) { m_premiers[o.b] = begin; }
		return o;
	}
	Ou Effacer(Ou o) {   // rend la suivante
		auto& bloc = *m_blocs[o.b];
		--bloc.n;
		Copier(bloc, o.i, bloc, o.i + 1, bloc.n - o.i);
		if (bloc.n == 0) {
			m_blocs.erase(m_blocs.begin() + static_cast<ptrdiff_t>(o.b));
			m_premiers.erase(m_premiers.begin() + static_cast<ptrdiff_t>(o.b));
			return {o.b, 0};
		}
		if (o.i == 0) { m_premiers[o.b] = bloc.debut[0]; }
		if (o.i == bloc.n) { return {o.b + 1, 0}; }
		return o;
	}
	std::vector<uint64_t>              m_premiers;
	std::vector<std::unique_ptr<Bloc>> m_blocs;
};
}   // namespace Libs::Graphics
