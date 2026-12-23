#pragma once
#include <atomic>
#include <cstdint>

namespace PerformanceSize {
struct Size {
    uint32_t width, height;
    bool operator==(const Size&) const = default;
};
constexpr Size ForHeight(uint32_t h) {
    switch (h) {
    case 720: return {1280,720};
    case 900: return {1600,900};
    case 1080: return {1920,1080};
    case 1440: return {2560,1440};
    default: return {};
    }
}
class Request {
    std::atomic<uint32_t> pending{0};
public:
    bool Choose(uint32_t h) {
        if (!ForHeight(h).height) return false;
        pending.store(h);
        return true;
    }
    Size Take() { return ForHeight(pending.exchange(0)); }
};
}
