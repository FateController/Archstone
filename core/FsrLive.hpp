#pragma once
// Shared by the two PRXs. Win32 process variables cross their separate CRTs.
#include <cstdio>
#include <cstdlib>
#include <mutex>
namespace FsrLive {
inline constexpr auto ready = "APS5_FSR_READY";
inline constexpr auto percent = "APS5_FSR_SHARP_PERCENT";
inline int Read(const char* key, int fallback) {
    char text[8] {};
    const auto n = GetEnvironmentVariableA(key, text, sizeof(text));
    if (!n || n >= sizeof(text)) return fallback;
    char* end = nullptr;
    const auto v = std::strtol(text, &end, 10);
    return end == text + n && v >= 0 && v <= 100 ? static_cast<int>(v) : fallback;
}
inline bool Write(const char* key, int value) {
    if (value < 0 || value > 100) return false;
    char text[8] {};
    std::snprintf(text, sizeof(text), "%d", value);
    return SetEnvironmentVariableA(key, text) != 0;
}
// Only the renderer calls this, once per accepted context and once on release.
inline void ContextChanged(bool added, float initial = 0) {
    static std::mutex lock;
    static unsigned count = 0;
    std::lock_guard guard(lock);
    if (added) {
        if (count++ == 0) Write(ready, initial >= 0 && initial <= 1 ? static_cast<int>(initial * 100 + 0.5f) : 30);
    } else if (count && --count == 0) {
        SetEnvironmentVariableA(ready, nullptr);
    }
}
inline int MenuValue() {
    const int initial = Read(ready, -1);
    return initial < 0 ? -1 : Read(percent, initial);
}
inline float Sharpness(float fallback) {
    const int v = Read(percent, -1);
    return v < 0 ? fallback : static_cast<float>(v) / 100.0f;
}
}
