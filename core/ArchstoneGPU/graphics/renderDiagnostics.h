#pragma once
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "graphics/pauseRing.h"   // [pause-ring] ARCHSTONE_PAUSE_RING=1

namespace ArchDiagnostics {
// Independent from frame timings and error reporting. Read once at startup.
inline bool Detailed() {
    static const bool enabled = [] {
        const char* quiet = std::getenv("ARCHSTONE_QUIET_RENDER");
        return !quiet || quiet[0] != '1' || quiet[1] != 0;
    }();
    return enabled;
}
inline auto Stamp(bool enabled) {
    using Clock = std::chrono::steady_clock;
    return enabled ? Clock::now() : Clock::time_point{};
}
inline bool FrameTimes() {
    static const bool enabled = [] {
        const char* v = std::getenv("ARCHSTONE_FRAME_TIMES");
        return v && v[0] == '1';
    }();
    return enabled;
}
// Match presentation timestamps across worker threads. Nested waits must
// be correlated by their intervals, not added to the enclosing operation.
class LongWait {
    using Clock = std::chrono::steady_clock;
    const char* stage;
    Clock::time_point start;
    uint64_t ring_t0 = 0;
public:
    explicit LongWait(const char* name) : stage(name), start(Stamp(FrameTimes())) {
        if (PauseRing::Enabled()) { PauseRing::Mark(name, PauseRing::Frame(), 0); ring_t0 = PauseRing::NowNs(); }
    }
    LongWait(const LongWait&) = delete;
    LongWait& operator=(const LongWait&) = delete;
    ~LongWait() {
        if (ring_t0) {
            PauseRing::Mark(stage, PauseRing::Frame(), 1);
            const uint64_t us = (PauseRing::NowNs() - ring_t0) / 1000;
            // Les fils au repos attendent normalement du travail : pas de vidage pour eux.
            const bool idle = std::strcmp(stage, "producer_drain") == 0 || std::strcmp(stage, "producer_input") == 0 ||
                              std::strcmp(stage, "resolver_input") == 0 || std::strcmp(stage, "executor_input") == 0;
            if (!idle && us >= PauseRing::ThresholdMs() * 1000) PauseRing::Flush(stage, us);
        }
        if (start == Clock::time_point{}) return;
        Report(stage, start, Clock::now());
    }
    static void Report(const char* stage, Clock::time_point start, Clock::time_point end) {
        if (start == Clock::time_point{}) return;
        if (end - start < std::chrono::milliseconds(50)) return;
        const auto us = [](Clock::time_point t) {
            return static_cast<unsigned long long>(
                std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count());
        };
        std::fprintf(stderr, "[frame-stall] stage=%s kind=0 start_us=%llu end_us=%llu\n",
                     stage, us(start), us(end));
    }
};
}
