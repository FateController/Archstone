// NullListGuardAtLoad.cpp - garde anti-plantage d'une liste nulle (Claude, 06/12).
//
// Plantage vu le 06/12 00h00 (exe107-run-21, Nexus, t ~150 s, fil 'BPE JobWorkerThread CPU12') :
//   AV en lecture a DSRemake.exe+0x207bd7 (exe 1.07, .elf0 VMA 0x5f7bd7) : mov r13, [rax + r15*8] avec rax = 0.
// La fonction (VMA 0x5f7a80, seul appelant 0x7ece87) recoit (rdi, rsi, rdx = tableau, ecx = compte) ; l'appelant passe
// [rbx+0xb0] (tableau) et [rbx+0xa8] (compte). Le tableau est NUL alors que le compte est > 0. Le crash-guard de la
// libc saute la 1re lecture (index 0, adresse 0) mais pas la 2e (index 1, adresse 8) -> FATAL. Kyty n'a pas ce site.
//
// Correctif (comme les gardes de scene de Kyty : un objet nul = rien a faire) : la seconde boucle de la fonction
// commence par `mov eax,[rbp-0x2c] ; test eax,eax ; jle sortie`. On y ajoute : si [rbp-0x40] (le tableau) est nul,
// sortie aussi (la sortie normale de la fonction : xor eax,eax ; epilogue). eax et les registres ne changent pas sur le
// chemin normal ; le chemin nul fait un `lock inc` sur un compteur, imprime toutes les 30 s s'il a bouge.
//
// Site : trouve par motif dans .elf0 (exe 1.07). Absent ou ambigu = rien pose (journal), code du jeu intact.
// Pose : site (7 o) -> jmp rel32 vers un tremplin (bourrage int3 de .elf0, comme SceneGuardAtLoad) -> stub libre.
//
// Levier : APS5_NULL_LIST_GUARD_LOAD = 1 pour poser. 0 ou absent (DEFAUT) : inerte, aucune lecture, aucun journal.

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

namespace {

struct Section {
    unsigned char* base = nullptr;
    size_t         size = 0;
};

Section FindElf0() {
    Section s;
    auto* image = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos   = reinterpret_cast<IMAGE_DOS_HEADER*>(image);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return s; }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return s; }
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (std::memcmp(sec[i].Name, ".elf0", 6) == 0) {
            s.base = image + sec[i].VirtualAddress;
            s.size = sec[i].Misc.VirtualSize;
        }
    }
    return s;
}

// Motif : la seconde boucle de la fonction, de son test d'entree jusqu'a la lecture fautive (incluse) et l'appel.
const char* kSite =
    "8b 45 d4 85 c0 7e ?? 4c 8d 35 ?? ?? ?? ?? 89 c3 45 31 ff 49 8b 3e eb 10 0f 1f 84 00 00 00 00 00 "
    "49 ff c7 4c 39 fb 74 ?? 48 8b 45 c8 4c 8b 60 08 4d 85 e4 0f 94 c0 48 85 ff 0f 94 c1 08 c1 75 e0 "
    "48 8b 45 c0 44 89 fe 4e 8b 2c f8 e8";
constexpr unsigned kSiteSize = 7;   // mov eax,[rbp-0x2c] (3) ; test eax,eax (2) ; jle rel8 (2)

struct Pattern {
    unsigned char b[128] = {};
    unsigned char m[128] = {};
    size_t        n      = 0;
    explicit Pattern(const char* text) {
        auto hexv = [](char c) -> int {
            if (c >= '0' && c <= '9') { return c - '0'; }
            if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
            return -1;
        };
        for (const char* p = text; *p != 0 && n < sizeof(b);) {
            if (*p == ' ') { p++; continue; }
            if (p[0] == '?' && p[1] == '?') { b[n] = 0; m[n] = 0; n++; p += 2; continue; }
            const int hi = hexv(p[0]), lo = hexv(p[1]);
            if (hi < 0 || lo < 0) { break; }
            b[n] = static_cast<unsigned char>((hi << 4) | lo);
            m[n] = 0xFF;
            n++;
            p += 2;
        }
    }
    bool Matches(const unsigned char* at) const {
        for (size_t i = 0; i < n; i++) {
            if ((at[i] & m[i]) != b[i]) { return false; }
        }
        return true;
    }
};

std::vector<unsigned char*> FindAll(const Section& s, const Pattern& p, size_t limit) {
    std::vector<unsigned char*> out;
    for (size_t i = 0; i + p.n <= s.size; i++) {
        if (s.base[i] != p.b[0]) { continue; }
        if (p.Matches(s.base + i)) {
            out.push_back(s.base + i);
            if (out.size() > limit) { break; }
        }
    }
    return out;
}

// Tremplin : `ret` (C3) suivi d'au moins 15 octets CC (bourrage jamais execute). Un tremplin ecrit perd cette forme :
// jamais reutilise (SceneGuardAtLoad / TextureMipsAtLoad posent dans le meme fil, l'un apres l'autre).
unsigned char* NextTrampoline(const Section& s) {
    for (size_t i = 0; i + 16 <= s.size; i++) {
        if (s.base[i] != 0xC3) { continue; }
        bool pad = true;
        for (size_t k = 1; k < 16 && pad; k++) { pad = s.base[i + k] == 0xCC; }
        if (pad) { return s.base + i + 1; }
    }
    return nullptr;
}

bool InRel32(const unsigned char* from, const unsigned char* to) {
    const int64_t d = reinterpret_cast<int64_t>(to) - reinterpret_cast<int64_t>(from + 5);
    return d >= INT32_MIN && d <= INT32_MAX;
}

bool PatchJump(const Section& s, unsigned char* site, const unsigned char* stub, unsigned size) {
    unsigned char* tramp = NextTrampoline(s);
    if (tramp == nullptr || !InRel32(site, tramp)) { return false; }
    unsigned char t[14] = {0xFF, 0x25, 0, 0, 0, 0};
    const auto    to    = reinterpret_cast<uint64_t>(stub);
    std::memcpy(t + 6, &to, 8);
    DWORD old = 0;
    if (::VirtualProtect(tramp, sizeof(t), PAGE_EXECUTE_READWRITE, &old) == 0) { return false; }
    std::memcpy(tramp, t, sizeof(t));
    ::VirtualProtect(tramp, sizeof(t), old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), tramp, sizeof(t));
    unsigned char code[16];
    std::memset(code, 0xCC, sizeof(code));   // octets deplaces jamais atteints
    code[0]      = 0xE9;
    const auto d = static_cast<int32_t>(reinterpret_cast<int64_t>(tramp) - reinterpret_cast<int64_t>(site + 5));
    std::memcpy(code + 1, &d, 4);
    if (::VirtualProtect(site, size, PAGE_EXECUTE_READWRITE, &old) == 0) { return false; }
    std::memcpy(site, code, size);
    ::VirtualProtect(site, size, old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), site, size);
    return true;
}

volatile int64_t* g_skips = nullptr;

struct Emit {
    unsigned char* p;
    void u8(unsigned v) { *p++ = static_cast<unsigned char>(v); }
    void bytes(std::initializer_list<unsigned> v) { for (unsigned x: v) { u8(x); } }
    void imm64(uint64_t v) { std::memcpy(p, &v, 8); p += 8; }
    void jmpAbs(const void* to) { bytes({0xFF, 0x25, 0, 0, 0, 0}); imm64(reinterpret_cast<uint64_t>(to)); }
    void lockInc(volatile int64_t* counter) {   // lock inc qword [rip+disp32]
        bytes({0xF0, 0x48, 0xFF, 0x05});
        const auto d32 = static_cast<int32_t>(reinterpret_cast<int64_t>(counter) - reinterpret_cast<int64_t>(p + 4));
        std::memcpy(p, &d32, 4);
        p += 4;
    }
    unsigned char* jccShort(unsigned op) { u8(op); u8(0); return p - 1; }
    void           here(unsigned char* rel8) { *rel8 = static_cast<unsigned char>(p - (rel8 + 1)); }
};

void Reporter() {
    int64_t last = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        const int64_t now = *g_skips;
        if (now != last) {
            std::fprintf(stderr, "[null-list] listes nulles sautees (cumul) : %lld\n", static_cast<long long>(now));
            std::fflush(stderr);
            last = now;
        }
    }
}

void Install() {
    const char* text = std::getenv("APS5_NULL_LIST_GUARD_LOAD");
    if (text == nullptr || std::atoi(text) != 1) { return; }   // inerte
    const Section s = FindElf0();
    if (s.base == nullptr) {
        std::fprintf(stderr, "[null-list] refuse : section .elf0 introuvable, code du jeu intact\n");
        return;
    }
    const auto found = FindAll(s, Pattern(kSite), 2);
    if (found.size() != 1) {
        std::fprintf(stderr, "[null-list] refuse : %zu site(s) trouve(s) (1 attendu), code du jeu intact\n", found.size());
        return;
    }
    unsigned char* site = found[0];
    unsigned char* back = site + kSiteSize;                                  // lea r14,... (apres le jle)
    unsigned char* exit = back + static_cast<int8_t>(site[6]);              // xor eax,eax ; epilogue
    if (exit < s.base || exit >= s.base + s.size || exit[0] != 0x31 || exit[1] != 0xC0) {
        std::fprintf(stderr, "[null-list] refuse : sortie inattendue, code du jeu intact\n");
        return;
    }

    // Deux pages contigues : stub (passe ensuite en lecture+execution) puis compteur (lecture+ecriture, lock inc RIP-relatif).
    auto* mem = static_cast<unsigned char*>(::VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (mem == nullptr) {
        std::fprintf(stderr, "[null-list] refuse : VirtualAlloc a echoue, code du jeu intact\n");
        return;
    }
    g_skips = reinterpret_cast<volatile int64_t*>(mem + 0x1000);

    Emit e{mem};
    e.bytes({0x8B, 0x45, 0xD4});                     // mov eax, [rbp-0x2c]   (compte)
    e.bytes({0x85, 0xC0});                           // test eax, eax
    unsigned char* toExit = e.jccShort(0x7E);        // jle sortie
    e.bytes({0x48, 0x83, 0x7D, 0xC0, 0x00});         // cmp qword [rbp-0x40], 0   (tableau)
    unsigned char* toNull = e.jccShort(0x74);        // je nul
    e.jmpAbs(back);                                  // chemin normal : eax = compte > 0, reprise au lea r14
    e.here(toNull);
    e.lockInc(g_skips);                              // nul : compte, puis sortie normale de la fonction
    e.here(toExit);
    e.jmpAbs(exit);
    const size_t codeSize = static_cast<size_t>(e.p - mem);

    DWORD old = 0;
    if (::VirtualProtect(mem, 0x1000, PAGE_EXECUTE_READ, &old) == 0) {
        std::fprintf(stderr, "[null-list] refuse : VirtualProtect du stub a echoue, code du jeu intact\n");
        return;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), mem, codeSize);
    if (!PatchJump(s, site, mem, kSiteSize)) {
        std::fprintf(stderr, "[null-list] refuse : tremplin introuvable ou hors de portee, code du jeu intact\n");
        return;
    }
    std::fprintf(stderr, "[null-list] pose : site .elf0+0x%llx, sortie .elf0+0x%llx, stub %zu o a 0x%llx\n",
                 static_cast<unsigned long long>(site - s.base), static_cast<unsigned long long>(exit - s.base),
                 codeSize, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mem)));
    std::fflush(stderr);
    std::thread(Reporter).detach();
}

struct NullListGuardAtLoad {
    NullListGuardAtLoad() { Install(); }
};
[[maybe_unused]] NullListGuardAtLoad g_nullListGuardAtLoad;

} // namespace
