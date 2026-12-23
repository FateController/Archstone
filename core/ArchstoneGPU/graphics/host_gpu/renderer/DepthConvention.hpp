#pragma once
#include <array>
#include <cstdint>
#include <cstdlib>

namespace ArchDepth {
inline bool enabled() {
    static const bool on = [] {
        const char* s = std::getenv("ARCHSTONE_DEPTH_CHECK");
        // Auto-detect only for reconstruction. Preserve explicit overrides.
        if (!s) s = std::getenv("APS5_SUPER_RES_LOAD");
        return s && s[0] == '1' && !s[1];
    }();
    return on;
}
struct Planes { float nearClip, farClip; };
constexpr Planes planes(bool reversed, float farClip) {
    return reversed ? Planes{farClip, 0.1f} : Planes{0.1f, farClip};
}
struct Evidence {
    std::uint64_t serial{};
    unsigned greater{}, less{};
    int clear{-1};
    int direction{}; // 1 reversed, -1 conventional, 0 unknown
    void observe(bool reversed) {
        auto& n = reversed ? greater : less;
        if (n < 65535) ++n;
    }
    int resolve() {
        if (!direction) {
            if (greater >= 8 && greater > 4 * less && clear != 1) direction = 1;
            if (less >= 8 && less > 4 * greater && clear != 0) direction = -1;
        }
        return direction;
    }
};
// Only accept observations from this rendering thread and this allocation.
inline Evidence& get(std::uint64_t serial) {
    static thread_local std::array<Evidence,1024> table{};
    auto& e = table[serial % table.size()];
    if (e.serial != serial) e = Evidence{serial};
    return e;
}
}
