#pragma once
#include <cstdint>

namespace Libs::Graphics {
// The cache lock protects the sequence and the per-image ticket. An image
// can keep its serial across a park/unpark cycle, but not its old page watch.
class ReadbackTicket {
public:
	void Arm(uint64_t& sequence) noexcept {
		if (++sequence == 0) ++sequence;
		value = sequence;
	}
	void Cancel() noexcept { value = 0; }
	[[nodiscard]] uint64_t Snapshot() const noexcept { return value; }
	[[nodiscard]] bool Matches(uint64_t expected) const noexcept {
		return expected != 0 && expected == value;
	}
private:
	uint64_t value = 0;
};
}
