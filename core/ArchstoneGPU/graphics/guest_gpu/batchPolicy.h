#pragma once

#include <cstdint>

namespace ArchBatch {
// Feedback at optional submission boundaries only. The timeline is a hint,
// never evidence that a resource may be reused or a fence may be skipped.
constexpr std::uint32_t Limit(std::uint32_t base, std::uint64_t current,
                              std::uint64_t sent, std::uint64_t done, bool cpuWaiting) {
    if (base != 64 || current == 0 || done > sent || sent >= current) return base;
    // A recorded buffer may still be waiting for its submit thread.
    if (sent != current - 1) return base;
    const auto queued = sent - done;
    if (cpuWaiting) return queued <= 1 ? 16 : base;
    if (queued == 0) return 32;
    return queued >= 4 ? 96 : base;
}
}
