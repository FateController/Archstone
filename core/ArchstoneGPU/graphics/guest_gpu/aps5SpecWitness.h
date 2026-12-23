#pragma once
// [aps5-speculation] Etape 4 : temoin d'etat pour la traduction anticipee.
//
// Une speculation n'est saine que si l'etat materiel (contextes HW du CommandProcessor) lu au moment
// de la traduction est encore celui qui sera execute. Ce module garde, par sequence d'operation, une
// copie de cet etat et sait repondre « identique / diverge / absent / perime » quand l'execution
// arrive. Il ne change rien de lui-meme : aucun appelant ne l'active tant que le levier
// APS5_SPECULATE vaut 0 (voir Aps5Spec::Enabled).
//
// Ecrit pour ce port, sur le modele de ArchGPU (GPL-2.0-or-later) src/graphics/guest_gpu/speculation.cpp :
// la licence d'origine s'applique a cette reecriture. Aucune dependance Windows ni Vulkan : le module
// se compile et se teste seul (voir SelfTest).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace Libs::Graphics::Aps5Spec {

// Ce que l'on retient d'une operation : son etat materiel, sa sequence, et l'estampille du fil qui a
// fait la photo (utile au journal seulement).
template <typename State>
struct Witness {
	static_assert(std::is_trivially_copyable_v<State>, "l'etat temoin doit etre copiable tel quel");
	// La comparaison est un memcmp : State doit etre entierement initialise (remplissage compris),
	// sinon deux etats logiquement egaux diffèrent sur des octets morts.

	uint64_t sequence = 0;
	uint32_t thread   = 0;
	State    state {};
};

// Comparaison par defaut : octet pour octet. Piege a connaitre : deux etats logiquement egaux peuvent
// differer sur des octets de remplissage (struct avec champs de tailles differentes). Des qu'un etat
// en contient, fournir un comparateur champ par champ (voir EtatEqual dans l'auto-test).
template <typename State>
struct MemcmpEqual {
	[[nodiscard]] bool operator()(const State& a, const State& b) const {
		return std::memcmp(&a, &b, sizeof(State)) == 0;
	}
};

// Verdict d'une confrontation entre un temoin et l'etat vivant.
enum class Verdict : uint8_t {
	Missing,  // aucun temoin pour cette sequence (anneau vide, ou jamais capture)
	Stale,    // le temoin a ete recouvert : la sequence appartient deja a un tour plus recent
	Diverged, // l'etat vivant differe du temoin : la traduction anticipee serait fausse
	Match,    // l'etat vivant est identique : l'operation peut etre executee sur la photo
};

inline const char* VerdictName(Verdict verdict) {
	switch (verdict) {
		case Verdict::Missing: return "absent";
		case Verdict::Stale: return "perime";
		case Verdict::Diverged: return "diverge";
		case Verdict::Match: return "identique";
	}
	return "?";
}

struct WitnessCounters {
	std::atomic<uint64_t> captured {0};
	std::atomic<uint64_t> matched {0};
	std::atomic<uint64_t> diverged {0};
	std::atomic<uint64_t> missing {0};
	std::atomic<uint64_t> stale {0};
	std::atomic<uint64_t> overwritten {0};
	std::atomic<uint64_t> retries {0};

	[[nodiscard]] bool Empty() const {
		return captured.load(std::memory_order_relaxed) == 0;
	}
	void Note(Verdict verdict) {
		switch (verdict) {
			case Verdict::Match: matched.fetch_add(1, std::memory_order_relaxed); break;
			case Verdict::Diverged: diverged.fetch_add(1, std::memory_order_relaxed); break;
			case Verdict::Missing: missing.fetch_add(1, std::memory_order_relaxed); break;
			case Verdict::Stale: stale.fetch_add(1, std::memory_order_relaxed); break;
		}
	}
};

// Anneau de temoins, un par sequence d'operation. Chaque emplacement porte une seqlock : le fil qui
// capture marque « en cours » (valeur impaire), ecrit l'etat, puis republie (valeur paire). Celui qui
// valide lit la marque avant et apres sa copie et recommence si elle a bouge : il ne compare donc
// jamais un etat a moitie ecrit, et un emplacement recouvert est signale « perime », jamais « diverge ».
template <typename State, typename Same = MemcmpEqual<State>, size_t Capacity = 512>
class WitnessRing final {
public:
	static_assert(Capacity != 0 && (Capacity & (Capacity - 1)) == 0, "capacite en puissance de deux");

	WitnessRing() = default;

	void Capture(uint64_t sequence, const State& live, uint32_t thread = 0) {
		Slot&          slot  = m_slots[SlotIndex(sequence)];
		const uint32_t marque = slot.marque.load(std::memory_order_relaxed);
		if ((marque & 1u) != 0) {
			// Ne devrait pas arriver : un seul fil capture. On repare plutot que de bloquer.
			slot.marque.store(marque + 1u, std::memory_order_release);
		}
		slot.marque.store(slot.marque.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
		const uint64_t ancienne = slot.witness.sequence;
		if (ancienne != 0 && ancienne != sequence) {
			m_counters.overwritten.fetch_add(1, std::memory_order_relaxed);
		}
		slot.witness.sequence = sequence;
		slot.witness.thread   = thread;
		std::memcpy(&slot.witness.state, &live, sizeof(State));
		slot.marque.store(slot.marque.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
		m_counters.captured.fetch_add(1, std::memory_order_relaxed);
	}

	[[nodiscard]] Verdict Validate(uint64_t sequence, const State& live) const {
		const Slot& slot = m_slots[SlotIndex(sequence)];
		Verdict     verdict;
		bool        stable = false;
		Witness<State> copie {};
		for (int essai = 0; essai < 4 && !stable; ++essai) {
			const uint32_t avant = slot.marque.load(std::memory_order_acquire);
			if ((avant & 1u) != 0) {
				continue;
			}
			copie = slot.witness;
			stable = slot.marque.load(std::memory_order_acquire) == avant;
			if (!stable) {
				m_counters.retries.fetch_add(1, std::memory_order_relaxed);
			}
		}
		if (!stable) {
			verdict = Verdict::Stale;
		} else if (copie.sequence == 0) {
			verdict = Verdict::Missing;
		} else if (copie.sequence != sequence) {
			verdict = Verdict::Stale;
		} else {
			verdict = Same {}(copie.state, live) ? Verdict::Match : Verdict::Diverged;
		}
		m_counters.Note(verdict);
		return verdict;
	}

	// Copie du temoin, pour le journal ou une comparaison differee. Renvoie false si absent ou perime.
	[[nodiscard]] bool Peek(uint64_t sequence, Witness<State>& out) const {
		const Slot& slot = m_slots[SlotIndex(sequence)];
		for (int essai = 0; essai < 4; ++essai) {
			const uint32_t avant = slot.marque.load(std::memory_order_acquire);
			if ((avant & 1u) != 0) {
				continue;
			}
			out = slot.witness;
			if (slot.marque.load(std::memory_order_acquire) == avant && out.sequence == sequence) {
				return true;
			}
		}
		return false;
	}

	void Reset() {
		for (Slot& slot : m_slots) {
			slot.marque.store(0, std::memory_order_relaxed);
			slot.witness = Witness<State> {};
		}
	}

	[[nodiscard]] const WitnessCounters& Counters() const { return m_counters; }
	[[nodiscard]] static constexpr size_t Size() { return Capacity; }

private:
	struct alignas(64) Slot {
		std::atomic<uint32_t> marque {0};
		Witness<State>        witness {};
	};

	[[nodiscard]] static size_t SlotIndex(uint64_t sequence) { return static_cast<size_t>(sequence & (Capacity - 1)); }

	std::array<Slot, Capacity> m_slots {};
	mutable WitnessCounters    m_counters;
};

// Auto-test du module : trois sequences, un ecart force, un recouvrement d'anneau, un temoin absent.
// Renvoie true si tous les verdicts sont ceux attendus. Ecrivain et lecteur sont ici le meme fil : ce
// test verifie la logique, pas la course (l'anneau la tolere par construction et la signale).
inline bool SelfTest() {
	struct Etat {
		uint64_t a = 0;
		uint32_t b = 0;
		// 4 octets de remplissage : le memcmp par defaut les compare, d'ou le comparateur ci-dessous.
	};
	struct EtatEqual {
		[[nodiscard]] bool operator()(const Etat& x, const Etat& y) const { return x.a == y.a && x.b == y.b; }
	};
	WitnessRing<Etat, EtatEqual, 8> ring;
	bool                 ok = true;

	auto attendre = [&ok](Verdict obtenu, Verdict attendu, const char* nom) {
		if (obtenu != attendu) {
			std::fprintf(stderr, "[aps5-spec] autotest %s : %s au lieu de %s\n", nom, VerdictName(obtenu),
			             VerdictName(attendu));
			ok = false;
		}
	};

	Etat un {};
	un.a = 1;
	un.b = 2;
	Etat deux {};
	deux.a = 1;
	deux.b = 3;

	// Absent avant toute capture.
	attendre(ring.Validate(1, un), Verdict::Missing, "absent");

	// Identique, puis diverge sur un seul octet.
	ring.Capture(1, un);
	attendre(ring.Validate(1, un), Verdict::Match, "identique");
	attendre(ring.Validate(1, deux), Verdict::Diverged, "diverge");

	// Sequence jamais capturee.
	attendre(ring.Validate(2, un), Verdict::Missing, "jamais capturee");

	// Recouvrement : la sequence 1 et la sequence 9 tombent dans le meme emplacement.
	ring.Capture(9, deux);
	attendre(ring.Validate(1, un), Verdict::Stale, "recouverte");
	attendre(ring.Validate(9, deux), Verdict::Match, "apres recouvrement");
	// Meme valeur logique, remplissage different : le comparateur champ par champ ne bronche pas.
	Etat meme {};
	meme.a = 1;
	attendre(ring.Validate(9, meme), Verdict::Diverged, "champ different");

	// Peek rend l'etat capture.
	Witness<Etat> vu;
	if (!ring.Peek(9, vu) || vu.state.b != 3 || vu.sequence != 9) {
		std::fprintf(stderr, "[aps5-spec] autotest peek : temoin inattendu\n");
		ok = false;
	}
	if (ring.Counters().overwritten.load() != 1) {
		std::fprintf(stderr, "[aps5-spec] autotest compteurs : recouvrements=%llu\n",
		             static_cast<unsigned long long>(ring.Counters().overwritten.load()));
		ok = false;
	}
	return ok;
}

} // namespace Libs::Graphics::Aps5Spec
