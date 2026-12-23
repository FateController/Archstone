#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>

#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall SetEnvironmentVariableA(const char*, const char*);
#endif

namespace RenderRenewal {
struct Image {
    uint64_t serial;
    uint32_t width, height;
    bool reused{}, clipped{};
    bool exact(uint32_t w, uint32_t h) const {
        return !clipped && width == w && height == h;
    }
    bool covers(uint32_t w, uint32_t h, uint32_t x, uint32_t y) const {
        return serial && x <= width && y <= height && w <= width-x && h <= height-y;
    }
};
struct State {
    uint32_t width{}, height{};
    uint64_t watermark{}, generation{};
    bool pro{}, observed{}, fresh{}, recycled{};
    const char* phase() const {
        if (!fresh) return observed ? "region" : "waiting";
        return recycled ? "pooled" : "created";
    }

    void begin(uint32_t w, uint32_t h, uint64_t last, bool pssr) {
        *this = {w,h,last,generation+1,pssr};
    }
    bool observe(uint32_t w, uint32_t h, uint32_t x, uint32_t y, Image depth, Image motion,
                 Image color = {}) {
        if (!generation || fresh || width != w || height != h || pro != (color.serial != 0) ||
            !depth.covers(w,h,x,y) || !motion.covers(w,h,x,y) || depth.serial == motion.serial ||
            (pro && (!color.covers(w,h,x,y) || color.serial == depth.serial || color.serial == motion.serial)))
            return false;
        const bool replaced = !x && !y && depth.serial > watermark && motion.serial > watermark &&
                              depth.exact(w,h) && motion.exact(w,h) &&
                              (!pro || (color.serial > watermark && color.exact(w,h)));
        if (observed && !replaced) return false;
        observed = true;
        fresh = replaced;
        recycled = replaced && (depth.reused || motion.reused || (pro && color.reused));
        return true;
    }
};

inline std::mutex guard;
inline State state;
inline std::atomic<uint64_t> epoch{};
inline std::atomic<bool> watching{};
inline void publish() {
    const char* phase = state.phase();
    char text[64]{};
    std::snprintf(text,sizeof(text),"%ux%u/%s",state.width,state.height,phase);
#ifdef _WIN32
    SetEnvironmentVariableA("APS5_RENDER_STATUS",text);
#endif
    std::fprintf(stderr,"[rendu-3d] %s generation=%llu %s\n",state.pro ? "PSSR" : "TAA",
                 static_cast<unsigned long long>(state.generation),text);
}
inline void begin(uint32_t w,uint32_t h,uint64_t last,bool pro) {
    std::lock_guard lock(guard);
    state.begin(w,h,last,pro);
    publish();
    watching.store(true);
}
inline void observe(uint32_t w,uint32_t h,uint32_t x,uint32_t y,Image depth,Image motion,Image color={}) {
    std::lock_guard lock(guard);
    if (!state.observe(w,h,x,y,depth,motion,color)) return;
    if (state.fresh) {
        std::fprintf(stderr,"[rendu-3d] sources generation=%llu seuil=%llu profondeur=%llu/%d mouvement=%llu/%d couleur=%llu/%d\n",
            static_cast<unsigned long long>(state.generation),static_cast<unsigned long long>(state.watermark),
            static_cast<unsigned long long>(depth.serial),int(depth.reused),
            static_cast<unsigned long long>(motion.serial),int(motion.reused),
            static_cast<unsigned long long>(color.serial),int(color.reused));
    }
    // Rebuild temporal history once per accepted size even if allocations are reused.
    epoch.store(state.generation);
    if (state.fresh) watching.store(false);
    publish();
}
} // namespace RenderRenewal
