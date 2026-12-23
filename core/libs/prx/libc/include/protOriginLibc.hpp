#ifndef EMULATOR_SRC_LIBS_PRX_LIBC_INCLUDE_PROTORIGINLIBC_HPP_
#define EMULATOR_SRC_LIBS_PRX_LIBC_INCLUDE_PROTORIGINLIBC_HPP_

// ---------------------------------------------------------------- prot-origin libc (levier 29, cote libc.prx)
// Instrumentation SEULE, defaut 0 (APS5_PROT_ORIGIN=0 -> aucun appel, aucune table).
// Pourquoi une seconde implementation : arch_gpu et libc.prx sont deux modules separes ; aucun symbole
// ne peut etre reference d'un module a l'autre (barriere 7). Ce fichier est 100 % inline et sans
// dependance externe : chaque unite de compilation qui l'inclut emet ses propres symboles.
//
// But : compter QUI pose les protections cote libc. Le run po1 a montre que 99,7 % des pages fautives
// n'ont PAS ete protegees par PageManager::Protect() ; ces compteurs disent lequel des sites libc
// (fence resident, open resident, read trap, pages partagees, sous-pages) est responsable.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace Aps5::ProtOriginLibc {

enum Site : int {
	kResidentRun   = 0,
	kSharedRun     = 1,
	kSharedPage    = 2,
	kFenceResident = 3,
	kOpenResident  = 4,
	kSubpage       = 5,
	kReadTrap      = 6,
	kPageTrack     = 7,
	kCount         = 8
};

inline const char* const kNames[kCount] = {
    "resident-run", "shared-run", "shared-page", "fence-resident",
    "open-resident", "subpage", "read-trap", "page-track"};

struct Table {
	static constexpr unsigned kSlots = 1u << 15;
	struct Entry {
		std::atomic<uint64_t> page {~0ull};
	};
	std::unique_ptr<Entry[]> entries {new Entry[kSlots]};
};

inline Table& Get() {
	static Table table;
	return table;
}

inline std::atomic<uint64_t>& Poses(int site) {
	static std::atomic<uint64_t> poses[kCount] {};
	return poses[site];
}

inline std::atomic<uint64_t>& Pages(int site) {
	static std::atomic<uint64_t> pages[kCount] {};
	return pages[site];
}

inline uint64_t AsU64(uintptr_t value) { return static_cast<uint64_t>(value); }
inline uint64_t AsU64(const void* value) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(value)); }

inline bool On() {
	static const bool on = [] {
		const char* value = std::getenv("APS5_PROT_ORIGIN");
		return value != nullptr && std::atoi(value) != 0;
	}();
	return on;
}

inline unsigned Slot(uint64_t page) {
	return static_cast<unsigned>((page * 0x9E3779B97F4A7C15ull) >> 49) & (Table::kSlots - 1);
}

inline void NotePage(uint64_t page, Site site) {
	auto&          table = Get();
	const unsigned base  = Slot(page);
	for (unsigned probe = 0; probe < 4; ++probe) {
		auto&          entry   = table.entries[(base + probe) & (Table::kSlots - 1)];
		const uint64_t current = entry.page.load(std::memory_order_relaxed);
		if (current == page) { return; }
		if (current == ~0ull) {
			uint64_t expected = ~0ull;
			if (entry.page.compare_exchange_strong(expected, page, std::memory_order_relaxed) ||
			    expected == page) {
				Pages(site).fetch_add(1, std::memory_order_relaxed);
				return;
			}
		}
	}
}

inline void NoteRange(uint64_t vaddr, uint64_t size, Site site, uint64_t page_size) {
	if (!On() || size == 0 || page_size == 0) { return; }
	const uint64_t first = vaddr / page_size;
	const uint64_t last  = (vaddr + size - 1) / page_size;
	Poses(site).fetch_add(last - first + 1, std::memory_order_relaxed);
	if (last - first > 64) {
		NotePage(first, site);
		return;
	}
	for (uint64_t page = first; page <= last; ++page) { NotePage(page, site); }
}

inline void Dump() {
	if (!On()) { return; }
	for (int site = 0; site < kCount; ++site) {
		const auto poses = Poses(site).exchange(0, std::memory_order_relaxed);
		const auto pages = Pages(site).exchange(0, std::memory_order_relaxed);
		if (poses != 0) {
			std::fprintf(stderr, "[prot-origin-libc] site=%s poses=%llu pages=%llu\n", kNames[site],
			             static_cast<unsigned long long>(poses),
			             static_cast<unsigned long long>(pages));
		}
	}
	std::fflush(stderr);
}

inline void Tick() {
	if (!On()) { return; }
	static std::atomic<int64_t> last_ms {0};
	const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::steady_clock::now().time_since_epoch())
	                        .count();
	auto prev = last_ms.load(std::memory_order_relaxed);
	if (now_ms - prev >= 5000 && last_ms.compare_exchange_strong(prev, now_ms)) { Dump(); }
}

}   // namespace Aps5::ProtOriginLibc

#endif
