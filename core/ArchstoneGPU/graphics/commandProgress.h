#pragma once
#include <atomic>
#include <cstdint>

namespace ArchCommands {
// Single-writer sequence numbers. A diagnostic snapshot may straddle two updates.
struct Backlog {
	uint64_t input, ready;
	static constexpr Backlog Read(uint64_t emitted, uint64_t taken, uint64_t resolved,
	                              uint64_t executing, bool staged) noexcept {
		const auto consumed = staged ? taken : executing;
		return {emitted > consumed ? emitted - consumed : 0,
		        staged && resolved > executing ? resolved - executing : 0};
	}
};

// A deferred read can outlive its batch while the recording thread submits it.
// Batches advance monotonically. Never force a later batch for an older read.
class ReadbackDemand {
	std::atomic<uint64_t> latest{0};
	std::atomic<unsigned> readers{0};
public:
	void Begin(uint64_t tick) noexcept {
		auto last = latest.load(std::memory_order_relaxed);
		while (last < tick && !latest.compare_exchange_weak(last, tick, std::memory_order_relaxed)) {}
		readers.fetch_add(1, std::memory_order_release);
	}
	void End() noexcept { readers.fetch_sub(1, std::memory_order_release); }
	bool Waiting() const noexcept { return readers.load(std::memory_order_acquire) != 0; }
	bool NeedsBatch(uint64_t current) const noexcept {
		return Waiting() && latest.load(std::memory_order_relaxed) >= current;
	}
};
}
