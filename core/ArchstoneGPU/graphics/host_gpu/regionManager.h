#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_REGIONMANAGER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_REGIONMANAGER_H_

#include "common/assert.h"
#include "protOrigin.h"   // [prot-origin] levier 29
#include "common/threads.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/dirtyRing.h"   // [dirty-ring] anneau des armements differes
#include "graphics/host_gpu/bdaDirtyRegions.h"
#include "graphics/host_gpu/hostMemory.h"
#include <xxhash.h>   // [rearm-hash] XXH3 par page

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <xmmintrin.h>
#endif

#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
#include <windows.h>
#pragma comment(lib, "Synchronization.lib")
#undef min
#undef max
#undef MemoryBarrier
#elif defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Libs::Graphics {

// [lock-prof] levier APS5_LOCK_PROF=1 (Claude 15/12, piste D6) : temps passe a ATTENDRE un TrackingSpinLock
// (chemin LockSlow seulement : la prise sans contention n'est pas touchee). 0/absent = inerte.
// Rapport toutes les 5 s par module (AgcDriver, libkernel...) : attentes, ms, part dans le gestionnaire de fautes.
namespace Aps5LockProf {
#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
inline bool On() noexcept {
	static const bool on = [] {
		const char* v = std::getenv("APS5_LOCK_PROF");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}
inline uint64_t NowNs() noexcept {
	static const double k = [] {
		LARGE_INTEGER f {};
		QueryPerformanceFrequency(&f);
		return 1e9 / static_cast<double>(f.QuadPart);
	}();
	LARGE_INTEGER c {};
	QueryPerformanceCounter(&c);
	return static_cast<uint64_t>(static_cast<double>(c.QuadPart) * k);
}
struct Stats {
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> ns {0};
	std::atomic<uint64_t> n_fault {0};
	std::atomic<uint64_t> ns_fault {0};
	std::atomic<uint64_t> max_ns {0};
	std::atomic<uint64_t> next {0};
	std::atomic<uint64_t> t0 {0};
};
inline Stats             g_stats;
inline thread_local int  t_in_fault = 0;
inline void Report(uint64_t now) noexcept {
	uint64_t due = g_stats.next.load(std::memory_order_relaxed);
	if (due == 0) {
		if (g_stats.next.compare_exchange_strong(due, now + 5'000'000'000ull)) g_stats.t0.store(now);
		return;
	}
	if (now < due || !g_stats.next.compare_exchange_strong(due, now + 5'000'000'000ull)) return;
	char        name[MAX_PATH] = "?";
	HMODULE     mod            = nullptr;
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       reinterpret_cast<LPCSTR>(&g_stats), &mod) && mod != nullptr) {
		GetModuleFileNameA(mod, name, sizeof(name));
	}
	const char* base = std::strrchr(name, '\\');
	std::fprintf(stderr,
	             "[lock-prof] mod=%s t=%llus fenetre=5s attentes=%llu en_faute=%llu attente_ms=%.1f en_faute_ms=%.1f max_us=%llu\n",
	             base != nullptr ? base + 1 : name, static_cast<unsigned long long>((now - g_stats.t0.load()) / 1'000'000'000ull),
	             static_cast<unsigned long long>(g_stats.n.exchange(0)), static_cast<unsigned long long>(g_stats.n_fault.exchange(0)),
	             static_cast<double>(g_stats.ns.exchange(0)) / 1e6, static_cast<double>(g_stats.ns_fault.exchange(0)) / 1e6,
	             static_cast<unsigned long long>(g_stats.max_ns.exchange(0) / 1000));
	std::fflush(stderr);
}
inline void Note(uint64_t t0) noexcept {
	const uint64_t now = NowNs();
	const uint64_t dt  = now - t0;
	g_stats.n.fetch_add(1, std::memory_order_relaxed);
	g_stats.ns.fetch_add(dt, std::memory_order_relaxed);
	if (t_in_fault != 0) {
		g_stats.n_fault.fetch_add(1, std::memory_order_relaxed);
		g_stats.ns_fault.fetch_add(dt, std::memory_order_relaxed);
	}
	uint64_t m = g_stats.max_ns.load(std::memory_order_relaxed);
	while (dt > m && !g_stats.max_ns.compare_exchange_weak(m, dt, std::memory_order_relaxed)) {}
	Report(now);
}
#else
inline bool     On() noexcept { return false; }
inline uint64_t NowNs() noexcept { return 0; }
inline void     Note(uint64_t) noexcept {}
inline thread_local int t_in_fault = 0;
#endif
}   // namespace Aps5LockProf

class TrackingSpinLock final {
public:
	void lock() noexcept {
		const auto thread = CurrentThread();
		if (m_state.exchange(1, std::memory_order_acquire) != 0) [[unlikely]] {
			LockSlow(thread);
		}
		m_owner.store(thread, std::memory_order_relaxed);
	}
	void unlock() noexcept {
		EXIT_NOT_IMPLEMENTED(m_owner.load(std::memory_order_relaxed) != CurrentThread());
		m_owner.store(0, std::memory_order_relaxed);
		m_state.store(0, std::memory_order_seq_cst);
		if (m_sleepers.load(std::memory_order_seq_cst) != 0) [[unlikely]] {
			WakeSleeper();
		}
	}

private:
	static constexpr uint32_t SpinRounds = 4096;

#if defined(_MSC_VER) && !defined(__clang__)
	__declspec(noinline)
#else
	[[gnu::noinline]]
#endif
	void LockSlow(uint32_t thread) noexcept {
		const bool own_core = Common::Thread::HasReservedCore();
		const uint64_t lock_prof_t0 = Aps5LockProf::On() ? Aps5LockProf::NowNs() : 0;   // [lock-prof]
		for (uint32_t round = 0;; round++) {
			EXIT_NOT_IMPLEMENTED(m_owner.load(std::memory_order_relaxed) == thread);
			if (round < SpinRounds || own_core) {
#if defined(__x86_64__) || defined(_M_X64)
				_mm_pause();
#elif defined(_M_ARM64)
				__yield();
#elif defined(__aarch64__)
				asm volatile("yield");
#endif
			} else {
				m_sleepers.fetch_add(1, std::memory_order_seq_cst);
				SleepWhileHeld();
				m_sleepers.fetch_sub(1, std::memory_order_relaxed);
			}
			if (m_state.load(std::memory_order_relaxed) == 0 &&
			    m_state.exchange(1, std::memory_order_acquire) == 0) {
				if (lock_prof_t0 != 0) { Aps5LockProf::Note(lock_prof_t0); }   // [lock-prof]
				return;
			}
		}
	}

	void SleepWhileHeld() noexcept {
#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
		uint32_t held = 1;
		(void)::WaitOnAddress(&m_state, &held, sizeof(held), 1);
#else
		std::this_thread::yield();
#endif
	}

	void WakeSleeper() noexcept {
#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
		::WakeByAddressSingle(&m_state);
#endif
	}

	static uint32_t CurrentThread() noexcept {
#if ARCH_PLATFORM == ARCH_PLATFORM_WINDOWS
		static thread_local const uint32_t tid = GetCurrentThreadId();
		return tid;
#elif defined(__APPLE__)
		static thread_local const uint32_t tid =
		    static_cast<uint32_t>(pthread_mach_thread_np(pthread_self()));
		return tid;
#elif defined(__linux__)
		static thread_local const uint32_t tid = static_cast<uint32_t>(::syscall(SYS_gettid));
		return tid;
#else
		EXIT("region tracking thread identity is unsupported on this platform\n");
#endif
	}

	std::atomic_uint32_t m_state {0};
	std::atomic_uint32_t m_owner {0};
	std::atomic_uint32_t m_sleepers {0};
};

static_assert(std::atomic_uint32_t::is_always_lock_free);

extern "C" int Aps5TuneGet(int slot);   // Tune.cpp (leviers en direct)
extern "C" uint64_t Aps5CurrentFrame();     // Attentes.cpp (compteur d images)

// ---------------------------------------------------------------- hot-pages (levier 27 v2)
// Une page ecrite par le CPU K=3 images de suite reste CPU-sale a la consommation : on ne
// l'efface pas de m_cpu_dirty et on ne la re-protege pas. Elle est donc re-televersee depuis la
// memoire invitee a chaque usage GPU. Si elle n'a plus ete ecrite pendant N=60 images, elle est
// re-protegee comme les autres (et refautera si elle est encore chaude). Le suivi GPU-sale
// (NOACCESS + readback) n'est pas touche. A 0 : aucune table, aucun compteur.
// Credit : principe repris de ArchGPU (PageManager, GPL-2).
inline std::atomic<uint64_t> g_hot_skips {0};
inline std::atomic<uint64_t> g_hot_pages {0};


class RegionManager final {
public:
	RegionManager(PageManager& page_manager, uint64_t cpu_addr)
	    : m_page_manager(page_manager), m_cpu_addr(cpu_addr) {
		// rearm-hash-e : plus de pointeur statique vers une instance (il pointait sur la
		// DERNIERE region construite, pas sur le proprietaire de la page).
		m_cpu_dirty.Fill();
		for (auto& written: m_cpu_written) {
			written.Fill();
		}
		s_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
		// allocation PARESSEUSE : faite au premier FilterRearm quand le mode passe a != 0,
		// sinon les regions creees en mode 0 ne seraient jamais couvertes.
	}

	[[nodiscard]] static uint64_t CpuDirtyEpoch() {
		return s_cpu_dirty_epoch.load(std::memory_order_acquire);
	}

	[[nodiscard]] uint64_t RegionCpuDirtyEpoch() const {
		return m_cpu_dirty_epoch.load(std::memory_order_acquire);
	}

	// [dirty-ring] etat d'une page pour le drain : "encore sale, donc pas encore
	// televersee". A APPELER SOUS lock (le drain prend le verrou court, teste, relache
	// avant d'armer : TrackingSpinLock est NON recursif).
	[[nodiscard]] bool IsCpuDirtyPage(size_t page) const noexcept {
		return page < TRACKER_REGION_PAGES && m_cpu_dirty.Get(page);
	}

	// [dirty-ring] v3 / bloquant B2 : page passee gpu_dirty entre la publication et le drain.
	// Le drain l'ARME en lecture seule comme les autres (compteur "devenue_gpu" conserve, il ne
	// pilote plus l'armement) : la laisser non armee la rendait invisible au CPU apres son
	// readback, donc les ecritures suivantes n'etaient plus vues. Armer en lecture seule ne pose
	// aucun bit, donc ne peut pas ouvrir l'EXIT "CPU dirty state conflicts with GPU dirty state".
	// Ce predicat sert au drain a NE PAS appeler ChangeState<Cpu,true> sur une telle page
	// (compteur "conflit_gpu") : l'EXIT est impossible par construction.
	// A APPELER SOUS lock, comme IsCpuDirtyPage : sous ce verrou la valeur est exacte (tous les
	// ecrivains de m_gpu_dirty passent par ChangeState sous manager->lock, cf. memoryTracker.cpp
	// MarkRegionAsCpuModified / UnmarkRegionAsGpuModified).
	[[nodiscard]] bool IsGpuDirtyPage(size_t page) const noexcept {
		return page < TRACKER_REGION_PAGES && m_gpu_dirty.Get(page);
	}

	[[nodiscard]] uint64_t CpuModificationEpoch() const {
		if (m_deferred_protects.load(std::memory_order_acquire) != 0) return 0;
		return m_cpu_dirty_epoch.load(std::memory_order_acquire) + m_gpu_clean_epoch.load(std::memory_order_acquire) +
		       m_host_write_epoch.load(std::memory_order_acquire);
	}
	void BeginDeferredProtection() noexcept { m_deferred_protects.fetch_add(1, std::memory_order_acq_rel); }
	[[nodiscard]] bool DeferredProtectionPending() const noexcept {
		return m_deferred_protects.load(std::memory_order_acquire) != 0;
	}
	void ApplyDeferredProtection(uint64_t vaddr, uint64_t size) {
		m_page_manager.ReapplyProtection(vaddr, size);
		m_host_write_epoch.fetch_add(1, std::memory_order_acq_rel);
		m_deferred_protects.fetch_sub(1, std::memory_order_acq_rel);
	}
	// [prot-coal] levier 39 : meme chose pour une plage qui regroupe `entries` plages differees
	// STRICTEMENT contigues de ce gestionnaire. ReapplyProtection recalcule les runs a partir de
	// l'etat des pages : l'union appliquee est identique a celle des `entries` appels separes,
	// seule la repartition en appels systeme change. Les deux compteurs avancent du MEME total
	// qu'avant (entries), sinon DeferredProtectionPending / CpuModificationEpoch mentiraient.
	void ApplyDeferredProtectionMerged(uint64_t vaddr, uint64_t size, uint32_t entries) {
		m_page_manager.ReapplyProtection(vaddr, size);
		m_host_write_epoch.fetch_add(entries, std::memory_order_acq_rel);
		m_deferred_protects.fetch_sub(entries, std::memory_order_acq_rel);
	}
	void NoteHostWrite() noexcept { m_host_write_epoch.fetch_add(1, std::memory_order_release); }

	// --- APS5_REARM_BACKOFF : back-off des re-armements suivis d'une ecriture ---------------
	// Un "re-armement" est le passage write_watchers 0 -> 1 d'une page (re-protection en
	// lecture pour capturer la prochaine ecriture CPU). Si l'ecriture arrive vraiment, le
	// re-armement etait inutile : on attend alors Q images de calme avant de re-armer.
	// 0 (defaut) = comportement d'origine, strictement inchange.
	// 1 = levier actif ; 2 = actif + une ligne de compteurs toutes les 300 images.
	[[nodiscard]] static int RearmBackoffMode() {
		return Aps5TuneGet(0);   // slot 0 = rearm-backoff (Tune.cpp), valeur initiale APS5_REARM_BACKOFF
	}

	// Appele une fois par image par RenderContext::RunGarbageCollector().
	static void NoteFlip() noexcept {
		const auto flip = s_flip.fetch_add(1, std::memory_order_acq_rel) + 1;
		if (s_verified.load(std::memory_order_relaxed) != 0) {
			// un appelant qui saute la verification parce que l'epoch n'a pas bouge
			// doit quand meme voir quelque chose bouger chaque image.
			s_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
		}
		DrainPendingVerify();   // hors handler ; chaque entree connait sa region proprietaire
		if (flip % 300 != 0) {
			return;
		}
		RefreshHashModeFromFile();
		{
			// imprime TOUJOURS (mode 0 inclus) : sinon on ne peut pas distinguer
			// "levier inactif" de "chemin jamais atteint".
			std::fprintf(stderr,
			             "[rearm-hash] mode=%d flips=%llu verifiees=%llu gardees_rw=%llu hashes=%llu " 
			             "uploads_hash=%llu sorties=%llu fautes=%llu\n",
			             RearmHashMode(),
			             static_cast<unsigned long long>(flip),
			             static_cast<unsigned long long>(s_verified.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(s_kept_verified.exchange(0, std::memory_order_relaxed)),
			             static_cast<unsigned long long>(s_hashes.exchange(0, std::memory_order_relaxed)),
			             static_cast<unsigned long long>(s_hash_uploads.exchange(0, std::memory_order_relaxed)),
			             static_cast<unsigned long long>(s_hash_released.exchange(0, std::memory_order_relaxed)),
			             static_cast<unsigned long long>(s_fault_count.exchange(0, std::memory_order_relaxed)));
		{
			const double drain_us = static_cast<double>(s_ns_drain.exchange(0, std::memory_order_relaxed)) / 300.0 / 1000.0;
			const double hash_us  = static_cast<double>(s_ns_hash.exchange(0, std::memory_order_relaxed)) / 300.0 / 1000.0;
			std::fprintf(stderr, "[ceil] norearm_pur=%llu (mode 2, pages laissees propres)\n",
			             static_cast<unsigned long long>(s_norearm_pure.exchange(0, std::memory_order_relaxed)));
			std::fprintf(stderr, "[ceil] protections_sautees=%llu (norearm=3, pages laissees RW)\n",
			             static_cast<unsigned long long>(Aps5ProtectionsSkippedExchange(0)));
			// [dirty-ring] meme cadence que [vp-merge] : 300 images par ligne.
			Aps5DirtyRingLog(flip);
			if (Aps5TuneGet(12) != 0) {
				Aps5VpMergeFrame();
				{
					const auto frames = Aps5VpMergeStat(6);
					const auto runs   = Aps5VpMergeStat(7);
					const auto apres  = Aps5VpMergeStat(8);
					std::fprintf(stderr,
					             "[vp-merge] image : frames=%llu appels=%.2f/image apres_fusion=%.2f/image facteur=%.2f max=%.0f\n",
					             static_cast<unsigned long long>(frames),
					             frames != 0 ? static_cast<double>(runs) / static_cast<double>(frames) : 0.0,
					             frames != 0 ? static_cast<double>(apres) / static_cast<double>(frames) : 0.0,
					             apres != 0 ? static_cast<double>(runs) / static_cast<double>(apres) : 0.0,
					             static_cast<double>(Aps5VpMergeStat(9)));
				}
				const auto lots   = Aps5VpMergeStat(0);
				const auto plages = Aps5VpMergeStat(1);
				const auto pages  = Aps5VpMergeStat(2);
				const auto appels = Aps5VpMergeStat(3);
				const auto apres  = Aps5VpMergeStat(4);
				const auto hors   = Aps5VpMergeStat(5);
				std::fprintf(stderr,
				             "[vp-merge] lots=%llu plages=%.2f pages=%.2f appels=%.2f apres_fusion=%.2f "
				             "facteur=%.2f plages_par_appel=%.2f hors_lot=%llu\n",
				             static_cast<unsigned long long>(lots),
				             lots != 0 ? static_cast<double>(plages) / static_cast<double>(lots) : 0.0,
				             lots != 0 ? static_cast<double>(pages) / static_cast<double>(lots) : 0.0,
				             lots != 0 ? static_cast<double>(appels) / static_cast<double>(lots) : 0.0,
				             lots != 0 ? static_cast<double>(apres) / static_cast<double>(lots) : 0.0,
				             apres != 0 ? static_cast<double>(appels) / static_cast<double>(apres) : 0.0,
				             appels != 0 ? static_cast<double>(plages) / static_cast<double>(appels) : 0.0,
				             static_cast<unsigned long long>(hors));
			}
			std::fprintf(stderr, "[rearm-hash] cout drain=%.3f us/image hashcheck=%.3f us/image vq=%llu (300 images)\n",
			             drain_us, hash_us,
			             static_cast<unsigned long long>(s_vq_calls.exchange(0, std::memory_order_relaxed)));
		}
			std::fflush(stderr);
		}
		if (RearmBackoffMode() < 2) {
			return;
		}
		std::fprintf(stderr,
		             "[rearm-backoff] flips=%llu pages=%llu rearms=%llu differes=%llu " 
		             "rearms_ecrits=%llu\n",
		             static_cast<unsigned long long>(flip),
		             static_cast<unsigned long long>(s_tracked_pages.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(s_rearms.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(s_deferred.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(s_rearm_writes.load(std::memory_order_relaxed)));
		if (RearmBackoffMode() >= 3) {
			const uint64_t pages = s_would_pages.exchange(0, std::memory_order_relaxed);
			const uint64_t bytes = s_would_bytes.exchange(0, std::memory_order_relaxed);
			std::fprintf(stderr,
			             "[rearm-3] flips=%llu pages_differees=%llu octets=%llu octets_img=%.0f\n",
			             static_cast<unsigned long long>(flip),
			             static_cast<unsigned long long>(pages),
			             static_cast<unsigned long long>(bytes),
			             static_cast<double>(bytes) / 300.0);
		}
	}

	[[nodiscard]] static uint64_t GpuCleanEpoch() {
		return s_gpu_clean_epoch.load(std::memory_order_acquire);
	}

	[[nodiscard]] uint64_t RegionGpuCleanEpoch() const {
		return m_gpu_clean_epoch.load(std::memory_order_acquire);
	}

	ARCH_CLASS_NO_COPY(RegionManager);

	template <DirtySource source>
	[[nodiscard]] bool IsModified(uint64_t offset, uint64_t size) const {
		const auto [start, end] = GetPageRange(offset, size);
		if constexpr (source == DirtySource::Cpu) {
			if (RearmHashMode() != 0) { HashCheckRangeConst(start, end); }   // sinon une page verifiee ecrite par le CPU resterait "propre"
		}
		return GetBits<source>().Any(start, end);
	}

	void ResetHot(uint64_t start, uint64_t end) {
		if (!HotOn()) { return; }
		for (auto page = start; page < end && page < TRACKER_REGION_PAGES; ++page) {
			m_hot_streak[page] = 0;
		}
	}

	static bool HotOn() { return Aps5TuneGet(27) != 0; }   // [hot-pages] lu par Tune, pas de fopen

	void NoteHotWrite(uint64_t start, uint64_t end, uint32_t frame) {
		if (!HotOn()) { return; }
		for (auto page = start; page < end && page < TRACKER_REGION_PAGES; ++page) {
			const bool suite = m_hot_frame[page] != 0 && frame <= m_hot_frame[page] + 1;
			m_hot_streak[page] = suite ? static_cast<uint8_t>(std::min<unsigned>(m_hot_streak[page] + 1, 255)) : 1;
			m_hot_frame[page]  = frame;
		}
	}

	[[nodiscard]] bool HotPage(uint64_t page, uint32_t frame) const {
		return HotOn() && page < TRACKER_REGION_PAGES && m_hot_streak[page] >= 3 &&
		       frame <= m_hot_frame[page] + 60;
	}

	// Pages a effacer/re-proteger : toutes sauf les chaudes.
	RegionBits ColdOnly(RegionBits mask, uint32_t frame) {
		if (!HotOn()) { return mask; }
		RegionBits cold;
		uint64_t   hot = 0;
		for (const auto [first, last]: mask) {
			for (auto page = first; page < last; ++page) {
				if (HotPage(page, frame)) {
					++hot;
				} else {
					cold.Set(page);
				}
			}
		}
		if (hot != 0) {
			g_hot_skips.fetch_add(hot, std::memory_order_relaxed);
			g_hot_pages.store(hot, std::memory_order_relaxed);
		}
		return cold;
	}

	template <DirtySource source, bool enable>
	void ChangeState(uint64_t offset, uint64_t size) {
		const auto [start, end] = GetPageRange(offset, size);
		if constexpr (source == DirtySource::Cpu && enable) {
			if (m_gpu_dirty.Any(start, end)) {
				EXIT("CPU dirty state conflicts with GPU dirty state\n");
			}
		}
		auto&      bits = GetBits<source>();
		RegionBits changed = enable ? RegionBits(~bits, start, end) : RegionBits(bits, start, end);
		if constexpr (enable) {
			bits.SetRange(start, end);
		} else {
			bits.UnsetRange(start, end);
		}
		if constexpr (source == DirtySource::Cpu) {
			if constexpr (enable) {
				for (auto& written: m_cpu_written) {
					written.SetRange(start, end);
				}
				m_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
				s_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
				BdaDirtyRegions::Mark(m_cpu_addr / TRACKER_REGION_SIZE);
				NoteHotWrite(start, end, static_cast<uint32_t>(Aps5CurrentFrame()));   // [hot-pages]
			}
			RefreshHasCpuDirty();
			UpdateProtection<!enable, false>(changed);
		} else {
			if constexpr (!enable) {
				m_gpu_clean_epoch.fetch_add(1, std::memory_order_acq_rel);
				s_gpu_clean_epoch.fetch_add(1, std::memory_order_acq_rel);
			} else {
				m_gpu_written.SetRange(start, end);
				for (auto page = start; page < end; page++) { ReleaseVerified(page); }
			}
			UpdateProtection<enable, true>(changed);
		}
	}

	template <DirtySource source, bool clear, bool keep_hot = true, typename Func>
	void ForEachModifiedRange(uint64_t offset, uint64_t size, Func&& func) {
		const auto [start, end] = GetPageRange(offset, size);
		if constexpr (source == DirtySource::Cpu) {
			if (RearmHashMode() != 0) { HashCheckRange(start, end); }   // les pages verifiees d abord
		}
		auto&      bits         = GetBits<source>();
		if (!bits.Any(start, end)) {
			return;
		}
		RegionBits mask(bits, start, end);
		if constexpr (clear) {
			if constexpr (source == DirtySource::Cpu) {
				RegionBits cold = keep_hot ? ColdOnly(mask, static_cast<uint32_t>(Aps5CurrentFrame())) : mask;
				if constexpr (!keep_hot) { ResetHot(start, end); }   // chemin is_written : aucune exemption
				for (const auto [first, last]: cold) { bits.UnsetRange(first, last); }
				RefreshHasCpuDirty();
				UpdateProtection<true, false>(cold);
			} else {
				bits.UnsetRange(start, end);
				m_gpu_clean_epoch.fetch_add(1, std::memory_order_acq_rel);
				s_gpu_clean_epoch.fetch_add(1, std::memory_order_acq_rel);
				UpdateProtection<false, true>(mask);
			}
		}
		for (const auto [first, last]: mask) {
			func(m_cpu_addr + first * TRACKER_PAGE_SIZE, (last - first) * TRACKER_PAGE_SIZE);
		}
	}

	template <typename Func>
	void ConsumeCpuDirtyRanges(std::span<const std::pair<uint64_t, uint64_t>> ranges, Func&& func) {
		if (RearmHashMode() != 0) { HashCheckRanges(ranges); }
		RegionBits mask;
		for (const auto& [offset, size]: ranges) {
			const auto [start, end] = GetPageRange(offset, size);
			if (m_cpu_dirty.FirstRangeFrom(start).first < end) {
				mask |= RegionBits(m_cpu_dirty, start, end);
			}
		}
		if (mask.None()) {
			return;
		}
		RegionBits cold = ColdOnly(mask, static_cast<uint32_t>(Aps5CurrentFrame()));   // [hot-pages]
		for (const auto [first, last]: cold) {
			m_cpu_dirty.UnsetRange(first, last);
		}
		RefreshHasCpuDirty();
		UpdateProtection<true, false>(cold);
		for (size_t index = 0; index < ranges.size(); index++) {
			const auto [start, end] = GetPageRange(ranges[index].first, ranges[index].second);
			for (const auto [first, last]: RegionBits(mask, start, end)) {
				func(index, m_cpu_addr + first * TRACKER_PAGE_SIZE,
				     (last - first) * TRACKER_PAGE_SIZE);
			}
		}
	}

	template <typename Func>
	bool ConsumeCpuDirtyRangesKeepingBusy(std::span<const std::pair<uint64_t, uint64_t>> ranges,
	                                      uint32_t sync, Func&& func) {
		constexpr uint32_t MaxGap           = 3;
		constexpr uint8_t  MinWrites        = 3;
		constexpr uint32_t RevalidatePeriod = 12;
		if (RearmHashMode() != 0) { HashCheckRanges(ranges); }
		RegionBits mask;
		for (const auto& [offset, size]: ranges) {
			const auto [start, end] = GetPageRange(offset, size);
			if (m_cpu_dirty.FirstRangeFrom(start).first < end) {
				mask |= RegionBits(m_cpu_dirty, start, end);
			}
		}
		if (mask.None()) {
			return false;
		}
		if (m_busy == nullptr) {
			m_busy = std::make_unique<BusyPages>();
		}
		auto&      busy = *m_busy;
		RegionBits clean;
		bool       kept = false;
		for (const auto [first, last]: mask) {
			for (auto page = first; page < last; page++) {
				if (busy.faulted.Get(page)) {
					busy.faulted.Unset(page);
					const bool soon   = busy.seen[page] != 0 && sync - busy.seen[page] <= MaxGap;
					busy.writes[page] = soon ? static_cast<uint8_t>(std::min(busy.writes[page] + 1, 255)) : 1;
				}
				busy.seen[page] = sync;
				if (busy.writes[page] >= MinWrites && sync - busy.cleaned[page] < RevalidatePeriod &&
				    !m_gpu_written.Get(page)) {
					kept = true;
				} else {
					busy.writes[page]  = std::min(busy.writes[page], static_cast<uint8_t>(MinWrites - 1));
					busy.cleaned[page] = sync;
					clean.Set(page);
					m_cpu_dirty.Unset(page);
				}
			}
		}
		RegionBits cold_clean = ColdOnly(clean, static_cast<uint32_t>(Aps5CurrentFrame()));   // [hot-pages]
		RefreshHasCpuDirty();
		UpdateProtection<true, false>(cold_clean);
		if (kept) {
			m_kept_sync.store(sync, std::memory_order_relaxed);
		}
		for (size_t index = 0; index < ranges.size(); index++) {
			const auto [start, end] = GetPageRange(ranges[index].first, ranges[index].second);
			for (const auto [first, last]: RegionBits(mask, start, end)) {
				func(index, m_cpu_addr + first * TRACKER_PAGE_SIZE,
				     (last - first) * TRACKER_PAGE_SIZE);
			}
		}
		return kept;
	}

	void NoteGuestWriteFault(uint64_t offset) {
		// Anti-reentree : on ne hashe JAMAIS une page depuis le handler de faute (run ab107d :
		// hash de la vue invitee protegee -> faute dans la faute -> gel du fil de rendu).
		// Ici on ne fait que marquer la page candidate et pousser {region, page} dans la file.
		static thread_local bool in_fault = false;
		if (in_fault) {
			std::fprintf(stderr, "[rearm-hash] REENTREE dans NoteGuestWriteFault (offset=0x%llx), arret propre\n",
			             static_cast<unsigned long long>(offset));
			std::abort();
		}
		in_fault = true;
		if (RearmHashMode() != 0) {
			const auto page = static_cast<size_t>(offset / TRACKER_PAGE_SIZE);
			if (page < TRACKER_REGION_PAGES) {
				const auto flip = static_cast<uint32_t>(s_flip.load(std::memory_order_relaxed));
				s_fault_count.fetch_add(1, std::memory_order_relaxed);
				// m_fault_flip vit dans l'instance (alloue au constructeur, HORS handler) : la
				// decision ne depend donc plus de Verify(), qui peut etre nullptr dans les
				// regions jamais promues.
				const uint32_t last = m_fault_flip[page];
				const bool soon = last != 0 && flip - last <= 3;
				m_fault_flip[page] = flip;
				if (soon) { NotePendingVerify(this, page); }
			}
		}
		if (m_busy != nullptr) {
			m_busy->faulted.Set(static_cast<size_t>(offset / TRACKER_PAGE_SIZE));
		}
		if (m_rearm != nullptr) {
			auto& state           = m_rearm->states[static_cast<size_t>(offset / TRACKER_PAGE_SIZE)];
			state.wrote_since     = 1;
			state.last_write_flip = static_cast<uint32_t>(s_flip.load(std::memory_order_relaxed));
		}
		in_fault = false;
	}

	// File d'attente sans verrou des pages a verifier, drainee hors handler (NoteFlip).
	// rearm-hash-e : chaque entree porte SA region. L'ancienne version ne stockait que l'indice
	// de page et promouvait via un pointeur statique (s_self) qui designait la derniere region
	// construite : hors de cette region, on hashait la mauvaise memoire et EnsureVerify()
	// n'existait que pour une seule instance.
	struct PendingVerify {           // pas d'initialiseur par membre : le {} du tableau
		RegionManager* mgr;      // zero-initialise, et un initialiseur ici redeclencherait
		uint32_t       page;     // la classe englobante avant sa fin (erreur clang constatee)
	};
	static constexpr size_t PendingCapacity = 256;
	static inline std::atomic<uint32_t> s_pending_count {0};
	static inline std::array<PendingVerify, PendingCapacity> s_pending {};

	static void NotePendingVerify(RegionManager* mgr, size_t page) noexcept {
		const uint32_t slot = s_pending_count.fetch_add(1, std::memory_order_acq_rel);
		if (slot < PendingCapacity) {
			s_pending[slot].mgr  = mgr;
			s_pending[slot].page = static_cast<uint32_t>(page);
		}
	}

	// Une region detruite avec des entrees en file : on neutralise ses entrees (jamais de
	// dereference d'un pointeur mort au drain suivant).
	static void PurgePendingFor(const RegionManager* mgr) noexcept {
		const uint32_t count = std::min(s_pending_count.load(std::memory_order_acquire), static_cast<uint32_t>(PendingCapacity));
		for (uint32_t i = 0; i < count; i++) {
			if (s_pending[i].mgr == mgr) { s_pending[i].mgr = nullptr; }
		}
	}

	// Appele une fois par image depuis RenderContext::RunGarbageCollector().
	// Chaque entree est traitee par SA region : lisibilite verifiee sur sa vue CPU, table de
	// verification allouee pour elle (EnsureVerify, hors handler), puis hash.
	static void DrainPendingVerify() noexcept {
		uint32_t count = s_pending_count.exchange(0, std::memory_order_acq_rel);
		if (count > PendingCapacity) { count = PendingCapacity; }
		if (count == 0) { return; }
		const auto t0 = std::chrono::steady_clock::now();
		for (uint32_t i = 0; i < count; i++) {
			// Le slot est libere DES LA LECTURE : un writer qui ecrit pendant le drain ne peut
			// pas nous faire reprendre un ancien {mgr,page} ni un pointeur de region detruite.
			auto* const mgr    = s_pending[i].mgr;
			const auto  page   = static_cast<size_t>(s_pending[i].page);
			s_pending[i].mgr   = nullptr;
			s_pending[i].page  = 0;
			if (mgr == nullptr) { continue; }
			const auto addr = mgr->m_cpu_addr + page * TRACKER_PAGE_SIZE;
			s_vq_calls.fetch_add(1, std::memory_order_relaxed);
			if (!HostMemoryRangeIsReadable(addr, TRACKER_PAGE_SIZE)) { continue; }
			mgr->EnsureVerify();
			mgr->HashAndRecord(page);
		}
		s_ns_drain.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                         std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
	}

	// Hash d'une page DEJA LISIBLE (jamais depuis le handler de faute).
	void HashAndRecord(size_t page) noexcept {
		auto* const verify = Verify();
		if (verify == nullptr) { return; }
		const uint64_t hash = HashPage(page);
		const auto     flip = static_cast<uint32_t>(s_flip.load(std::memory_order_relaxed));
		if (verify->pages[page].hash == 0) {
			verify->pages[page].hash      = hash;
			verify->pages[page].last_flip = flip;
			s_verified.fetch_add(1, std::memory_order_relaxed);
			m_has_cpu_dirty.store(true, std::memory_order_release);
			return;
		}
		if (verify->pages[page].hash == hash) {
			// inchangee : la page reste en lecture-ecriture, aucun VirtualProtect, aucune faute.
			verify->pages[page].last_flip = flip;
			s_kept_verified.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		// elle a change : elle redevient franchement sale.
		RetireVerified(page);
	}

	[[nodiscard]] uint32_t KeptSync() const { return m_kept_sync.load(std::memory_order_relaxed); }

	template <typename Func>
	void ConsumeCpuWritten(CpuWriteConsumer consumer, uint64_t offset, uint64_t size, Func&& func) {
		const auto [start, end] = GetPageRange(offset, size);
		auto&      written      = m_cpu_written[static_cast<size_t>(consumer)];
		RegionBits mask(written, start, end);
		mask |= RegionBits(m_cpu_dirty, start, end);
		written.UnsetRange(start, end);
		ResetHot(start, end);   // [hot-pages] ecriture GPU declaree : la page redevient normale
		for (const auto [first, last]: mask) {
			func(m_cpu_addr + first * TRACKER_PAGE_SIZE, (last - first) * TRACKER_PAGE_SIZE);
		}
	}

	template <typename Func>
	void MarkGpuDirtyUnlessCpuDirty(uint64_t offset, uint64_t size, Func&& func) {
		const auto [start, end] = GetPageRange(offset, size);
		for (auto page = start; page < end; page++) { ReleaseVerified(page); }   // jamais GPU-dirty
		m_gpu_written.SetRange(start, end);
		RegionBits mask(~m_cpu_dirty, start, end);
		if (mask.None()) {
			return;
		}
		auto either = m_cpu_dirty;
		either |= m_gpu_dirty;
		RegionBits changed(~either, start, end);
		for (const auto [first, last]: mask) {
			m_gpu_dirty.SetRange(first, last);
		}
		UpdateProtection<true, true>(changed);
		for (const auto [first, last]: mask) {
			func(m_cpu_addr + first * TRACKER_PAGE_SIZE, (last - first) * TRACKER_PAGE_SIZE);
		}
	}

	bool CopyCpuDirty(RegionBits& pages) const {
		pages.Clear();
		pages |= m_cpu_dirty;
		return !pages.None();
	}

	[[nodiscard]] bool HasCpuDirty() const {
		return m_has_cpu_dirty.load(std::memory_order_acquire);
	}

	[[nodiscard]] bool HasGpuDirty() const {
		return m_has_gpu_dirty.load(std::memory_order_acquire);
	}

	TrackingSpinLock lock;

	~RegionManager() { PurgePendingFor(this); }   // rearm-hash-e : jamais d'entree orpheline

private:
	// APS5_REARM_BACKOFF : decide, page par page, si le re-armement (write_watchers 0 -> 1) a
	// lieu maintenant. Les pages differees restent NON surveillees (donc en lecture-ecriture)
	// et sont declarees "ecrites par le CPU" : la prochaine utilisation GPU les re-televerse
	// par le chemin sale existant, au lieu de payer une faute par image.
	// `changed` n'est jamais modifie : les appelants le reutilisent pour l'upload.
	void FilterRearm(const RegionBits& changed, RegionBits& arm) {
		const int backoff = Aps5TuneGet(0);   // slot 0 = rearm-backoff (v1, laisse a 0)
		const int hashm   = RearmHashMode();  // slot 5 = rearm-hash (v2, verification par hash)
		const int norearm_mode = Aps5TuneGet(7);   // slot 7 = ceil-norearm (1 = differe, 2 = plafond pur)
		const bool no_rearm    = norearm_mode != 0;
		if (backoff == 0 && hashm == 0 && !no_rearm) {   // tout a 0 : on re-arme tout, comme avant
			arm |= changed;
			return;
		}
		const auto flip = static_cast<uint32_t>(s_flip.load(std::memory_order_relaxed));
		RegionBits deferred;
		RegionBits norearm;   // mode 2 : pages laissees RW et propres (jamais marquees dirty)
		for (const auto [first, last]: changed) {
			for (auto page = first; page < last; page++) {
				if (no_rearm && !m_gpu_dirty.Get(page)) {
					// ceil-norearm : plus de cycle faute -> upload -> rearmement.
					// mode 1 : la page est declaree ecrite par le CPU (re-upload a l'usage GPU).
					// mode 2 : PLAFOND PUR - ni rearmee, ni marquee dirty : elle reste en
					// lecture-ecriture et propre, le GPU garde des donnees perimees.
					if (norearm_mode == 2) {
						norearm.Set(page);
						s_norearm_pure.fetch_add(1, std::memory_order_relaxed);
					} else if (norearm_mode == 3) {
						// [ceil3] armement NORMAL (compteurs inchanges) : la protection en
						// ecriture sera sautee dans pageManager, la page reste RW.
						arm.Set(page);
					} else {
						deferred.Set(page);
					}
					continue;
				}
				auto* const verify = Verify();
				if (hashm != 0 && verify != nullptr && verify->pages[page].hash != 0) {
					if (m_gpu_dirty.Get(page)) {
						// le GPU a ecrit la page : elle sort de l'ensemble et se re-arme normalement.
						ReleaseVerified(page);
					} else {
						s_kept_verified.fetch_add(1, std::memory_order_relaxed);
						continue;   // reste en lecture-ecriture : plus de faute, plus de VirtualProtect
					}
				}
				if (backoff == 0) {   // hash seul : le reste se re-arme comme avant
					arm.Set(page);
					continue;
				}
				auto& state = m_rearm->states[page];
				if (state.seen == 0) {
					state.seen = 1;
					s_tracked_pages.fetch_add(1, std::memory_order_relaxed);
				}
				if (state.wrote_since != 0) {
					// re-armement termine par une ecriture : il etait inutile, Q double.
					state.wrote_since = 0;
					state.rearms_written++;
					s_rearm_writes.fetch_add(1, std::memory_order_relaxed);
					if (state.q_exp < MaxRearmBackoffExp) {
						state.q_exp++;
					}
				}
				const auto calm = flip - state.last_write_flip;
				if (calm >= RearmCalmFlips && state.q_exp != 0) {
					state.q_exp = 0; // 600 images sans ecriture : retour a Q = 2
				}
				if (m_gpu_dirty.Get(page)) {
					// page ecrite par le GPU : JAMAIS differee. La différer creerait un etat
					// CPU+GPU dirty simultane (upload de memoire perimee par-dessus les donnees
					// GPU, ou EXIT "CPU dirty state conflicts with GPU dirty state").
					state.rearms++;
					s_rearms.fetch_add(1, std::memory_order_relaxed);
					arm.Set(page);
					continue;
				}
				if (calm < (2u << state.q_exp)) {
					if (Aps5TuneGet(0) >= 3) {
						// mode 3 : COMPTEURS SEULEMENT. On compte ce que la v1 aurait differe, puis on
						// re-arme quand meme (comportement d'origine) : cout nul, aucune page differee.
						s_would_pages.fetch_add(1, std::memory_order_relaxed);
						s_would_bytes.fetch_add(TRACKER_PAGE_SIZE, std::memory_order_relaxed);
						state.rearms++;
						s_rearms.fetch_add(1, std::memory_order_relaxed);
						arm.Set(page);
						continue;
					}
					state.deferred++;
					s_deferred.fetch_add(1, std::memory_order_relaxed);
					deferred.Set(page);
					continue;
				}
				state.rearms++;
				s_rearms.fetch_add(1, std::memory_order_relaxed);
				arm.Set(page);
			}
		}
		if (!deferred.None()) {
			// Memes effets que ChangeState<DirtySource::Cpu, true>, sans le re-armement :
			// la page n'a pas de surveillant, AddDelta<-1> declencherait un "underflow".
			m_cpu_dirty |= deferred;
			for (auto& written: m_cpu_written) {
				written |= deferred;
			}
			m_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
			s_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
			BdaDirtyRegions::Mark(m_cpu_addr / TRACKER_REGION_SIZE);
			RefreshHasCpuDirty();
		}
	}

	template <bool track, bool is_read>
	void UpdateProtection(RegionBits& changed) {
		Libs::Graphics::ProtOrigin::Scope origin(Libs::Graphics::ProtOrigin::kRegionUpdate);
		if (changed.None()) {
			return;
		}
		if constexpr (is_read) {
			m_has_gpu_dirty.store(!m_gpu_dirty.None(), std::memory_order_release);
		}
		// Pages a (re)armer en lecture seule : `changed`, ou le resultat de FilterRearm.
		RegionBits*       armed    = &changed;
		RegionBits        filtered;
		if constexpr (track && !is_read) {
			if (m_rearm == nullptr && (RearmBackoffMode() != 0 || Aps5TuneGet(7) != 0)) {
				m_rearm = std::make_unique<RearmStates>();
			}
			if (m_rearm != nullptr) {
				FilterRearm(changed, filtered);
				if (filtered.None()) {
					return;
				}
				armed = &filtered;
			}
		}
		if constexpr (track && !is_read) {
			// [dirty-ring] correction 2 : l'armement en lecture seule nait ICI, a la
			// consommation du bit (ForEachModifiedRange / ConsumeCpuDirtyRanges).
			// ChangeState<Cpu,true> ne fait qu'OUVRIR la page (UpdateProtection<false,false>).
			// Avec le levier, l'armement n'est plus pose sur place : une entree par page part
			// dans l'anneau, et le drain de la tete de lot suivant regroupe les armements de
			// tout le lot. Une page par entree, une entree par page.
			if (Aps5DirtyRingPublishEnabled()) {
				// Invariant I2 : une page gpu_dirty n'entre JAMAIS dans l'anneau. Son armement
				// reste immediat, sinon une ecriture CPU sur cette page creerait l'etat
				// "CPU dirty + GPU dirty" que ChangeState refuse par EXIT.
				RegionBits immediate(*armed);
				immediate &= m_gpu_dirty;
				RegionBits candidate(*armed);
				candidate &= ~m_gpu_dirty;
				if (!candidate.None()) {
					// v2 : le hash de chaque page est pris ICI, donc AVANT la copie d'upload
					// (func() est appele apres UpdateProtection par ForEachModifiedRange /
					// ConsumeCpuDirtyRanges). Les pages sans vue hote ne sont pas verifiables au
					// drain : elles ne sont pas differees et repartent en armement synchrone,
					// exactement comme sans le levier (I9).
					RegionBits deferred;
					if (!Aps5DirtyRingPublish(m_cpu_addr, candidate, deferred)) {
						// Invariant I5 : anneau sature (rien n'a ete pousse). On degrade :
						// armement synchrone, ancien chemin, aucune protection perdue.
						immediate |= candidate;
					} else {
						RegionBits synchronous(candidate);
						synchronous &= ~deferred;
						immediate |= synchronous;
					}
				}
				if (!immediate.None()) {
					m_page_manager.UpdatePageWatchersForRegion<track, is_read>(m_cpu_addr,
					                                                           immediate);
				}
				return;
			}
		}
		m_page_manager.UpdatePageWatchersForRegion<track, is_read>(m_cpu_addr, *armed);
	}

	template <DirtySource source>
	RegionBits& GetBits() {
		if constexpr (source == DirtySource::Cpu) {
			return m_cpu_dirty;
		} else {
			return m_gpu_dirty;
		}
	}

	template <DirtySource source>
	const RegionBits& GetBits() const {
		if constexpr (source == DirtySource::Cpu) {
			return m_cpu_dirty;
		} else {
			return m_gpu_dirty;
		}
	}

	[[nodiscard]] static std::pair<size_t, size_t> GetPageRange(uint64_t offset, uint64_t size) {
		return {static_cast<size_t>(offset / TRACKER_PAGE_SIZE),
		        static_cast<size_t>((offset + size + TRACKER_PAGE_SIZE - 1) / TRACKER_PAGE_SIZE)};
	}

	// [hot-pages] levier 27 : etat par page, sous manager->lock
	std::array<uint8_t, TRACKER_REGION_PAGES>  m_hot_streak {};
	std::array<uint32_t, TRACKER_REGION_PAGES> m_hot_frame {};

	PageManager& m_page_manager;
	uint64_t     m_cpu_addr = 0;
	RegionBits   m_cpu_dirty;
	std::array<RegionBits, CPU_WRITE_CONSUMERS> m_cpu_written;
	RegionBits   m_gpu_dirty;
	std::atomic_bool      m_has_cpu_dirty {true};
	std::atomic_bool      m_has_gpu_dirty {false};
	std::atomic<uint64_t> m_cpu_dirty_epoch {1};
	std::atomic<uint64_t> m_gpu_clean_epoch {1};
	struct BusyPages {
		std::array<uint32_t, TRACKER_REGION_PAGES> seen {};
		std::array<uint32_t, TRACKER_REGION_PAGES> cleaned {};
		std::array<uint8_t, TRACKER_REGION_PAGES>  writes {};
		RegionBits                                 faulted;
	};
	RegionBits                 m_gpu_written;
	std::unique_ptr<BusyPages> m_busy;
	std::atomic<uint32_t>      m_kept_sync {0};
	std::atomic<uint64_t> m_host_write_epoch {0};
	std::atomic<uint32_t> m_deferred_protects {0};

	// --- APS5_REARM_HASH (v2) : verification par hash ---------------------------------------
	// Une page qui faute en ecriture dans au moins 2 des 4 dernieres images n'est plus
	// re-armee : elle reste en lecture-ecriture et on retient le XXH3 de son contenu.
	// A chaque demande "cette plage est-elle modifiee par le CPU ?", les pages verifiees de
	// la plage sont hachees : hash different -> la page est declaree sale (upload) et le hash
	// est mis a jour ; identique -> rien. Aucune page GPU-dirty n'entre jamais dans l'ensemble.
	// Le levier est relu ICI, depuis liaison\tune.txt, et non via Aps5TuneGet(4) :
	// la valeur lue par Aps5TuneGet depend du module qui la lit (le shim est compile
	// a la fois dans l'exe et dans le PRX, donc deux copies des atomics). Verifie au
	// run ab107b : [tune] rearm-hash=1 apparaissait dans le log alors que NoteFlip
	// imprimait mode=0 en permanence.
	static std::atomic<int>& HashModeCache() noexcept {
		static std::atomic<int> value {-1};
		return value;
	}

	// Le levier est relu ICI depuis liaison\tune.txt, pas via Aps5TuneGet(4) : le shim est
	// compile a la fois dans l'exe et dans le PRX, donc deux copies des atomics et la
	// valeur lue depend du module. Verifie au run ab107b : [tune] rearm-hash=1 apparaissait
	// dans le log pendant que NoteFlip imprimait mode=0 en permanence.
	[[nodiscard]] static int RearmHashMode() {
		const int cached = HashModeCache().load(std::memory_order_acquire);
		if (cached >= 0) { return cached; }
		return Aps5TuneGet(4);
	}

	static void RefreshHashModeFromFile() noexcept {
		const char* path = std::getenv("APS5_TUNE_FILE");
		if (path == nullptr || path[0] == 0) { return; }
		std::ifstream file(path);
		if (!file) { return; }
		int         value = 0;
		std::string line;
		while (std::getline(file, line)) {
			char name[64] = {};
			int  v        = 0;
			if (std::sscanf(line.c_str(), "%63s %d", name, &v) != 2) { continue; }
			if (std::strcmp(name, "rearm-hash") == 0) { value = v; }
		}
		HashModeCache().store(value, std::memory_order_release);
		// rearm-hash-e : plus d'EnsureVerify global ici (il ne visait que s_self) ; la table
		// est allouee PAR REGION au drain, hors handler.
	}


	struct VerifyEntry {
		uint64_t hash      = 0;   // XXH3 du contenu au dernier upload ; 0 = page non verifiee
		uint32_t last_flip = 0;   // image du dernier changement de hash
	};
	struct VerifyPages {
		std::array<VerifyEntry, TRACKER_REGION_PAGES> pages {};
	};

	[[nodiscard]] VerifyPages* Verify() const noexcept { return m_verify.load(std::memory_order_acquire); }

	VerifyPages* EnsureVerify() {
		VerifyPages* current = m_verify.load(std::memory_order_acquire);
		if (current != nullptr) { return current; }
		auto* fresh = new VerifyPages();
		VerifyPages* expected = nullptr;
		if (!m_verify.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) {
			delete fresh;
			return expected;
		}
		return fresh;
	}

	[[nodiscard]] uint64_t HashPage(size_t page) const {
		return XXH3_64bits(reinterpret_cast<const void*>(m_cpu_addr + page * TRACKER_PAGE_SIZE),
		                   TRACKER_PAGE_SIZE);
	}

	// Sortie de l'ensemble des pages verifiees : la page n'est plus surveillee par hash,
	// elle doit donc redevenir franchement sale pour que l'upload la voie et que FilterRearm la rearme.
	void RetireVerified(size_t page) noexcept {
		auto* const verify = Verify();
		if (verify == nullptr || verify->pages[page].hash == 0) { return; }
		verify->pages[page].hash      = 0;
		verify->pages[page].last_flip = 0;
		s_hash_released.fetch_add(1, std::memory_order_relaxed);
		s_verified.fetch_sub(1, std::memory_order_relaxed);   // rearm-hash-e : le compte doit descendre
		MarkCpuDirtyPage(page);
	}

	// Effets identiques a ChangeState<DirtySource::Cpu, true> pour UNE page.
	void MarkCpuDirtyPage(size_t page) noexcept {
		m_cpu_dirty.Set(page);
		for (auto& written: m_cpu_written) { written.Set(page); }
		m_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
		s_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
		BdaDirtyRegions::Mark(m_cpu_addr / TRACKER_REGION_SIZE);
		RefreshHasCpuDirty();
	}

	void ReleaseVerified(size_t page) noexcept {
		auto* const verify = Verify();
		if (verify == nullptr || verify->pages[page].hash == 0) { return; }
		verify->pages[page].hash      = 0;
		verify->pages[page].last_flip = 0;
		s_hash_released.fetch_add(1, std::memory_order_relaxed);
		s_verified.fetch_sub(1, std::memory_order_relaxed);
	}

	// Hache les pages verifiees de [start,end) et met a jour la salete CPU en consequence.
	void HashCheckRange(uint64_t start, uint64_t end) {
		auto* const verify = Verify();
		if (verify == nullptr) { return; }
		const auto t_range = std::chrono::steady_clock::now();
		const auto flip = static_cast<uint32_t>(s_flip.load(std::memory_order_relaxed));
		for (auto page = start; page < end; page++) {
			auto& entry = verify->pages[page];
			if (entry.hash == 0) { continue; }
			// Jamais de lecture d'une page non lisible : une page encore armee est sautee.
			s_vq_calls.fetch_add(1, std::memory_order_relaxed);
			if (!HostMemoryRangeIsReadable(m_cpu_addr + page * TRACKER_PAGE_SIZE, TRACKER_PAGE_SIZE)) { continue; }
			const uint64_t hash = HashPage(page);
			s_hashes.fetch_add(1, std::memory_order_relaxed);
			if (hash == entry.hash) {
				// JAMAIS de Unset : cpu_dirty peut venir d'ailleurs (creation de buffer, readback).
				// On ne fait qu'AJOUTER du sale. L'absence d'upload vient du fait que HashCheckRange
				// n'ajoute rien quand le contenu est identique.
				if (flip - entry.last_flip > 600) { RetireVerified(page); }   // 600 images calmes
				continue;
			}
			entry.hash      = hash;
			entry.last_flip = flip;
			if (!m_cpu_dirty.Get(page)) { m_cpu_dirty.Set(page); }
			for (auto& written: m_cpu_written) { written.Set(page); }   // memes effets que ChangeState<Cpu,true>
			m_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
			s_cpu_dirty_epoch.fetch_add(1, std::memory_order_acq_rel);
			BdaDirtyRegions::Mark(m_cpu_addr / TRACKER_REGION_SIZE);
			RefreshHasCpuDirty();
			s_hash_uploads.fetch_add(1, std::memory_order_relaxed);
		}
		s_ns_hash.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                        std::chrono::steady_clock::now() - t_range).count()), std::memory_order_relaxed);
	}

	void RefreshHasCpuDirty() {
		const bool any = !m_cpu_dirty.None() ||
		                 s_verified.load(std::memory_order_relaxed) != 0;   // des pages verifiees existent
		m_has_cpu_dirty.store(any, std::memory_order_release);
	}

	void HashCheckRangeConst(uint64_t start, uint64_t end) const {
		if (Verify() == nullptr) { return; }
		const_cast<RegionManager*>(this)->HashCheckRange(start, end);
	}

	void HashCheckRanges(std::span<const std::pair<uint64_t, uint64_t>> ranges) {
		if (Verify() == nullptr) { return; }
		for (const auto& [offset, size]: ranges) {
			const auto [start, end] = GetPageRange(offset, size);
			HashCheckRange(start, end);
		}
	}

	std::atomic<VerifyPages*> m_verify {nullptr};   // alloue une seule fois (CAS), jamais libere
	// rearm-hash-e : tableau des dernieres images de faute, PAR INSTANCE, alloue au constructeur
	// (4 Ko) et jamais dans le handler. La decision "soon" ne depend donc plus de Verify().
	std::array<uint32_t, TRACKER_REGION_PAGES> m_fault_flip {};
	inline static std::atomic<uint64_t> s_vq_calls {0};   // nb d'appels a HostMemoryRangeIsReadable
	inline static std::atomic<uint64_t> s_ns_drain {0};   // temps cumule du drain (ns)
	inline static std::atomic<uint64_t> s_ns_hash {0};    // temps cumule de HashCheckRange (ns)
	inline static std::atomic<uint64_t> s_verified {0};
	inline static std::atomic<uint64_t> s_hashes {0};
	inline static std::atomic<uint64_t> s_hash_uploads {0};
	inline static std::atomic<uint64_t> s_hash_released {0};
	inline static std::atomic<uint64_t> s_fault_count {0};
	inline static std::atomic<uint64_t> s_kept_verified {0};
	inline static std::atomic<uint64_t> s_norearm_pure {0};   // ceil-norearm mode 2

	// Etat du levier APS5_REARM_BACKOFF (alloue seulement si le levier est non nul).
	struct RearmState {
		uint32_t last_write_flip = 0; // image du dernier defaut d'ecriture
		uint32_t rearms          = 0; // re-armements effectues sur cette page
		uint32_t rearms_written  = 0; // re-armements suivis d'une ecriture (donc inutiles)
		uint32_t deferred        = 0; // re-armements differes
		uint8_t  q_exp           = 0; // Q = 2 << q_exp (2, 4, 8, 16, 32, 64)
		uint8_t  wrote_since     = 0; // 1 = le dernier re-armement a ete suivi d'une ecriture
		uint8_t  seen            = 0;
	};
	struct RearmStates {
		std::array<RearmState, TRACKER_REGION_PAGES> states {};
	};
	static constexpr uint8_t  MaxRearmBackoffExp = 5;   // plafond : Q = 2 << 5 = 64 images
	static constexpr uint32_t RearmCalmFlips     = 600; // retour a Q = 2 apres 600 images calmes
	std::unique_ptr<RearmStates> m_rearm;
	inline static std::atomic<uint64_t> s_flip {0};
	inline static std::atomic<uint64_t> s_tracked_pages {0};
	inline static std::atomic<uint64_t> s_rearms {0};
	inline static std::atomic<uint64_t> s_deferred {0};
	inline static std::atomic<uint64_t> s_would_pages {0};
	inline static std::atomic<uint64_t> s_would_bytes {0};
	inline static std::atomic<uint64_t> s_rearm_writes {0};

	inline static std::atomic<uint64_t> s_cpu_dirty_epoch {0};
	inline static std::atomic<uint64_t> s_gpu_clean_epoch {0};
};

}

#endif
