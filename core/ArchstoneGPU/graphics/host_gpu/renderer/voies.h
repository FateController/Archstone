#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_VOIES_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_VOIES_H_
// [voies] Claude 23/12 : par quel chemin passe chaque dessin, pourquoi les tables le refusent, et combien il coute au fil d'execution.
// Comptage seul, ne change rien a l'image. Eteint par defaut ; voies=1 ou ARCHSTONE_VOIES=1.
// Raison = dernier Spec::Refuse du dessin. Seul le fil d'execution remplit ; `raison` peut etre ecrite ailleurs (compilation), sans danger.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::Voies {
inline std::atomic<int>         g_mode {-1};   // -1 : variable d'environnement pas encore lue
inline std::atomic<const char*> g_raison {nullptr}, g_detail {nullptr};

inline bool Actif() noexcept { return g_mode.load(std::memory_order_relaxed) == 1; }
inline void Raison(const char* texte) noexcept {
	if (Actif()) g_raison.store(texte, std::memory_order_relaxed);
}
inline void Detail(const char* texte) noexcept {
	if (Actif()) g_detail.store(texte, std::memory_order_relaxed);
}
inline void Regler(int mode) {
	mode = mode != 0 ? 1 : 0;
	if (g_mode.exchange(mode, std::memory_order_relaxed) != mode) {
		std::fprintf(stderr, "[voies] %s\n", mode != 0 ? "actif" : "eteint");
		std::fflush(stderr);
	}
}

enum Voie : uint32_t { Table, Direct, Complet, Processeur, Nombre };
struct Somme {
	uint64_t n = 0, ns = 0, lents = 0, ns_lents = 0;   // lent : 5 us ou plus
	void     Noter(uint64_t duree) {
		++n;
		ns += duree;
		if (duree >= 5000) { ++lents; ns_lents += duree; }
	}
};
struct Compteur {
	std::array<Somme, Nombre> voies {};
	struct Cle {
		const char *raison, *detail;
		uint32_t    voie;
		bool        operator==(const Cle&) const = default;
	};
	struct Hache {
		size_t operator()(const Cle& c) const noexcept {
			return (reinterpret_cast<size_t>(c.raison) * 31u + reinterpret_cast<size_t>(c.detail)) * 31u + c.voie;
		}
	};
	struct Paire {
		Somme       s;
		const char* raison = nullptr;
		uint64_t    vs = 0, ps = 0;
	};
	std::unordered_map<Cle, Somme, Hache> raisons;
	std::unordered_map<uint64_t, Paire>   paires;   // hors tables seulement
	std::unordered_map<uint64_t, Somme>   passes;   // tous les dessins, par cibles : largeur, hauteur, couleurs, profondeur, couches, premiere cible
	std::chrono::steady_clock::time_point debut = std::chrono::steady_clock::now();
};
inline Compteur& Le() {
	static Compteur c;
	return c;
}
inline void Bilan(Compteur& c, double secondes) {
	static constexpr const char* noms[Nombre] = {"tables", "direct", "complet", "processeur"};
	std::string texte = "[voies] " + std::to_string(secondes).substr(0, 4) + " s |";
	char        ligne[320];
	for (uint32_t v = 0; v < Nombre; ++v) {
		const auto& s = c.voies[v];
		std::snprintf(ligne, sizeof(ligne), " %s %llu (%.1f ms, %.2f us ; >=5us %llu, %.1f ms)", noms[v], (unsigned long long)s.n, s.ns / 1e6,
		              s.n != 0 ? s.ns / 1e3 / double(s.n) : 0.0, (unsigned long long)s.lents, s.ns_lents / 1e6);
		texte += ligne;
	}
	std::fprintf(stderr, "%s\n", texte.c_str());
	std::vector<std::pair<Compteur::Cle, Somme>> raisons(c.raisons.begin(), c.raisons.end());
	std::sort(raisons.begin(), raisons.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
	for (size_t i = 0; i < std::min<size_t>(raisons.size(), 14); ++i) {
		const auto& [k, s] = raisons[i];
		std::fprintf(stderr, "[voies-raison] %s n=%llu %.1f ms %.2f us | %s%s%s\n", noms[k.voie], (unsigned long long)s.n, s.ns / 1e6, s.ns / 1e3 / double(s.n),
		             k.raison != nullptr ? k.raison : "sans raison", k.detail != nullptr ? " / " : "", k.detail != nullptr ? k.detail : "");
	}
	std::vector<std::pair<uint64_t, Somme>> passes(c.passes.begin(), c.passes.end());
	std::sort(passes.begin(), passes.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
	for (size_t i = 0; i < std::min<size_t>(passes.size(), 24); ++i) {
		const auto& [k, s] = passes[i];
		std::fprintf(stderr, "[voies-passe] %ux%u couleurs=%u prof=%u couches=%u cible=%u n=%llu %.1f ms %.2f us\n", unsigned(k >> 50u), unsigned(k >> 36u & 0x3fffu),
		             unsigned(k >> 32u & 0xfu), unsigned(k >> 31u & 1u), unsigned(k >> 20u & 0x7ffu), unsigned(k & 0xfffffu), (unsigned long long)s.n, s.ns / 1e6, s.ns / 1e3 / double(s.n));
	}
	std::vector<Compteur::Paire> paires;
	for (const auto& [k, p]: c.paires) paires.push_back(p);
	std::sort(paires.begin(), paires.end(), [](const auto& a, const auto& b) { return a.s.ns > b.s.ns; });
	for (size_t i = 0; i < std::min<size_t>(paires.size(), 12); ++i) {
		const auto& p = paires[i];
		std::fprintf(stderr, "[voies-paire] VS=%llx PS=%llx n=%llu %.1f ms %.2f us | %s\n", (unsigned long long)p.vs, (unsigned long long)p.ps,
		             (unsigned long long)p.s.n, p.s.ns / 1e6, p.s.ns / 1e3 / double(p.s.n), p.raison != nullptr ? p.raison : "sans raison");
	}
	std::fflush(stderr);
}

// Un dessin, du debut a la fin. Imbrique (un indirect decoupe en directs) : seul le plus exterieur compte.
class Dessin {
public:
	Dessin(uint64_t vs, uint64_t ps) {
		auto mode = g_mode.load(std::memory_order_relaxed);
		if (mode < 0) {
			const char* v = std::getenv("ARCHSTONE_VOIES");
			Regler(v != nullptr && v[0] == '1' ? 1 : 0);
			mode = g_mode.load(std::memory_order_relaxed);
		}
		if (mode != 1 || s_dedans) return;
		s_dedans = m_compte = true;
		s_voie = Complet;
		s_passe = 0;
		m_vs = vs;
		m_ps = ps;
		g_raison.store(nullptr, std::memory_order_relaxed);
		g_detail.store(nullptr, std::memory_order_relaxed);
		m_debut = std::chrono::steady_clock::now();
	}
	~Dessin() {
		if (!m_compte) return;
		s_dedans         = false;
		const auto fin   = std::chrono::steady_clock::now();
		const auto duree = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(fin - m_debut).count());
		auto&      c     = Le();
		const auto voie  = s_voie;
		c.voies[voie].Noter(duree);
		c.passes[s_passe].Noter(duree);
		if (voie != Table || duree >= 5000) {
			const auto* raison = g_raison.load(std::memory_order_relaxed);
			const auto* detail = g_detail.load(std::memory_order_relaxed);
			c.raisons[{raison, detail, voie}].Noter(duree);
			if (voie != Table) {
				auto& p  = c.paires[(m_vs * 0x9e3779b97f4a7c15ull) ^ m_ps];
				p.vs     = m_vs;
				p.ps     = m_ps;
				p.raison = raison;
				p.s.Noter(duree);
			}
		}
		if (const double s = std::chrono::duration<double>(fin - c.debut).count(); s >= 5.0) {
			Bilan(c, s);
			c       = Compteur {};
			c.debut = std::chrono::steady_clock::now();
		}
	}
	Dessin(const Dessin&)            = delete;
	Dessin& operator=(const Dessin&) = delete;
	static void Par(Voie voie) noexcept { if (s_voie != Processeur) s_voie = voie; }
	static void Passe(uint32_t largeur, uint32_t hauteur, uint32_t couleurs, bool profondeur, uint32_t couches, uint32_t cible) noexcept {
		s_passe = uint64_t {std::min(largeur, 0x3fffu)} << 50u | uint64_t {std::min(hauteur, 0x3fffu)} << 36u | uint64_t {couleurs & 0xfu} << 32u |
		          uint64_t {profondeur} << 31u | uint64_t {std::min(couches, 0x7ffu)} << 20u | (cible & 0xfffffu);
	}
	static void SiComplet(Voie voie) noexcept { if (s_voie == Complet) s_voie = voie; }

private:
	static inline bool     s_dedans = false;   // fil d'execution seulement
	static inline uint32_t s_voie   = Complet;
	static inline uint64_t s_passe  = 0;
	bool                   m_compte = false;
	uint64_t               m_vs = 0, m_ps = 0;
	std::chrono::steady_clock::time_point m_debut;
};
}   // namespace Libs::Graphics::Voies
#endif
