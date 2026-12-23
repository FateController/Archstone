#pragma once
#include <chrono>
#include <cstdlib>
#include <cstdio>

namespace ResolutionTrace {
inline bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("APS5_RES_TRACE");
        return v && v[0] == '1' && !v[1];
    }();
    return enabled;
}
inline long long TimeMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
inline bool Candidate(unsigned w, unsigned h) {
    return (w == 1280 && h == 720) || (w == 1600 && h == 900) ||
           (w == 1920 && h == 1080) || (w == 2560 && h == 1440) ||
           (w == 2688 && h == 1512) || (w == 3840 && h == 2160);
}
}
