#pragma once
// [plans-0113] The compressed bytes of a shader plan sent out of memory, kept in RAM (~3 KB each, MaxBytes at most for
// all): brought back, the plan is not read from the disk by the render thread on arrival in a world. Whatever fails
// here leaves `ready` false, and the plan is read from its file as before. ARCHSTONE_PLANS_RAM=0 keeps none.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

struct PlanRam {
	static constexpr size_t MaxBytes = size_t {32} << 20u;
	static inline std::atomic<size_t>   total {0};
	static inline std::atomic<uint64_t> from_ram {0}, from_disk {0}; // (plans read back)

	std::vector<char> bytes; // (written by one thread before `ready`, never after)
	std::atomic<bool> ready {false};
	size_t            counted = 0;

	PlanRam()                          = default;
	PlanRam(const PlanRam&)            = delete;
	PlanRam& operator=(const PlanRam&) = delete;
	~PlanRam() { total.fetch_sub(counted, std::memory_order_relaxed); }

	static bool Enabled() {
		static const bool enabled = [] {
			const char* value = std::getenv("ARCHSTONE_PLANS_RAM");
			return value == nullptr || value[0] != '0';
		}();
		return enabled;
	}
	// Room for `size` bytes, or null.
	static std::shared_ptr<PlanRam> Make(size_t size) {
		if (!Enabled() || size == 0) return nullptr;
		if (total.fetch_add(size, std::memory_order_relaxed) + size > MaxBytes) {
			total.fetch_sub(size, std::memory_order_relaxed);
			return nullptr;
		}
		auto kept     = std::make_shared<PlanRam>();
		kept->counted = size;
		return kept;
	}
	// Any one thread, once: read(data, size) fills the bytes.
	template <typename Read>
	void Fill(Read&& read) {
		std::vector<char> filled(counted);
		if (!read(filled.data(), filled.size())) return;
		bytes = std::move(filled);
		ready.store(true, std::memory_order_release);
	}
	const std::vector<char>* Bytes() const { return ready.load(std::memory_order_acquire) ? &bytes : nullptr; }
};
