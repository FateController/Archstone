// [denombre] Claude 23/12, comptage seul : combien de dessins et de petits calculs qui se suivent pourraient n'en faire qu'un.
// Rien n'est change au jeu ni a l'image. Fil Resolve uniquement. Eteint par defaut (denombre=1 ou ARCHSTONE_DENOMBRE=1).
#ifndef GRAPHICS_GUEST_GPU_DENOMBRE_H
#define GRAPHICS_GUEST_GPU_DENOMBRE_H

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace Denombre {
using Mots = std::array<uint32_t, 32>;
struct Dessin {
	bool        indirect = false, special = false;   // special : hors du chemin des tables, jamais fusionne
	uint32_t    commandes = 1;
	uint64_t    index = 0;          // tampon d'index (indirect) ou adresse des index (direct)
	uint32_t    index_type = 0;
	uint64_t    programme = 0;      // empreinte des registres de shaders hors donnees
	uint64_t    contexte_id = 0, config_id = 0;
	const void* contexte = nullptr; size_t taille_contexte = 0;
	const void* config = nullptr;   size_t taille_config = 0;
	Mots        hs {}, gs {}, ps {};
};
struct Calcul {
	uint64_t programme = 0;
	bool     indirect = false;
	uint32_t groupes = 0;           // 0 : inconnu (indirect)
	Mots     cs {};
};

class Compteur {
public:
	static constexpr uint32_t Max = 64;   // commandes par operation, comme aujourd'hui
	// Une fusion simulee : dessins qui se suivent sous une regle donnee.
	struct Regle {
		uint64_t ops = 0;
		std::array<uint64_t, 7> longueurs {};   // dessins par taille de groupe : 1, 2-3, 4-7, 8-15, 16-31, 32-63, 64+
		uint32_t groupe = 0, commandes = 0;
		void Fermer() {
			if (groupe == 0) return;
			uint32_t c = 0;
			while (c < 6 && (groupe >> (c + 1u)) != 0) ++c;
			longueurs[c] += groupe;
			groupe = commandes = 0;
		}
		void Ajouter(bool suite, uint32_t n) {
			if (!suite || commandes + n > Max) { Fermer(); ++ops; }
			++groupe;
			commandes += n;
		}
	};
	uint64_t dessins = 0, commandes = 0, directs = 0, calculs = 0, coupures = 0;
	// raison pour laquelle un dessin ne rejoint pas le precedent (la premiere trouvee)
	enum { Tete, Special, Genre, Programme, Contexte, Config, Index, Hs, Ps, Gs, Pareil, NbRaisons };
	std::array<uint64_t, NbRaisons> raisons {};
	Regle gs, gsps, tout;                 // donnees de sommets seules ; + pixels ; + tampons d'index differents
	Regle suites;                         // dessins sans rien entre eux : taille maximale d'un paquet d'aide
	std::unordered_map<uint64_t, uint64_t> masques;   // registres de donnees qui changent (gs seuls)

	void Ajouter(const Dessin& d) {
		++dessins;
		commandes += d.commandes;
		directs += d.indirect ? 0u : 1u;
		int r = Pareil;
		uint32_t mgs = 0, mps = 0, mhs = 0;
		const bool ctx = MemeBloc(m_contexte, d.contexte_id, d.contexte, d.taille_contexte);
		const bool cfg = MemeBloc(m_config, d.config_id, d.config, d.taille_config);
		if (m_suite) { mgs = Masque(m_avant.gs, d.gs); mps = Masque(m_avant.ps, d.ps); mhs = Masque(m_avant.hs, d.hs); }
		const bool index = m_suite && m_avant.index == d.index && m_avant.index_type == d.index_type;
		if (!m_suite) r = Tete;
		else if (d.special || m_avant.special) r = Special;
		else if (d.indirect != m_avant.indirect) r = Genre;
		else if (d.programme != m_avant.programme) r = Programme;
		else if (!ctx) r = Contexte;
		else if (!cfg) r = Config;
		else if (!index) r = Index;
		else if (mhs != 0) r = Hs;
		else if (mps != 0) r = Ps;
		else if (mgs != 0) r = Gs;
		++raisons[r];
		if (r == Gs) ++masques[mgs];
		const bool base = r >= Index;   // meme genre, memes programmes, meme etat
		gs.Ajouter(r >= Gs, d.commandes);
		gsps.Ajouter(r >= Ps, d.commandes);
		tout.Ajouter(base && mhs == 0 && m_avant.index_type == d.index_type, d.commandes);
		suites.commandes = 0;           // pas de limite de commandes ici
		suites.Ajouter(m_suite, 0);
		m_avant = d;
		m_suite = true;
	}
	void Couper() {   // calcul, copie, attente...
		if (!m_suite) return;
		m_suite = false;
		++coupures;
	}

	struct Programme_ { uint64_t n = 0, suivis = 0, un_groupe = 0, indirects = 0, memes = 0; std::unordered_map<uint32_t, uint64_t> masques; };
	std::unordered_map<uint64_t, Programme_> programmes;
	uint64_t suivis = 0;
	void Ajouter(uint64_t file, const Calcul& c) {
		++calculs;
		auto& f = m_files[file];
		auto& p = programmes[c.programme];
		++p.n;
		p.un_groupe += c.groupes == 1 ? 1u : 0u;
		p.indirects += c.indirect ? 1u : 0u;
		if (f.suite && f.avant.programme == c.programme) {   // colle au precedent, meme programme : candidat
			++p.suivis;
			++suivis;
			const auto m = Masque(f.avant.cs, c.cs);
			if (m == 0) ++p.memes; else ++p.masques[m];
		}
		f.avant = c;
		f.suite = true;
	}
	void CouperFile(uint64_t file) { m_files[file].suite = false; }

	std::string Texte() {
		for (auto* r: {&gs, &gsps, &tout, &suites}) r->Fermer();
		m_suite = false;
		std::string t = "dessins=" + N(dessins) + " directs=" + N(directs) + " commandes=" + N(commandes) + " coupures=" + N(coupures);
		static constexpr const char* noms[] {"tete", "special", "genre", "programme", "contexte", "config", "index", "hs", "ps", "gs", "pareil"};
		t += " | pourquoi";
		for (int i = 0; i < NbRaisons; ++i) t += std::string(" ") + noms[i] + "=" + N(raisons[i]);
		const auto regle = [&](const char* nom, const Regle& r) {
			t += std::string(" | ") + nom + " ops=" + N(r.ops) + " tailles";
			for (const auto v: r.longueurs) t += " " + N(v);
		};
		regle("sommets", gs); regle("sommets+pixels", gsps); regle("+index", tout); regle("suites", suites);
		t += " | registres" + Tete3(masques);
		t += "\n[denombre] calculs=" + N(calculs) + " suivis=" + N(suivis);
		std::vector<std::pair<uint64_t, const Programme_*>> l;
		for (const auto& [a, p]: programmes) l.push_back({a, &p});
		std::sort(l.begin(), l.end(), [](const auto& a, const auto& b) { return a.second->n > b.second->n; });
		for (size_t i = 0; i < l.size() && i < 14; ++i) {
			const auto& p = *l[i].second;
			char h[24]; std::snprintf(h, sizeof(h), " | %llx", static_cast<unsigned long long>(l[i].first));
			t += std::string(h) + " n=" + N(p.n) + " suivis=" + N(p.suivis) + " memes=" + N(p.memes) + " un=" + N(p.un_groupe) + " ind=" + N(p.indirects) + Tete3(p.masques);
		}
		return t;
	}
	void Vider() { *this = Compteur(); }

private:
	struct Bloc { uint64_t id = 0; std::vector<unsigned char> octets; };
	struct File { Calcul avant; bool suite = false; };
	static std::string N(uint64_t v) { return std::to_string(v); }
	static uint32_t Masque(const Mots& a, const Mots& b) {
		uint32_t m = 0;
		for (uint32_t i = 0; i < 32; ++i) m |= uint32_t {a[i] != b[i]} << i;
		return m;
	}
	static bool MemeBloc(Bloc& b, uint64_t id, const void* p, size_t n) {
		if (b.id == id && b.octets.size() == n && id != 0) return true;
		const bool pareil = b.octets.size() == n && (n == 0 || std::memcmp(b.octets.data(), p, n) == 0);
		b.id = id;
		if (!pareil) { b.octets.resize(n); if (n != 0) std::memcpy(b.octets.data(), p, n); }
		return pareil;
	}
	template <typename M> static std::string Tete3(const M& m) {
		std::vector<std::pair<uint64_t, uint64_t>> l;
		for (const auto& [a, n]: m) l.push_back({n, a});
		std::sort(l.rbegin(), l.rend());
		std::string t;
		for (size_t i = 0; i < l.size() && i < 3; ++i) { char h[48]; std::snprintf(h, sizeof(h), " %llx:%llu", (unsigned long long)l[i].second, (unsigned long long)l[i].first); t += h; }
		return t;
	}
	Dessin m_avant;
	bool   m_suite = false;
	Bloc   m_contexte, m_config;
	std::unordered_map<uint64_t, File> m_files;
};
}
#endif
