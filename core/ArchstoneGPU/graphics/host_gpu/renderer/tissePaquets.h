#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TISSEPAQUETS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TISSEPAQUETS_H_
// [tisse] Etape 2 du partage des dessins : les paquets et les fils des aides, d'apres « the weave » de ArchGPU-DSW (GPL-2, tresse-2212,
// local/weave.cpp). Le lecteur coupe la suite des dessins en paquets numerotes ; chaque aide en prend un, dans l'ordre des numeros ; le fil
// d'execution les retrouve dans l'ordre, s'en sert ou non, puis les passe. Qui finit en dernier, lui ou l'aide, rend la case.
//
// Personne ne s'attend en rond :
// - le lecteur n'attend jamais : pas de case libre, pas de paquet (chez nous c'est le fil Resolve, dont le fil d'execution a besoin) ;
// - le fil d'execution n'attend une aide que dans Ouvrir, au plus le temps donne, et dans Suspendre, au plus un dessin ;
// - une aide n'attend le fil d'execution qu'a l'entree d'un dessin (Arrets::Dessin), jamais dedans.
#include "graphics/host_gpu/renderer/tisseArret.h"

#include <chrono>
#include <functional>
#include <memory>
#include <thread>

namespace Libs::Graphics::Tisse {

template <typename Charge>
class Paquets {
public:
	enum Etat : uint32_t { Libre, Remplissage, Coupe, Pris, Fait, Saute, Rendu };
	static constexpr uint32_t Cases = 256;

	struct alignas(64) Paquet {
		std::atomic<uint32_t> etat {Libre};
		std::atomic<bool>     passe {false};     // le fil d'execution n'en veut plus
		std::atomic<bool>     lache {false};     // l'aide s'arrete a son prochain dessin
		std::atomic<bool>     perdu {false};     // rien d'utilisable dedans
		std::atomic<uint32_t> avance {0};        // dessins finis par l'aide (publies : le resultat du dessin i est lisible si avance > i)
		std::atomic<uint64_t> numero {0};
		uint64_t              premiere = 0;      // sequence de sa premiere operation ; les suivantes se suivent
		uint32_t              nombre   = 0;
		uint64_t              suite    = 0;      // dessins sans rien entre eux, d'un paquet a l'autre
		Charge                charge;
	};
	struct Corps {
		std::function<void(uint32_t aide, Paquet&)> faire;    // fil d'une aide ; teste lache avant chaque dessin
		std::function<void(Paquet&)>                rendre;   // une fois par paquet, par le dernier qui le quitte
		std::function<void(uint32_t aide)>          debut;    // nom et place du fil (facultatif)
		std::function<void()>                       secouer;  // reveille une aide qui attend une zone (facultatif)
	};
	struct Compte {
		uint64_t publies = 0, abandons = 0, sans_case = 0, passes = 0, sautes = 0;
	};

	Paquets() = default;
	~Paquets() { Arreter(); }
	Paquets(const Paquets&)            = delete;
	Paquets& operator=(const Paquets&) = delete;

	// --- fil d'execution ---
	[[nodiscard]] bool Demarrer(uint32_t aides, Corps corps) {
		if (m_marche.load(std::memory_order_relaxed) || m_fini || aides == 0) { return false; }
		m_corps = std::move(corps);
		m_cases = std::make_unique<Paquet[]>(Cases);
		m_marche.store(true, std::memory_order_seq_cst);
		for (uint32_t a = 0; a < std::min(aides, AidesMax); a++) { m_fils.emplace_back([this, a] { Boucle(a); }); }
		return true;
	}
	// A appeler quand plus aucun lecteur ne coupe.
	void Arreter() {
		m_fini = true;
		if (!m_marche.exchange(false, std::memory_order_seq_cst)) { return; }
		for (uint32_t i = 0; i < Cases; i++) { m_cases[i].lache.store(true, std::memory_order_seq_cst); }
		m_signal.fetch_add(1, std::memory_order_seq_cst);
		Reveiller(m_signal);
		if (m_corps.secouer) { m_corps.secouer(); }
		for (auto& f: m_fils) { f.join(); }
		m_fils.clear();
		for (uint32_t i = 0; i < Cases; i++) {
			if (m_cases[i].etat.load(std::memory_order_acquire) != Libre) { Rendre(m_cases[i]); }
		}
	}
	// Jamais sous un Arret : une aide retenue a l'entree d'un dessin ne finirait pas son paquet.
	// Au retour, aucune aide n'est dans un paquet et aucune n'en commencera avant Reprendre. Un paquet que le lecteur est en train de
	// remplir n'est pas attendu : il sera publie puis passe comme les autres, sans qu'une aide y touche.
	void Suspendre() {
		if (!m_marche.load(std::memory_order_relaxed) || m_suspendu.exchange(true, std::memory_order_seq_cst)) { return; }
		PasserAvant(m_publies.load(std::memory_order_seq_cst));
		if (m_corps.secouer) { m_corps.secouer(); }
		for (uint32_t i = 0; i < Cases; i++) {
			while (m_cases[i].etat.load(std::memory_order_seq_cst) == Pris) { Souffler(); }
		}
	}
	void Reprendre() { m_suspendu.store(false, std::memory_order_seq_cst); }

	enum class Reponse : uint8_t {
		Absent,      // pas de paquet pour cette operation (pas encore publie, deja passe, abandonne) : dessin normal
		PasEncore,   // l'aide n'y est pas arrivee : dessin normal, redemander au suivant
		Perdu,       // rien d'utilisable : dessin normal, paquet passe
		Pret,        // le resultat de ce dessin est lisible
	};
	// Le paquet du dessin `sequence`, son rang dedans, et ou en est l'aide. Les sequences se suivent dans un paquet et montent d'un paquet a
	// l'autre : rien a ecrire dans l'operation. Attend au plus `patience_ns`, et seulement si une aide est dessus. Les paquets d'avant sont
	// passes : le fil d'execution ne revient jamais en arriere.
	[[nodiscard]] Reponse Ouvrir(uint64_t sequence, int64_t patience_ns, Paquet*& sortie, uint32_t& rang) {
		sortie = nullptr;
		auto* const trouve = Trouver(sequence, rang);
		if (trouve == nullptr) { return Reponse::Absent; }
		auto&      p      = *trouve;
		const auto numero = m_prochain;
		auto etat = p.etat.load(std::memory_order_acquire);
		if (etat == Coupe) {   // aucune aide n'a eu le temps : le fil d'execution le fait, elles vont plus loin
			auto attendu = static_cast<uint32_t>(Coupe);
			if (p.etat.compare_exchange_strong(attendu, Saute, std::memory_order_acq_rel)) {
				PasserAvant(numero + 1);
				return Reponse::Perdu;
			}
			etat = attendu;
		}
		if (p.avance.load(std::memory_order_acquire) <= rang && etat == Pris && patience_ns > 0) {
			const auto fin = Maintenant() + patience_ns;
			while (p.avance.load(std::memory_order_acquire) <= rang && p.etat.load(std::memory_order_acquire) == Pris && Maintenant() < fin) {
				for (int k = 0; k < 8; k++) { Souffler(); }
			}
		}
		etat = p.etat.load(std::memory_order_acquire);   // avant `avance` : Fait dit que l'aide n'avancera plus
		if (p.perdu.load(std::memory_order_acquire)) {
			PasserAvant(numero + 1);
			return Reponse::Perdu;
		}
		if (p.avance.load(std::memory_order_acquire) > rang) {
			sortie = &p;
			return Reponse::Pret;
		}
		if (etat == Fait) {   // l'aide s'est arretee avant ce dessin
			PasserAvant(numero + 1);
			return Reponse::Perdu;
		}
		return Reponse::PasEncore;
	}
	// Le paquet de ce dessin et son rang, sans rien attendre ni changer d'autre que passer les paquets d'avant. Nul : aucun.
	[[nodiscard]] Paquet* Trouver(uint64_t sequence, uint32_t& rang) {
		const auto publies = m_publies.load(std::memory_order_acquire);
		while (m_prochain < publies && m_cases[m_prochain % Cases].premiere + m_cases[m_prochain % Cases].nombre <= sequence) { PasserAvant(m_prochain + 1); }
		if (m_prochain >= publies || sequence < m_cases[m_prochain % Cases].premiere) { return nullptr; }
		auto& p = m_cases[m_prochain % Cases];
		rang    = static_cast<uint32_t>(sequence - p.premiere);
		return &p;
	}
	// Combien de dessins de cette suite sont deja en paquets, a partir du paquet courant (`assez` suffit).
	[[nodiscard]] uint32_t Longueur(uint64_t suite, uint32_t assez) const {
		const auto publies = m_publies.load(std::memory_order_acquire);
		uint32_t   n       = 0;
		for (auto i = m_prochain; i < publies && n < assez && m_cases[i % Cases].suite == suite; i++) { n += m_cases[i % Cases].nombre; }
		return n;
	}
	// Le paquet courant (rendu par Trouver), ENTIER. Attend au plus `patience_ns`, meme si aucune aide ne l'a encore pris.
	[[nodiscard]] Reponse Attendre(Paquet& p, int64_t patience_ns) {
		const auto fini = [&](uint32_t etat) { return etat != Coupe && etat != Pris; };
		auto       etat = p.etat.load(std::memory_order_acquire);
		if (!fini(etat) && patience_ns > 0) {
			const auto fin = Maintenant() + patience_ns;
			while (!fini(etat = p.etat.load(std::memory_order_acquire)) && Maintenant() < fin) {
				for (int k = 0; k < 8; k++) { Souffler(); }
			}
		}
		if (etat == Fait && !p.perdu.load(std::memory_order_acquire) && p.avance.load(std::memory_order_acquire) == p.nombre) { return Reponse::Pret; }
		if (etat == Fait) { return Reponse::Perdu; }
		return Reponse::PasEncore;
	}
	// Dans la zone : au lieu d'attendre une aide, le fil d'execution fait lui-meme le premier paquet de cette suite que personne n'a pris.
	[[nodiscard]] bool Prendre(uint64_t suite, uint32_t aide) {
		const auto publies = m_publies.load(std::memory_order_acquire);
		for (auto i = m_prochain; i < publies && m_cases[i % Cases].suite == suite; i++) {
			auto& p       = m_cases[i % Cases];
			auto  attendu = static_cast<uint32_t>(Coupe);
			if (p.etat.load(std::memory_order_acquire) != Coupe || !p.etat.compare_exchange_strong(attendu, Pris, std::memory_order_seq_cst)) { continue; }
			m_corps.faire(aide, p);
			p.etat.store(Fait, std::memory_order_seq_cst);   // jamais passe entre-temps : c'est ce fil qui passe les paquets
			return true;
		}
		return false;
	}
	// Le fil d'execution en a fini avec tous les paquets avant `numero`.
	void PasserAvant(uint64_t numero) {
		while (m_prochain < numero) { Passer(m_cases[m_prochain++ % Cases]); }
	}

	// --- lecteur (un seul fil) ---
	[[nodiscard]] Paquet* Commencer() {
		if (!m_marche.load(std::memory_order_acquire) || m_suspendu.load(std::memory_order_acquire)) { return nullptr; }
		const auto numero = m_publies.load(std::memory_order_relaxed);
		auto&      p      = m_cases[numero % Cases];
		if (p.etat.load(std::memory_order_acquire) != Libre) {
			m_sans_case.fetch_add(1, std::memory_order_relaxed);
			return nullptr;
		}
		p.passe.store(false, std::memory_order_relaxed);
		p.lache.store(false, std::memory_order_relaxed);
		p.perdu.store(false, std::memory_order_relaxed);
		p.avance.store(0, std::memory_order_relaxed);
		p.numero.store(numero, std::memory_order_relaxed);
		p.premiere = 0;
		p.nombre   = 0;
		p.suite    = 0;
		p.etat.store(Remplissage, std::memory_order_release);
		return &p;
	}
	void Publier(Paquet& p) {
		const auto numero = p.numero.load(std::memory_order_relaxed);
		p.etat.store(Coupe, std::memory_order_seq_cst);
		m_publies.store(numero + 1, std::memory_order_seq_cst);
		m_signal.fetch_add(1, std::memory_order_seq_cst);
		if (m_dorment.load(std::memory_order_seq_cst) != 0) { Reveiller(m_signal); }
	}
	void Abandonner(Paquet& p) {
		m_abandons.fetch_add(1, std::memory_order_relaxed);
		Rendre(p);
	}

	[[nodiscard]] Compte Bilan() const {
		return {m_publies.load(std::memory_order_relaxed), m_abandons.load(std::memory_order_relaxed), m_sans_case.load(std::memory_order_relaxed), m_prochain,
		        m_sautes};
	}
	[[nodiscard]] bool Marche() const noexcept { return m_marche.load(std::memory_order_relaxed); }

private:
	static constexpr uint32_t ToursAvantSommeil = 2048;
	[[nodiscard]] static int64_t Maintenant() {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
	void Rendre(Paquet& p) {
		if (m_corps.rendre) { m_corps.rendre(p); }
		p.etat.store(Libre, std::memory_order_release);
	}
	// L'aide lit `passe` apres son Fait ; ici on lit l'etat apres `passe` : l'un des deux voit l'autre, et un seul rend la case.
	void Passer(Paquet& p) {
		p.lache.store(true, std::memory_order_relaxed);
		p.passe.store(true, std::memory_order_seq_cst);
		auto etat = p.etat.load(std::memory_order_seq_cst);
		if (etat == Coupe && p.etat.compare_exchange_strong(etat, Saute, std::memory_order_seq_cst)) { etat = Saute; }
		if (etat == Saute) { m_sautes++; }
		if ((etat == Saute || etat == Fait) && p.etat.compare_exchange_strong(etat, Rendu, std::memory_order_seq_cst)) { Rendre(p); }
	}
	[[nodiscard]] bool AttendrePublie(uint64_t ticket) {
		for (uint32_t tours = 0; m_publies.load(std::memory_order_acquire) <= ticket;) {
			if (!m_marche.load(std::memory_order_acquire)) { return false; }
			if (tours++ < ToursAvantSommeil) {
				Souffler();
				continue;
			}
			m_dorment.fetch_add(1, std::memory_order_seq_cst);
			const auto signal = m_signal.load(std::memory_order_seq_cst);
			if (m_publies.load(std::memory_order_seq_cst) <= ticket && m_marche.load(std::memory_order_seq_cst)) { Dormir(m_signal, signal); }
			m_dorment.fetch_sub(1, std::memory_order_seq_cst);
			tours = 0;
		}
		return m_marche.load(std::memory_order_acquire);
	}
	void Boucle(uint32_t aide) {
		if (m_corps.debut) { m_corps.debut(aide); }
		for (;;) {
			const auto ticket = m_tickets.fetch_add(1, std::memory_order_relaxed);
			if (!AttendrePublie(ticket)) { return; }
			auto& p = m_cases[ticket % Cases];
			// (Passe et la case deja donnee a un paquet plus recent : celui-la a son propre ticket.)
			if (p.etat.load(std::memory_order_acquire) != Coupe || p.numero.load(std::memory_order_relaxed) != ticket) { continue; }
			auto attendu = static_cast<uint32_t>(Coupe);
			if (!p.etat.compare_exchange_strong(attendu, Pris, std::memory_order_seq_cst)) { continue; }
			// (Pris, puis suspendu ; Suspendre ecrit suspendu puis lit Pris : l'un des deux voit l'autre.)
			if (m_suspendu.load(std::memory_order_seq_cst)) {
				p.perdu.store(true, std::memory_order_release);
			} else {
				m_corps.faire(aide, p);
			}
			p.etat.store(Fait, std::memory_order_seq_cst);
			if (p.passe.load(std::memory_order_seq_cst)) {
				attendu = Fait;
				if (p.etat.compare_exchange_strong(attendu, Rendu, std::memory_order_seq_cst)) { Rendre(p); }
			}
		}
	}

	Corps                                 m_corps;
	std::unique_ptr<Paquet[]>             m_cases;
	std::vector<std::thread>              m_fils;
	bool                                  m_fini = false;
	std::atomic<bool>                     m_marche {false};
	std::atomic<bool>                     m_suspendu {false};
	alignas(64) std::atomic<uint64_t>     m_publies {0};    // lecteur
	std::atomic<uint64_t>                 m_abandons {0}, m_sans_case {0};
	alignas(64) std::atomic<uint64_t>     m_tickets {0};    // aides
	alignas(64) std::atomic<uint32_t>     m_signal {0};
	std::atomic<uint32_t>                 m_dorment {0};
	alignas(64) uint64_t                  m_prochain = 0;   // fil d'execution : premier paquet pas encore passe
	uint64_t                              m_sautes   = 0;
};

}   // namespace Libs::Graphics::Tisse
#endif
