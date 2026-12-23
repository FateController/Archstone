#pragma once
// [compte] Aller-retour carte -> processeur evite (Claude, 21/12, accord Fate 20h46).
// Producteur (96 octets) : compte = tampon[0] ; tampon[0] = 0 ; tampon[1] = compte ; args[4..7] = compte,1,1,0.
// Consommateur, lance par ces args (compte groupes) : « si numero de groupe >= tampon[1], ne rien faire ». Toujours faux par
// construction, et tampon[1] ne sert qu'a ca. Notre traduction lit pourtant tampon[1] sur le processeur, donc attend la carte
// (4,7 ms, une image sur deux) ou prend une vieille valeur. Ici : lire 0xffffffff, resultat identique au jeu, sans attente.
// Rien n'est suppose : code des deux calculs, tampons et adresse des args sont compares a chaque fois. compte=0 : inerte.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace CompteTuiles {

inline constexpr uint32_t kProducteur[24] = {0xbfa00001, 0xe0300000, 0x80000000, 0x7e020280, 0x7e040281, 0x7e060284, 0x7e080285, 0x7e0a0286,
                                             0x7e0c0287, 0xbf8c0000, 0xe0700000, 0x80000100, 0xe0702000, 0x80010204, 0xe0702000, 0x80010205,
                                             0xe0702000, 0x80010106, 0xbf8c3f70, 0xe0702000, 0x80000002, 0xe0702000, 0x80010003, 0xbf810000};
inline constexpr uint32_t kConsommateur[11] = {0xbfa00003, 0xf4040700, 0xfa000008, 0xbf8cc07f, 0xf408010e, 0xfa000020,
                                               0xbf8cc07f, 0xf4201a82, 0xfa000004, 0xbf8cc07f, 0xbf0a6a02};   // puis s_cbranch_scc0

inline std::atomic<int>      g_mode {0};
inline std::atomic<uint64_t> g_adresse {0};   // tampon[1] pendant le consommateur, 0 sinon
inline uint64_t              g_tampon = 0, g_args = 0;   // fil d'execution seulement
inline std::atomic<uint64_t> g_paires {0}, g_evitees {0}, g_autres {0};

inline void Regler(int n) {
	if (g_mode.exchange(n == 1 ? 1 : 0) != (n == 1 ? 1 : 0)) { std::fprintf(stderr, "[compte] mode=%d\n", n == 1 ? 1 : 0); }
}

inline uint64_t Base(const uint32_t* v) { return v[0] | (static_cast<uint64_t>(v[1] & 0xffffu) << 32u); }
inline bool     Pas4(const uint32_t* v) { return ((v[1] >> 16u) & 0x3fffu) == 4u; }

inline void Direct(uint64_t code, const uint32_t* ud) {
	g_tampon = 0;
	if (g_mode.load(std::memory_order_relaxed) == 0 || code == 0) return;
	// [deja-lu] (Claude, nuit du 22/12) Le code d'un calcul peut partager sa page avec des donnees que la carte ecrit : le relire a
	// chaque lancement provoquait alors une faute et une relecture attendue de la carte (1,5 ms par image, plus la carte arretee),
	// un lancement du jeu sur deux environ. Un programme deja vu et different n'est plus relu ; au pire une adresse reutilisee
	// plus tard par le producteur perd l'economie, jamais la justesse.
	static uint64_t vus[1024] {};
	static int      nombre = 0;
	uint32_t        place  = static_cast<uint32_t>((code >> 8u) * 0x9e3779b1u) >> 22u;
	while (vus[place] != 0) {
		if (vus[place] == code) return;
		place = (place + 1) & 1023u;
	}
	const auto* c = reinterpret_cast<const uint32_t*>(code);
	if (c[1] != kProducteur[1] || std::memcmp(c, kProducteur, sizeof(kProducteur)) != 0) {
		if (++nombre > 700) { std::memset(vus, 0, sizeof(vus)); nombre = 0; place = static_cast<uint32_t>((code >> 8u) * 0x9e3779b1u) >> 22u; }
		vus[place] = code;
		return;
	}
	if (!Pas4(ud) || !Pas4(ud + 4)) return;
	g_tampon = Base(ud);
	g_args   = Base(ud + 4);
}

inline void Indirect(uint64_t code, uint64_t args) {
	const uint64_t tampon = g_tampon;
	g_tampon              = 0;
	if (tampon == 0 || code == 0) return;
	const auto* c = reinterpret_cast<const uint32_t*>(code);
	if (args != g_args + 16 || std::memcmp(c, kConsommateur, sizeof(kConsommateur)) != 0 || (c[11] >> 16u) != 0xbf84u) {
		if (g_autres.fetch_add(1, std::memory_order_relaxed) < 3) {
			std::fprintf(stderr, "[compte] paire non reconnue cs=%llx args=%llx attendu=%llx mots %08x %08x %08x\n", static_cast<unsigned long long>(code),
			             static_cast<unsigned long long>(args), static_cast<unsigned long long>(g_args + 16), c[7], c[8], c[10]);
		}
		return;
	}
	g_adresse.store(tampon + 4, std::memory_order_relaxed);
	const auto n = g_paires.fetch_add(1, std::memory_order_relaxed) + 1;
	if (n == 1 || n % 600 == 0) {
		std::fprintf(stderr, "[compte] paires=%llu lectures evitees=%llu autres=%llu cs=%llx tampon=%llx\n", static_cast<unsigned long long>(n),
		             static_cast<unsigned long long>(g_evitees.load()), static_cast<unsigned long long>(g_autres.load()),
		             static_cast<unsigned long long>(code), static_cast<unsigned long long>(tampon));
	}
}
inline void Fin() { g_adresse.store(0, std::memory_order_relaxed); }

// Lecture d'un mot en attente d'ecriture par la carte : vrai si c'est la valeur sans effet.
inline bool Lire(uint64_t adresse, void* valeur, uint64_t taille) {
	if (taille != 4 || adresse == 0 || adresse != g_adresse.load(std::memory_order_relaxed)) return false;
	const uint32_t tout = 0xffffffffu;
	std::memcpy(valeur, &tout, 4);
	g_evitees.fetch_add(1, std::memory_order_relaxed);
	return true;
}

}   // namespace CompteTuiles
