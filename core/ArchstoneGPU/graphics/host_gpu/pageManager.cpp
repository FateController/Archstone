#include "graphics/host_gpu/pageManager.h"

#include "phaseProf.h"   // [phase-prof] levier 35
#include "protOrigin.h"   // [prot-origin] levier 29

#include "common/alignment.h"
#include "common/logging/log.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/dirtyRing.h"   // [dirty-ring] garde d'appariement, compteurs
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/regionManager.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <xmmintrin.h>
#endif

#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Libs::Graphics {

// [ceil3] compteur des protections en ecriture sautees (levier ceil-norearm=3).
static std::atomic<uint64_t> g_aps5_prot_skipped {0};

uint64_t Aps5ProtectionsSkippedExchange(uint64_t value) {
	return g_aps5_prot_skipped.exchange(value, std::memory_order_relaxed);
}

// [dirty-ring] compteur d'appels VirtualProtect, toutes origines. Sert de verite terrain
// pour "VirtualProtect/image" dans les deux bras du levier (le compteur existe meme
// quand le levier est a 0 : c'est la mesure de reference).
static std::atomic<uint64_t> g_aps5_protect_calls {0};
static std::atomic<uint64_t> g_aps5_protect_bytes {0};

uint64_t Aps5ProtectCallsExchange(uint64_t value) noexcept {
	return g_aps5_protect_calls.exchange(value, std::memory_order_relaxed);
}

uint64_t Aps5ProtectBytesExchange(uint64_t value) noexcept {
	return g_aps5_protect_bytes.exchange(value, std::memory_order_relaxed);
}

// ---------------------------------------------------------------- lev34 no-prot-churn (moteur)
// Levier 34, slot 30 de Tune.cpp (env APS5_NO_PROT_CHURN, puis liaison\no-prot-churn.txt).
// 0 (defaut) = comportement strictement inchange : aucune table lue, aucun compteur.
// 1 = une pose de lecture seule sur une page ramenee en READWRITE il y a moins de 16 ms (une
// image a 60 Hz) ne sert a rien : elle est suivie de son retour en RW dans la meme image, donc
// elle ne peut attraper aucune ecriture CPU dans sa fenetre. On ne la pose pas du tout.
// La comptabilite des watchers reste intacte (seul l'appel de protection disparait), comme le
// fait deja ceil-norearm=3 pour les poses en ecriture.
#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
namespace lev34 {
constexpr int      kSlot      = 30;
constexpr uint64_t kFenetreMs = 16;   // une image a 60 Hz, ~2 images a 140 fps
constexpr unsigned kSlots     = 1u << 16;

struct Entry {
	std::atomic<uint64_t> key {~0ull};   // (page << 20) | (dernier retour en RW, ms, 20 bits)
};
Entry                 g_cache[kSlots];
std::atomic<uint64_t> g_poses_sautees {0};
std::atomic<uint64_t> g_pages_sautees {0};

inline bool On() { return Aps5TuneGet(kSlot) != 0; }

inline unsigned Slot(uint64_t page) {
	return static_cast<unsigned>(((page * 0x9E3779B97F4A7C15ull) >> 42) & (kSlots - 1));
}

inline uint64_t NowMs() { return static_cast<uint64_t>(GetTickCount64()); }

inline void NoteReadWrite(uint64_t vaddr, uint64_t size) {
	const uint64_t now = NowMs();
	for (uint64_t page = vaddr >> 12, last = (vaddr + size + 0xfff) >> 12; page < last; page++) {
		g_cache[Slot(page)].key.store((page << 20) | (now & 0xfffffull), std::memory_order_relaxed);
	}
}

inline bool RetourRecent(uint64_t vaddr, uint64_t size) {
	const uint64_t now = NowMs();
	for (uint64_t page = vaddr >> 12, last = (vaddr + size + 0xfff) >> 12; page < last; page++) {
		const uint64_t key = g_cache[Slot(page)].key.load(std::memory_order_relaxed);
		if ((key >> 20) != page) { return false; }
		const uint64_t ms = key & 0xfffffull;
		if (now < ms || now - ms > kFenetreMs) { return false; }
	}
	return true;
}

inline void Report() {
	const uint64_t n = g_poses_sautees.load(std::memory_order_relaxed);
	if ((n & 0x3ffu) != 0) { return; }   // une ligne toutes les 1024 poses sautees
	std::fprintf(stderr, "[lev34] poses RO sautees=%llu pages=%llu (retour RW < %llu ms)\n",
	             static_cast<unsigned long long>(n),
	             static_cast<unsigned long long>(g_pages_sautees.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(kFenetreMs));
	std::fflush(stderr);
}
} // namespace lev34
#else
namespace lev34 {
inline bool On() { return false; }
inline void NoteReadWrite(uint64_t, uint64_t) {}
inline bool RetourRecent(uint64_t, uint64_t) { return false; }
inline void Report() {}
} // namespace lev34
#endif

// ---------------------------------------------------------------- vp-merge-prof
// Instrumentation seule : on enregistre les (adresse, taille, droits) des appels
// VirtualProtect emis pendant un lot d'armement differe, puis on calcule ce que
// donnerait la fusion des plages contigues de memes droits. Rien n'est modifie.
namespace {
struct VpMergeRun {
	uint64_t address = 0;
	uint64_t size    = 0;
	int      perms   = 0;
};
thread_local std::vector<VpMergeRun> t_vpm_runs;
thread_local std::vector<VpMergeRun> t_vpm_frame;   // appels hors lot, cumules jusqu a la fin d image
thread_local bool                    t_vpm_active = false;
std::atomic<uint64_t>                g_vpm_lots {0};
std::atomic<uint64_t>                g_vpm_plages {0};
std::atomic<uint64_t>                g_vpm_pages {0};
std::atomic<uint64_t>                g_vpm_appels {0};
std::atomic<uint64_t>                g_vpm_apres {0};
std::atomic<uint64_t>                g_vpm_hors_lot {0};
std::atomic<uint64_t>                g_vpm_frames {0};
std::atomic<uint64_t>                g_vpm_frame_runs {0};
std::atomic<uint64_t>                g_vpm_frame_after {0};
std::atomic<uint64_t>                g_vpm_frame_max {0};
} // namespace

void Aps5VpMergeBegin() noexcept {
	t_vpm_runs.clear();
	t_vpm_active = true;
}

void Aps5VpMergeRange(uint64_t bytes) noexcept {
	g_vpm_plages.fetch_add(1, std::memory_order_relaxed);
	// PAGE_SIZE est un membre de Impl ; ici on est hors classe, la page invite fait 4 Kio.
	static constexpr uint64_t kVpmPageSize = 4096;
	g_vpm_pages.fetch_add(bytes / kVpmPageSize, std::memory_order_relaxed);
}

void Aps5VpMergeNoteRun(uint64_t address, uint64_t size, int perms) noexcept {
	if (!t_vpm_active) {
		g_vpm_hors_lot.fetch_add(1, std::memory_order_relaxed);
		if (t_vpm_frame.size() < 262144) { t_vpm_frame.push_back(VpMergeRun {address, size, perms}); }
		return;
	}
	g_vpm_appels.fetch_add(1, std::memory_order_relaxed);
	t_vpm_runs.push_back(VpMergeRun {address, size, perms});
}

void Aps5VpMergeEnd() noexcept {
	t_vpm_active = false;
	g_vpm_lots.fetch_add(1, std::memory_order_relaxed);
	if (t_vpm_runs.size() < 2) {
		g_vpm_apres.fetch_add(t_vpm_runs.size(), std::memory_order_relaxed);
		t_vpm_runs.clear();
		return;
	}
	std::sort(t_vpm_runs.begin(), t_vpm_runs.end(),
	          [](const VpMergeRun& a, const VpMergeRun& b) noexcept { return a.address < b.address; });
	uint64_t apres    = 1;
	uint64_t fin_cour = t_vpm_runs[0].address + t_vpm_runs[0].size;
	int      droits   = t_vpm_runs[0].perms;
	for (size_t i = 1; i < t_vpm_runs.size(); i++) {
		const auto& run = t_vpm_runs[i];
		if (run.address == fin_cour && run.perms == droits) {
			fin_cour = run.address + run.size;
		} else {
			apres++;
			fin_cour = run.address + run.size;
			droits   = run.perms;
		}
	}
	g_vpm_apres.fetch_add(apres, std::memory_order_relaxed);
	t_vpm_runs.clear();
}

// Fusionne un vecteur de plages triees par adresse quand elles sont contigues ET de memes droits.
static uint64_t VpMergeCount(std::vector<VpMergeRun>& runs) {
	if (runs.empty()) { return 0; }
	std::sort(runs.begin(), runs.end(),
	          [](const VpMergeRun& a, const VpMergeRun& b) noexcept { return a.address < b.address; });
	uint64_t total    = 1;
	uint64_t fin_cour = runs[0].address + runs[0].size;
	int      droits   = runs[0].perms;
	for (size_t i = 1; i < runs.size(); i++) {
		const auto& run = runs[i];
		if (run.address == fin_cour && run.perms == droits) {
			fin_cour = run.address + run.size;
		} else {
			total++;
			fin_cour = run.address + run.size;
			droits   = run.perms;
		}
	}
	return total;
}

// Appele une fois par image : mesure ce que donnerait la fusion de TOUS les appels
// Protect emis hors lot pendant l image (le chemin effectivement utilise au runtime).
void Aps5VpMergeFrame() noexcept {
	if (t_vpm_frame.empty()) { return; }
	const uint64_t appels = t_vpm_frame.size();
	const uint64_t apres  = VpMergeCount(t_vpm_frame);
	g_vpm_frames.fetch_add(1, std::memory_order_relaxed);
	g_vpm_frame_runs.fetch_add(appels, std::memory_order_relaxed);
	g_vpm_frame_after.fetch_add(apres, std::memory_order_relaxed);
	uint64_t ancien = g_vpm_frame_max.load(std::memory_order_relaxed);
	while (appels > ancien && !g_vpm_frame_max.compare_exchange_weak(ancien, appels, std::memory_order_relaxed)) {}
	t_vpm_frame.clear();
}

uint64_t Aps5VpMergeStat(int index) noexcept {
	switch (index) {
		case 0: return g_vpm_lots.load(std::memory_order_relaxed);
		case 1: return g_vpm_plages.load(std::memory_order_relaxed);
		case 2: return g_vpm_pages.load(std::memory_order_relaxed);
		case 3: return g_vpm_appels.load(std::memory_order_relaxed);
		case 4: return g_vpm_apres.load(std::memory_order_relaxed);
		case 5: return g_vpm_hors_lot.load(std::memory_order_relaxed);
		case 6: return g_vpm_frames.load(std::memory_order_relaxed);
		case 7: return g_vpm_frame_runs.load(std::memory_order_relaxed);
		case 8: return g_vpm_frame_after.load(std::memory_order_relaxed);
		case 9: return g_vpm_frame_max.load(std::memory_order_relaxed);
		// 10..32 : [dirty-ring], meme ordre que Aps5DirtyRingStat(0..22). 32 = 22 = conflit_gpu
		// (v3, B2) : libre dans l'arbre d'origine, 0..9 restant les compteurs vp-merge.
		case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17:
		case 18: case 19: case 20: case 21: case 22: case 23: case 24: case 25:
		case 26: case 27: case 28: case 29: case 30: case 31: case 32:
			return Aps5DirtyRingStat(index - 10);
		default: return 0;
	}
}

namespace {

constexpr uint64_t PAGE_SIZE    = TRACKER_PAGE_SIZE;
constexpr uint64_t REGION_SIZE  = TRACKER_REGION_SIZE;
constexpr uint64_t ADDRESS_SIZE = TRACKER_ADDRESS_SIZE;
constexpr uint64_t REGION_COUNT = ADDRESS_SIZE / REGION_SIZE;

constexpr uint64_t REGION_PAGES = REGION_SIZE / PAGE_SIZE;
constexpr uint64_t READ_GRANULE_SIZE  = 64 * 1024;
constexpr uint64_t READ_GRANULE_PAGES = READ_GRANULE_SIZE / PAGE_SIZE;

[[noreturn]] void Fatal(const char* format, ...) {
	char    text[1024];
	va_list args;
	va_start(args, format);
	std::vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	std::fprintf(stderr, "PageManager fatal: %s\n", text);
	std::fflush(stderr);
	Log::WriteToSessionLog(std::string("PageManager fatal: ") + text + "\n");
	Log::Flush();
	std::_Exit(322);
}

using SpinGuard = std::lock_guard<TrackingSpinLock>;

thread_local std::vector<PageManager::DeferredRange>* g_deferred_write_protect = nullptr;

// ---------------------------------------------------------------- vp-arch
// Adapte de ArchGPU (GPL-2.0-only), commit 30f04f7b.
// Levier slot 15 "vp-arch", defaut 0. Masque (numerotation de la v1, cf. liaison\vp-arch-note.md
// paragraphe 9) :
//   1 = protection de lecture differee sur le fil GPU (pages NoAccess regroupees, videes aux
//       points de synchronisation) -- EXPERIMENTAL : ne pas armer avant une nouvelle revue ;
//   2 = protections RW sautees pour une plage en cours de demap (SetUnmappingRange) ;
//   4 = un seul VirtualProtect par plage cote shim (MemoryBacking.cpp, plages toutes mappees).
// A 0, aucun de ces chemins n'est pris : Protect emet exactement l'appel systeme d'origine.
constexpr int VP_ARCH_SLOT       = 15;
constexpr int VP_ARCH_DEFER_READ = 1;
constexpr int VP_ARCH_UNMAP_SKIP = 2;

// Pages NoAccess en attente : disjointes et non adjacentes (une plage voisine etend la sienne).
//
// v2 -- deux courses de la v1, corrigees ici :
//   VK1 : la v1 differait tout appel NoAccess des que le bit 1 etait arme, sur N'IMPORTE quel
//         fil. Un fil qui ne vide jamais (faute invitee, fil de commande, mprotect invite)
//         laissait la plage en attente pour toujours : la page n'etait donc jamais protegee et
//         l'invitee lisait des donnees perimees au lieu de fauter. g_defer_read_protect est
//         desormais teste AVANT de differer : seul le fil qui l'a arme (le fil GPU) differe.
//   VK2 : la v1 gardait la liste en thread_local, donc FlushReadProtectOverlapping ne voyait que
//         la liste du fil appelant : le fil GPU differait NoAccess(X), le fil invitee remettait X
//         en RW sans rien vider (sa liste etait vide), puis le fil GPU vidait et posait NoAccess
//         sur une page sans watcher (faute sans proprietaire). La liste est globale et TOUT
//         Protect, de n'importe quel fil, applique d'abord les plages en attente qu'il recouvre,
//         sous le meme verrou que l'ajout : l'ordre NoAccess puis RW est preserve.
struct PendingReadProtect {
	uint64_t begin = 0;
	uint64_t end   = 0;
};
std::mutex                      g_read_protect_mutex;
std::vector<PendingReadProtect> g_read_protects;
// Nombre de plages en attente, lu sans verrou : a 0 (levier a 0, ou bit 1 jamais arme) Protect ne
// prend ni verrou ni liste. C'est ce qui rend le levier eteint inerte.
std::atomic<uint32_t> g_read_protect_pending {0};
// Arme par DeferReadProtection(true), sur le fil GPU : c'est ce drapeau, et non le levier, qui
// autorise le report (VK1).
thread_local bool     g_defer_read_protect = false;
// [vp-arch] Demap en cours sur ce fil (SetUnmappingRange). Par fil : le demap et les protections
// qu'il saute sont sur le meme fil.
thread_local uint64_t g_unmapping_begin = 0;
thread_local uint64_t g_unmapping_end   = 0;
// Un vidage de n'importe quel fil doit etre vu de tous : l'epoque est globale (VK2).
std::atomic<uint64_t> g_observation_epoch {0};

std::atomic<uint64_t> g_vk_pending_max {0};
std::atomic<uint64_t> g_vk_flush_calls {0};
std::atomic<uint64_t> g_vk_flush_bytes {0};
std::atomic<uint64_t> g_vk_unmap_skipped {0};
std::atomic<uint64_t> g_vk_unmap_bytes {0};
std::atomic<uint64_t> g_vk_unmap_refused {0};
// [vp-arch] bit 4 : compteurs tenus cote shim (MemoryBacking.cpp), meme DLL.
extern "C" uint64_t Aps5Vp1Echecs() noexcept;
extern "C" uint64_t Aps5VpSyscalls() noexcept;

// Un appel systeme de protection, compte comme avant ([dirty-ring]) : c'est la seule porte
// vers ProtectGuestHostMemory dans ce fichier.
void ProtectHostCounted(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode) noexcept {
	APS5_PHASE_SCOPE(kPageProt);   // [phase-prof] (e) protection de pages (chemin compte)
	g_aps5_protect_calls.fetch_add(1, std::memory_order_relaxed);
	g_aps5_protect_bytes.fetch_add(size, std::memory_order_relaxed);
	if (!Libs::LibKernel::Memory::ProtectGuestHostMemory(vaddr, size, mode)) {
		Fatal("address-space protection failed at 0x%016" PRIx64 ", mode=0x%08" PRIx32, vaddr,
		      static_cast<uint32_t>(mode));
	}
}

void ApplyPendingReadProtect(const PendingReadProtect& range) noexcept {
	ProtectHostCounted(range.begin, range.end - range.begin, Common::VirtualMemory::Mode::NoAccess);
	g_vk_flush_calls.fetch_add(1, std::memory_order_relaxed);
	g_vk_flush_bytes.fetch_add(range.end - range.begin, std::memory_order_relaxed);
}

// (Appelant tient g_read_protect_mutex.)
void FlushReadProtectLocked() noexcept {
	for (const auto& range: g_read_protects) ApplyPendingReadProtect(range);
	g_read_protects.clear();
	g_read_protect_pending.store(0, std::memory_order_relaxed);
}

void FlushReadProtect() noexcept {
	if (g_read_protect_pending.load(std::memory_order_relaxed) == 0) return;
	std::lock_guard lock(g_read_protect_mutex);
	FlushReadProtectLocked();
}

// Les plages en attente qui recouvrent [begin, end) d'abord : une protection de ces pages vient
// apres elles. Les pages des autres restent en attente (des protections de pages disjointes ne
// dependent pas de leur ordre). Verrou pris seulement si la liste n'est pas vide.
void FlushReadProtectOverlapping(uint64_t begin, uint64_t end) noexcept {
	if (g_read_protect_pending.load(std::memory_order_relaxed) == 0) return;
	std::lock_guard lock(g_read_protect_mutex);
	for (size_t i = 0; i < g_read_protects.size();) {
		if (g_read_protects[i].begin < end && begin < g_read_protects[i].end) {
			ApplyPendingReadProtect(g_read_protects[i]);
			g_read_protects[i] = g_read_protects.back();
			g_read_protects.pop_back();
		} else {
			++i;
		}
	}
	g_read_protect_pending.store(static_cast<uint32_t>(g_read_protects.size()), std::memory_order_relaxed);
}

// Une plage NoAccess rejoint les plages en attente : fusionnee avec celles qu'elle recouvre ou
// touche (un appel pour toutes).
void AddReadProtect(uint64_t begin, uint64_t end) noexcept {
	std::lock_guard lock(g_read_protect_mutex);
	for (size_t i = 0; i < g_read_protects.size();) {
		if (g_read_protects[i].begin <= end && begin <= g_read_protects[i].end) {
			begin              = std::min(begin, g_read_protects[i].begin);
			end                = std::max(end, g_read_protects[i].end);
			g_read_protects[i] = g_read_protects.back();
			g_read_protects.pop_back();
		} else {
			++i;
		}
	}
	g_read_protects.push_back({begin, end});
	const auto pending = static_cast<uint32_t>(g_read_protects.size());
	g_read_protect_pending.store(pending, std::memory_order_relaxed);
	uint64_t ancien = g_vk_pending_max.load(std::memory_order_relaxed);
	while (pending > ancien &&
	       !g_vk_pending_max.compare_exchange_weak(ancien, pending, std::memory_order_relaxed)) {
	}
}

void ValidateRange(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		Fatal("invalid range vaddr=0x%016" PRIx64 ", size=0x%016" PRIx64, vaddr, size);
	}
}

}

struct PageManager::Impl {
	struct PageState {
		uint8_t write_watchers  = 0;
		uint8_t access_watchers = 0;

		[[nodiscard]] Common::VirtualMemory::Mode Perms() const noexcept {
			if (access_watchers != 0) {
				return Common::VirtualMemory::Mode::NoAccess;
			}
			if (write_watchers != 0) {
				return Common::VirtualMemory::Mode::Read;
			}
			return Common::VirtualMemory::Mode::ReadWrite;
		}

		template <int delta, bool is_read>
		uint32_t AddDelta(uint64_t address) {
			static_assert(delta >= -1 && delta <= 1);
			if constexpr (is_read) {
				if constexpr (delta == 1) {
					if (access_watchers == UINT8_MAX) {
						Fatal("read-watcher overflow at 0x%016" PRIx64, address);
					}
					return ++access_watchers;
				} else if constexpr (delta == -1) {
					if (access_watchers == 0) {
						Fatal("read-watcher underflow at 0x%016" PRIx64, address);
					}
					return --access_watchers;
				} else {
					return access_watchers;
				}
			} else {
				if constexpr (delta == 1) {
					if (write_watchers == UINT8_MAX) {
						Fatal("write-watcher overflow at 0x%016" PRIx64, address);
					}
					return ++write_watchers;
				} else if constexpr (delta == -1) {
					if (write_watchers == 0) {
						Fatal("write-watcher underflow at 0x%016" PRIx64, address);
					}
					return --write_watchers;
				} else {
					return write_watchers;
				}
			}
		}
	};
	static_assert(sizeof(PageState) == 2);

	struct Region {
		TrackingSpinLock                    lock;
		std::array<PageState, REGION_PAGES> pages;
		std::array<std::atomic<uint8_t>, REGION_PAGES> read_hint {};
	};

	Impl() {
#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
		SYSTEM_INFO info {};
		GetSystemInfo(&info);
		if (info.dwPageSize != PAGE_SIZE) {
			Fatal("unsupported host page size 0x%08" PRIx32,
			      static_cast<uint32_t>(info.dwPageSize));
		}
#elif defined(__APPLE__)
		if (static_cast<uint64_t>(getpagesize()) != PAGE_SIZE) {
			Fatal("unsupported host page size 0x%08" PRIx32, static_cast<uint32_t>(getpagesize()));
		}
#else
		const auto host_page_size = ::sysconf(_SC_PAGESIZE);
		if (host_page_size < 0 || static_cast<uint64_t>(host_page_size) != PAGE_SIZE) {
			Fatal("unsupported host page size %ld", static_cast<long>(host_page_size));
		}
#endif
		regions = std::make_unique<std::atomic<Region*>[]>(REGION_COUNT);
	}

	~Impl() {
		for (const auto& region: region_storage) {
			SpinGuard lock(region->lock);
			for (auto& page: region->pages) {
				if (page.write_watchers != 0 || page.access_watchers != 0) {
					Fatal("destroyed with live page state");
				}
			}
		}
	}

	Region* FindRegion(uint64_t vaddr) const noexcept {
		return regions[vaddr / REGION_SIZE].load(std::memory_order_acquire);
	}

	Region* GetOrCreateRegion(uint64_t vaddr) {
		const auto index = vaddr / REGION_SIZE;
		if (auto* region = regions[index].load(std::memory_order_acquire); region != nullptr) {
			return region;
		}
		std::lock_guard lock(region_mutex);
		if (auto* region = regions[index].load(std::memory_order_acquire); region != nullptr) {
			return region;
		}
		auto  region = std::make_unique<Region>();
		auto* ptr    = region.get();
		region_storage.push_back(std::move(region));
		regions[index].store(ptr, std::memory_order_release);
		return ptr;
	}

	void Protect(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode) noexcept {
		// [lev34] pose RO d'une page revenue en RW dans la meme image : rien a poser, et rien a
		// defaire 200 us plus tard. Le retour en RW est note pour la prochaine pose RO.
		if (lev34::On()) {
			if (mode == Common::VirtualMemory::Mode::Read) {
				if (lev34::RetourRecent(vaddr, size)) {
					lev34::g_poses_sautees.fetch_add(1, std::memory_order_relaxed);
					lev34::g_pages_sautees.fetch_add((size + 0xfff) / PAGE_SIZE, std::memory_order_relaxed);
					lev34::Report();
					return;
				}
			} else if (mode == Common::VirtualMemory::Mode::ReadWrite) {
				lev34::NoteReadWrite(vaddr, size);
			}
		}
		// [prot-origin] levier 29 : on note qui protege, uniquement sur une pose de protection.
		if (mode != Common::VirtualMemory::Mode::ReadWrite) {
			const int site = Libs::Graphics::ProtOrigin::TlsSite();
			Libs::Graphics::ProtOrigin::NoteRange(
			    vaddr, size,
			    site >= 0 ? static_cast<Libs::Graphics::ProtOrigin::Site>(site)
			              : Libs::Graphics::ProtOrigin::kOther,
			    PAGE_SIZE);
		}
		// [vp-arch] levier slot 15 : a 0 (defaut) on tombe directement sur l'appel d'origine.
		const int vp_arch = Aps5TuneGet(VP_ARCH_SLOT);
		// VK1 : on ne differe que si CE fil a arme le report (DeferReadProtection, fil GPU). Sur
		// tout autre fil -- faute invitee, fil de commande, mprotect invite -- le levier arme ne
		// change rien : protection immediate, aucune page n'attend un vidage que ce fil ne fera
		// jamais.
		if ((vp_arch & VP_ARCH_DEFER_READ) != 0 && g_defer_read_protect &&
		    mode == Common::VirtualMemory::Mode::NoAccess) {
			// Protection de lecture du travail GPU : differee, fusionnee avec ses voisines.
			AddReadProtect(vaddr, vaddr + size);
			return;
		}
		const auto end = vaddr + size;
		const auto apply = [&] {
			if ((vp_arch & VP_ARCH_UNMAP_SKIP) != 0 && mode == Common::VirtualMemory::Mode::ReadWrite &&
			    g_unmapping_end > g_unmapping_begin && vaddr < g_unmapping_end && end > g_unmapping_begin) {
				// Demap en cours : la plage perd sa protection avec le demap, la reposer plage par
				// plage ne servirait a rien (SetUnmappingRange n'arme que les plages sans watcher
				// de lecture, donc aucune page NoAccess ne peut rester en place).
				if (vaddr < g_unmapping_begin) {
					ProtectHostCounted(vaddr, g_unmapping_begin - vaddr, mode);
				}
				if (end > g_unmapping_end) {
					ProtectHostCounted(g_unmapping_end, end - g_unmapping_end, mode);
				}
				g_vk_unmap_skipped.fetch_add(1, std::memory_order_relaxed);
				g_vk_unmap_bytes.fetch_add(size, std::memory_order_relaxed);
				return;
			}
			ProtectHostCounted(vaddr, size, mode);
		};
		// VK2 : les plages en attente que cette protection recouvre passent d'abord, de n'importe
		// quel fil, et sous le meme verrou que l'ajout. Sans cela le fil GPU pouvait vider une
		// plage apres que ce fil l'eut remise en RW, posant NoAccess sur une page sans watcher.
		// Condition Claude 12:20 : pas de chemin rapide. Le test "pending == 0" sans verrou se lit
		// sur une valeur qui peut etre perimee : l'autre fil peut ajouter une plage recouvrante
		// juste apres la lecture, l'appliquer ici en RW puis la voir vider en NoAccess par le fil
		// GPU -- exactement la course que VK2 corrige. On prend donc toujours le verrou (non
		// conteste : ~1 345 appels par image, cout mesure nul) et on vide ce qui recouvre.
		{
			std::lock_guard lock(g_read_protect_mutex);
			for (size_t i = 0; i < g_read_protects.size();) {
				if (g_read_protects[i].begin < end && vaddr < g_read_protects[i].end) {
					ApplyPendingReadProtect(g_read_protects[i]);
					g_read_protects[i] = g_read_protects.back();
					g_read_protects.pop_back();
				} else {
					++i;
				}
			}
			g_read_protect_pending.store(static_cast<uint32_t>(g_read_protects.size()),
			                             std::memory_order_relaxed);
			apply();
		}
	}

	template <bool track, bool is_read, bool masked>
	void UpdateRegionWatchers(Region& region, uint64_t base_addr, size_t first, size_t last,
	                          const RegionBits* mask = nullptr) {
		SpinGuard lock(region.lock);
		auto      perms                 = region.pages[first].Perms();
		uint64_t  range_begin           = 0;
		uint64_t  range_bytes           = 0;
		uint64_t  potential_range_bytes = 0;

		const auto release_pending = [&] {
			if (range_bytes != 0) {
				if (track && !is_read && g_deferred_write_protect != nullptr) {
					g_deferred_write_protect->push_back({base_addr + range_begin * PAGE_SIZE, range_bytes});
				} else {
					if constexpr (track && !is_read) {
						// [ceil3] norearm=3 : toute la comptabilite est conservee (les write_watchers
						// sont incrementes normalement) mais on ne pose PAS PAGE_READONLY : la page
						// reste en lecture-ecriture, aucune faute, donc aucun desarmement a venir
						// et aucun underflow. Donnees perimees acceptees (plafond pur, sans faute).
						if (Aps5TuneGet(7) == 3 && perms == Common::VirtualMemory::Mode::Read) {
							g_aps5_prot_skipped.fetch_add(range_bytes / PAGE_SIZE, std::memory_order_relaxed);
						} else {
							Aps5VpMergeNoteRun(base_addr + range_begin * PAGE_SIZE, range_bytes, static_cast<int>(perms));
							Protect(base_addr + range_begin * PAGE_SIZE, range_bytes, perms);
						}
					} else {
						Aps5VpMergeNoteRun(base_addr + range_begin * PAGE_SIZE, range_bytes, static_cast<int>(perms));
						Protect(base_addr + range_begin * PAGE_SIZE, range_bytes, perms);
					}
				}
				range_bytes           = 0;
				potential_range_bytes = 0;
			}
		};

		constexpr int delta = track ? 1 : -1;
		// [dirty-ring] garde d'appariement (levier slot 13, corrections 1 et 3). Avec l'armement
		// differe, l'increment (pose par le drain, plus tard) et le decrement (ouverture au
		// defaut CPU, tout de suite) ne sont plus dans le meme appel. Le compteur doit rester dans
		// {0,1} et chaque armement doit avoir exactement un desarmement, sinon :
		//   - decrement d'une page non surveillee -> Fatal "write-watcher underflow" ;
		//   - increment d'une page deja surveillee -> un seul desarmement pour deux armements,
		//     donc un underflow differe (et une page laissee protegee a tort).
		// On laisse donc la page telle quelle quand le compteur ne permet pas l'operation.
		// Aps5DirtyRingPairing() est un latch : inerte tant que le levier n'a jamais ete actif.
		//
		// v2 / point 5 de la revue -- "sale ET deja armee" (course entre le test du drain et
		// l'armement). Numeros de ligne : arbre d'origine, avant application du diff.
		//   1. ChangeState<Cpu,true> sur une page deja sale ne l'inclut PAS dans `changed`
		//      (regionManager.h:310, changed = RegionBits(~bits, start, end)) ; si la plage est
		//      entierement sale, UpdateProtection sort des la premiere ligne (regionManager.h:733),
		//      donc AUCUN AddDelta n'est emis et le compteur d'armement n'est pas touche.
		//   2. Si la page est sale ET armee, la consommation du bit la re-arme : cette garde saute
		//      l'increment (counter != 0), le compteur reste 1, et l'armement ne change pas les
		//      droits (new_perms == perms) donc n'emet AUCUN VirtualProtect.
		//   3. Le bit etant deja pose, l'upload aura bien lieu : aucune donnee n'est perdue ; au
		//      pire une faute supplementaire quand la page sera reellement reecrite.
		// Conclusion : la garde {0,1} tient dans tous les entrelacements, y compris celui que le
		// hash de v2 ne couvre pas (le hash couvre le CONTENU, pas l'etat du compteur).
		const bool pair = !is_read && Aps5DirtyRingPairing();
		for (size_t page_index = first; page_index < last; page_index++) {
			auto&      page    = region.pages[page_index];
			const auto address = base_addr + page_index * PAGE_SIZE;
			const bool update  = !masked || mask->Get(page_index);

			const auto old_perms = page.Perms();
			bool       apply     = update;
			if (pair && update) {
				const uint8_t counter = is_read ? page.access_watchers : page.write_watchers;
				if ((track && counter != 0) || (!track && counter == 0)) {
					apply = false;
					if constexpr (track) {
						Aps5DirtyRingNoteSkippedOverArm();
					} else {
						Aps5DirtyRingNoteSkippedUnderflow();
					}
				}
			}
			const auto new_count = apply ? page.AddDelta<delta, is_read>(address)
			                             : page.AddDelta<0, is_read>(address);
			const auto new_perms = page.Perms();
			if constexpr (is_read) {
				const bool faults = page.access_watchers != 0;
				if (faults) MarkReadGranule(address);
				region.read_hint[page_index].store(faults, std::memory_order_release);
			}

			if (new_perms != perms) [[unlikely]] {
				release_pending();
				perms = new_perms;
			} else if (range_bytes != 0) {
				potential_range_bytes += PAGE_SIZE;
			}

			if (!update) {
				continue;
			}

			const bool watcher_edge = (track && new_count == 1) || (!track && new_count == 0);
			if (watcher_edge && old_perms != new_perms) {
				if (range_bytes == 0) {
					range_begin           = page_index;
					potential_range_bytes = PAGE_SIZE;
				}
				range_bytes = potential_range_bytes;
			}
		}

		release_pending();
		if constexpr (is_read) SyncReadGranules(region, base_addr, first, last);
	}

	std::unique_ptr<std::atomic<uint64_t>[]> read_granules =
	    std::make_unique<std::atomic<uint64_t>[]>(ADDRESS_SIZE / READ_GRANULE_SIZE / 64);

	void MarkReadGranule(uint64_t address) noexcept {
		const auto granule = address / READ_GRANULE_SIZE;
		read_granules[granule / 64].fetch_or(uint64_t {1} << (granule % 64), std::memory_order_release);
	}

	void SyncReadGranules(const Region& region, uint64_t base_addr, size_t first, size_t last) noexcept {
		if (first >= last) return;
		for (size_t g = first / READ_GRANULE_PAGES; g <= (last - 1) / READ_GRANULE_PAGES; ++g) {
			bool any = false;
			for (size_t p = g * READ_GRANULE_PAGES; p < (g + 1) * READ_GRANULE_PAGES; ++p)
				any |= region.read_hint[p].load(std::memory_order_relaxed) != 0;
			const auto granule = base_addr / READ_GRANULE_SIZE + g;
			const auto bit     = uint64_t {1} << (granule % 64);
			if (any)
				read_granules[granule / 64].fetch_or(bit, std::memory_order_release);
			else if ((read_granules[granule / 64].load(std::memory_order_relaxed) & bit) != 0)
				read_granules[granule / 64].fetch_and(~bit, std::memory_order_release);
		}
	}

	[[nodiscard]] bool MayHaveReadWatchers(uint64_t vaddr, uint64_t last_byte) const noexcept {
		if (last_byte >= ADDRESS_SIZE) return true;
		for (auto g = vaddr / READ_GRANULE_SIZE; g <= last_byte / READ_GRANULE_SIZE; ++g)
			if (((read_granules[g / 64].load(std::memory_order_acquire) >> (g % 64)) & 1u) != 0) return true;
		return false;
	}

	// [vp-arch] Un watcher de lecture dans [begin, end) ? Filtre par granule de 64 Kio (aucun
	// verrou quand le granule est clair), puis verification exacte page par page des seuls
	// granules marques.
	[[nodiscard]] bool HasReadWatchersIn(uint64_t begin, uint64_t end) noexcept {
		for (auto at = begin; at < end;) {
			const auto granule = at / READ_GRANULE_SIZE;
			const auto until   = std::min(end, (granule + 1) * READ_GRANULE_SIZE);
			if (((read_granules[granule / 64].load(std::memory_order_acquire) >> (granule % 64)) & 1u) != 0) {
				for (auto page = at; page < until; page += PAGE_SIZE) {
					if (auto* region = FindRegion(page); region != nullptr) {
						SpinGuard lock(region->lock);
						if (region->pages[(page % REGION_SIZE) / PAGE_SIZE].access_watchers != 0) {
							return true;
						}
					}
				}
			}
			at = until;
		}
		return false;
	}

	void ReapplyProtection(uint64_t vaddr, uint64_t size) {
		Libs::Graphics::ProtOrigin::Scope origin(Libs::Graphics::ProtOrigin::kReapply);
		ValidateRange(vaddr, size);
		const auto begin = Common::AlignDown(vaddr, PAGE_SIZE);
		const auto end   = Common::AlignUp(vaddr + size, PAGE_SIZE);
		for (auto chunk_begin = begin; chunk_begin < end;) {
			const auto chunk_end   = std::min(end, Common::AlignUp(chunk_begin + 1, REGION_SIZE));
			const auto region_base = Common::AlignDown(chunk_begin, REGION_SIZE);
			if (auto* region = FindRegion(chunk_begin); region != nullptr) {
				SpinGuard  lock(region->lock);
				const auto first     = static_cast<size_t>((chunk_begin - region_base) / PAGE_SIZE);
				const auto last      = static_cast<size_t>((chunk_end - region_base) / PAGE_SIZE);
				size_t     run_begin = first;
				auto       run_perms = Common::VirtualMemory::Mode::ReadWrite;
				bool       in_run    = false;
				for (size_t page_index = first; page_index <= last; page_index++) {
					const bool watched = page_index < last && (region->pages[page_index].write_watchers != 0 ||
					                                           region->pages[page_index].access_watchers != 0);
					const auto perms   = watched ? region->pages[page_index].Perms() : run_perms;
					if (in_run && (!watched || perms != run_perms)) {
						Aps5VpMergeNoteRun(region_base + run_begin * PAGE_SIZE, (page_index - run_begin) * PAGE_SIZE,
						                   static_cast<int>(run_perms));
						Protect(region_base + run_begin * PAGE_SIZE, (page_index - run_begin) * PAGE_SIZE, run_perms);
						in_run = false;
					}
					if (watched && !in_run) {
						run_begin = page_index;
						run_perms = perms;
						in_run    = true;
					}
				}
			}
			chunk_begin = chunk_end;
		}
	}

	template <bool track, bool is_read>
	void UpdatePageWatchers(uint64_t vaddr, uint64_t size) {
		Libs::Graphics::ProtOrigin::Scope origin(Libs::Graphics::ProtOrigin::kPageWatchers);
		ValidateRange(vaddr, size);
		const auto begin = Common::AlignDown(vaddr, PAGE_SIZE);
		const auto end   = Common::AlignUp(vaddr + size, PAGE_SIZE);
		for (auto chunk_begin = begin; chunk_begin < end;) {
			const auto chunk_end = std::min(end, Common::AlignUp(chunk_begin + 1, REGION_SIZE));
			const auto region_base = Common::AlignDown(chunk_begin, REGION_SIZE);
			auto*      region = track ? GetOrCreateRegion(chunk_begin) : FindRegion(chunk_begin);
			if (region == nullptr) {
				Fatal("untracking unknown page 0x%016" PRIx64, chunk_begin);
			}
			const auto first = static_cast<size_t>((chunk_begin - region_base) / PAGE_SIZE);
			const auto last  = static_cast<size_t>((chunk_end - region_base) / PAGE_SIZE);
			UpdateRegionWatchers<track, is_read, false>(*region, region_base, first, last);
			chunk_begin = chunk_end;
		}
	}

	std::unique_ptr<std::atomic<Region*>[]> regions;
	std::vector<std::unique_ptr<Region>>    region_storage;
	std::mutex                              region_mutex;
};

static_assert(std::atomic<void*>::is_always_lock_free);

PageManager::PageManager(): m_impl(std::make_unique<Impl>()) {}

PageManager::~PageManager() = default;

const std::atomic<uint64_t>* PageManager::ReadGranules() const noexcept {
	static_assert(READ_GRANULE_SIZE == uint64_t {1} << READ_GRANULE_BITS);
	return m_impl->read_granules.get();
}

bool PageManager::HasReadWatchers(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) return false;
	if (!m_impl->MayHaveReadWatchers(vaddr, vaddr + size - 1)) return false;
	const auto end = Common::AlignDown(vaddr + size - 1, PAGE_SIZE);
	for (auto page = Common::AlignDown(vaddr, PAGE_SIZE);; page += PAGE_SIZE) {
		if (const auto* region = m_impl->FindRegion(page);
		    region != nullptr &&
		    region->read_hint[(page % REGION_SIZE) / PAGE_SIZE].load(std::memory_order_acquire))
			return true;
		if (page == end) return false;
	}
}

bool PageManager::IsWatched(uint64_t vaddr) const {
	auto* region = m_impl->FindRegion(vaddr);
	if (region == nullptr) {
		return false;
	}
	const auto page = static_cast<size_t>((vaddr % REGION_SIZE) / PAGE_SIZE);
	SpinGuard  lock(region->lock);
	return region->pages[page].write_watchers != 0 || region->pages[page].access_watchers != 0;
}

bool PageManager::WatchedSpan(uint64_t vaddr, uint64_t size, uint64_t* first, uint64_t* end) const noexcept {
	bool           any  = false;
	const uint64_t stop = UINT64_MAX - vaddr < size ? UINT64_MAX : vaddr + size;
	for (uint64_t at = Common::AlignDown(vaddr, PAGE_SIZE); at < stop && at < ADDRESS_SIZE;) {
		const uint64_t until = std::min(stop, (at / REGION_SIZE + 1) * REGION_SIZE);
		if (auto* region = m_impl->FindRegion(at); region != nullptr) {
			SpinGuard lock(region->lock);
			for (uint64_t page = at; page < until; page += PAGE_SIZE) {
				const auto& state = region->pages[(page % REGION_SIZE) / PAGE_SIZE];
				if (state.write_watchers == 0 && state.access_watchers == 0) continue;
				if (!any) *first = page;
				any  = true;
				*end = page + PAGE_SIZE;
			}
		}
		at = until;
	}
	return any;
}

bool PageManager::AllowExecute(uint64_t vaddr) {
	using Mode   = Common::VirtualMemory::Mode;
	auto* region = m_impl->FindRegion(vaddr);
	if (region == nullptr) {
		return false;
	}
	const auto page = static_cast<size_t>((vaddr % REGION_SIZE) / PAGE_SIZE);
	SpinGuard  lock(region->lock);
	const auto perms = region->pages[page].Perms();
	if (perms == Mode::NoAccess) {
		return false;
	}
	APS5_PHASE_SCOPE(kPageProt);   // [phase-prof] (e) protection de pages (AllowExecute)
	return Libs::LibKernel::Memory::ProtectGuestHostMemory(
	    Common::AlignDown(vaddr, PAGE_SIZE), PAGE_SIZE,
	    static_cast<Mode>(static_cast<uint32_t>(perms) | static_cast<uint32_t>(Mode::Execute)));
}

void PageManager::SetDeferredWriteProtectSink(std::vector<DeferredRange>* sink) noexcept {
	g_deferred_write_protect = sink;
}

void PageManager::DeferReadProtection(bool on) noexcept {
	if (!on) {
		// (Liste globale : on vide tout, pas seulement ce que ce fil aurait laisse -- un vidage
		// doit valoir pour tous les fils.)
		FlushReadProtect();
		g_observation_epoch.fetch_add(1, std::memory_order_relaxed);
	}
	g_defer_read_protect = on;
}

void PageManager::FlushDeferredProtection() noexcept {
	FlushReadProtect();
	g_observation_epoch.fetch_add(1, std::memory_order_relaxed);
}

uint64_t PageManager::ObservationEpoch() noexcept {
	return g_observation_epoch.load(std::memory_order_relaxed);
}

void PageManager::SetUnmappingRange(uint64_t begin, uint64_t end) noexcept {
	if (end == 0 || end <= begin || (Aps5TuneGet(VP_ARCH_SLOT) & VP_ARCH_UNMAP_SKIP) == 0) {
		g_unmapping_begin = 0;
		g_unmapping_end   = 0;
		return;
	}
	// v2 : une plage differee qui recouvre [begin, end) doit etre appliquee AVANT le demap, sinon
	// le vidage ulterieur protegerait de la memoire demontee. Verrou de liste pris et rendu ici,
	// avant les verrous de region de HasReadWatchersIn : l'ordre est toujours region -> liste.
	FlushReadProtectOverlapping(begin, end);
	// Une page NoAccess laissee en place serait une faute en boucle a la reconstruction de la vue :
	// le saut n'est arme que si aucun watcher de lecture ne couvre la plage. Rien n'arme de watcher
	// pendant un demap, donc l'etat lu ici vaut pour toute la duree du demap.
	if (m_impl->HasReadWatchersIn(begin, end)) {
		g_vk_unmap_refused.fetch_add(1, std::memory_order_relaxed);
		g_unmapping_begin = 0;
		g_unmapping_end   = 0;
		return;
	}
	g_unmapping_begin = begin;
	g_unmapping_end   = end;
}

void PageManager::ReapplyProtection(uint64_t vaddr, uint64_t size) {
	m_impl->ReapplyProtection(vaddr, size);
}

template <bool track, bool is_read>
void PageManager::UpdatePageWatchers(uint64_t vaddr, uint64_t size) {
	m_impl->UpdatePageWatchers<track, is_read>(vaddr, size);
}

template void PageManager::UpdatePageWatchers<true, true>(uint64_t, uint64_t);
template void PageManager::UpdatePageWatchers<true, false>(uint64_t, uint64_t);
template void PageManager::UpdatePageWatchers<false, true>(uint64_t, uint64_t);
template void PageManager::UpdatePageWatchers<false, false>(uint64_t, uint64_t);

template <bool track, bool is_read>
void PageManager::UpdatePageWatchersForRegion(uint64_t base_addr, RegionBits& mask) {
	const auto start_range = mask.FirstRange();
	const auto end_range   = mask.LastRange();
	const auto first       = start_range.first;
	const auto last        = end_range.second;
	if (start_range.second == end_range.second) {
		m_impl->UpdatePageWatchers<track, is_read>(base_addr + first * PAGE_SIZE,
		                                           (last - first) * PAGE_SIZE);
		return;
	}

	auto* region = track ? m_impl->GetOrCreateRegion(base_addr) : m_impl->FindRegion(base_addr);
	if (region == nullptr) {
		Fatal("untracking unknown region 0x%016" PRIx64, base_addr);
	}
	m_impl->UpdateRegionWatchers<track, is_read, true>(*region, base_addr, first, last, &mask);
}

template void PageManager::UpdatePageWatchersForRegion<true, true>(uint64_t, RegionBits&);
template void PageManager::UpdatePageWatchersForRegion<true, false>(uint64_t, RegionBits&);
template void PageManager::UpdatePageWatchersForRegion<false, true>(uint64_t, RegionBits&);
template void PageManager::UpdatePageWatchersForRegion<false, false>(uint64_t, RegionBits&);

uint64_t Aps5VpArchStat(int index) noexcept {
	switch (index) {
		case 0: return g_vk_pending_max.load(std::memory_order_relaxed);
		case 1: return g_vk_flush_calls.load(std::memory_order_relaxed);
		case 2: return g_vk_flush_bytes.load(std::memory_order_relaxed);
		case 3: return g_vk_unmap_skipped.load(std::memory_order_relaxed);
		case 4: return g_vk_unmap_bytes.load(std::memory_order_relaxed);
		case 5: return g_vk_unmap_refused.load(std::memory_order_relaxed);
		case 6: return Aps5Vp1Echecs();
		case 7: return Aps5VpSyscalls();
		default: return 0;
	}
}

}
