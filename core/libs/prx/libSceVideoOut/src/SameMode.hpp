#pragma once
#include <atomic>
#include <cstring>
#include <mutex>

namespace SameMode {
// The offline build reserves one aligned LONG. The engine negates it when
// accepting a request on the regular display update path.
struct Queue {
    std::mutex guard;
    std::atomic<unsigned> waiting{0};
    std::atomic<unsigned> cancelledHeight{0};
    unsigned revision{};
    unsigned armedHeight{};
    void select(volatile LONG* word, bool active) {
        if (!word) return;
        std::lock_guard lock(guard);
        const LONG prior = InterlockedCompareExchange(word,0,0);
        if (prior > 0) InterlockedCompareExchange(word,0,prior);
        cancelledHeight.store(0);
        if (++revision == 0) ++revision;
        waiting.store(active ? revision : 0);
    }
    bool arm(volatile LONG* word, LONG mode, unsigned height, unsigned current, unsigned ticket, bool sortie = false) {   // sortie : l'image finale change, meme si la 3D garde sa taille
        if (!word || (mode != 3 && mode != 5) || height < 160 || height > 2160) return false;   // [sortie] Ultra performance vers 480p
        std::lock_guard lock(guard);
        if (!ticket || ticket != waiting.load()) return false;
        if (height == current && !sortie) { waiting.store(false); return false; }
        if (InterlockedCompareExchange(word,mode,0) != 0) return false;
        armedHeight = height;
        waiting.store(false);
        return true;
    }
    bool cancel(volatile LONG* word, LONG mode) {
        std::lock_guard lock(guard);
        if (!word || (mode != 3 && mode != 5) || InterlockedCompareExchange(word,0,-mode) != -mode)
            return false;
        if (!waiting.load()) cancelledHeight.store(armedHeight);
        return true;
    }
    bool consume(volatile LONG* word, LONG mode, unsigned height) {
        std::lock_guard lock(guard);
        if (!word || (mode != 3 && mode != 5) || InterlockedCompareExchange(word,0,-mode) != -mode ||
            waiting.load()) return false;
        if (height && height == armedHeight) return true;
        cancelledHeight.store(armedHeight);
        return false;
    }
};
inline Queue queue;
inline volatile LONG* locate(unsigned char* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr))) {
    if (!base) return nullptr;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage != 0x3b72000 || nt->FileHeader.NumberOfSections < 2) return nullptr;
    auto* s = IMAGE_FIRST_SECTION(nt) + nt->FileHeader.NumberOfSections - 2;
    if (std::memcmp(s->Name,".3dreq",7) || s->VirtualAddress != 0x3b70000 ||
        s->Misc.VirtualSize != 20 || s->Characteristics != 0xc0000040 ||
        std::memcmp(s[1].Name,".3dmode",8) || s[1].VirtualAddress != 0x3b71000 ||
        s[1].Characteristics != 0x60000020 || std::memcmp(base+s->VirtualAddress,"APS5REQ1",8))
        return nullptr;
    return reinterpret_cast<volatile LONG*>(base+s->VirtualAddress+8);
}
inline volatile LONG* word() {
    static auto* slot = FsrLive::Read("APS5_SAME_MODE",0) == 1 ? locate() : nullptr;
    return slot;
}
inline LONG mode() { return FsrLive::Read("APS5_RES_MODE",0); }
}
