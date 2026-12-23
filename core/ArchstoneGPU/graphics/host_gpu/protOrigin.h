#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_PROTORIGIN_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_PROTORIGIN_H_

// ---------------------------------------------------------------- prot-origin (levier 29)
// Instrumentation SEULE. A 0 : aucune table, aucun compteur, aucun appel.
// But : savoir QUEL site a pose la protection en ecriture sur la page qui vient de faulter.
// Chaque site de pose enregistre (page -> site) dans une table ouverte ; la faute lit la
// derniere valeur et incremente le compteur du site.
// Limite assumee : seuls les sites du module arch_gpu (PageManager, RegionManager, rearm-hash)
// sont instrumentes ici ; les sites de libc.prx (WindowsMappings, WindowsPageTrack, GuestArena)
// sont dans un autre PRX et ne partagent pas ces compteurs.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <mutex>
#include <windows.h>

namespace Libs::Graphics::ProtOrigin {

enum Site : int {
	kPageWatchers = 0,
	kReapply      = 1,
	kSync         = 2,
	kRegionUpdate = 3,
	kBusyPages    = 4,
	kRearmHash    = 5,
	kOther        = 6,
	kCount        = 7
};

inline const char* const kNames[kCount] = {
    "UpdatePageWatchers", "ReapplyProtection", "SyncProtection",
    "RegionUpdateProtection", "BusyPages", "rearm-hash", "protect-autre"};

struct Table {
	static constexpr unsigned kSlots = 1u << 16;
	struct Entry {
		std::atomic<uint64_t> page {~0ull};
		std::atomic<int>      site {-1};
	};
	std::unique_ptr<Entry[]> entries {new Entry[kSlots]};
};

inline Table& Get() {
	static Table table;
	return table;
}

inline std::atomic<uint64_t>& Counter(int site) {
	static std::atomic<uint64_t> counts[kCount] {};
	return counts[site];
}

// Portee : les appelants posent leur site, Protect() enregistre.
inline int& TlsSite() {
	static thread_local int site = -1;
	return site;
}

struct Scope {
	explicit Scope(Site s) : prev(TlsSite()) { TlsSite() = static_cast<int>(s); }
	~Scope() { TlsSite() = prev; }
	Scope(const Scope&)            = delete;
	Scope& operator=(const Scope&) = delete;
	int prev;
};

inline bool On() {
	static const bool on = [] {
		if (const char* value = std::getenv("APS5_PROT_ORIGIN"); value != nullptr) {
			return std::atoi(value) != 0;
		}
		return false;
	}();
	return on;
}

inline unsigned Slot(uint64_t page) {
	return static_cast<unsigned>((page * 0x9E3779B97F4A7C15ull) >> 48) & (Table::kSlots - 1);
}

inline void Note(uint64_t page, Site site) {
	if (!On()) { return; }
	auto&    table = Get();
	const unsigned base = Slot(page);
	for (unsigned probe = 0; probe < 4; ++probe) {
		auto& entry = table.entries[(base + probe) & (Table::kSlots - 1)];
		const uint64_t current = entry.page.load(std::memory_order_relaxed);
		if (current == page) {
			entry.site.store(site, std::memory_order_relaxed);
			return;
		}
		if (current == ~0ull) {
			uint64_t expected = ~0ull;
			if (entry.page.compare_exchange_strong(expected, page, std::memory_order_relaxed)) {
				entry.site.store(site, std::memory_order_relaxed);
				return;
			}
			if (expected == page) {
				entry.site.store(site, std::memory_order_relaxed);
				return;
			}
		}
	}
}

inline void NoteRange(uint64_t vaddr, uint64_t size, Site site, uint64_t page_size) {
	if (!On() || size == 0 || page_size == 0) { return; }
	const uint64_t first = vaddr / page_size;
	const uint64_t last  = (vaddr + size - 1) / page_size;
	if (last - first > 1024) {
		Note(first, site);
		return;
	}
	for (uint64_t page = first; page <= last; ++page) { Note(page, site); }
}

inline int Read(uint64_t page) {
	if (!On()) { return -1; }
	auto&    table = Get();
	const unsigned base = Slot(page);
	for (unsigned probe = 0; probe < 4; ++probe) {
		auto& entry = table.entries[(base + probe) & (Table::kSlots - 1)];
		const uint64_t current = entry.page.load(std::memory_order_relaxed);
		if (current == page) { return entry.site.load(std::memory_order_relaxed); }
		if (current == ~0ull) { return -1; }
	}
	return -1;
}

enum FaultProt : int { kProtReadOnly = 0, kProtNoAccess = 1, kProtGuard = 2, kProtWriteCopy = 3, kProtReadWrite = 4, kProtOther = 5, kProtCount = 6 };

inline const char* const kFaultNames[kProtCount] = {"READONLY", "NOACCESS", "GUARD", "WRITECOPY", "READWRITE", "autre"};

inline std::atomic<uint64_t>& FaultProtCounter(int index) {
	static std::atomic<uint64_t> counters[kProtCount] {};
	return counters[index];
}

// Point (2) du 25/11 : a chaque faute, on note la protection COURANTE de la page. Une page en
// WRITECOPY ou une vue de section lecture seule n'a pas ete posee par un VirtualProtect.
inline void NoteFaultProtection(uint64_t vaddr) {
	if (!On()) { return; }
	MEMORY_BASIC_INFORMATION info {};
	if (VirtualQuery(reinterpret_cast<void*>(vaddr & ~0xfffull), &info, sizeof(info)) == 0) { return; }
	const DWORD protect = info.Protect;
	int         index   = kProtOther;
	if ((protect & PAGE_GUARD) != 0) {
		index = kProtGuard;
	} else if ((protect & 0xffu) == PAGE_NOACCESS) {
		index = kProtNoAccess;
	} else if ((protect & 0xffu) == PAGE_READONLY) {
		index = kProtReadOnly;
	} else if ((protect & 0xffu) == PAGE_WRITECOPY) {
		index = kProtWriteCopy;
	} else if ((protect & 0xffu) == PAGE_READWRITE) {
		index = kProtReadWrite;
	}
	FaultProtCounter(index).fetch_add(1, std::memory_order_relaxed);
}

inline void Dump();
inline void DumpFaultProtections();

inline void NoteFault(uint64_t page) {
	if (!On()) { return; }
	const int site = Read(page);
	if (site >= 0 && site < kCount) { Counter(site).fetch_add(1, std::memory_order_relaxed); }

	// Vidage toutes les 5 s, quel que soit le fil qui faute (instrumentation seule).
	static std::atomic<int64_t> last_ms {0};
	const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::steady_clock::now().time_since_epoch())
	                        .count();
	auto prev = last_ms.load(std::memory_order_relaxed);
	if (now_ms - prev >= 5000 && last_ms.compare_exchange_strong(prev, now_ms)) {
			Dump();
			DumpFaultProtections();
		}
}

inline void Dump() {
	if (!On()) { return; }
	for (int site = 0; site < kCount; ++site) {
		const auto count = Counter(site).exchange(0, std::memory_order_relaxed);
		if (count != 0) {
			std::fprintf(stderr, "[prot-origin] site=%s fautes=%llu\n", kNames[site],
			             static_cast<unsigned long long>(count));
		}
	}
}

inline void DumpFaultProtections() {
	if (!On()) { return; }
	for (int index = 0; index < kProtCount; ++index) {
		const auto count = FaultProtCounter(index).exchange(0, std::memory_order_relaxed);
		if (count != 0) {
			std::fprintf(stderr, "[vp-wrap-fault] prot=%s fautes=%llu\n", kFaultNames[index],
			             static_cast<unsigned long long>(count));
		}
	}
}

}   // namespace Libs::Graphics::ProtOrigin

extern "C" inline int  Aps5ProtOriginOn() { return Libs::Graphics::ProtOrigin::On() ? 1 : 0; }
extern "C" inline void Aps5ProtOriginDump() { Libs::Graphics::ProtOrigin::Dump(); }

#endif
