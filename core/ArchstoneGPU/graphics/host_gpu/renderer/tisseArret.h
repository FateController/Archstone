#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TISSEARRET_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TISSEARRET_H_
// [tisse] Etape 2 du partage des dessins : points d'arret et journal des liberations. D'apres « the weave » de ArchGPU-DSW (GPL-2,
// tresse-2212, local/weave.cpp, Hold / DrawScope / NoteFreed / HoldsSlot). Pas branche dans le moteur.
//
// Les aides lisent les caches du fil d'execution sans verrou, un dessin a la fois (Dessin). Le fil d'execution, avant de changer ce
// qu'elles lisent, ouvre un Arret : il attend que chaque aide sorte de son dessin et les garde dehors. Une aide n'attend jamais le fil
// d'execution a l'interieur d'un dessin, donc l'attente vaut au plus un dessin. Ce qui est libere est note : une aide qui avait vu
// l'objet verra son morceau coupe au moment de le coller.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#if defined(_WIN32)
#include "common/hostSync.h"
#endif

namespace Libs::Graphics::Tisse {

constexpr uint32_t AidesMax = 8;

inline void Souffler() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
	_mm_pause();
#endif
}
// Attendre qu'une valeur change. Windows : WaitOnAddress direct ; atomic::wait y passe par un verrou partage (voir hostSync.h).
inline void Dormir(const std::atomic<uint32_t>& valeur, uint32_t vue) noexcept {
#if defined(_WIN32)
	Aps5Sync::WaitOnValue(valeur, vue);
#else
	valeur.wait(vue, std::memory_order_seq_cst);
#endif
}
inline void Reveiller(std::atomic<uint32_t>& valeur) noexcept {
#if defined(_WIN32)
	Aps5Sync::WakeAll(valeur);
#else
	valeur.notify_all();
#endif
}

class Arrets {
public:
	struct alignas(64) PorteAide {
		std::atomic<uint32_t> dedans {0};
		std::atomic<uint64_t> horloge {0};
	};
	// --- aide ---
	class Dessin {
	public:
		Dessin(Arrets& a, uint32_t aide) noexcept: m_a(a), m_p(a.m_portes[aide]) {
			for (;;) {
				m_p.horloge.store(a.m_horloge.load(std::memory_order_acquire), std::memory_order_relaxed);
				m_p.dedans.store(1, std::memory_order_seq_cst);                 // je suis dedans...
				if (a.m_arrets.load(std::memory_order_seq_cst) == 0) { return; }  // ...et personne ne tient l'arret
				Sortir();
				for (auto n = a.m_arrets.load(std::memory_order_acquire); n != 0; n = a.m_arrets.load(std::memory_order_acquire)) {
					Dormir(a.m_arrets, n);
				}
			}
		}
		~Dessin() { Sortir(); }
		Dessin(const Dessin&)            = delete;
		Dessin& operator=(const Dessin&) = delete;

	private:
		void Sortir() noexcept {
			m_p.dedans.store(0, std::memory_order_seq_cst);
			if (m_a.m_arrets.load(std::memory_order_seq_cst) != 0) { Reveiller(m_p.dedans); }
		}
		Arrets&        m_a;
		PorteAide&     m_p;
	};

	// --- fil d'execution ; s'emboite ---
	class Arret {
	public:
		explicit Arret(Arrets& a) noexcept: m_a(a) {
			if (m_a.m_niveau++ != 0) { return; }
			m_a.m_arrets.store(1, std::memory_order_seq_cst);
			for (auto& p: m_a.m_portes) {
				for (uint32_t tours = 0; p.dedans.load(std::memory_order_seq_cst) != 0;) {
					if (tours++ < 2048) { Souffler(); } else { Dormir(p.dedans, 1); }
				}
			}
		}
		~Arret() {
			if (--m_a.m_niveau != 0) { return; }
			m_a.m_arrets.store(0, std::memory_order_seq_cst);
			Reveiller(m_a.m_arrets);
		}
		Arret(const Arret&)            = delete;
		Arret& operator=(const Arret&) = delete;

	private:
		Arrets& m_a;
	};

	// Une image retiree garde son numero jusqu'a son effacement, et un jeu d'images deja connu la nomme encore (un tampon, lui, se cherche
	// par adresse : une fois sorti des recherches, plus personne ne le trouve). Donc, pour une image : Retirer AVANT la premiere demande
	// PeutEffacer, puis Efface juste APRES l'effacement. Une aide demande EnRetrait dans son dessin, avant de lire l'image, et laisse
	// celle qui part au fil d'execution. Retirer rend faux quand la liste est pleine : garder l'image et redemander plus tard.
	[[nodiscard]] bool Retirer(uint64_t cle) {
		const std::lock_guard verrou(m_verrou);
		for (auto& r: m_retraits) {
			if (r.load(std::memory_order_relaxed) != 0) { continue; }
			r.store(cle + 1, std::memory_order_seq_cst);
			m_nb_retraits.fetch_add(1, std::memory_order_seq_cst);
			return true;
		}
		return false;
	}
	void Efface(uint64_t cle) {
		const std::lock_guard verrou(m_verrou);
		for (auto& r: m_retraits) {
			if (r.load(std::memory_order_relaxed) != cle + 1) { continue; }
			m_nb_retraits.fetch_sub(1, std::memory_order_seq_cst);
			r.store(0, std::memory_order_seq_cst);
			return;
		}
	}
	[[nodiscard]] bool EnRetrait(uint64_t cle) const noexcept {
		if (m_nb_retraits.load(std::memory_order_seq_cst) == 0) { return false; }
		for (const auto& r: m_retraits) {
			if (r.load(std::memory_order_seq_cst) == cle + 1) { return true; }
		}
		return false;
	}

	// Peut-on effacer cette case retiree (tampon ou image) ? Vrai une fois que toute aide qui etait dans un dessin a la premiere demande en
	// est sortie. `cle` = sorte << 32 | numero. Sous verrou : les caches effacent aussi depuis le fil des operations differees.
	[[nodiscard]] bool PeutEffacer(uint64_t cle) {
		const std::lock_guard verrou(m_verrou);
		const auto [it, neuve] = m_retenues.try_emplace(cle, 0);
		if (neuve) { it->second = m_horloge.fetch_add(1, std::memory_order_seq_cst) + 1; }
		for (auto& p: m_portes) {
			// Une aide entree avant ce numero a pu voir la case.
			if (p.dedans.load(std::memory_order_seq_cst) != 0 && p.horloge.load(std::memory_order_relaxed) < it->second) { return false; }
		}
		m_retenues.erase(it);
		return true;
	}
	[[nodiscard]] size_t Retenues() const {
		const std::lock_guard verrou(m_verrou);
		return m_retenues.size();
	}

private:
	friend class Dessin;
	friend class Arret;
	alignas(64) std::atomic<uint32_t>      m_arrets {0};
	alignas(64) std::atomic<uint64_t>      m_horloge {0};
	alignas(64) std::atomic<uint32_t>      m_nb_retraits {0};
	std::array<std::atomic<uint64_t>, 64>  m_retraits {};   // cle + 1, 0 = libre
	alignas(64) uint32_t                   m_niveau = 0;    // fil d'execution
	mutable std::mutex                     m_verrou;
	std::unordered_map<uint64_t, uint64_t> m_retenues;

	std::array<PorteAide, AidesMax> m_portes {};
};

// Etapes 3 et 4 : l'inverse d'un Arret. Les aides ne lisent les caches QUE pendant une zone que le fil d'execution ouvre pour UNE suite de
// dessins ; dans la zone il ne fait que coller. Tout le reste du temps (calculs, copies, dessins normaux) les caches sont a lui seul.
// Une aide ne passe donc jamais par-dessus une operation qui separe deux suites.
class Zone {
public:
	// --- aide --- vrai : dedans (appeler Sortir) ; faux : son paquet n'est plus voulu
	[[nodiscard]] bool Entrer(uint32_t aide, uint64_t suite, const std::atomic<bool>& lache) noexcept {
		auto& porte = m_portes[aide].dedans;
		for (uint32_t tours = 0;;) {
			if (lache.load(std::memory_order_acquire)) { return false; }
			if (m_suite.load(std::memory_order_acquire) == suite) {
				porte.store(1, std::memory_order_seq_cst);                       // je suis dedans...
				if (m_suite.load(std::memory_order_seq_cst) == suite) { return true; }   // ...et la zone est toujours ouverte
				porte.store(0, std::memory_order_seq_cst);
				continue;
			}
			if (tours++ < ToursAvantSommeil) {
				for (int k = 0; k < 8; k++) { Souffler(); }
				continue;
			}
			m_dorment.fetch_add(1, std::memory_order_seq_cst);
			const auto signal = m_signal.load(std::memory_order_seq_cst);
			if (m_suite.load(std::memory_order_seq_cst) != suite && !lache.load(std::memory_order_seq_cst)) { Dormir(m_signal, signal); }
			m_dorment.fetch_sub(1, std::memory_order_seq_cst);
			tours = 0;
		}
	}
	void Sortir(uint32_t aide) noexcept { m_portes[aide].dedans.store(0, std::memory_order_release); }

	// --- fil d'execution ---
	void Ouvrir(uint64_t suite) noexcept {   // suite != 0
		m_suite.store(suite, std::memory_order_seq_cst);
		Secouer();
	}
	void Fermer() noexcept {   // au retour, aucune aide n'est dedans ; attend au plus un dessin
		m_suite.store(0, std::memory_order_seq_cst);
		for (auto& p: m_portes) {
			while (p.dedans.load(std::memory_order_seq_cst) != 0) { Souffler(); }
		}
	}
	[[nodiscard]] uint64_t Ouverte() const noexcept { return m_suite.load(std::memory_order_relaxed); }
	void Secouer() noexcept {   // une aide endormie relit son `lache`
		m_signal.fetch_add(1, std::memory_order_seq_cst);
		if (m_dorment.load(std::memory_order_seq_cst) != 0) { Reveiller(m_signal); }
	}

private:
	static constexpr uint32_t ToursAvantSommeil = 1024;   // environ 0,2 ms : l'ecart entre deux suites tient dedans
	struct alignas(64) Porte {
		std::atomic<uint32_t> dedans {0};
	};
	alignas(64) std::atomic<uint64_t> m_suite {0};
	alignas(64) std::atomic<uint32_t> m_signal {0};
	std::atomic<uint32_t>             m_dorment {0};
	std::array<Porte, AidesMax>       m_portes {};
};

// Journal des liberations : seul le fil d'execution ecrit et relit ; une aide lit seulement l'horloge en commencant son paquet.
class Liberations {
public:
	static constexpr uint64_t Taille = 1u << 14;
	void Noter(const void* objet) noexcept {
		const auto n = m_n.load(std::memory_order_relaxed);
		m_cases[n % Taille] = objet;
		m_n.store(n + 1, std::memory_order_release);
	}
	[[nodiscard]] uint64_t Horloge() const noexcept { return m_n.load(std::memory_order_acquire); }
	enum class Reponse { Rien, Trouve, Perdu };   // Perdu : le journal a fait un tour, tout refaire
	[[nodiscard]] Reponse Chercher(uint64_t& depuis, std::span<const void* const> tries, std::vector<const void*>& trouves) const {
		const auto fin = m_n.load(std::memory_order_relaxed);
		if (fin - depuis > Taille) { depuis = fin; return Reponse::Perdu; }
		bool vu = false;
		for (; depuis != fin; depuis++) {
			const void* o = m_cases[depuis % Taille];
			if (std::binary_search(tries.begin(), tries.end(), o)) { trouves.push_back(o); vu = true; }
		}
		return vu ? Reponse::Trouve : Reponse::Rien;
	}

private:
	std::vector<const void*> m_cases = std::vector<const void*>(Taille);
	std::atomic<uint64_t>    m_n {0};
};

}   // namespace Libs::Graphics::Tisse
#endif
