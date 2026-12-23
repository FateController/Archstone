#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

inline bool archHudEnabled() {
    static const bool enabled = GetEnvironmentVariableA("APS5_ORIGINAL_HUD", nullptr, 0) != 0;
    return enabled;
}
namespace ArchHud {
struct Plane {
    int left, top, width, height;
    uint32_t revision;
};
struct Frame {
    Plane menu, fps;
};
constexpr size_t maxMenu = 4096 * 2160;
constexpr size_t maxFps = 512 * 512;
struct Shared {
    SRWLOCK lock;
    Frame frame;
    uint32_t menu[maxMenu];
    uint32_t fps[maxFps];
};
struct Mapping {
    HANDLE handle = nullptr;
    Shared* view = nullptr;
    Mapping() {
        wchar_t name[64];
        swprintf(name,64,L"ArchstonePixels_%lu",GetCurrentProcessId());
        handle = CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Shared),name);
        if (handle) view = static_cast<Shared*>(MapViewOfFile(handle,FILE_MAP_ALL_ACCESS,0,0,sizeof(Shared)));
    }
    ~Mapping() {
        if (view) UnmapViewOfFile(view);
        if (handle) CloseHandle(handle);
    }
};
inline Shared* pixels() {
    static Mapping map;
    return map.view;
}
struct Lock {
    Shared* data = pixels();
    Lock() { if (data) AcquireSRWLockExclusive(&data->lock); }
    ~Lock() { if (data) ReleaseSRWLockExclusive(&data->lock); }
    Lock(const Lock&) = delete;
};
inline Frame read() {
    Lock lock;
    return lock.data ? lock.data->frame : Frame{};
}
inline void hide(bool menu) {
    Lock lock;
    if (!lock.data) return;
    auto& p=menu ? lock.data->frame.menu : lock.data->frame.fps;
    if (p.width) {
        p.width=0;
        ++p.revision;
    }
}
}
