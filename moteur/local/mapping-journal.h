#pragma once
// [servi-0113] Archstone. The latest changes of the guest's GPU mappings (a map or an unmap, each one mapping epoch), kept
// so that a game thread can ask whether ONE range changed since an epoch. SelfServe asked whether anything had: while a
// level streams, a map or an unmap anywhere refused its shortcut everywhere (10 refusals a frame at rest, 51 while
// streaming in 1-1), and each refused read waits for the GPU thread. The GPU thread's own serve already asks by range
// (GpuResourceManager::UnmappedSince), but from structures only that thread may read.
// One writer at a time (the caller's lock); any reader, no lock. In doubt the answer is "changed".
#include <atomic>
#include <cstdint>

namespace MappingJournal {
inline constexpr uint64_t Entries = 1024;
inline constexpr uint64_t Reach   = 256; // (older than that: changed)
struct Entry {
	std::atomic<uint64_t> epoch {0}, begin {0}, end {0}; // epoch 0: being written
};
inline Entry g_entries[Entries];

// The change that made `epoch` the mapping epoch (every epoch once, in order).
inline void Note(uint64_t epoch, uint64_t vaddr, uint64_t size) noexcept {
	auto& e = g_entries[epoch % Entries];
	e.epoch.store(0, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_release);
	e.begin.store(vaddr, std::memory_order_relaxed);
	e.end.store(size > UINT64_MAX - vaddr ? UINT64_MAX : vaddr + size, std::memory_order_relaxed);
	e.epoch.store(epoch, std::memory_order_release);
}

// Whether [vaddr, vaddr + size) may have been mapped or unmapped after `since`, up to `now` (the mapping epoch just read).
[[nodiscard]] inline bool ChangedSince(uint64_t since, uint64_t now, uint64_t vaddr, uint64_t size) noexcept {
	if (now == since) return false;
	if (now < since || now - since > Reach) return true;
	for (uint64_t at = since + 1; at <= now; ++at) {
		const auto& e = g_entries[at % Entries];
		if (e.epoch.load(std::memory_order_acquire) != at) return true; // (not written yet, or written over)
		const auto begin = e.begin.load(std::memory_order_relaxed), end = e.end.load(std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_acquire);
		if (e.epoch.load(std::memory_order_relaxed) != at) return true;
		if (begin < vaddr + size && vaddr < end) return true;
	}
	return false;
}
} // namespace MappingJournal
