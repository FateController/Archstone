// [dirty-ring] etat et compteurs du levier slot 13. Voir dirtyRing.h pour le contrat.
//
// Ce fichier ne prend aucun verrou et n'alloue rien (l'anneau est un tableau statique construit
// au premier usage reel) : la publication est appelee depuis le fil GPU au moment ou un upload
// consomme le bit cpu_dirty (chemin chaud), le drain en tete de lot depuis le meme fil.
//
// v2 : la publication prend le XXH3-64 de la page par la VUE HOTE. C'est le seul endroit ou le
// contenu est lu, avec le re-hachage du drain. La vue invitee n'est JAMAIS lue ici (incident
// ab107e5 : faute dans le handler de faute = gel du fil de rendu).

#include "graphics/host_gpu/dirtyRing.h"

#include "graphics/host_gpu/pageManager.h"   // Aps5ProtectCallsExchange (instrumentation)
#include "kernel/memory.h"                   // FindBackingPointer (vue hote)

#include <xxhash.h>   // XXH3_64bits (deja utilise par [rearm-hash])

#include <chrono>
#include <cstdio>

namespace Libs::Graphics {

namespace {

struct DirtyRingCounters {
	std::atomic<uint64_t> published {0};
	std::atomic<uint64_t> drained {0};
	std::atomic<uint64_t> armed {0};
	std::atomic<uint64_t> hot {0};
	std::atomic<uint64_t> stale {0};
	std::atomic<uint64_t> dropped {0};
	std::atomic<uint64_t> drains {0};
	std::atomic<uint64_t> age_max {0};
	std::atomic<uint64_t> age_sum {0};
	std::atomic<uint64_t> dup {0};
	std::atomic<uint64_t> occupation_max {0};
	std::atomic<uint64_t> skipped_underflow {0};
	std::atomic<uint64_t> skipped_over_arm {0};
	std::atomic<uint64_t> faults {0};
	std::atomic<uint64_t> groups {0};
	std::atomic<uint64_t> incoherent {0};
	std::atomic<uint64_t> window_writes {0};   // fenetre_ecrites
	std::atomic<uint64_t> became_gpu {0};      // devenue_gpu
	std::atomic<uint64_t> gpu_conflict {0};    // conflit_gpu : ecart de hash sur page gpu_dirty
	std::atomic<uint64_t> verified {0};
	std::atomic<uint64_t> ns_hash_pub {0};
	std::atomic<uint64_t> ns_hash_drain {0};
	std::atomic<uint64_t> ns_drain {0};
};

DirtyRingCounters     g_counters;
std::atomic<uint32_t> g_drain_serial {0};

void NoteMax(std::atomic<uint64_t>& target, uint64_t value) noexcept {
	uint64_t current = target.load(std::memory_order_relaxed);
	while (value > current &&
	       !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {}
}

void NoteAdd(std::atomic<uint64_t>& target, uint64_t value) noexcept {
	if (value != 0) {
		target.fetch_add(value, std::memory_order_relaxed);
	}
}

} // namespace

DirtyRing& DirtyRingOfProcess() noexcept {
	static DirtyRing ring;   // construit au premier usage ; jamais detruit
	return ring;
}

bool Aps5DirtyRingPublishEnabled() noexcept {
	// Slot 7 (ceil-norearm) decide du meme armement : s'il est actif, il gagne. Les modes 2 et 3
	// laissent volontairement des pages propres en lecture-ecriture ; le drain les re-armerait.
	return Aps5TuneGet(DIRTY_RING_TUNE_SLOT) != 0 && Aps5TuneGet(7) == 0;
}

bool Aps5DirtyRingPairing() noexcept {
	static std::atomic<bool> latched {false};
	if (!latched.load(std::memory_order_relaxed) && Aps5DirtyRingPublishEnabled()) {
		latched.store(true, std::memory_order_relaxed);
	}
	return latched.load(std::memory_order_relaxed);
}

uint64_t Aps5DirtyRingHashPage(uint64_t vaddr) noexcept {
	// VUE HOTE uniquement. FindBackingPointer rend le pointeur de backing de l'etat courant
	// (cf. rearm-hash-f.md : MemoryObjectState::base + offset, sans passer par la vue invitee,
	// donc sans faute si la page est en lecture seule ou partiellement mappee).
	const void* backing = Libs::LibKernel::Memory::FindBackingPointer(vaddr, TRACKER_PAGE_SIZE);
	if (backing == nullptr) {
		return 0;   // non verifiable : la page ne sera pas differee / pas comparee
	}
	const uint64_t hash = XXH3_64bits(backing, TRACKER_PAGE_SIZE);
	// 0 est la sentinelle "non verifiable" : un XXH3 nul est replie sur 1. Les deux cotes
	// (publication et drain) appliquent exactement la meme regle, la comparaison reste valide.
	return hash == 0 ? 1 : hash;
}

bool Aps5DirtyRingPublish(uint64_t base, const RegionBits& mask, RegionBits& deferred_out) noexcept {
	deferred_out.Clear();
	// Passe 1 : quelles pages ont une vue hote ? Decide de ce qui peut etre differe ET verifie.
	// Une page sans vue hote garde le chemin synchrone : elle ne peut pas etre comparee au drain,
	// et la lire par la vue invitee est interdit (I9).
	RegionBits verifiable;
	uint32_t   pages = 0;
	for (const auto [first, last]: mask) {
		for (auto page = first; page < last; page++) {
			if (Libs::LibKernel::Memory::FindBackingPointer(base + page * TRACKER_PAGE_SIZE,
			                                                TRACKER_PAGE_SIZE) != nullptr) {
				verifiable.Set(page);
				pages++;
			}
		}
	}
	if (pages == 0) {
		return true;   // rien de differable : l'appelant arme tout de suite (comportement d'origine)
	}
	DirtyRing& ring = DirtyRingOfProcess();
	if (ring.FreeSlots() < pages) {
		// Invariant I5 : pas la place. On refuse AVANT de pousser quoi que ce soit, pour que
		// l'appelant arme la totalite du masque par l'ancien chemin sans doublon.
		NoteAdd(g_counters.dropped, pages);
		return false;
	}
	const uint32_t epoch = g_drain_serial.load(std::memory_order_relaxed);
	const auto     t0    = std::chrono::steady_clock::now();
	uint32_t       pushed = 0;
	// Passe 2 : hash + poussee. `pages` peut diminuer si un backing disparait entre les deux
	// passes (course avec un unmap) : la page repart alors par l'armement synchrone.
	for (const auto [first, last]: verifiable) {
		for (auto page = first; page < last; page++) {
			DirtyRingEntry entry;
			entry.page  = base + page * TRACKER_PAGE_SIZE;
			entry.hash  = Aps5DirtyRingHashPage(entry.page);
			entry.epoch = epoch;
			entry.kind  = static_cast<uint8_t>(DirtyRingKind::Arm);
			if (entry.hash == 0) {
				pages--;   // backing perdu entre les deux passes
				continue;
			}
			if (!ring.TryPush(entry)) {
				// Course perdue avec le consommateur : on degrade, et l'appelant arme tout de
				// suite. Les pages deja poussees seront re-armees au drain ; la garde
				// d'appariement de pageManager neutralise le doublon (I6), et un armement
				// idempotent n'emet aucun VirtualProtect (pageManager.cpp:370).
				NoteAdd(g_counters.published, pushed);
				NoteAdd(g_counters.dropped, pages - pushed);
				NoteMax(g_counters.occupation_max, ring.Size());
				NoteAdd(g_counters.ns_hash_pub,
				        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				                              std::chrono::steady_clock::now() - t0)
				                                  .count()));
				deferred_out.Clear();
				return false;
			}
			deferred_out.Set(page);
			pushed++;
		}
	}
	NoteAdd(g_counters.ns_hash_pub,
	        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                              std::chrono::steady_clock::now() - t0)
	                                  .count()));
	if (pushed != pages) {
		// Backing perdu en cours de route : les pages non poussees restent a armer tout de suite.
		NoteAdd(g_counters.dropped, pages - pushed);
	}
	NoteAdd(g_counters.published, pushed);
	NoteMax(g_counters.occupation_max, ring.Size());
	return true;
}

uint32_t Aps5DirtyRingPop(DirtyRingEntry* out, uint32_t max) noexcept {
	return DirtyRingOfProcess().Pop(out, max);
}

uint32_t Aps5DirtyRingSize() noexcept {
	return DirtyRingOfProcess().Size();
}

uint32_t Aps5DirtyRingOccupancy() noexcept {
	// A 0 depuis le demarrage, le latch est faux et l'anneau n'est meme pas construit : la ligne
	// de journal ne doit pas provoquer son allocation (contrainte "0 = aucun cout").
	if (!Aps5DirtyRingPairing()) {
		return 0;
	}
	return DirtyRingOfProcess().Size();
}

uint32_t Aps5DirtyRingBeginDrain() noexcept {
	return g_drain_serial.fetch_add(1, std::memory_order_relaxed) + 1;
}

void Aps5DirtyRingNoteDrain(const DirtyRingDrainStats& stats, uint64_t ns_total) noexcept {
	if (stats.popped == 0) {
		return;
	}
	// I8 verifie ICI, sur des valeurs calculees par un seul drain : la lecture du journal se fait
	// dans un autre bloc de compteurs et ne peut donc pas produire de faux positif en comparant
	// un "drainees" deja remis a zero a un "armees" pas encore compte.
	// `became_gpu` = filtrage AVANT armement : depuis v3 (B2) ces pages sont ARMEES en lecture
	// seule, donc deja comptees dans `armed` : le compteur est un sous-ensemble, pas une classe
	// disjointe, et il ne doit PAS entrer dans la somme. `became_gpu_late` / `gpu_conflict` =
	// page devenue GPU entre l'armement et la verification : egalement deja comptee dans `armed`.
	if (stats.armed + stats.hot + stats.stale + stats.dup != stats.popped) {
		g_counters.incoherent.fetch_add(1, std::memory_order_relaxed);
		std::fprintf(stderr,
		             "[dirty-ring] INCOHERENCE lues=%llu armees=%llu chaudes=%llu devenue_gpu=%llu "
		             "perimees=%llu doublons=%llu\n",
		             static_cast<unsigned long long>(stats.popped),
		             static_cast<unsigned long long>(stats.armed),
		             static_cast<unsigned long long>(stats.hot),
		             static_cast<unsigned long long>(stats.became_gpu),
		             static_cast<unsigned long long>(stats.stale),
		             static_cast<unsigned long long>(stats.dup));
		std::fflush(stderr);
	}
	g_counters.drains.fetch_add(1, std::memory_order_relaxed);
	g_counters.drained.fetch_add(stats.popped, std::memory_order_relaxed);
	g_counters.armed.fetch_add(stats.armed, std::memory_order_relaxed);
	g_counters.hot.fetch_add(stats.hot, std::memory_order_relaxed);
	g_counters.stale.fetch_add(stats.stale, std::memory_order_relaxed);
	g_counters.dup.fetch_add(stats.dup, std::memory_order_relaxed);
	g_counters.groups.fetch_add(stats.groups, std::memory_order_relaxed);
	g_counters.age_sum.fetch_add(stats.age_sum, std::memory_order_relaxed);
	g_counters.window_writes.fetch_add(stats.window_writes, std::memory_order_relaxed);
	g_counters.became_gpu.fetch_add(stats.became_gpu + stats.became_gpu_late,
	                                std::memory_order_relaxed);
	g_counters.gpu_conflict.fetch_add(stats.gpu_conflict, std::memory_order_relaxed);
	g_counters.verified.fetch_add(stats.verified, std::memory_order_relaxed);
	g_counters.ns_hash_drain.fetch_add(stats.ns_hash, std::memory_order_relaxed);
	g_counters.ns_drain.fetch_add(ns_total, std::memory_order_relaxed);
	NoteMax(g_counters.age_max, stats.max_age);
}

void Aps5DirtyRingNoteFault() noexcept {
	g_counters.faults.fetch_add(1, std::memory_order_relaxed);
}

void Aps5DirtyRingNoteSkippedUnderflow() noexcept {
	g_counters.skipped_underflow.fetch_add(1, std::memory_order_relaxed);
}

void Aps5DirtyRingNoteSkippedOverArm() noexcept {
	g_counters.skipped_over_arm.fetch_add(1, std::memory_order_relaxed);
}

uint64_t Aps5DirtyRingStat(int index) noexcept {
	switch (index) {
		case 0: return g_counters.published.load(std::memory_order_relaxed);
		case 1: return g_counters.drained.load(std::memory_order_relaxed);
		case 2: return g_counters.armed.load(std::memory_order_relaxed);
		case 3: return g_counters.hot.load(std::memory_order_relaxed);
		case 4: return g_counters.stale.load(std::memory_order_relaxed);
		case 5: return g_counters.dropped.load(std::memory_order_relaxed);
		case 6: return g_counters.drains.load(std::memory_order_relaxed);
		case 7: return g_counters.age_max.load(std::memory_order_relaxed);
		case 8: return g_counters.age_sum.load(std::memory_order_relaxed);
		case 9: return g_counters.occupation_max.load(std::memory_order_relaxed);
		case 10: return g_counters.skipped_underflow.load(std::memory_order_relaxed);
		case 11: return g_counters.skipped_over_arm.load(std::memory_order_relaxed);
		case 12: return g_counters.faults.load(std::memory_order_relaxed);
		case 13: return g_counters.groups.load(std::memory_order_relaxed);
		case 14: return g_counters.dup.load(std::memory_order_relaxed);
		case 15: return g_counters.incoherent.load(std::memory_order_relaxed);
		case 16: return g_counters.window_writes.load(std::memory_order_relaxed);
		case 17: return g_counters.became_gpu.load(std::memory_order_relaxed);
		case 18: return g_counters.verified.load(std::memory_order_relaxed);
		case 19: return g_counters.ns_hash_pub.load(std::memory_order_relaxed);
		case 20: return g_counters.ns_hash_drain.load(std::memory_order_relaxed);
		case 21: return g_counters.ns_drain.load(std::memory_order_relaxed);
		case 22: return g_counters.gpu_conflict.load(std::memory_order_relaxed);
		default: return 0;
	}
}

void Aps5DirtyRingLog(uint64_t flip) {
	constexpr double   Window = 300.0;   // cadence de NoteFlip (flip % 300 == 0)
	const auto         ex     = [](std::atomic<uint64_t>& counter) {
		return counter.exchange(0, std::memory_order_relaxed);
	};
	const uint64_t published = ex(g_counters.published);
	const uint64_t drained   = ex(g_counters.drained);
	const uint64_t armed     = ex(g_counters.armed);
	const uint64_t hot       = ex(g_counters.hot);
	const uint64_t stale     = ex(g_counters.stale);
	const uint64_t dup       = ex(g_counters.dup);
	const uint64_t dropped   = ex(g_counters.dropped);
	const uint64_t drains    = ex(g_counters.drains);
	const uint64_t age_max   = ex(g_counters.age_max);
	const uint64_t age_sum   = ex(g_counters.age_sum);
	const uint64_t occ_max   = ex(g_counters.occupation_max);
	const uint64_t underflow = ex(g_counters.skipped_underflow);
	const uint64_t over_arm  = ex(g_counters.skipped_over_arm);
	const uint64_t faults    = ex(g_counters.faults);
	const uint64_t groups    = ex(g_counters.groups);
	const uint64_t window    = ex(g_counters.window_writes);
	const uint64_t gpu       = ex(g_counters.became_gpu);
	const uint64_t conflict  = ex(g_counters.gpu_conflict);   // conflit_gpu (v3, B2)
	const uint64_t verified  = ex(g_counters.verified);
	const auto     us_img    = [](uint64_t ns) { return static_cast<double>(ns) / 1000.0 / Window; };
	const auto     per_img   = [](uint64_t value) { return static_cast<double>(value) / Window; };
	// Cout v2 : hash_pub (publication : resolution du backing + XXH3 + CAS, hors FilterRearm) et
	// hash_drain (re-hachage seul), plus drain_us (drain complet, VirtualProtect compris). Le
	// protocole de test rejette si hash_pub + hash_drain + drain depasse le gain VirtualProtect.
	const double hash_pub_us   = us_img(ex(g_counters.ns_hash_pub));
	const double hash_drain_us = us_img(ex(g_counters.ns_hash_drain));
	const double drain_us      = us_img(ex(g_counters.ns_drain));
	const uint64_t protect     = Aps5ProtectCallsExchange(0);
	// I8 est verifie par Aps5DirtyRingNoteDrain, drain par drain (valeurs locales) : ici on ne
	// fait que compter les violations de la fenetre, ce qui ne peut pas produire de faux positif.
	const uint64_t incoherent = ex(g_counters.incoherent);
	std::fprintf(stderr,
	             "[dirty-ring] mode=%d anneau=%u publiees=%llu (%.1f/img) drainees=%llu (%.1f/img) "
	             "armees=%llu (%.1f/img) par_appel=%.2f chaudes=%llu devenue_gpu=%llu conflit_gpu=%llu "
	             "fenetre_ecrites=%llu perimees=%llu doublons=%llu abandonnees=%llu "
	             "drains=%llu (%.1f/img) age_max=%llu lots age_moyen=%.2f lots occ_max=%u "
	             "garde_sous_flux=%llu garde_sur_arm=%llu verifiees=%llu fautes=%llu (%.1f/img) "
	             "incoherence=%llu hash_pub_us/img=%.2f hash_drain_us/img=%.2f drain_us/img=%.2f "
	             "vprotect=%llu (%.2f/img) vp1_echecs=%llu flips=%llu\n",
	             Aps5TuneGet(DIRTY_RING_TUNE_SLOT), Aps5DirtyRingOccupancy(),
	             static_cast<unsigned long long>(published), per_img(published),
	             static_cast<unsigned long long>(drained), per_img(drained),
	             static_cast<unsigned long long>(armed), per_img(armed),
	             groups != 0 ? static_cast<double>(armed) / static_cast<double>(groups) : 0.0,
	             static_cast<unsigned long long>(hot), static_cast<unsigned long long>(gpu),
	             static_cast<unsigned long long>(conflict),
	             static_cast<unsigned long long>(window),
	             static_cast<unsigned long long>(stale), static_cast<unsigned long long>(dup),
	             static_cast<unsigned long long>(dropped),
	             static_cast<unsigned long long>(drains), per_img(drains),
	             static_cast<unsigned long long>(age_max),
	             drained != 0 ? static_cast<double>(age_sum) / static_cast<double>(drained) : 0.0,
	             static_cast<unsigned>(occ_max), static_cast<unsigned long long>(underflow),
	             static_cast<unsigned long long>(over_arm),
	             static_cast<unsigned long long>(verified),
	             static_cast<unsigned long long>(faults), per_img(faults),
	             static_cast<unsigned long long>(incoherent), hash_pub_us, hash_drain_us,
	             drain_us, static_cast<unsigned long long>(protect), per_img(protect),
	             static_cast<unsigned long long>(Aps5VpArchStat(6)),
	             static_cast<unsigned long long>(flip));
	// [vp-arch] meme fenetre de stats que [dirty-ring] : rien n'est imprime tant que le levier
	// slot 15 est a 0 (defaut).
	if (Aps5TuneGet(15) != 0) {
		std::fprintf(stderr,
		             "[vp-arch] mode=%d attente_max=%llu videes=%llu octets_vides=%llu sans_reprot=%llu octets_sans=%llu "
		             "demap_refuses=%llu vp1_echecs=%llu vprotect=%llu (%.2f/img) vp_noyau=%llu (%.2f/img) fautes=%llu (%.2f/img)\n",
		             Aps5TuneGet(15),
		             static_cast<unsigned long long>(Aps5VpArchStat(0)),
		             static_cast<unsigned long long>(Aps5VpArchStat(1)),
		             static_cast<unsigned long long>(Aps5VpArchStat(2)),
		             static_cast<unsigned long long>(Aps5VpArchStat(3)),
		             static_cast<unsigned long long>(Aps5VpArchStat(4)),
		             static_cast<unsigned long long>(Aps5VpArchStat(5)),
		             static_cast<unsigned long long>(Aps5VpArchStat(6)),
		             static_cast<unsigned long long>(protect), per_img(protect),
		             static_cast<unsigned long long>(Aps5VpArchStat(7)), per_img(Aps5VpArchStat(7)),
		             static_cast<unsigned long long>(faults), per_img(faults));
	}
	std::fflush(stderr);
}

} // namespace Libs::Graphics
