#include "kernel/memory.h"
#include "ZoneLisible.hpp"

#include "MemoryShim.hpp"
#ifdef _WIN32
#include "GardeLecture.hpp"
#include "RamEssai.hpp"
#include "Lent.hpp"
#include "local/texture-offload.h"
#endif
#include <functional>
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include "FinMoteur.hpp"
#else
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace Libs::LibKernel::Memory {
bool IsGpuAddressRange(uint64_t vaddr,uint64_t size);
constexpr uint64_t kExtendedMemoryBase  = 0x080000000000ull;   // [greffe2] n'existe plus dans leur en-tete
constexpr uint64_t kExtendedMemorySize  = 512ull * 1024 * 1024 * 1024;

namespace {

#ifdef _WIN32
constexpr int PROT_NONE = 0;
constexpr int PROT_READ = 1;
constexpr int PROT_WRITE = 2;
constexpr int PROT_EXEC = 4;
#endif

constexpr uint64_t PageBits = 14;
constexpr uint64_t PageSize = uint64_t {1} << PageBits;
constexpr uint64_t PageMask = PageSize - 1u;
constexpr uint64_t BucketPages = uint64_t {1} << 16u;
constexpr uint64_t BucketCount = ((kExtendedMemoryBase + kExtendedMemorySize) >> PageBits) / BucketPages;
constexpr uint32_t PrivateEntry = ~uint32_t {0};
constexpr uint64_t HostPageSize = 0x1000;
constexpr uint64_t HostPageMask = HostPageSize - 1u;
constexpr size_t ProbeBatch = 512;
#ifndef _WIN32
constexpr uint64_t SeekMinBytes = uint64_t {64} << 10u;
constexpr uint64_t SeekFirstChunk = uint64_t {64} << 10u;
constexpr uint64_t SeekLastChunk = uint64_t {1} << 20u;
#endif

#if defined(__linux__)
class GuestDeliveryLock {
public:
	explicit GuestDeliveryLock(verrous::mutex& mutex) : m_lock(mutex) {}
	GuestDeliveryLock(const GuestDeliveryLock&) = delete;
	GuestDeliveryLock& operator=(const GuestDeliveryLock&) = delete;

private:
	struct Hold {
		Hold() { GuestDeliveryHold_nid_no_patch(); }
		~Hold() { GuestDeliveryRelease_nid_no_patch(); }
		Hold(const Hold&) = delete;
		Hold& operator=(const Hold&) = delete;
	};

	Hold m_hold;
	std::lock_guard<verrous::mutex> m_lock;
};
#else
using GuestDeliveryLock = std::lock_guard<verrous::mutex>;
#endif

class PageTable {
public:
	[[nodiscard]] uint32_t Load(uint64_t page) const {
		if (page / BucketPages >= BucketCount) return 0;
		const auto* entries = m_buckets[page / BucketPages].load(std::memory_order_acquire);
		return entries != nullptr ? entries[page % BucketPages].load(std::memory_order_relaxed) : 0;
	}

	[[nodiscard]] uint32_t LoadBacking(uint64_t page) const {
		const auto entry = Load(page);
		return entry == PrivateEntry ? 0 : entry;
	}

	void Store(uint64_t vaddr, uint64_t size, uint32_t first, bool step) {
		const auto end = vaddr + size;
		auto entry = first;
		for (auto page = vaddr >> PageBits; page < end >> PageBits; ++page) {
			const auto b = page / BucketPages;
			auto& bucket = m_buckets[b];
			auto* entries = bucket.load(std::memory_order_acquire);
			if (entries == nullptr) {
				if (first == 0) {
					page = (b + 1u) * BucketPages - 1u;
					continue;
				}
				auto* created = new std::atomic<uint32_t>[BucketPages] {};
				if (bucket.compare_exchange_strong(entries, created, std::memory_order_acq_rel)) {
					entries = created;
				} else {
					delete[] created;
				}
			}
			auto& gbucket = m_granule_counts[b];
			auto* counts = gbucket.load(std::memory_order_acquire);
			if (counts == nullptr) {
				auto* created = new std::atomic<uint16_t>[GranulesPerBucket] {};
				if (gbucket.compare_exchange_strong(counts, created, std::memory_order_acq_rel)) {
					counts = created;
				} else {
					delete[] created;
				}
			}
			const auto idx = page % BucketPages;
			const uint32_t prev = entries[idx].exchange(entry, std::memory_order_relaxed);
			if ((prev == 0) != (entry == 0)) {
				if (entry != 0) counts[idx / PagesPerGranule].fetch_add(1, std::memory_order_relaxed);
				else counts[idx / PagesPerGranule].fetch_sub(1, std::memory_order_relaxed);
			}
			if (step) ++entry;
		}
	}

	[[nodiscard]] bool AnyMapped(uint64_t vaddr, uint64_t size) const {
		for (auto page = vaddr >> PageBits; page < (vaddr + size + PageMask) >> PageBits; ++page) {
			if (page / BucketPages >= BucketCount) return false;
			if (m_buckets[page / BucketPages].load(std::memory_order_acquire) == nullptr) {
				page = (page / BucketPages + 1u) * BucketPages - 1u;
				continue;
			}
			if (Load(page) != 0) return true;
		}
		return false;
	}

	void StoreExecutable(uint64_t start, uint64_t end, bool executable) {
		for (auto host = start & ~HostPageMask; host < end; host += HostPageSize) {
			const auto page = host >> PageBits;
			if (page / BucketPages >= BucketCount) return;
			auto& bucket = m_exec[page / BucketPages];
			auto* bits = bucket.load(std::memory_order_acquire);
			if (bits == nullptr) {
				if (!executable) {
					host = (((page / BucketPages + 1u) * BucketPages) << PageBits) - HostPageSize;
					continue;
				}
				auto* created = new std::atomic<uint8_t>[BucketPages] {};
				if (bucket.compare_exchange_strong(bits, created, std::memory_order_acq_rel)) {
					bits = created;
				} else {
					delete[] created;
				}
			}
			const auto bit = static_cast<uint8_t>(1u << ((host >> 12u) & 3u));
			if (executable) {
				bits[page % BucketPages].fetch_or(bit, std::memory_order_relaxed);
			} else {
				bits[page % BucketPages].fetch_and(static_cast<uint8_t>(~bit), std::memory_order_relaxed);
			}
		}
	}

	[[nodiscard]] bool Executable(uint64_t vaddr) const {
		const auto page = vaddr >> PageBits;
		if (page / BucketPages >= BucketCount) return false;
		const auto* bits = m_exec[page / BucketPages].load(std::memory_order_acquire);
		return bits != nullptr && (bits[page % BucketPages].load(std::memory_order_relaxed) & (1u << ((vaddr >> 12u) & 3u))) != 0;
	}

	[[nodiscard]] uint8_t Probed(uint64_t host) const {
		const auto page = host >> PageBits;
		if (page / BucketPages >= BucketCount) return ProbeUnknown;
		const auto* bits = m_probe[page / BucketPages].load(std::memory_order_acquire);
		if (bits == nullptr) return ProbeUnknown;
		return static_cast<uint8_t>((bits[page % BucketPages].load(std::memory_order_acquire) >> ProbeShift(host)) & ProbeMask);
	}

	void StoreProbe(uint64_t host, bool readable) {
		const auto page = host >> PageBits;
		if (page / BucketPages >= BucketCount) return;
		auto& bucket = m_probe[page / BucketPages];
		auto* bits = bucket.load(std::memory_order_acquire);
		if (bits == nullptr) {
			auto* created = new std::atomic<uint8_t>[BucketPages] {};
			if (bucket.compare_exchange_strong(bits, created, std::memory_order_acq_rel)) {
				bits = created;
			} else {
				delete[] created;
			}
		}
		const auto shift = ProbeShift(host);
		const auto value = static_cast<uint8_t>((readable ? ProbeReadable : ProbeUnreadable) << shift);
		auto& slot = bits[page % BucketPages];
		auto current = slot.load(std::memory_order_relaxed);
		while (!slot.compare_exchange_weak(current, static_cast<uint8_t>((current & ~(ProbeMask << shift)) | value), std::memory_order_acq_rel)) {}
	}

	void ClearProbes(uint64_t start, uint64_t end) {
		for (auto host = start & ~HostPageMask; host < end; host += HostPageSize) {
			const auto page = host >> PageBits;
			if (page / BucketPages >= BucketCount) return;
			auto* bits = m_probe[page / BucketPages].load(std::memory_order_acquire);
			if (bits == nullptr) {
				host = (((page / BucketPages + 1u) * BucketPages) << PageBits) - HostPageSize;
				continue;
			}
			if ((host & PageMask) == 0 && end - host >= PageSize) {
				bits[page % BucketPages].store(0, std::memory_order_release);
				host += PageSize - HostPageSize;
				continue;
			}
			bits[page % BucketPages].fetch_and(static_cast<uint8_t>(~(ProbeMask << ProbeShift(host))), std::memory_order_acq_rel);
		}
	}

	static constexpr uint8_t ProbeUnknown = 0;
	static constexpr uint8_t ProbeUnreadable = 1;
	static constexpr uint8_t ProbeReadable = 3;

	template <typename Run>
	void ForEachMappedRun(Run&& run) const {
		uint64_t start = 0;
		bool open = false;
		for (uint64_t bucket = 0; bucket < BucketCount; ++bucket) {
			const auto* entries = m_buckets[bucket].load(std::memory_order_acquire);
			for (uint64_t index = 0; index < BucketPages; ++index) {
				const bool mapped = entries != nullptr && entries[index].load(std::memory_order_relaxed) != 0;
				const auto address = (bucket * BucketPages + index) << PageBits;
				if (mapped && !open) {
					start = address;
					open = true;
				} else if (!mapped && open) {
					run(start, address - start);
					open = false;
				}
				if (entries == nullptr && !open) break;
			}
		}
		if (open) run(start, (BucketCount * BucketPages << PageBits) - start);
	}

	// [Archstone vitesse] Collecte instantanee par compteur 2 Mio (512 uint16 = 1 Kio/bucket au lieu de 65536 uint32 = 256 Kio).
	void CollectGranules2M(std::vector<uint32_t>* out) const {
		out->clear();
		constexpr uint64_t MaxGranule = uint64_t {1} << 19u;
		for (uint64_t bucket = 0; bucket < BucketCount; ++bucket) {
			const auto* counts = m_granule_counts[bucket].load(std::memory_order_acquire);
			if (counts == nullptr) continue;
			const uint64_t base_g = bucket * GranulesPerBucket;
			if (base_g >= MaxGranule) break;
			for (uint64_t g = 0; g < GranulesPerBucket && base_g + g < MaxGranule; ++g) {
				if (counts[g].load(std::memory_order_relaxed) != 0)
					out->push_back(static_cast<uint32_t>(base_g + g));
			}
		}
	}

private:
	static constexpr uint8_t ProbeMask = 3;
	static constexpr uint64_t PagesPerGranule   = uint64_t {1} << (21u - PageBits);
	static constexpr uint64_t GranulesPerBucket = BucketPages / PagesPerGranule;

	[[nodiscard]] static unsigned ProbeShift(uint64_t host) {
		return static_cast<unsigned>(((host >> 12u) & 3u) * 2u);
	}

	std::array<std::atomic<std::atomic<uint32_t>*>, BucketCount> m_buckets {};
	std::array<std::atomic<std::atomic<uint16_t>*>, BucketCount> m_granule_counts {};
	std::array<std::atomic<std::atomic<uint8_t>*>, BucketCount> m_exec {};
	std::array<std::atomic<std::atomic<uint8_t>*>, BucketCount> m_probe {};
};

struct ViewState {
	uint8_t* base = nullptr;
	uint64_t guest_bytes = 0;
	uint64_t view_bytes = 0;
	uint64_t arena_start = 0;
	uint64_t arena_end = 0;
#ifndef _WIN32
	pid_t pid = 0;
	int guest_file = -1;
	int direct_file = -1;
#endif
	std::atomic<bool> enabled {false};
};

PageTable& Pages() {
	static auto* pages = new PageTable;
	return *pages;
}

ViewState& State() {
	static auto* state = new ViewState;
	return *state;
}

// [greffe2] combien de pages du jeu montrent chaque page de fond, et la protection voulue par le jeu.
template <typename T>
class Casier {
public:
	std::atomic<T>* Case(uint64_t page, bool creer) {
		if (page / BucketPages >= Paniers) return nullptr;
		auto& panier = m_paniers[page / BucketPages];
		auto* cases  = panier.load(std::memory_order_acquire);
		if (cases == nullptr) {
			if (!creer) return nullptr;
			auto* neuf = new std::atomic<T>[BucketPages] {};
			if (panier.compare_exchange_strong(cases, neuf, std::memory_order_acq_rel)) cases = neuf;
			else delete[] neuf;
		}
		return &cases[page % BucketPages];
	}

private:
	static constexpr uint64_t Paniers = uint64_t {1} << 16u;
	std::array<std::atomic<std::atomic<T>*>, Paniers> m_paniers {};
};
Casier<uint16_t>& Possesseurs() { static auto* c = new Casier<uint16_t>; return *c; }
Casier<uint8_t>&  Protections() { static auto* c = new Casier<uint8_t>; return *c; }

// Sous HookMutex : l'ancien fond des pages perd un possesseur, le nouveau en gagne un.
void ComptePossesseurs(uint64_t vaddr, uint64_t size, uint32_t first, bool step) {
	auto entry = first;
	for (auto page = vaddr >> PageBits; page < (vaddr + size) >> PageBits; ++page) {
		if (const auto ancien = Pages().LoadBacking(page); ancien != 0) {
			if (auto* c = Possesseurs().Case(ancien - 1u, false); c != nullptr && c->load(std::memory_order_relaxed) != 0) c->fetch_sub(1, std::memory_order_acq_rel);
		}
		if (entry != 0 && entry != PrivateEntry) {
			if (auto* c = Possesseurs().Case(entry - 1u, true); c != nullptr) c->fetch_add(1, std::memory_order_acq_rel);
		}
		if (step) ++entry;
	}
}

std::atomic<uint64_t> g_probe_epoch {0};
std::atomic<uint64_t> g_probe_calls {0};
std::atomic<bool> g_any_probe {false};

void ForgetProbes(uint64_t start, uint64_t size) {
	g_probe_epoch.fetch_add(1, std::memory_order_seq_cst);
	if (g_any_probe.load(std::memory_order_seq_cst)) Pages().ClearProbes(start, start + size);
}

std::atomic<uint64_t> g_backing_epoch {0};
constexpr uint64_t BackingChangeHistory = 4096;
verrous::mutex g_backing_changes_mutex;
std::array<std::pair<uint64_t, uint64_t>, BackingChangeHistory> g_backing_changes {};

void BumpBackingEpoch(uint64_t start, uint64_t size) noexcept {
	GuestDeliveryLock lock(g_backing_changes_mutex);
	const auto epoch = g_backing_epoch.load(std::memory_order_relaxed) + 1;
	g_backing_changes[epoch % BackingChangeHistory] = {start, size};
	g_backing_epoch.store(epoch, std::memory_order_release);
}

bool FirstClamp(uint64_t vaddr, uint64_t size, uint64_t clamped) {
	static verrous::mutex mutex;
	static std::set<std::tuple<uint64_t, uint64_t, uint64_t>> reported;
	GuestDeliveryLock lock(mutex);
	return reported.emplace(vaddr, size, clamped).second;
}

#ifndef _WIN32
constexpr uint64_t HostPage = 0x1000;

struct HostRange {
	uint64_t first = 0;
	uint64_t end = 0;
};

HostRange HostPages(uint64_t address, uint64_t bytes) {
	return {address & ~(HostPage - 1u), (address + bytes + HostPage - 1u) & ~(HostPage - 1u)};
}

struct HostWriteHold {
	HostRange pages;
	bool overridden = false;
};

verrous::mutex g_host_write_holds_mutex;
std::vector<HostWriteHold> g_host_write_holds;

enum class PageKeep : uint8_t { Writable, Untouched };

struct KeptRange {
	HostRange pages;
	PageKeep keep = PageKeep::Writable;
};

#if defined(__linux__)
void KeepThreadStack(void* context, std::uintptr_t first, std::uintptr_t end) {
	static_cast<std::vector<KeptRange>*>(context)->push_back({HostPages(first, end - first), PageKeep::Untouched});
}
#endif

bool ProtectHostPages(uint64_t start, uint64_t stop, int protection, const std::vector<KeptRange>& kept) {
	if (kept.empty()) return ::mprotect(reinterpret_cast<void*>(start), stop - start, protection) == 0;
	std::vector<uint64_t> bounds {start, stop};
	for (const auto& range : kept) {
		if (range.pages.first > start && range.pages.first < stop) bounds.push_back(range.pages.first);
		if (range.pages.end > start && range.pages.end < stop) bounds.push_back(range.pages.end);
	}
	std::sort(bounds.begin(), bounds.end());
	bounds.erase(std::unique(bounds.begin(), bounds.end()), bounds.end());
	const auto protection_at = [&](uint64_t page) {
		auto applied = protection;
		for (const auto& range : kept) {
			if (page < range.pages.first || page >= range.pages.end) continue;
			if (range.keep == PageKeep::Untouched) return -1;
			applied = protection | PROT_READ | PROT_WRITE;
		}
		return applied;
	};
	for (std::size_t index = 0; index + 1 < bounds.size();) {
		const auto applied = protection_at(bounds[index]);
		auto next = index + 1;
		while (next + 1 < bounds.size() && protection_at(bounds[next]) == applied) ++next;
		if (applied >= 0 && ::mprotect(reinterpret_cast<void*>(bounds[index]), bounds[next] - bounds[index], applied) != 0) return false;
		index = next;
	}
	return true;
}
#endif

std::recursive_mutex& HookMutex() {
	static auto* mutex = new std::recursive_mutex;
	return *mutex;
}

Shim::RangeHook g_map_hook = nullptr;
// [fresh-0110] libkernel annonce la vue AVANT la protection : le moteur ne pouvait pas savoir si le jeu ecrit dans la
// memoire neuve et la croyait deja ecrite (5 Mio epargnes au lieu de 1 521 chez Kyty, meme PC).
std::atomic<Shim::ProtectionHook> g_protect_hook {nullptr};
std::atomic<bool>                 g_protection_suit {false};
// Ce que le jeu a montre avant le moteur (peut etre ecrit sans avoir ete vu) : adresse du fond, octets. Sous HookMutex.
std::vector<std::pair<uint64_t, uint64_t>> g_avant_moteur;
Shim::RangeHook g_unmap_hook = nullptr;

bool ValidRange(uint64_t vaddr, uint64_t size) {
	return size != 0 && UINT64_MAX - vaddr >= size;
}

#ifndef _WIN32
bool SparseReadsEnabled() {
	const char* value = std::getenv("ANYPS5_KYTY_SPARSE_READS");
	if (value == nullptr || *value == '\0') return true;
	const std::string_view text(value);
	if (text != "0" && text != "1") Shim::Fail("KytyShim memory: ANYPS5_KYTY_SPARSE_READS=%s is neither 0 nor 1\n", value);
	return text == "1";
}
#endif

void CopyFromView(uint8_t* destination, uint64_t offset, uint64_t bytes) {
	const auto& state = State();
#ifdef _WIN32
	std::memcpy(destination, state.base + offset, bytes);
#else
	if (bytes < SeekMinBytes || state.guest_file < 0) {
		std::memcpy(destination, state.base + offset, bytes);
		return;
	}
	const auto end = offset + bytes;
	auto chunk = SeekFirstChunk;
	for (auto cursor = offset; cursor < end;) {
		const bool guest = cursor < state.guest_bytes;
		const auto file = guest ? state.guest_file : state.direct_file;
		const auto file_start = guest ? 0 : state.guest_bytes;
		const auto file_stop = guest ? std::min(end, state.guest_bytes) : end;
		auto* out = destination + (cursor - offset);
		const auto data = ::lseek(file, static_cast<off_t>(cursor - file_start), SEEK_DATA);
		if (data < 0 && errno != ENXIO) {
			std::memcpy(out, state.base + cursor, file_stop - cursor);
			cursor = file_stop;
			continue;
		}
		const auto hole_end = data < 0 ? file_stop : std::min(file_stop, file_start + static_cast<uint64_t>(data));
		if (hole_end > cursor) {
			std::memset(out, 0, hole_end - cursor);
			cursor = hole_end;
			chunk = SeekFirstChunk;
			continue;
		}
		const auto copy_end = std::min(file_stop, (cursor & ~(chunk - 1u)) + chunk);
		std::memcpy(out, state.base + cursor, copy_end - cursor);
		cursor = copy_end;
		chunk = std::min(chunk * 2u, SeekLastChunk);
	}
#endif
}

template <typename Region, typename Gap>
void ForEachRun(uint64_t vaddr, uint64_t size, Region&& region, Gap&& gap) {
	const auto& pages = Pages();
	const auto end = vaddr + size;
	for (auto start = vaddr; start < end;) {
		const auto entry = pages.LoadBacking(start >> PageBits);
		const uint32_t step = entry != 0 ? 1 : 0;
		auto expected = entry + step;
		auto stop = (start | PageMask) + 1u;
		while (stop < end && pages.LoadBacking(stop >> PageBits) == expected) {
			stop += PageSize;
			expected += step;
		}
		stop = std::min(stop, end);
		if (entry != 0) {
			region((uint64_t {entry - 1u} << PageBits) + (start & PageMask), start, stop - start);
		} else {
			gap(start, stop - start);
		}
		start = stop;
	}
}

#ifdef _WIN32
bool HostReadable(const MEMORY_BASIC_INFORMATION& memory) {
	constexpr DWORD Readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
	return memory.State == MEM_COMMIT && (memory.Protect & PAGE_GUARD) == 0 && (memory.Protect & Readable) != 0;
}

uint64_t ReadablePrefix(uint64_t start, uint64_t end) {
	for (auto cursor = start; cursor < end;) {
		MEMORY_BASIC_INFORMATION memory {};
		if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(cursor)), &memory, sizeof(memory)) != sizeof(memory) || !HostReadable(memory)) {
			return cursor - start;
		}
		cursor = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
	}
	return end - start;
}

void CopyReadable(uint64_t start, uint8_t* destination, uint64_t bytes) {
	const auto end = start + bytes;
	const HANDLE process = GetCurrentProcess();
	for (auto cursor = start; cursor < end;) {
		SIZE_T read = 0;
		const bool complete = ReadProcessMemory(process, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(cursor)), destination + (cursor - start), end - cursor, &read) != 0;
		if (complete) return;
		cursor += read;
		if (cursor < end) {
			const auto page_end = std::min(end, (cursor | HostPageMask) + 1u);
			SIZE_T page_read = 0;
			if (ReadProcessMemory(process, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(cursor)), destination + (cursor - start), page_end - cursor, &page_read) == 0) {
				std::memset(destination + (cursor - start), 0, page_end - cursor);
			}
			cursor = page_end;
		}
	}
}
#else
size_t ReadOwnMemory(const iovec& local, const iovec* remote, size_t count) {
	const auto read = ::process_vm_readv(State().pid, &local, 1, remote, count, 0);
	if (read >= 0) return static_cast<size_t>(read);
	if (errno != EFAULT) Shim::Fail("KytyShim memory: process_vm_readv on guest memory failed: %s\n", std::strerror(errno));
	return 0;
}

uint64_t ReadablePrefix(uint64_t start, uint64_t end) {
	auto& pages = Pages();
	for (auto cursor = start; cursor < end;) {
		const auto known = pages.Probed(cursor);
		if (known == PageTable::ProbeUnreadable) return cursor - start;
		if (known == PageTable::ProbeReadable) {
			cursor = (cursor | HostPageMask) + 1u;
			continue;
		}
		std::array<iovec, ProbeBatch> remote {};
		std::array<char, ProbeBatch> sink {};
		size_t count = 0;
		for (auto page = cursor; page < end && count < ProbeBatch && (count == 0 || pages.Probed(page) == PageTable::ProbeUnknown); page = (page | HostPageMask) + 1u) {
			remote[count++] = {reinterpret_cast<void*>(static_cast<std::uintptr_t>(page)), 1};
		}
		const auto epoch = g_probe_epoch.load(std::memory_order_seq_cst);
		g_any_probe.store(true, std::memory_order_seq_cst);
		g_probe_calls.fetch_add(1, std::memory_order_relaxed);
		const iovec local {sink.data(), count};
		const auto read = ReadOwnMemory(local, remote.data(), count);
		const auto known_end = std::min(read + 1u, count);
		for (size_t i = 0; i < known_end; ++i) pages.StoreProbe(reinterpret_cast<std::uintptr_t>(remote[i].iov_base), i < read);
		const auto probed_end = (reinterpret_cast<std::uintptr_t>(remote[known_end - 1u].iov_base) | HostPageMask) + 1u;
		if (g_probe_epoch.load(std::memory_order_seq_cst) != epoch) pages.ClearProbes(cursor, probed_end);
		if (read < count) return reinterpret_cast<std::uintptr_t>(remote[read].iov_base) - start;
		cursor = probed_end;
	}
	return end - start;
}
#endif

uint64_t UnreportedMappedPrefix(uint64_t start, uint64_t end) {
	const auto& state = State();
	if (start < state.arena_start || start >= state.arena_end) return 0;
	return ReadablePrefix(start, std::min(end, state.arena_end));
}

bool AnyUnreportedMapped(uint64_t start, uint64_t end) {
	const auto& state = State();
	end = std::min(end, state.arena_end);
#ifdef _WIN32
	return ZoneLisible::Existe(std::max(start, state.arena_start), end, HostReadable);   // [zones]
#endif
	for (auto cursor = std::max(start, state.arena_start); cursor < end; cursor = (cursor | HostPageMask) + 1u) {
		if (ReadablePrefix(cursor, end) != 0) return true;
	}
	return false;
}

#ifndef _WIN32
void CopyReadable(uint64_t start, uint8_t* destination, uint64_t bytes) {
	const auto end = start + bytes;
	for (auto cursor = start; cursor < end;) {
		std::array<iovec, ProbeBatch> remote {};
		size_t count = 0;
		auto stop = cursor;
		while (stop < end && count < ProbeBatch) {
			const auto next = std::min(end, (stop | HostPageMask) + 1u);
			remote[count++] = {reinterpret_cast<void*>(static_cast<std::uintptr_t>(stop)), next - stop};
			stop = next;
		}
		const iovec local {destination + (cursor - start), stop - cursor};
		cursor += ReadOwnMemory(local, remote.data(), count);
		if (cursor < stop) {
			const auto skipped = std::min(end, (cursor | HostPageMask) + 1u);
			std::memset(destination + (cursor - start), 0, skipped - cursor);
			cursor = skipped;
		}
	}
}
#endif

void CopyUnreported(uint64_t start, uint8_t* destination, uint64_t bytes) {
	const auto& state = State();
	const auto end = start + bytes;
	const auto low = std::max(start, state.arena_start);
	const auto high = std::min(end, state.arena_end);
	if (low >= high) {
		std::memset(destination, 0, bytes);
		return;
	}
	std::memset(destination, 0, low - start);
	CopyReadable(low, destination + (low - start), high - low);
	std::memset(destination + (high - start), 0, end - high);
}

void CopyGuestPages(uint64_t start, uint8_t* destination, uint64_t bytes) {
	const auto& pages = Pages();
	const auto end = start + bytes;
	for (auto cursor = start; cursor < end;) {
		const bool reported = pages.Load(cursor >> PageBits) == PrivateEntry;
		auto stop = std::min(end, (cursor | PageMask) + 1u);
		while (stop < end && (pages.Load(stop >> PageBits) == PrivateEntry) == reported) stop = std::min(end, stop + PageSize);
		if (reported) {
			std::memcpy(destination + (cursor - start), reinterpret_cast<const void*>(cursor), stop - cursor);
		} else {
			CopyUnreported(cursor, destination + (cursor - start), stop - cursor);
		}
		cursor = stop;
	}
}

uint64_t MappedPrefix(uint64_t vaddr, uint64_t size) {
	const auto& pages = Pages();
	const auto end = vaddr + size;
	auto cursor = vaddr;
	while (cursor < end) {
		if (pages.Load(cursor >> PageBits) != 0) {
			cursor = std::min(end, (cursor | PageMask) + 1u);
			continue;
		}
		auto stop = std::min(end, (cursor | PageMask) + 1u);
		while (stop < end && pages.Load(stop >> PageBits) == 0) stop = std::min(end, stop + PageSize);
		cursor += UnreportedMappedPrefix(cursor, stop);
		if (cursor < stop) break;
	}
	return cursor - vaddr;
}

int HostProtection(Common::VirtualMemory::Mode mode) {
	switch (mode) {
		case Common::VirtualMemory::Mode::Read: return PROT_READ;
		case Common::VirtualMemory::Mode::Write:
		case Common::VirtualMemory::Mode::ReadWrite: return PROT_READ | PROT_WRITE;
		case Common::VirtualMemory::Mode::Execute: return PROT_EXEC;
		case Common::VirtualMemory::Mode::ExecuteRead: return PROT_EXEC | PROT_READ;
		case Common::VirtualMemory::Mode::ExecuteWrite:
		case Common::VirtualMemory::Mode::ExecuteReadWrite: return PROT_EXEC | PROT_READ | PROT_WRITE;
		case Common::VirtualMemory::Mode::NoAccess:
		default: return PROT_NONE;
	}
}

int GuestProtectionBits(Common::VirtualMemory::Mode mode) {
	const auto host = HostProtection(mode);
	return ((host & PROT_READ) != 0 ? 0x01 : 0) | ((host & PROT_WRITE) != 0 ? 0x02 : 0) | ((host & PROT_EXEC) != 0 ? 0x04 : 0);
}

#ifdef _WIN32
void ChangeGuardedView(uint64_t a,uint64_t n,uint32_t first,bool step,bool replacing);
#endif
void StoreGuestView(uint64_t a,uint64_t n,uint32_t first,bool step,bool replacing=false) {
#ifdef _WIN32
	if (ReadGuardsOn()) return ChangeGuardedView(a,n,first,step,replacing);
#endif
	Pages().Store(a,n,first,step);
}

void OnViewChange(std::uintptr_t address, std::size_t bytes, std::uint64_t offset) {
	const Lent::Operation lente("vue",address,bytes);
	if (((address | bytes) & PageMask) != 0) {
		Shim::Fail("KytyShim memory: libkernel reported a view change 0x%016" PRIx64 "+0x%zx that is not 16 KiB aligned\n", static_cast<uint64_t>(address), bytes);
	}
	std::lock_guard lock(HookMutex());
	auto& pages = Pages();
	ForgetProbes(address, bytes);
	if (offset == DirectMemoryViewReplacing) {
		if (pages.AnyMapped(address, bytes)) {
			if (g_unmap_hook != nullptr) g_unmap_hook(address, bytes);
			ComptePossesseurs(address, bytes, 0, false);
			StoreGuestView(address, bytes, 0, false, true);
			BumpBackingEpoch(address, bytes);
		}
		GuestArena::GuestArenaNoteHostProtection_nid_no_patch(address, bytes, true);
		return;
	}
	if (offset == DirectMemoryViewUnmapped) {
		const bool mapped = pages.AnyMapped(address, bytes);
		if (mapped && g_unmap_hook != nullptr) g_unmap_hook(address, bytes);
		ComptePossesseurs(address, bytes, 0, false);
		StoreGuestView(address, bytes, 0, false);
		BumpBackingEpoch(address, bytes);
		GuestArena::GuestArenaNoteHostProtection_nid_no_patch(address, bytes, true);
		return;
	}
	uint32_t first = PrivateEntry;
	bool step = false;
	if (offset != DirectMemoryViewPrivate) {
		if ((offset & PageMask) != 0 || (offset >> PageBits) + (bytes >> PageBits) >= PrivateEntry) {
			Shim::Fail("KytyShim memory: libkernel reported view offset 0x%016" PRIx64 " for 0x%016" PRIx64 "+0x%zx\n", offset, static_cast<uint64_t>(address), bytes);
		}
		first = static_cast<uint32_t>(offset >> PageBits) + 1u;
		step = true;
	}
	ComptePossesseurs(address, bytes, first, step);
	StoreGuestView(address, bytes, first, step);
	BumpBackingEpoch(address, bytes);
	if (step && g_protect_hook.load(std::memory_order_acquire) == nullptr) g_avant_moteur.emplace_back(offset, bytes);
	if (g_map_hook != nullptr) {
		bool neuve = offset != DirectMemoryViewPrivate && g_protect_hook.load(std::memory_order_acquire) != nullptr;
		for (auto page = address; neuve && page < address + bytes; page += PageSize) neuve = Shim::ProtectionAt(page) < 0;
		g_protection_suit.store(neuve, std::memory_order_release);
		g_map_hook(address, bytes);
		g_protection_suit.store(false, std::memory_order_release);
	}
}

void OnProtectionChange(std::uintptr_t address, std::size_t bytes, int protection) {
	if (UINT64_MAX - address < bytes) {
		Shim::Fail("KytyShim memory: libkernel reported a protection change 0x%016" PRIx64 "+0x%zx past the address space\n", static_cast<uint64_t>(address), bytes);
	}
	Pages().StoreExecutable(address, address + bytes, protection >= 0 && (protection & 0x04) != 0);
	ForgetProbes(address, bytes);
	// [greffe2] 0x80 = connue ; bits du jeu : 1 lecture, 2 ecriture, 4 execution, 0x30 carte graphique
	for (auto page = address >> PageBits; page < (address + bytes + PageMask) >> PageBits; ++page) {
		if (auto* c = Protections().Case(page, protection >= 0); c != nullptr)
			c->store(protection >= 0 ? static_cast<uint8_t>(0x80 | (protection & 0x37)) : 0, std::memory_order_release);
	}
	if (protection < 0) return;
	if (const auto hook = g_protect_hook.load(std::memory_order_acquire); hook != nullptr) hook(address, bytes, protection);
}

void EnableViewOnce() {
	auto& state = State();
	uint8_t* view = nullptr;
	std::size_t guest_bytes = 0;
	std::size_t view_bytes = 0;
	try {
		if (!DirectMemoryEnableView_nid_no_patch(&OnViewChange, &view, &guest_bytes, &view_bytes)) {
			Shim::Fail("KytyShim memory: the guest arena is not available, so guest memory has no second view\n");
		}
	} catch (const std::exception& error) {
		Shim::Fail("KytyShim memory: enabling the second view of guest memory failed: %s\n", error.what());
	}
	std::uintptr_t arena_base = 0;
	std::size_t arena_bytes = 0;
	GuestArena::GuestArenaRange_nid_postfix(&arena_base, &arena_bytes);
	state.arena_start = arena_base;
	state.arena_end = arena_base + arena_bytes;
#ifndef _WIN32
	state.pid = ::getpid();
#endif
	state.base = view;
	state.guest_bytes = guest_bytes;
	state.view_bytes = view_bytes;
	std::fprintf(stderr, "[kyty] second view of guest memory at %p: guest range 0x%zx bytes, direct memory after it, 0x%zx bytes in all\n", static_cast<void*>(view), guest_bytes, view_bytes);
#ifndef _WIN32
	if (SparseReadsEnabled()) {
		int guest_file = -1;
		int direct_file = -1;
		if (!DirectMemoryViewFiles_nid_no_patch(&guest_file, &direct_file) || guest_file < 0 || direct_file < 0) {
			Shim::Fail("KytyShim memory: libkernel did not give the files behind the second view of guest memory\n");
		}
		state.guest_file = guest_file;
		state.direct_file = direct_file;
	}
#endif
	DirectMemoryWatchProtections_nid_no_patch(&OnProtectionChange);
	state.enabled.store(true, std::memory_order_release);
}

}

namespace Shim {

void Fail(const char* format, ...) {
	va_list args;
	va_start(args, format);
	std::vfprintf(stderr, format, args);
	va_end(args);
	std::fflush(stderr);
	std::abort();
}

bool ViewEnabled() {
	return State().enabled.load(std::memory_order_acquire);
}

#ifndef _WIN32
void HoldHostWrite(std::uintptr_t address, std::size_t bytes) {
	GuestDeliveryLock lock(g_host_write_holds_mutex);
	g_host_write_holds.push_back({HostPages(address, bytes)});
}

bool ReleaseHostWrite(std::uintptr_t address, std::size_t bytes) {
	const auto pages = HostPages(address, bytes);
	GuestDeliveryLock lock(g_host_write_holds_mutex);
	const auto hold = std::find_if(g_host_write_holds.begin(), g_host_write_holds.end(), [&pages](const auto& held) { return held.pages.first == pages.first && held.pages.end == pages.end; });
	if (hold == g_host_write_holds.end()) return false;
	const bool overridden = hold->overridden;
	*hold = g_host_write_holds.back();
	g_host_write_holds.pop_back();
	return overridden;
}
#endif

bool IsBacked(uint64_t vaddr, uint64_t size) {
	if (!ValidRange(vaddr, size)) return false;
	const auto& pages = Pages();
	for (auto page = vaddr >> PageBits; page <= (vaddr + size - 1u) >> PageBits; ++page) {
		if (pages.LoadBacking(page) == 0) return false;
	}
	return true;
}

bool InGuestSpace(uint64_t vaddr, uint64_t size) {
	return ValidRange(vaddr, size) && ViewEnabled() && vaddr < State().guest_bytes && size <= State().guest_bytes - vaddr;
}

bool OverlapsPrivate(uint64_t vaddr, uint64_t size) {
	const auto& pages = Pages();
	const auto end = vaddr + size;
	// [zones] les pages non declarees qui se suivent sont interrogees ensemble : meme reponse, moins d'appels.
	const auto first = vaddr & ~HostPageMask;
	const auto last = (end + HostPageMask) & ~HostPageMask;
	uint64_t gap_start = 0, gap_end = 0;
	for (auto page = vaddr & ~PageMask; page < end; page += PageSize) {
		const auto entry = pages.Load(page >> PageBits);
		if (entry == PrivateEntry) return true;
		if (entry != 0) continue;
		if (gap_end != page) {
			if (gap_start < gap_end && AnyUnreportedMapped(std::max(gap_start, first), std::min(gap_end, last))) return true;
			gap_start = page;
		}
		gap_end = page + PageSize;
	}
	return gap_start < gap_end && AnyUnreportedMapped(std::max(gap_start, first), std::min(gap_end, last));
}

bool TryWriteBackedRuns(uint64_t vaddr, const void* data, uint64_t size) {
	if (data == nullptr || !InGuestSpace(vaddr, size) || OverlapsPrivate(vaddr, size)) return false;
	const auto* source = static_cast<const uint8_t*>(data);
	auto* base = State().base;
	ForEachRun(
	    vaddr, size,
	    [&](uint64_t offset, uint64_t start, uint64_t bytes) { std::memcpy(base + offset, source + (start - vaddr), bytes); },
	    [](uint64_t, uint64_t) {});
	return true;
}

bool TryWriteBackedQwords(uint64_t vaddr, const uint64_t* values, uint32_t count, uint64_t stride) {
	if (count == 0 || values == nullptr) return false;
	const auto size = uint64_t {count - 1u} * stride + sizeof(uint64_t);
	if (!InGuestSpace(vaddr, size) || OverlapsPrivate(vaddr, size)) return false;
	if (const auto* backing = static_cast<const uint8_t*>(FindBackingPointer(vaddr, size)); backing != nullptr) {
		auto* target = const_cast<uint8_t*>(backing);
		for (uint32_t i = count; i-- > 0;) {
			*reinterpret_cast<volatile uint64_t*>(target + i * stride) = values[i];
		}
		return true;
	}
	for (uint32_t i = count; i-- > 0;) {
		(void)TryWriteBackedRuns(vaddr + i * stride, &values[i], sizeof(uint64_t));
	}
	return true;
}

bool ProtectionSuit() noexcept { return g_protection_suit.load(std::memory_order_acquire); }

void SetGpuRangeHooks(RangeHook map, RangeHook unmap, ProtectionHook protect) {
	std::lock_guard lock(HookMutex());
	g_map_hook = map;
	g_unmap_hook = unmap;
	g_protect_hook.store(protect, std::memory_order_release);
	if (map != nullptr) Pages().ForEachMappedRun([&](uint64_t start, uint64_t size) { map(start, size); });
}

// [greffe2]
bool Unique(uint64_t vaddr, uint64_t size) {
	if (!IsBacked(vaddr, size)) return false;
	for (auto page = vaddr >> PageBits; page <= (vaddr + size - 1u) >> PageBits; ++page) {
		const auto entry = Pages().LoadBacking(page);
		if (entry == 0) return false;
		const auto* c = Possesseurs().Case(entry - 1u, false);
		if (c == nullptr || c->load(std::memory_order_acquire) != 1) return false;
	}
	return true;
}

bool TryWriteUniqueNoWait(uint64_t vaddr, uint64_t size, bool dry, const std::function<void(uint8_t*)>& ecrire) {
	std::unique_lock lock(HookMutex(), std::try_to_lock);   // aucun changement de vue pendant l'ecriture ; occupe : refus
	if (!lock.owns_lock()) return false;
	auto* fond = static_cast<uint8_t*>(const_cast<void*>(FindBackingPointer(vaddr, size)));
	if (fond == nullptr || !Unique(vaddr, size)) return false;
	if (!dry) ecrire(fond);
	return true;
}

int ProtectionAt(uint64_t vaddr) {
	const auto* c = Protections().Case(vaddr >> PageBits, false);
	const auto  v = c != nullptr ? c->load(std::memory_order_acquire) : uint8_t {0};
	return (v & 0x80) != 0 ? (v & 0x7f) : -1;
}

void ForEachMapped(uint64_t vaddr, uint64_t size, const std::function<void(uint64_t, uint64_t, bool)>& run) {
	const auto end = vaddr + size;
	for (auto start = vaddr; start < end;) {
		const auto kind = [](uint64_t at) { const auto e = Pages().Load(at >> PageBits); return e == 0 ? 0 : e == PrivateEntry ? 2 : 1; };
		const auto here = kind(start);
		auto       stop = std::min(end, (start | PageMask) + 1u);
		while (stop < end && kind(stop) == here) stop = std::min(end, stop + PageSize);
		if (here != 0) run(start, stop - start, here == 2);
		start = stop;
	}
}

uint64_t BackingRunEnd(uint64_t vaddr) {
	// Memoire par fil : la meme grande plage est redemandee des milliers de fois par image (6,6 % du fil de rendu, partie7).
	struct Plage { uint64_t epoque = ~uint64_t {0}, debut = 0, fin = 0; };
	thread_local std::array<Plage, 256> plages {};
	const auto epoque = g_backing_epoch.load(std::memory_order_acquire);
	auto&      plage  = plages[(vaddr >> 20u) * 0x9e3779b97f4a7c15ull >> 56u];
	if (plage.epoque == epoque && vaddr >= plage.debut && vaddr < plage.fin) return plage.fin;
	const auto depart = vaddr >> PageBits << PageBits;
	const auto fini   = [&](uint64_t fin) { plage = {epoque, depart, fin}; return fin; };
	auto entry = Pages().LoadBacking(vaddr >> PageBits);
	if (entry == 0) return 0;
	auto page = vaddr >> PageBits;
	do { ++page; ++entry; } while (Pages().LoadBacking(page) == entry);
	return fini(page << PageBits);
}

uint64_t MappedRunEnd(uint64_t vaddr) {
	auto page = vaddr >> PageBits;
	if (Pages().Load(page) == 0) return 0;
	const auto protection = ProtectionAt(vaddr);
	do { ++page; } while (Pages().Load(page) != 0 && ProtectionAt(page << PageBits) == protection);
	return page << PageBits;
}

void Granules2M(std::vector<uint32_t>* out) {
	Pages().CollectGranules2M(out);
}

void ViewBounds(uint64_t* base, uint64_t* size) {
	*base = reinterpret_cast<uint64_t>(State().base);
	*size = State().view_bytes;
}

void ForEachSeenBefore(const std::function<void(uint64_t, uint64_t)>& run) {
	std::lock_guard lock(HookMutex());
	for (const auto& [offset, bytes]: g_avant_moteur) run(reinterpret_cast<uint64_t>(State().base) + offset, bytes);
}

uint64_t ProbeCalls() {
	return g_probe_calls.load(std::memory_order_relaxed);
}

void EnableView() {
	EnableViewOnce();
}

uint64_t DirectMappedBytes() {
	uint64_t bytes = 0;
	const auto guest_bytes = State().guest_bytes;
	Pages().ForEachMappedRun([&](uint64_t run_start, uint64_t run_size) {
		for (auto page = run_start; page < run_start + run_size; page += PageSize) {
			const auto entry = Pages().LoadBacking(page >> PageBits);
			if (entry != 0 && (uint64_t {entry - 1u} << PageBits) >= guest_bytes) bytes += PageSize;
		}
	});
	return bytes;
}

}

#ifdef _WIN32
namespace {
using UGuard = uint64_t;
struct GuardHost {
	UGuard backing(UGuard p) const {
		if (!IsGpuAddressRange(p,1)) return 0;
		const auto index = Pages().LoadBacking(p >> PageBits);
		if (!index || !State().base) return 0;
		return reinterpret_cast<UGuard>(State().base) + (UGuard{index-1} << PageBits) + (p & PageMask);
	}
	bool readable(UGuard p) const { const int prot=Shim::ProtectionAt(p); return prot>=0 && (prot & 3)!=0; }
	bool excluded(UGuard p,UGuard b) const {
		return TextureOffload::MayOverlap(p,4096) || TextureOffload::MayOverlapBacking(b,4096);
	}
	static bool query(UGuard p, MEMORY_BASIC_INFORMATION& m) {
		return VirtualQuery(reinterpret_cast<void*>(p),&m,sizeof m)==sizeof m &&
		       m.State==MEM_COMMIT && m.Type==MEM_MAPPED;
	}
	bool pin(UGuard b) const {
		const Lent::Operation lente("verrouiller-page",b,4096);
		MEMORY_BASIC_INFORMATION m{};
		return query(b,m) && !(m.Protect & (PAGE_NOACCESS|PAGE_GUARD)) &&
		       VirtualLock(reinterpret_cast<void*>(b),4096)!=0;
	}
	bool unlock(UGuard b) const {
		const Lent::Operation lente("deverrouiller-page",b,4096);
		return VirtualUnlock(reinterpret_cast<void*>(b),4096)!=0 || GetLastError()==ERROR_NOT_LOCKED;
	}
	ArchReadGuard::State state(UGuard p) const {
		MEMORY_BASIC_INFORMATION m{};
		if (!query(p,m)) return ArchReadGuard::State::Unknown;
		return m.Protect==PAGE_NOACCESS ? ArchReadGuard::State::Blocked : ArchReadGuard::State::Open;
	}
	bool set(UGuard p,UGuard n,unsigned flags,unsigned* previous) const {
		DWORD old=0;
		const int64_t t=Lent::On() ? Lent::Ns() : 0;
		const bool ok=VirtualProtect(reinterpret_cast<void*>(p),n,flags,&old)!=0;
		if (t) Lent::t_noyau+=Lent::Ns()-t;
		if (!ok) return false;
		*previous=old;
		return true;
	}
	bool guard(UGuard p,UGuard n) const {
		unsigned old=0;
		return set(p,n,PAGE_READONLY | PAGE_GUARD,&old);
	}
	bool rearm(UGuard p) const {
		MEMORY_BASIC_INFORMATION m{};
		if (!query(p,m)) return false;
		// A different fault may have already restored write access or a hot trap.
		if (m.Protect!=PAGE_READONLY) return (m.Protect & PAGE_GUARD)!=0 || m.Protect==PAGE_READWRITE || m.Protect==PAGE_NOACCESS;
		return guard(p,4096);
	}
};
bool HotEnabled() {
	static const bool on=[] {
		const char* s=std::getenv("KYTY_HOT_READS");
		// Offload can discard a backing page even after a failed drop (void hook).
		// Keep guards, but never pin memory in this optional configuration.
		return (!s || *s!='0') && !TextureOffload::AnyEnabled();
	}();
	return on;
}
uint64_t HotMinimum() {
	const char* v=std::getenv("KYTY_HOT_READS_MIN_AVAIL_MB");
	char* end=nullptr;
	const auto n=v ? std::strtoull(v,&end,10) : 0;
	// [noires-0110] 512, not 1536: below it the hot pages stand aside for one-shot guards, and another thread reads a page in a guard's gap
	// (KytyPS5 #242: 3.5 % of the picture flashing, textures there one frame and gone the next; seen by Fate at 800 MiB). They are at most
	// 32 MiB, locked, and the game closes itself under 650 MiB (ARCHSTONE_ARRET_MIO).
	return v && end!=v && *end==0 && n<=1048576 ? n : 512;
}
auto& Guards() {
	static auto* table=new ArchReadGuard::Table<GuardHost>(GuardHost{},HotEnabled(),HotMinimum());
	return *table;
}
void ChangeGuardedView(uint64_t a,uint64_t n,uint32_t first,bool step,bool replacing) {
	const Lent::Operation lente(replacing ? "vue-remplacee" : "vue-changee",a,n);
	Guards().remap(a,n,[&]{Pages().Store(a,n,first,step);},replacing);
}
uint64_t FreeForGuard() {
	MEMORYSTATUSEX m{sizeof m};
	return GlobalMemoryStatusEx(&m) ? RamEssai(m.ullAvailPhys>>20,'g') : 0;
}
// [attente-0110] The table's system calls (ArchReadGuard::Table::work), on a thread of their own.
HANDLE g_garde_fin=nullptr,g_garde_fil=nullptr;
DWORD WINAPI GardeFil(void*) {
	(void)SetThreadDescription(GetCurrentThread(),L"Archstone.Garde");
	for (DWORD wait=5;WaitForSingleObject(g_garde_fin,wait)==WAIT_TIMEOUT;) {
		bool any=false;
		for (int i=0;i<64 && Guards().work(GetTickCount64());++i) any=true;
		wait=any ? 5 : 20;
	}
	return 0;
}
SIZE_T oldMin{},oldMax{},newMin{},newMax{};
DWORD oldFlags{};
bool quotaChanged=false;
}
bool ReadGuardsOn() {
	static const bool active=[] {
		MEMORYSTATUSEX m{sizeof m};
		// [garde-0114] every PC since 0.1.13; KYTY_READ_GUARD=0 turns the guards off, and the 650 MiB close (ArretMemoire.hpp) comes back with it
		return GlobalMemoryStatusEx(&m) && ArchReadGuard::enabled(m.ullTotalPhys,std::getenv("KYTY_READ_GUARD"));
	}();
	return active;
}
void StartReadGuards() {
	if (!ReadGuardsOn()) return;
	const auto free=FreeForGuard();
	Guards().start(free);
	// Process quota only, as in AllowHotReadLocks. Never change OS settings,
	// raise a soft maximum only to the new minimum. Skip hard limits.
	if (HotEnabled() && free && free>=HotMinimum() && !quotaChanged &&
	    GetProcessWorkingSetSizeEx(GetCurrentProcess(),&oldMin,&oldMax,&oldFlags) && !(oldFlags & 5u)) {   // [chaud-0110] 1 et 4 = limites dures ; Windows rend 0xA (« pas de limite dure ») d'habitude, et !oldFlags refusait donc toujours
		newMin=oldMin+(40ull<<20);
		newMax=std::max(oldMax,newMin);
		if (newMin>oldMin) quotaChanged=SetProcessWorkingSetSizeEx(GetCurrentProcess(),newMin,newMax,oldFlags)!=0;
	}
	if (HotEnabled() && g_garde_fil==nullptr) {
		g_garde_fin=CreateEventW(nullptr,TRUE,FALSE,nullptr);
		g_garde_fil=g_garde_fin!=nullptr ? CreateThread(nullptr,0,&GardeFil,nullptr,0,nullptr) : nullptr;
	}
	std::fprintf(stderr,"[read-guard] active, hot=%d min=%llu MiB quota=%d\n",int(HotEnabled()),
	             static_cast<unsigned long long>(HotMinimum()),int(quotaChanged));
}
void StopReadGuards() {
	if (!ReadGuardsOn()) return;
	if (g_garde_fil!=nullptr) {
		SetEvent(g_garde_fin);
		FinMoteur::Attendre(g_garde_fil,2000);
		CloseHandle(g_garde_fil); CloseHandle(g_garde_fin);
		g_garde_fil=g_garde_fin=nullptr;
	}
	Guards().stop();
	SIZE_T a{},b{}; DWORD flags{};
	if (quotaChanged && !Guards().size() && GetProcessWorkingSetSizeEx(GetCurrentProcess(),&a,&b,&flags)
	    && a==newMin && b==newMax && flags==oldFlags)
		quotaChanged=!SetProcessWorkingSetSizeEx(GetCurrentProcess(),oldMin,oldMax,oldFlags);
	const auto s=Guards().report();
	std::fprintf(stderr,"[read-guard] guards=%llu hot=%llu locks=%llu refused=%llu failures=%llu remaining=%zu\n",
	             s.guards,s.traps,s.locked,s.lockFailures,s.failed+s.unlockFailures,Guards().size());
}
void NoteHotRead(uint64_t p) {
	if (IsGpuAddressRange(p,1) && ReadGuardsOn() && HotEnabled()) { const Lent::Operation lente("page-chaude",p,4096); Guards().note(p,GetTickCount64()); }
}
void CoolHotReads() {
	if (!ReadGuardsOn() || !HotEnabled()) return;
	static std::atomic<uint64_t> sample{};
	const auto now=GetTickCount64();
	auto prev=sample.load(std::memory_order_relaxed);
	if (now-prev>=100 && sample.compare_exchange_strong(prev,now)) { const Lent::Operation lente("pages-froides",0,0); Guards().tick(now,FreeForGuard()); }
}
void DropHotReadsBacking(uint64_t b,uint64_t size) {
	if (ReadGuardsOn()) Guards().drop(b,size);
}
// [rendre-0112] (Rendre.hpp) VirtualUnlock sur une page non verrouillee la sort du jeu de pages ; sur une page chaude il ouvrirait la porte
// que la garde doit tenir fermee.
void SortirDuJeuDePages(const uint8_t* fond,uint64_t size) {
	const auto sortir=[](uint64_t b,uint64_t n) { (void)VirtualUnlock(reinterpret_cast<void*>(b),n); };
	if (ReadGuardsOn()) Guards().trim(reinterpret_cast<uint64_t>(fond),size,sortir);
	else sortir(reinterpret_cast<uint64_t>(fond),size);
}
bool RearmerGarde(uint64_t address) noexcept {
	return IsGpuAddressRange(address,1) && ReadGuardsOn() && Guards().rearm(address & ~uint64_t{4095});
}
#else
bool ReadGuardsOn() { return false; }
void CoolHotReads() {}
void DropHotReadsBacking(uint64_t,uint64_t) {}
#endif

bool TryReadBacking(uint64_t vaddr, void* data, uint64_t size) {
	if (data == nullptr || !Shim::IsBacked(vaddr, size)) return false;
	auto* destination = static_cast<uint8_t*>(data);
	ForEachRun(
	    vaddr, size,
	    [&](uint64_t offset, uint64_t start, uint64_t bytes) { CopyFromView(destination + (start - vaddr), offset, bytes); },
	    [&](uint64_t start, uint64_t bytes) { std::memset(destination + (start - vaddr), 0, bytes); });
	return true;
}

const void* FindBackingPointer(uint64_t vaddr, uint64_t size) {
	if (!ValidRange(vaddr, size) || !Shim::ViewEnabled()) return nullptr;
	const uint8_t* result = nullptr;
	bool split = false;
	const auto* base = State().base;
	ForEachRun(
	    vaddr, size,
	    [&](uint64_t offset, uint64_t start, uint64_t) {
		    if (start == vaddr) {
			    result = base + offset;
		    } else {
			    split = true;
		    }
	    },
	    [&](uint64_t, uint64_t) { split = true; });
	return split ? nullptr : result;
}

bool TryGetBackingPieces(uint64_t vaddr, uint64_t size, std::vector<std::pair<const uint8_t*, uint64_t>>& pieces) {
	pieces.clear();
	if (!ValidRange(vaddr, size) || !Shim::ViewEnabled()) return false;
	bool complete = true;
	const auto* base = State().base;
	ForEachRun(
	    vaddr, size,
	    [&](uint64_t offset, uint64_t, uint64_t bytes) { pieces.emplace_back(base + offset, bytes); },
	    [&](uint64_t, uint64_t) { complete = false; });
	return complete && !pieces.empty();
}

bool TryGetSparseBackingPieces(uint64_t vaddr, uint64_t size, std::vector<std::pair<const uint8_t*, uint64_t>>& pieces) {
	if (TryGetBackingPieces(vaddr, size, pieces)) return true;
	pieces.clear();
	if (!Shim::InGuestSpace(vaddr, size) || Shim::OverlapsPrivate(vaddr, size)) return false;
	const auto* base = State().base;
	ForEachRun(
	    vaddr, size,
	    [&](uint64_t offset, uint64_t, uint64_t bytes) { pieces.emplace_back(base + offset, bytes); },
	    [&](uint64_t, uint64_t bytes) { pieces.emplace_back(nullptr, bytes); });
	return true;
}

bool IsBackingReadable(uint64_t vaddr, uint64_t size) {
	return Shim::IsBacked(vaddr, size);
}

uint64_t BackingEpoch() noexcept {
	return g_backing_epoch.load(std::memory_order_acquire);
}

bool BackingChangesSince(uint64_t epoch, std::vector<std::pair<uint64_t, uint64_t>>& changes) {
	GuestDeliveryLock lock(g_backing_changes_mutex);
	const auto current = g_backing_epoch.load(std::memory_order_relaxed);
	if (current - epoch > BackingChangeHistory) return false;
	for (auto change = epoch + 1; change <= current; ++change) {
		changes.push_back(g_backing_changes[change % BackingChangeHistory]);
	}
	return true;
}

bool IsFullyMapped(uint64_t vaddr, uint64_t size) {
	if (!ValidRange(vaddr, size)) return size == 0;
	return Shim::IsBacked(vaddr, size) || MappedPrefix(vaddr, size) == size;
}

uint64_t ClampRangeSize(uint64_t vaddr, uint64_t size) {
	if (!ValidRange(vaddr, size)) {
		Shim::Fail("KytyShim memory: attempted to access invalid address 0x%016" PRIx64 " with size 0x%016" PRIx64 "\n", vaddr, size);
	}
	if (IsFullyMapped(vaddr, size)) return size;
	const auto clamped = MappedPrefix(vaddr, size);
	if (clamped == 0) {
		Shim::Fail("KytyShim memory: attempted to access invalid address 0x%016" PRIx64 " with size 0x%016" PRIx64 "\n", vaddr, size);
	}
	if (FirstClamp(vaddr, size, clamped)) std::fprintf(stderr, "KytyShim memory: clamped buffer range addr=0x%016" PRIx64 " size=0x%016" PRIx64 " to 0x%016" PRIx64 "\n", vaddr, size, clamped);
	return clamped;
}

template <bool CopyPrivate>
static bool CopySparse(uint64_t vaddr, void* data, uint64_t size) {
	if (TryReadBacking(vaddr, data, size)) return true;
	if (data == nullptr || !Shim::InGuestSpace(vaddr, size)) return false;
	if constexpr (!CopyPrivate) {
		if (Shim::OverlapsPrivate(vaddr, size)) return false;
	}
	auto* destination = static_cast<uint8_t*>(data);
	ForEachRun(
	    vaddr, size,
	    [&](uint64_t offset, uint64_t start, uint64_t bytes) { CopyFromView(destination + (start - vaddr), offset, bytes); },
	    [&](uint64_t start, uint64_t bytes) {
		    if constexpr (CopyPrivate) {
			    CopyGuestPages(start, destination + (start - vaddr), bytes);
		    } else {
			    std::memset(destination + (start - vaddr), 0, bytes);
		    }
	    });
	return true;
}

bool TryReadSparseBacking(uint64_t vaddr, void* data, uint64_t size) {
	return CopySparse<false>(vaddr, data, size);
}

bool CopySparseMemory(uint64_t vaddr, void* data, uint64_t size) {
	return CopySparse<true>(vaddr, data, size);
}

// [vp-kyty] levier slot 15 (Tune.cpp) : bit 2 = un seul VirtualProtect par plage mappee.
extern "C" int Aps5TuneGet(int slot);
// [vp-kyty] compteur du repli du bit 4 : nombre d'appels uniques refuses (la boucle par granule
// reprend alors). Sans objet tant que le bit 4 est a 0 : le bloc n'est jamais atteint.
namespace {
std::atomic<uint64_t> g_vp1_echecs {0};
// [vp-kyty] compteur NOYAU : nombre d'appels VirtualProtect reellement emis par le shim.
// C'est la seule mesure qui voit l'effet du bit 4 (le compteur du moteur, vprotect, est
// inchange par construction : le bit 4 agit SOUS lui). A comparer aux fautes/image.
std::atomic<uint64_t> g_vp_noyau {0};
}
extern "C" uint64_t Aps5VpSyscalls() noexcept { return g_vp_noyau.load(std::memory_order_relaxed); }
extern "C" void     Aps5Vp1EchecsAdd() noexcept { g_vp1_echecs.fetch_add(1, std::memory_order_relaxed); }
extern "C" uint64_t Aps5Vp1Echecs() noexcept { return g_vp1_echecs.load(std::memory_order_relaxed); }
// [vp-prof] enveloppe de mesure autour d'un VirtualProtect : levier a 0 => appel direct, zero surcout.
extern "C" uint64_t Aps5VpBegin();
extern "C" void     Aps5VpEnd(uint64_t t0, int writable);
extern "C" uint64_t Aps5VpFuncBegin();
extern "C" void     Aps5VpFuncEnd(uint64_t t0);

// [vp-diag] Attribution des appels (levier slot 16, defaut 0) : qui appelle ProtectGuestHostMemory ?
// Un appel sur 4096 est echantillonne. Pour chaque echantillon : module et offset de l adresse de
// retour (_ReturnAddress() evalue dans ProtectGuestHostMemory, donc l appelant reel -- AgcDriver,
// libkernel, VEH, GuestArena ou DirectMemory), mode demande, taille, et identifiant de fil.
// Chaque fenetre de 512 echantillons imprime le top 16 des couples module+offset, la repartition
// par mode, par fil, et le nombre d appels noyau par appel moteur. Aucun cout a 0.
namespace vp_diag {
struct Entree {
	uint64_t base = 0;
	uint64_t off = 0;
	uint64_t n = 0;
	uint64_t octets = 0;
	uint64_t mode[4] = {};
	char     module[40] = {};
};
struct Stats {
	verrous::mutex lock;
	uint64_t   seen = 0;
	uint64_t   calls = 0;
	uint64_t   granules = 0;
	uint64_t   bytes = 0;
	uint64_t   bucket[6] = {};
	uint64_t   unmapped[3] = {};
	uint64_t   same = 0, diff = 0, distinct = 0;
	uint64_t   region = 0, commit = 0, reserve = 0, free = 0;
	uint64_t   last_alloc = 0;
	uint64_t   prev_no = 0, syscalls = 0, intervalles = 0;
	uint64_t   mode_tout[4] = {};
	uint64_t   sans_base = 0;
	Entree     top[16];
	int        ntop = 0;
	uint64_t   fils[8] = {};
	uint64_t   fils_n[8] = {};
	int        nfils = 0;
};
Stats g;
}

template <typename Mapped>
static void VpDiagSample(const uint64_t host_first, const uint64_t host_end, const uint64_t size,
                         const int mode, const uint64_t retour, const Mapped& mapped) {
	if (Aps5TuneGet(16) == 0) { return; }
	++vp_diag::g.seen;
	if ((vp_diag::g.seen % 4096u) != 0) { return; }
	std::lock_guard<verrous::mutex> guard(vp_diag::g.lock);
	const uint64_t noyau = Aps5VpSyscalls();
	if (vp_diag::g.prev_no != 0) {
		vp_diag::g.syscalls += noyau - vp_diag::g.prev_no;
		vp_diag::g.intervalles += 4096;
	}
	vp_diag::g.prev_no = noyau;
	++vp_diag::g.calls;
	vp_diag::g.bytes += size;
	const uint64_t granules = (host_end - host_first) / PageSize;
	vp_diag::g.granules += granules;
	const uint64_t b = granules <= 1 ? 0 : granules == 2 ? 1 : granules == 3 ? 2 : granules == 4 ? 3
	                 : granules <= 16 ? 4 : 5;
	++vp_diag::g.bucket[b];
	uint64_t unmapped = 0;
	for (auto granule = host_first & ~PageMask; granule < host_end; granule += PageSize) {
		if (mapped.Load(granule >> PageBits) == 0) { ++unmapped; }
	}
	++vp_diag::g.unmapped[unmapped == 0 ? 0 : unmapped == 1 ? 1 : 2];
	if (granules >= 2) {
		MEMORY_BASIC_INFORMATION premier {};
		if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(host_first)), &premier,
		                 sizeof(premier)) == sizeof(premier)) {
			vp_diag::g.region += premier.RegionSize;
			if (premier.State == MEM_COMMIT) { ++vp_diag::g.commit; }
			else if (premier.State == MEM_RESERVE) { ++vp_diag::g.reserve; }
			else { ++vp_diag::g.free; }
			const auto base = reinterpret_cast<std::uintptr_t>(premier.AllocationBase);
			if (base != vp_diag::g.last_alloc) { ++vp_diag::g.distinct; vp_diag::g.last_alloc = base; }
			MEMORY_BASIC_INFORMATION second {};
			if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(host_first + PageSize)),
			                 &second, sizeof(second)) == sizeof(second)) {
				if (second.AllocationBase == premier.AllocationBase) { ++vp_diag::g.same; }
				else { ++vp_diag::g.diff; }
			}
		}
	}
	const int m = (mode < 0 || mode > 3) ? 3 : mode;
	++vp_diag::g.mode_tout[m];
	if (retour != 0) {
		HMODULE h = nullptr;
		uint64_t base = 0;
		char nom[40] = "(sans module)";
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                       reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(retour)), &h) && h != nullptr) {
			base = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
			wchar_t chemin[260] = {};
			if (GetModuleFileNameW(h, chemin, 260) != 0) {
				int d = 0;
				for (int i = 0; chemin[i] != 0; ++i) {
					if (chemin[i] == L'\\' || chemin[i] == L'/') { d = i + 1; }
				}
				WideCharToMultiByte(CP_UTF8, 0, chemin + d, -1, nom, sizeof(nom), nullptr, nullptr);
			}
		} else {
			++vp_diag::g.sans_base;
		}
		const uint64_t off = retour - base;
		bool trouve = false;
		for (int i = 0; i < vp_diag::g.ntop; ++i) {
			if (vp_diag::g.top[i].base == base && vp_diag::g.top[i].off == off) {
				++vp_diag::g.top[i].n; vp_diag::g.top[i].octets += size; ++vp_diag::g.top[i].mode[m];
				trouve = true; break;
			}
		}
		if (!trouve && vp_diag::g.ntop < 16) {
			auto& e = vp_diag::g.top[vp_diag::g.ntop];
			e.base = base; e.off = off; e.n = 1; e.octets = size; ++e.mode[m];
			std::snprintf(e.module, sizeof(e.module), "%s", nom);
			++vp_diag::g.ntop;
		}
	}
	const auto tid = static_cast<uint64_t>(GetCurrentThreadId());
	bool vu = false;
	for (int i = 0; i < vp_diag::g.nfils; ++i) {
		if (vp_diag::g.fils[i] == tid) { ++vp_diag::g.fils_n[i]; vu = true; break; }
	}
	if (!vu && vp_diag::g.nfils < 8) {
		vp_diag::g.fils[vp_diag::g.nfils] = tid;
		vp_diag::g.fils_n[vp_diag::g.nfils] = 1;
		++vp_diag::g.nfils;
	}
	if (vp_diag::g.calls >= 512) {
		const double appels = static_cast<double>(vp_diag::g.calls);
		std::fprintf(stderr,
		             "[vp-diag] appels=512 sur_echantillon=4096 granule_moy=%.2f plage_moy=%.0f o b1=%llu b2=%llu "
		             "b3=%llu b4=%llu b5_16=%llu b17p=%llu trou0=%llu trou1=%llu trou2p=%llu alloc_meme=%llu "
		             "alloc_diff=%llu alloc_distinctes=%llu region_moy=%.0f commit=%llu reserve=%llu free=%llu "
		             "noyau_par_appel=%.2f m0=%llu m1=%llu m2=%llu m3=%llu sans_base=%llu\n",
		             static_cast<double>(vp_diag::g.granules) / appels,
		             static_cast<double>(vp_diag::g.bytes) / appels,
		             static_cast<unsigned long long>(vp_diag::g.bucket[0]),
		             static_cast<unsigned long long>(vp_diag::g.bucket[1]),
		             static_cast<unsigned long long>(vp_diag::g.bucket[2]),
		             static_cast<unsigned long long>(vp_diag::g.bucket[3]),
		             static_cast<unsigned long long>(vp_diag::g.bucket[4]),
		             static_cast<unsigned long long>(vp_diag::g.bucket[5]),
		             static_cast<unsigned long long>(vp_diag::g.unmapped[0]),
		             static_cast<unsigned long long>(vp_diag::g.unmapped[1]),
		             static_cast<unsigned long long>(vp_diag::g.unmapped[2]),
		             static_cast<unsigned long long>(vp_diag::g.same),
		             static_cast<unsigned long long>(vp_diag::g.diff),
		             static_cast<unsigned long long>(vp_diag::g.distinct),
		             static_cast<double>(vp_diag::g.region) / appels,
		             static_cast<unsigned long long>(vp_diag::g.commit),
		             static_cast<unsigned long long>(vp_diag::g.reserve),
		             static_cast<unsigned long long>(vp_diag::g.free),
		             vp_diag::g.intervalles != 0
		                 ? static_cast<double>(vp_diag::g.syscalls) / static_cast<double>(vp_diag::g.intervalles)
		                 : 0.0,
		             static_cast<unsigned long long>(vp_diag::g.mode_tout[0]),
		             static_cast<unsigned long long>(vp_diag::g.mode_tout[1]),
		             static_cast<unsigned long long>(vp_diag::g.mode_tout[2]),
		             static_cast<unsigned long long>(vp_diag::g.mode_tout[3]),
		             static_cast<unsigned long long>(vp_diag::g.sans_base));
		for (int i = 0; i < vp_diag::g.ntop; ++i) {
			const auto& e = vp_diag::g.top[i];
			std::fprintf(stderr,
			             "[vp-diag-top] %2d %s+0x%llx n=%llu part=%.1f%% m0=%llu m1=%llu m2=%llu m3=%llu taille_moy=%.0f\n",
			             i + 1, e.module, static_cast<unsigned long long>(e.off),
			             static_cast<unsigned long long>(e.n),
			             100.0 * static_cast<double>(e.n) / appels,
			             static_cast<unsigned long long>(e.mode[0]),
			             static_cast<unsigned long long>(e.mode[1]),
			             static_cast<unsigned long long>(e.mode[2]),
			             static_cast<unsigned long long>(e.mode[3]),
			             e.n != 0 ? static_cast<double>(e.octets) / static_cast<double>(e.n) : 0.0);
		}
		for (int i = 0; i < vp_diag::g.nfils; ++i) {
			std::fprintf(stderr, "[vp-diag-fil] tid=%llu n=%llu part=%.1f%%\n",
			             static_cast<unsigned long long>(vp_diag::g.fils[i]),
			             static_cast<unsigned long long>(vp_diag::g.fils_n[i]),
			             100.0 * static_cast<double>(vp_diag::g.fils_n[i]) / appels);
		}
		std::fflush(stderr);
		vp_diag::g.calls = 0; vp_diag::g.granules = 0; vp_diag::g.bytes = 0;
		for (int i = 0; i < 6; i++) { vp_diag::g.bucket[i] = 0; }
		vp_diag::g.unmapped[0] = vp_diag::g.unmapped[1] = vp_diag::g.unmapped[2] = 0;
		vp_diag::g.same = vp_diag::g.diff = vp_diag::g.distinct = 0;
		vp_diag::g.region = vp_diag::g.commit = vp_diag::g.reserve = vp_diag::g.free = 0;
		vp_diag::g.syscalls = vp_diag::g.intervalles = 0;
		vp_diag::g.ntop = 0; vp_diag::g.nfils = 0; vp_diag::g.sans_base = 0;
		for (int i = 0; i < 4; i++) { vp_diag::g.mode_tout[i] = 0; }
	}
}

// ---------------------------------------------------------------- lev34 no-prot-churn (shim)
// Levier 34, slot 30 de Tune.cpp (env APS5_NO_PROT_CHURN, puis liaison\no-prot-churn.txt).
// 0 (defaut) = comportement strictement inchange : aucune table lue, aucun compteur, un seul
// test d'atomics par appel de protection.
// 1 = on ne re-emet pas un VirtualProtect qui demande la protection DEJA en place sur la plage
// (c'est la transition RW -> RO -> RW payee deux fois dans la meme image). Le cache par page
// n'est qu'un filtre : VirtualQuery tranche avant de sauter, parce que libc.prx (WindowsMappings,
// GuestArena) protege les memes pages depuis un autre module et peut avoir change l'etat.
#ifdef _WIN32
namespace lev34 {
constexpr int      kSlot  = 30;
constexpr unsigned kSlots = 1u << 17;   // 128 k entrees de 8 octets = 1 Mio, .bss du PRX

struct Entry {
	std::atomic<uint64_t> key {~0ull};   // (page << 9) | protection Windows demandee, garde comprise
};
Entry                 g_cache[kSlots];
std::atomic<uint64_t> g_vp_sautes {0};      // VirtualProtect non emis : page deja dans l'etat demande
std::atomic<uint64_t> g_appels_sautes {0};  // appels dont toute la plage etait deja dans l'etat demande
std::atomic<uint64_t> g_pages_sautees {0};

inline bool On() { return Aps5TuneGet(kSlot) != 0; }

inline unsigned Slot(uint64_t page) {
	return static_cast<unsigned>(((page * 0x9E3779B97F4A7C15ull) >> 40) & (kSlots - 1));
}

// (une page de garde en lecture seule n'est pas une page en lecture seule : la garde compte dans la cle)
inline DWORD    Etat(DWORD protection) { return (protection & 0xffu) | ((protection & PAGE_GUARD) != 0 ? 0x100u : 0u); }
inline uint64_t Key(uint64_t page, DWORD protection) { return (page << 9) | Etat(protection); }

inline bool CacheHit(uint64_t page, DWORD protection) {
	return g_cache[Slot(page)].key.load(std::memory_order_relaxed) == Key(page, protection);
}

inline bool Deja(uint64_t page, DWORD protection) {
	if (!CacheHit(page, protection)) { return false; }
	MEMORY_BASIC_INFORMATION info {};
	const auto*              address = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(page << 12));
	if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT ||
	    Etat(info.Protect) != Etat(protection)) {
		g_cache[Slot(page)].key.store(~0ull, std::memory_order_relaxed);
		return false;
	}
	return true;
}

inline void Remember(void* address, uint64_t bytes, DWORD protection) {
	const uint64_t first = reinterpret_cast<std::uintptr_t>(address) >> 12;
	const uint64_t last  = (reinterpret_cast<std::uintptr_t>(address) + bytes + 0xfffu) >> 12;
	for (uint64_t page = first; page < last; page++) {
		g_cache[Slot(page)].key.store(Key(page, protection), std::memory_order_relaxed);
	}
}

inline void Report() {
	const uint64_t vp = g_vp_sautes.load(std::memory_order_relaxed);
	if ((vp & 0xfffu) != 0) { return; }   // une ligne toutes les 4096 economies
	std::fprintf(stderr, "[lev34] vp sautes=%llu appels=%llu pages=%llu (protection deja en place)\n",
	             static_cast<unsigned long long>(vp),
	             static_cast<unsigned long long>(g_appels_sautes.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pages_sautees.load(std::memory_order_relaxed)));
	std::fflush(stderr);
}
} // namespace lev34
#else
namespace lev34 {
inline bool On() { return false; }
inline bool CacheHit(uint64_t, int) { return false; }
inline bool Deja(uint64_t, int) { return false; }
inline void Remember(void*, uint64_t, int) {}
inline void Report() {}
} // namespace lev34
#endif

// ------------------------------------------------------------- levier 39 : prot-coalesce
// Fusion des pages contigues de MEME protection en UN SEUL VirtualProtect.
// A 0 (defaut) : les compteurs restent a zero, aucun QueryPerformanceCounter n'est appele, les
// chemins d'origine sont inchanges au bit pres.
// Preuve : une ligne [prot-coal] toutes les 10 s donnant les granules demandes, les appels
// systeme reellement emis, le nombre d'appels fusionnes, les refus et le cout par image.
extern "C" uint64_t Aps5CurrentFrame();   // Attentes.cpp : compteur d'images, avance a chaque image
namespace lev39 {
constexpr int kSlot = 32;   // Tune.cpp : "prot-coalesce", env APS5_PROT_COALESCE, fichier liaison\prot-coalesce.txt

#ifdef _WIN32
std::atomic<uint64_t> g_demandes {0};   // granules soumis a la protection (chemin granules)
std::atomic<uint64_t> g_appels {0};     // appels systeme reellement emis par ce chemin
std::atomic<uint64_t> g_fusions {0};    // appels couvrant plus d'un granule
std::atomic<uint64_t> g_sautees {0};    // pages demandees mais sautees par levier 34 (deja en place)
std::atomic<uint64_t> g_refus {0};      // fusions rejetees (VirtualProtect en echec sur la plage)
std::atomic<uint64_t> g_ticks {0};      // temps cumule de la boucle, en ticks QPC
std::atomic<uint64_t> g_images {0};     // compteur d'images au debut de la fenetre
std::atomic<uint64_t> g_next {0};       // echeance du prochain rapport (ticks QPC)

inline bool On() { return Aps5TuneGet(kSlot) != 0; }

inline uint64_t Ticks() {
	LARGE_INTEGER counter = {};
	QueryPerformanceCounter(&counter);
	return static_cast<uint64_t>(counter.QuadPart);
}

inline uint64_t Freq() {
	static const uint64_t freq = [] {
		LARGE_INTEGER value = {};
		QueryPerformanceFrequency(&value);
		return static_cast<uint64_t>(value.QuadPart);
	}();
	return freq;
}

// Appele une fois par ProtectGuestHostMemory quand le levier est arme. Les compteurs sont des
// ECHANGES : chaque ligne decrit exactement la fenetre ecoulee, sans accumulation.
void Add(uint64_t demandes, uint64_t appels, uint64_t fusions, uint64_t sautees, uint64_t refus,
         uint64_t ticks) {
	g_demandes.fetch_add(demandes, std::memory_order_relaxed);
	g_appels.fetch_add(appels, std::memory_order_relaxed);
	g_fusions.fetch_add(fusions, std::memory_order_relaxed);
	g_sautees.fetch_add(sautees, std::memory_order_relaxed);
	g_refus.fetch_add(refus, std::memory_order_relaxed);
	g_ticks.fetch_add(ticks, std::memory_order_relaxed);
	const uint64_t now = Ticks();
	const uint64_t due = g_next.load(std::memory_order_relaxed);
	if (due == 0) {
		// Premiere entree : on prend la reference d'images ICI, sinon la premiere fenetre
		// compterait toutes les images depuis le demarrage et sous-estimerait le ms/img.
		std::fprintf(stderr,
		             "[prot-coal] actif v2 (slot 32) : granules contigus du shim fusionnes, chemin "
		             "bit 2 (un appel par requete) compte, plages differees de memoryTracker "
		             "fusionnees, rapport toutes les 10 s\n");
		std::fflush(stderr);
		g_images.store(Aps5CurrentFrame(), std::memory_order_relaxed);
		g_next.store(now + Freq() * 10u, std::memory_order_relaxed);
		return;
	}
	if (now < due) {
		return;
	}
	g_next.store(now + Freq() * 10u, std::memory_order_relaxed);
	const uint64_t d = g_demandes.exchange(0, std::memory_order_relaxed);
	const uint64_t a = g_appels.exchange(0, std::memory_order_relaxed);
	const uint64_t f = g_fusions.exchange(0, std::memory_order_relaxed);
	const uint64_t s = g_sautees.exchange(0, std::memory_order_relaxed);
	const uint64_t r = g_refus.exchange(0, std::memory_order_relaxed);
	const uint64_t t = g_ticks.exchange(0, std::memory_order_relaxed);
	const uint64_t frame = Aps5CurrentFrame();
	const uint64_t images = frame - g_images.exchange(frame, std::memory_order_relaxed);
	const double   freq = static_cast<double>(Freq());
	const double   ms = freq == 0.0 ? 0.0 : static_cast<double>(t) * 1000.0 / freq;
	const double   par_image = images == 0 ? 0.0 : ms / static_cast<double>(images);
	const double   par_appel = a == 0 ? 0.0 : static_cast<double>(d) / static_cast<double>(a);
	std::fprintf(stderr,
	             "[prot-coal] demandes=%llu appels=%llu fusion=%llu sautees=%llu ms/img=%.2f "
	             "refus=%llu images=%llu pages/appel=%.2f\n",
	             static_cast<unsigned long long>(d), static_cast<unsigned long long>(a),
	             static_cast<unsigned long long>(f), static_cast<unsigned long long>(s), par_image,
	             static_cast<unsigned long long>(r), static_cast<unsigned long long>(images),
	             par_appel);
	std::fflush(stderr);
}
#else
inline bool On() { return false; }
inline void Add(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
#endif
}   // namespace lev39

static BOOL Aps5ProtectTimed(void* address, uint64_t bytes, DWORD protection, DWORD* previous,
                             const int writable) {
	const Lent::Operation lente(protection==PAGE_NOACCESS ? "protection-lecture" : writable ? "ouverture" : "protection-ecriture",reinterpret_cast<uint64_t>(address),bytes);
	const uint64_t t0 = Aps5VpBegin();
	g_vp_noyau.fetch_add(1, std::memory_order_relaxed);
	BOOL ok;
	if (ReadGuardsOn()) {
		unsigned old=0;
		ok=Guards().protect(reinterpret_cast<uint64_t>(address),bytes,protection,PAGE_NOACCESS,
		                   PAGE_READONLY | PAGE_GUARD,&old);
		if (ok) *previous=old;
	} else ok=VirtualProtect(address,static_cast<SIZE_T>(bytes),protection,previous);
#ifdef _WIN32
	if (ok != 0 && lev34::On()) { lev34::Remember(address, bytes, protection); }   // [lev34] inerte a 0
#endif
	Aps5VpEnd(t0, writable);   // inerte si t0 == 0
	return ok;
}

bool ProtectGuestHostMemory(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode) {
	if (!ValidRange(vaddr, size)) return false;
	const auto protection = HostProtection(mode);
	const bool writable = (protection & PROT_WRITE) != 0;
	const uint64_t vp_func_t0 = Aps5VpFuncBegin();   // [vp-prof] duree de la fonction entiere
#ifdef _WIN32
	const DWORD host_protection = protection == PROT_NONE                               ? PAGE_NOACCESS
	                              : (protection & PROT_EXEC) != 0 && writable             ? PAGE_EXECUTE_READWRITE
	                              : (protection & PROT_EXEC) != 0 && (protection & PROT_READ) != 0 ? PAGE_EXECUTE_READ
	                              : (protection & PROT_EXEC) != 0                         ? PAGE_EXECUTE
	                              : writable                                              ? PAGE_READWRITE
	                                                                                      : PAGE_READONLY;
	if (!writable) GuestArena::GuestArenaNoteHostProtection_nid_no_patch(vaddr, size, false);
	const auto& mapped_pages = Pages();
	const auto host_first = vaddr & ~uint64_t {0xfff};
	const auto host_end = (vaddr + size + 0xfff) & ~uint64_t {0xfff};
	VpDiagSample(host_first, host_end, size, static_cast<int>(mode), reinterpret_cast<uint64_t>(__builtin_return_address(0)), mapped_pages);   // [vp-diag] inerte si slot 16 = 0
	// [vp-kyty] adapte de KytyPS5 (GPL-2.0-only), commit 30f04f7b (bit 2 du levier slot 15) :
	// une plage dont tous les granules sont mappes prend UN VirtualProtect au lieu d'un par
	// granule. Si l'appel echoue (pages non commitees, regions distinctes), on retombe sur la
	// boucle d'origine, inchangee.
	// [lev34] plage deja entierement dans la protection demandee : aucun VirtualProtect. Le test
	// ne coute qu'un acces au cache quand la premiere page ne colle pas (cas non redondant).
	bool lev34_saute = false;
#ifdef _WIN32
	if (lev34::On() && host_first < host_end && lev34::CacheHit(host_first >> PageBits, host_protection)) {
		bool deja = true;
		for (auto granule = host_first; granule < host_end && deja; granule += PageSize) {
			deja = mapped_pages.Load(granule >> PageBits) != 0 && lev34::Deja(granule >> PageBits, host_protection);
		}
		if (deja) {
			lev34_saute = true;
			lev34::g_appels_sautes.fetch_add(1, std::memory_order_relaxed);
			lev34::g_pages_sautees.fetch_add((host_end - host_first) / PageSize, std::memory_order_relaxed);
			lev34::Report();
		}
	}
#endif
	bool     vp_kyty_done  = false;
	uint64_t vp_kyty_pages = 0;
	if ((static_cast<uint32_t>(Aps5TuneGet(15)) & 4u) != 0 && host_first < host_end && !lev34_saute) {
		bool all_mapped = true;
		for (auto granule = host_first & ~PageMask; granule < host_end && all_mapped; granule += PageSize) {
			all_mapped = mapped_pages.Load(granule >> PageBits) != 0;
		}
		if (all_mapped) {
			DWORD previous = 0;
			vp_kyty_done = Aps5ProtectTimed(reinterpret_cast<void*>(static_cast<std::uintptr_t>(host_first)),
			                                host_end - host_first, host_protection, &previous,
			                                writable ? 1 : 0) != 0;
			if (!vp_kyty_done) {
				Aps5Vp1EchecsAdd();
			} else {
				// [prot-coal] v2 : pages reellement couvertes par cet appel unique. C'est le
				// chemin CHAUD depuis que le slot 15 vaut 4 (mode=4) : la boucle de granules
				// ci-dessous ne s'execute alors jamais.
				vp_kyty_pages = (host_end - host_first) / PageSize;
			}
		}
	}
	// [prot-coal] levier 39 : compteurs de la fenetre + fusion des granules contigus.
	// A 0, ces variables restent a zero, aucun appel de plus.
	const bool coal = lev39::On();
	uint64_t   coal_t0      = 0;
	uint64_t   coal_pages   = 0;
	uint64_t   coal_appels  = 0;
	uint64_t   coal_fusions = 0;
	uint64_t   coal_sautees = 0;
	uint64_t   coal_refus   = 0;
	if (coal) {
		coal_t0 = lev39::Ticks();
		// [prot-coal] v2 : la requete traitee par le chemin bit 2 (UN VirtualProtect pour toute
		// la plage) etait invisible : la boucle de granules ne s'execute pas, donc demandes
		// restait a 0 et le rapport affichait pages/appel=0.00 alors que des milliers de pages
		// etaient protegees. On la compte ici : 1 appel, vp_kyty_pages pages.
		// Les pages que levier 34 a sautees (protection deja en place) sont comptees a part :
		// ce sont des pages DEMANDEES sans appel noyau, la seule marge restante du levier.
		coal_pages += vp_kyty_pages;
		if (vp_kyty_pages != 0) {
			coal_appels += 1;
			if (vp_kyty_pages > 1) { coal_fusions += 1; }
		}
		if (lev34_saute) { coal_sautees += (host_end - host_first) / PageSize; }
	}
	for (auto start = vp_kyty_done || lev34_saute ? host_end : host_first; start < host_end;) {
		auto stop = std::min(host_end, (start | PageMask) + 1u);
		if (mapped_pages.Load(start >> PageBits) != 0) {
#ifdef _WIN32
			// [lev34] page deja dans la protection demandee : on saute le seul appel qui reste.
			if (lev34::On() && lev34::Deja(start >> PageBits, host_protection)) {
				lev34::g_vp_sautes.fetch_add(1, std::memory_order_relaxed);
				lev34::g_pages_sautees.fetch_add((stop - start) / PageSize, std::memory_order_relaxed);
				if (coal) { coal_sautees += (stop - start) / PageSize; }
				lev34::Report();
				start = stop;
				continue;
			}
#endif
			// [prot-coal] levier 39 : etend la plage sur les granules SUIVANTS, contigus, mappes
			// et dans la requete. Un seul VirtualProtect pour la plage au lieu d'un par granule.
			// Bornes : stop part de [start, start+4096) et n'avance que tant que stop < host_end.
			// La plage couverte est donc TOUJOURS un sous-ensemble de [host_first, host_end) et
			// chaque granule ajoute a ete verifie mappe : aucune page hors requete n'est touchee.
			// On s'arrete a la premiere page que lev34 sauterait, pour qu'il garde son mot a
			// dire page par page (test de cache, sans appel systeme).
			if (coal) {
				while (stop < host_end && mapped_pages.Load(stop >> PageBits) != 0) {
					if (lev34::On() && lev34::CacheHit(stop >> PageBits, host_protection)) { break; }
					stop += PageSize;
				}
				coal_pages += (stop - start) / PageSize;
			}
			DWORD previous = 0;
			if (Aps5ProtectTimed(reinterpret_cast<void*>(static_cast<std::uintptr_t>(start)), stop - start, host_protection, &previous, writable ? 1 : 0) == 0) {
				// [prot-coal] fusion refusee par le noyau : on retombe sur le decoupage par
				// region d'origine, inchange, et on le compte.
				if (coal && (stop - start) > PageSize) { coal_refus += 1; }
				for (auto cursor = start; cursor < stop;) {
					MEMORY_BASIC_INFORMATION memory {};
					if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(cursor)), &memory, sizeof(memory)) != sizeof(memory)) return false;
					const auto region_end = std::min<uint64_t>(stop, reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize);
					if (memory.State == MEM_COMMIT && Aps5ProtectTimed(reinterpret_cast<void*>(static_cast<std::uintptr_t>(cursor)), region_end - cursor, host_protection, &previous, writable ? 1 : 0) == 0) return false;
					cursor = region_end;
				}
			} else if (coal) {
				coal_appels += 1;
				if ((stop - start) > PageSize) { coal_fusions += 1; }
			}
		}
		start = stop;
	}
	if (coal) {
		lev39::Add(coal_pages, coal_appels, coal_fusions, coal_sautees, coal_refus,
		           lev39::Ticks() - coal_t0);
	}
	if (writable) GuestArena::GuestArenaNoteHostProtection_nid_no_patch(vaddr, size, true);
	Aps5VpFuncEnd(vp_func_t0);   // [vp-prof] inerte a 0
	return true;
#else
	if (!writable) GuestArena::GuestArenaNoteHostProtection_nid_no_patch(vaddr, size, false);
	const auto first = vaddr & ~uint64_t {0xfff};
	const auto end = (vaddr + size + 0xfff) & ~uint64_t {0xfff};
	std::vector<KeptRange> kept;
#if defined(__linux__)
	GuestThreadStackMappings_nid_no_patch(first, end, &KeepThreadStack, &kept);
#endif
	std::optional<GuestDeliveryLock> holds;
	if (!writable) {
		holds.emplace(g_host_write_holds_mutex);
		for (auto& hold : g_host_write_holds) {
			if (hold.pages.first >= end || hold.pages.end <= first) continue;
			hold.overridden = true;
			kept.push_back({hold.pages, PageKeep::Writable});
		}
	}
	const auto& pages = Pages();
	for (auto start = first; start < end;) {
		const bool mapped = pages.Load(start >> PageBits) != 0;
		auto stop = std::min(end, (start | PageMask) + 1u);
		while (stop < end && (pages.Load(stop >> PageBits) != 0) == mapped) {
			stop = std::min(end, stop + PageSize);
		}
		if (mapped && !ProtectHostPages(start, stop, protection, kept)) return false;
		start = stop;
	}
	if (writable) GuestArena::GuestArenaNoteHostProtection_nid_no_patch(vaddr, size, true);
	return true;
#endif
}

bool IsGuestExecutable(uint64_t vaddr) {
	return Pages().Executable(vaddr);
}

uint64_t WaitForTransientUnmap(uint64_t) noexcept {
	return 0;
}

bool RetryTransientUnmapFault(uint64_t, uint64_t) noexcept {
	return false;
}

uint64_t AllocateRuntimeMemory(uint64_t search_addr, uint64_t size, Common::VirtualMemory::Mode mode, const char* name, bool fixed) {
	constexpr int GuestMapFixed = 0x10;
	if (size == 0 || size > UINT64_MAX - PageMask || name == nullptr || (fixed && (search_addr == 0 || (search_addr & PageMask) != 0))) return 0;
	void* address = reinterpret_cast<void*>(static_cast<std::uintptr_t>(search_addr));
	try {
		if (DoMapAnon_nid_no_patch(&address, (size + PageMask) & ~PageMask, GuestProtectionBits(mode), fixed ? GuestMapFixed : 0, PageSize, fixed) != 0) return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "KytyShim memory: runtime memory \"%s\" of 0x%" PRIx64 " bytes not mapped: %s\n", name, size, error.what());
		return 0;
	}
	return reinterpret_cast<std::uintptr_t>(address);
}

bool FreeGuestMemory(uint64_t vaddr, uint64_t size) {
	if (vaddr == 0 || size == 0 || size > UINT64_MAX - PageMask) return false;
	try {
		return DoMunmap_nid_no_patch(reinterpret_cast<void*>(static_cast<std::uintptr_t>(vaddr)), (size + PageMask) & ~PageMask) == 0;
	} catch (const std::exception& error) {
		Shim::Fail("KytyShim memory: freeing runtime memory 0x%016" PRIx64 "+0x%" PRIx64 " failed: %s\n", vaddr, size, error.what());
	}
}


}
