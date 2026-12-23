#pragma once
// [aps5-speculation] Etape 7, premiere moitie : journal de plages pour la validation d'une traduction
// anticipee.
//
// Une traduction anticipee n'est valable que si la memoire invitée qu'elle a lue n'a pas bouge avant
// l'execution. Ce journal enregistre les plages lues pendant une passe, puis les confronte aux
// ecritures invitée survenues depuis : tant qu'aucune ecriture ne touche une plage lue, la traduction
// reste bonne ; des qu'une la touche, elle est perimee et doit etre refaite en ligne.
//
// Repris du mecanisme de ArchGPU (GPL-2.0-or-later, src/graphics/guest_gpu/speculation.cpp : plages
// lues, plages ecrites, validation) et reecrit sur notre Spec::RangeList (etape 2). Aucun appelant :
// rien de ce fichier n'est atteint tant que l'etape qui l'active n'existe pas.

#include "graphics/guest_gpu/speculation.h"

#include <atomic>
#include <cstdint>

namespace Libs::Graphics::Aps5Spec {

// Verdict d'une passe : propre (toutes les lectures sont intactes), perimee (au moins une a ete
// ecrite), ou vide (aucune lecture notee : rien a valider, la passe ne sert a rien).
enum class PassVerdict : uint8_t {
	Empty,
	Clean,
	Dirty,
};

inline const char* PassVerdictName(PassVerdict verdict) {
	switch (verdict) {
		case PassVerdict::Empty: return "vide";
		case PassVerdict::Clean: return "propre";
		case PassVerdict::Dirty: return "perimee";
	}
	return "?";
}

struct RangeCounters {
	std::atomic<uint64_t> passes {0};
	std::atomic<uint64_t> clean {0};
	std::atomic<uint64_t> dirty {0};
	std::atomic<uint64_t> empty {0};
	std::atomic<uint64_t> reads {0};
	std::atomic<uint64_t> writes {0};
	std::atomic<uint64_t> collisions {0};

	[[nodiscard]] bool Empty() const { return passes.load(std::memory_order_relaxed) == 0; }
};

// Journal d'une passe de traduction. Un seul fil ecrit (celui qui traduit) ; un seul lit (celui qui
// execute) apres publication. Pas de verrou : la coherence vient de l'ordre des appels, et Validate
// peut etre appele plusieurs fois sans consommer l'etat.
class RangeJournal final {
public:
	explicit RangeJournal(uint64_t sequence = 0) : m_sequence(sequence) {}

	void Begin(uint64_t sequence) {
		m_sequence = sequence;
		m_reads.Clear();
		m_writes.Clear();
		m_validated = false;
	}

	// Une plage lue par la traduction (registres, tables indirectes, index...).
	void NoteRead(uint64_t address, uint64_t size) {
		if (size == 0) {
			return;
		}
		m_reads.Insert(address, size);
		m_counters.reads.fetch_add(1, std::memory_order_relaxed);
	}

	// Une ecriture invitée survenue depuis : elle invalide les lectures qui la touchent.
	void NoteWrite(uint64_t address, uint64_t size) {
		if (size == 0) {
			return;
		}
		m_writes.Insert(address, size);
		m_counters.writes.fetch_add(1, std::memory_order_relaxed);
	}

	// Confronte une lecture aux ecritures deja notees.
	[[nodiscard]] bool ReadTouched(uint64_t address, uint64_t size) const { return m_writes.Touches(address, size); }

	// Verdict de la passe : toute lecture touchee par une ecriture rend la passe perimee. Compte une
	// passe par appel (les appels repetes sont utiles pour le journal, pas pour la logique).
	[[nodiscard]] PassVerdict Validate() {
		PassVerdict verdict;
		if (m_reads.Empty()) {
			verdict = PassVerdict::Empty;
		} else if (m_writes.Empty()) {
			verdict = PassVerdict::Clean;
		} else {
			bool touchee = false;
			for (const Range& lecture : m_reads.Ranges()) {
				if (m_writes.Touches(lecture.begin, lecture.Size())) {
					touchee = true;
					m_counters.collisions.fetch_add(1, std::memory_order_relaxed);
					break;
				}
			}
			verdict = touchee ? PassVerdict::Dirty : PassVerdict::Clean;
		}
		m_counters.passes.fetch_add(1, std::memory_order_relaxed);
		switch (verdict) {
			case PassVerdict::Clean: m_counters.clean.fetch_add(1, std::memory_order_relaxed); break;
			case PassVerdict::Dirty: m_counters.dirty.fetch_add(1, std::memory_order_relaxed); break;
			case PassVerdict::Empty: m_counters.empty.fetch_add(1, std::memory_order_relaxed); break;
		}
		m_validated = true;
		return verdict;
	}

	// Clot une passe : renvoie le nombre de plages distinctes et le total d'octets lus, puis remet le
	// journal a zero pour la passe suivante. C'est ce couple qui dimensionne le cout d'une validation.
	struct PassStats {
		uint64_t ranges = 0;
		uint64_t bytes  = 0;
	};

	[[nodiscard]] PassStats ClosePass() {
		PassStats stats;
		stats.ranges = m_reads.Count();
		for (const Range& lecture : m_reads.Ranges()) {
			stats.bytes += lecture.Size();
		}
		m_reads.Clear();
		m_writes.Clear();
		m_validated = false;
		return stats;
	}

	[[nodiscard]] uint64_t Sequence() const { return m_sequence; }
	[[nodiscard]] bool     Validated() const { return m_validated; }
	[[nodiscard]] const RangeList& Reads() const { return m_reads; }
	[[nodiscard]] const RangeList& Writes() const { return m_writes; }
	[[nodiscard]] const RangeCounters& Counters() const { return m_counters; }

private:
	uint64_t       m_sequence  = 0;
	bool           m_validated = false;
	RangeList      m_reads;
	RangeList      m_writes;
	mutable RangeCounters m_counters;
};

// Auto-test : les cas qui comptent (lecture isolee, ecriture ailleurs, ecriture qui chevauche, passe
// vide, ecriture annulee par une seconde passe). Renvoie true si tout est conforme.
inline bool RangeSelfTest() {
	bool ok = true;
	auto attendre = [&ok](PassVerdict obtenu, PassVerdict attendu, const char* nom) {
		if (obtenu != attendu) {
			std::fprintf(stderr, "[aps5-spec] autotest plages %s : %s au lieu de %s\n", nom,
			             PassVerdictName(obtenu), PassVerdictName(attendu));
			ok = false;
		}
	};

	RangeJournal journal(1);

	// Passe vide.
	attendre(journal.Validate(), PassVerdict::Empty, "vide");

	// Lecture seule, aucune ecriture : propre.
	journal.Begin(2);
	journal.NoteRead(0x1000, 0x100);
	attendre(journal.Validate(), PassVerdict::Clean, "lecture seule");

	// Ecriture ailleurs : toujours propre.
	journal.NoteWrite(0x8000, 0x10);
	attendre(journal.Validate(), PassVerdict::Clean, "ecriture ailleurs");

	// Ecriture qui chevauche la lecture, meme partiellement : perimee.
	journal.NoteWrite(0x10f0, 0x20);
	attendre(journal.Validate(), PassVerdict::Dirty, "chevauchement");

	// Deux lectures qui se touchent sont fusionnees en une seule plage.
	journal.Begin(3);
	journal.NoteRead(0x1000, 0x10);
	journal.NoteRead(0x1010, 0x10);
	if (journal.Reads().Count() != 1) {
		std::fprintf(stderr, "[aps5-spec] autotest plages fusion : %llu plage(s)\n",
		             static_cast<unsigned long long>(journal.Reads().Count()));
		ok = false;
	}
	// Une ecriture au bord exact (fin exclusive) ne touche pas la lecture.
	journal.NoteWrite(0x1020, 0x10);
	attendre(journal.Validate(), PassVerdict::Clean, "bord exact");

	// Une ecriture d'un octet au dernier octet lu touche bien.
	journal.NoteWrite(0x101f, 1);
	attendre(journal.Validate(), PassVerdict::Dirty, "dernier octet");

	// ReadTouched repond sans consommer.
	if (!journal.ReadTouched(0x1000, 0x20) || journal.ReadTouched(0x2000, 0x10)) {
		std::fprintf(stderr, "[aps5-spec] autotest plages ReadTouched faux\n");
		ok = false;
	}
	return ok;
}

} // namespace Libs::Graphics::Aps5Spec
