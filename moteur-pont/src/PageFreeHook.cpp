// PageFreeHook.cpp - portage du hook de liberation de KytyPS5 (loader/demonsSoulsPageFree.cpp,
// KYTY_ENGINE_FREE_BUFFERS, commit amont cb1d7c93 : « buffers 2.69 -> 1.72 GiB, 48.1 -> 59.2 fps »).
//
// Constat (Claude, 05/12) : chez nous, toute la chaine de reception existe deja et est compilee
// (Libs::LibKernel::Memory::NoteGameFree -> RenderContext::FreedByGame -> BufferCache::DropFreedRange,
// renderContext.cpp:498), mais RIEN ne l'appelle : MemoryPageFree.cpp n'est qu'une coquille et aucun
// hook n'est pose sur la fonction de liberation de l'allocateur de pages du jeu. Les buffers GPU restent
// donc poses sur des blocs que le jeu a liberes puis reutilise (fautes, protections, relectures, attentes).
//
// Ce fichier pose ce hook, comme KytyPS5 :
//   - site = entree de la fonction free de l'allocateur de pages du jeu, trouvee PAR SIGNATURE dans la
//     section .elf0 de DSRemake.exe (relevee le 05/12 a .elf0 image +0x804b00 dans port-anykyty\DSRemake.exe) ;
//     la signature amont (FreeBlock, demonsSoulsPageFree.h) ne correspond pas a notre build (push r12 en plus,
//     sub rsp 0x20), d'ou notre propre motif, valide par trois ancres du corps ;
//   - descripteur de bloc (rdi a l'entree) : taille +0x50, octets mappes +0x58, adresse +0x60 — verifie dans
//     notre build : le corps compare [rbx+0x58] a [rbx+0x50] puis lit [rbx+0x60] ;
//   - a chaque liberation, avant le verrou de l'allocateur (comme OnFree amont) : si mapped == size,
//     NoteGameFree(adresse, taille). Un bloc partiellement mappe est demappe par le moteur, et le demappage
//     lache deja les buffers.
//
// Pose UNIQUEMENT au chargement du PRX (initialisation statique, avant toute execution du code invite),
// jamais a chaud : la cause probable des gels du levier J2 (IdlePatch.cpp, exclu du build) etait un patch
// pose pendant que des fils executaient le site.
//
// Levier : APS5_PAGE_FREE_HOOK (variable d'environnement, lue une fois au chargement)
//   0 ou absente (DEFAUT) : inerte, aucune lecture memoire, aucun journal, processus identique au bit pres ;
//   1 : hook pose, NoteGameFree appele ;
//   2 : hook pose, compteurs seuls (NoteGameFree n'est PAS appele) — temoin pour isoler le cout du hook.
// Compteur toutes les 30 s sur stderr : [page-free] liberations, blocs pleins, Mio signales.
// Le resultat cote GPU est deja journalise par FreedByGame (« Engine frees: ... buffers let go »).

#include "kernel/memory.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace {

// Ancres du corps (decalages depuis l'entree de la fonction).
struct Anchor {
    size_t      at;
    const char* pat;
};
// Une version du code du jeu : motif d'entree de la free de l'allocateur de pages, ancres du corps,
// prologue deplace (instructions entieres, independantes de la position) et, en 1.07, un `mov r14, [rip+d32]`
// juste apres le prologue, re-emis dans le thunk en adresse absolue.
// Le site recoit un saut ABSOLU de 14 octets (jmp [rip+0] ; dq thunk) + nops : la page du thunk peut etre
// n'importe ou (aucune grotte dans .elf0 : plus longue suite de 0xCC = 16 octets, releve du 05/12).
struct Variant {
    const char*   name;
    const char*   head;
    Anchor        anchors[4];
    size_t        anchorCount;
    unsigned char prologue[16];
    size_t        prologueLen;
    bool          ripMovR14;   // `4c 8b 35 d32` (mov r14, [rip+d32]) juste apres le prologue
    size_t        patchLen;    // octets remplaces au site (>= 14)
};
constexpr Variant kVariants[] = {
    // 01.005.000 (notre DSRemake.exe au 05/12 : .elf0 image +0x804b00 ; fonctions auditees par KytyPS5
    // pour 01.005.000 identiques a l'octet). Corps releve dans notre build.
    {"01.005.000",
     "55 48 89 e5 41 57 41 56 41 54 53 48 83 ec 20 4c 8b 35 ?? ?? ?? ?? 48 89 fb 49 c7 c7 ff ff ff ff "
     "31 c9 49 8b 06 48 89 45 d8 48 83 3d ?? ?? ?? ?? 00 74",
     {{0xa2, "0f b6 4b 70 48 c7 43 20 00 00 00 00"},   // index du pool, decrochage du noeud de liste
      {0xd6, "48 8b 4b 58"},                           // mov rcx, [rbx+0x58]   (octets mappes)
      {0xe5, "48 8b 73 50"},                           // mov rsi, [rbx+0x50]   (taille)
      {0x102, "4c 8b 7b 60"}},                         // mov r15, [rbx+0x60]   (adresse)
     4,
     // push rbp ; mov rbp,rsp ; push r15 ; push r14 ; push r12 ; push rbx ; sub rsp,0x20
     {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xEC, 0x20},
     15, false, 15},
    // 01.007.000 (eboot avec lequel KytyPS5 fait 60 fps : motif FreeBlock / FreeBlockBody de
    // loader/demonsSoulsPageFree.h, retrouve dans kyty-app0\eboot.bin a va 0x80f550).
    {"01.007.000",
     "55 48 89 e5 41 57 41 56 53 48 83 ec 18 4c 8b 35 ?? ?? ?? ?? 48 89 fb 49 c7 c7 ff ff ff ff "
     "31 c9 49 8b 06 48 89 45 e0 48 83 3d ?? ?? ?? ?? 00 74",
     {{0x97, "48 8b 05 ?? ?? ?? ?? 48 8d 73 20 0f b6 4b 70 48 c7 43 20 00 00 00 00 4c 8b 4b 28 4c 8b 43 30 48 8d 14 89"},
      {0, nullptr},
      {0, nullptr},
      {0, nullptr}},
     1,
     // push rbp ; mov rbp,rsp ; push r15 ; push r14 ; push rbx ; sub rsp,0x18   (13 o) + mov r14,[rip+d32] (7 o)
     {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xEC, 0x18},
     13, true, 20},
};
constexpr uint32_t kSizeAt = 0x50, kMappedAt = 0x58, kAddressAt = 0x60;

int                   g_mode = 0;
std::atomic<uint64_t> g_frees {0};
std::atomic<uint64_t> g_full {0};
std::atomic<uint64_t> g_full_bytes {0};
std::atomic<int64_t>  g_next_report {0};

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void Report() {
    const int64_t now  = NowMs();
    int64_t       next = g_next_report.load(std::memory_order_relaxed);
    if (next == 0) {
        g_next_report.compare_exchange_strong(next, now + 30000);
        return;
    }
    if (now < next || !g_next_report.compare_exchange_strong(next, now + 30000)) { return; }
    const auto frees = g_frees.exchange(0, std::memory_order_relaxed);
    const auto full  = g_full.exchange(0, std::memory_order_relaxed);
    const auto bytes = g_full_bytes.exchange(0, std::memory_order_relaxed);
    std::fprintf(stderr, "[page-free] mode=%d 30 s : %llu liberations, %llu blocs pleins (%.0f Mio) %s\n", g_mode,
                 static_cast<unsigned long long>(frees), static_cast<unsigned long long>(full),
                 static_cast<double>(bytes) / 1048576.0, g_mode == 1 ? "signales au GPU" : "NON signales (temoin)");
    std::fflush(stderr);
}

} // namespace

// Appele par le thunk, sur le fil qui libere, a l'entree de la fonction free du jeu (ABI Win64 : rcx = bloc).
extern "C" void Aps5OnGameFree(uint64_t block) {
    g_frees.fetch_add(1, std::memory_order_relaxed);
    if (block != 0) {
        const uint64_t size    = __atomic_load_n(reinterpret_cast<const uint64_t*>(block + kSizeAt), __ATOMIC_RELAXED);
        const uint64_t mapped  = __atomic_load_n(reinterpret_cast<const uint64_t*>(block + kMappedAt), __ATOMIC_RELAXED);
        const uint64_t address = __atomic_load_n(reinterpret_cast<const uint64_t*>(block + kAddressAt), __ATOMIC_RELAXED);
        if (size != 0 && mapped == size && address != 0) {
            g_full.fetch_add(1, std::memory_order_relaxed);
            g_full_bytes.fetch_add(size, std::memory_order_relaxed);
            if (g_mode == 1) { Libs::LibKernel::Memory::NoteGameFree(address, size); }
        }
    }
    Report();
}

namespace {

struct Emit {
    unsigned char b[192];
    size_t        n = 0;
    void          u8(unsigned v) { b[n++] = static_cast<unsigned char>(v); }
    void          bytes(std::initializer_list<unsigned> v) {
        for (unsigned x: v) { u8(x); }
    }
    void imm64(uint64_t v) {
        for (int i = 0; i < 8; i++) { u8(static_cast<unsigned>((v >> (8 * i)) & 0xFFu)); }
    }
};

// Thunk : sauve drapeaux + volatiles SysV + etat SSE, appelle Aps5OnGameFree(rdi) en Win64 (rcx), restaure,
// execute le prologue deplace (et, en 1.07, le mov r14,[rip+d32] en adresse absolue), puis revient au site +
// patchLen par un saut absolu.
// Entree : RSP = 8 mod 16 (on arrive par jmp depuis l'entree de fonction, juste apres le call de l'appelant).
//   pushfq + 9 push = 80 o -> RSP = 8 mod 16 ; sub 0x228 (= 8 mod 16) -> RSP = 0 mod 16 ;
//   fxsave64 [rsp+0x20] (aligne 16) ; [rsp .. rsp+0x20) = shadow space Win64 de l'appele.
size_t EmitThunk(unsigned char* out, unsigned char* site, const Variant& v) {
    Emit e;
    e.u8(0x9C);                                                  // pushfq
    e.bytes({0x50, 0x51, 0x52, 0x56, 0x57});                     // push rax rcx rdx rsi rdi
    e.bytes({0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});   // push r8 r9 r10 r11
    e.bytes({0x48, 0x81, 0xEC, 0x28, 0x02, 0x00, 0x00});         // sub rsp, 0x228
    e.bytes({0x48, 0x0F, 0xAE, 0x44, 0x24, 0x20});               // fxsave64 [rsp+0x20]
    e.bytes({0x48, 0x89, 0xF9});                                 // mov rcx, rdi   (le bloc)
    e.u8(0x48);
    e.u8(0xB8);
    e.imm64(reinterpret_cast<uint64_t>(&Aps5OnGameFree));        // mov rax, Aps5OnGameFree
    e.bytes({0xFF, 0xD0});                                       // call rax
    e.bytes({0x48, 0x0F, 0xAE, 0x4C, 0x24, 0x20});               // fxrstor64 [rsp+0x20]
    e.bytes({0x48, 0x81, 0xC4, 0x28, 0x02, 0x00, 0x00});         // add rsp, 0x228
    e.bytes({0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58});   // pop r11 r10 r9 r8
    e.bytes({0x5F, 0x5E, 0x5A, 0x59, 0x58});                     // pop rdi rsi rdx rcx rax
    e.u8(0x9D);                                                  // popfq
    for (size_t i = 0; i < v.prologueLen; i++) { e.u8(v.prologue[i]); }   // prologue deplace
    if (v.ripMovR14) {
        // mov r14, [rip+d32] a site+prologueLen (7 o) : la cible est site + prologueLen + 7 + d32.
        int32_t d32 = 0;
        std::memcpy(&d32, site + v.prologueLen + 3, 4);
        const auto slot = reinterpret_cast<uint64_t>(site + v.prologueLen + 7) + static_cast<int64_t>(d32);
        e.bytes({0x49, 0xBE});
        e.imm64(slot);                                            // movabs r14, slot
        e.bytes({0x4D, 0x8B, 0x36});                              // mov r14, [r14]
    }
    e.bytes({0xFF, 0x25, 0x00, 0x00, 0x00, 0x00});               // jmp [rip+0]
    e.imm64(reinterpret_cast<uint64_t>(site + v.patchLen));      //   -> site + patchLen
    std::memcpy(out, e.b, e.n);
    return e.n;
}

size_t ParsePattern(const char* text, unsigned char* bytes, unsigned char* mask, size_t maxLen) {
    auto hexv = [](char c) -> int {
        if (c >= '0' && c <= '9') { return c - '0'; }
        if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
        if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
        return -1;
    };
    size_t      n = 0;
    const char* p = text;
    while (*p != 0 && n < maxLen) {
        if (*p == ' ') {
            p++;
            continue;
        }
        if (p[0] == '?' && p[1] == '?') {
            bytes[n] = 0;
            mask[n]  = 0x00;
            n++;
            p += 2;
            continue;
        }
        const int hi = hexv(p[0]);
        const int lo = hexv(p[1]);
        if (hi < 0 || lo < 0) { break; }
        bytes[n] = static_cast<unsigned char>((hi << 4) | lo);
        mask[n]  = 0xFF;
        n++;
        p += 2;
    }
    return n;
}

bool MatchesAt(const unsigned char* at, const char* text) {
    unsigned char pat[64] = {};
    unsigned char msk[64] = {};
    const size_t  n       = ParsePattern(text, pat, msk, sizeof(pat));
    if (n == 0) { return false; }
    for (size_t i = 0; i < n; i++) {
        if ((at[i] & msk[i]) != (pat[i] & msk[i])) { return false; }
    }
    return true;
}

void Install() {
    const char* text = std::getenv("APS5_PAGE_FREE_HOOK");
    g_mode           = text != nullptr ? std::atoi(text) : 0;
    if (g_mode != 1 && g_mode != 2) {
        g_mode = 0;
        return;   // inerte : aucune lecture, aucun journal
    }

    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return; }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return; }
    unsigned char* section = nullptr;
    size_t         size    = 0;
    auto*          sec     = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (std::memcmp(sec[i].Name, ".elf0", 6) == 0) {
            section = base + sec[i].VirtualAddress;
            size    = sec[i].Misc.VirtualSize;
            break;
        }
    }
    if (section == nullptr) {
        std::fprintf(stderr, "[page-free] refuse : section .elf0 introuvable\n");
        std::fflush(stderr);
        g_mode = 0;
        return;
    }

    unsigned char* site    = nullptr;
    const Variant* variant = nullptr;
    unsigned       hits    = 0;
    for (const auto& v: kVariants) {
        unsigned char pat[64] = {};
        unsigned char msk[64] = {};
        const size_t  plen    = ParsePattern(v.head, pat, msk, sizeof(pat));
        for (size_t i = 0; i + plen <= size; i++) {
            if (section[i] != pat[0]) { continue; }
            size_t j = 1;
            while (j < plen && (section[i + j] & msk[j]) == (pat[j] & msk[j])) { j++; }
            if (j != plen) { continue; }
            bool anchored = i + 0x110 <= size;
            for (size_t k = 0; k < v.anchorCount; k++) {
                anchored = anchored && MatchesAt(section + i + v.anchors[k].at, v.anchors[k].pat);
            }
            if (!anchored) { continue; }
            hits++;
            site    = section + i;
            variant = &v;
        }
    }
    if (hits != 1 || variant == nullptr) {
        std::fprintf(stderr, "[page-free] refuse : %u site(s) trouve(s) au lieu de 1, code du jeu intact\n", hits);
        std::fflush(stderr);
        g_mode = 0;
        return;
    }

    const bool ripOk = !variant->ripMovR14 || (site[variant->prologueLen] == 0x4C &&
                                               site[variant->prologueLen + 1] == 0x8B &&
                                               site[variant->prologueLen + 2] == 0x35);
    if (std::memcmp(site, variant->prologue, variant->prologueLen) != 0 || !ripOk) {
        std::fprintf(stderr, "[page-free] refuse : prologue inattendu (%s), code du jeu intact\n", variant->name);
        std::fflush(stderr);
        g_mode = 0;
        return;
    }

    unsigned char thunk[192] = {};
    const size_t  thunkLen   = EmitThunk(thunk, site, *variant);
    auto*         page       = static_cast<unsigned char*>(
        ::VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (page == nullptr) {
        std::fprintf(stderr, "[page-free] refuse : VirtualAlloc (%lu), code du jeu intact\n", ::GetLastError());
        std::fflush(stderr);
        g_mode = 0;
        return;
    }
    std::memcpy(page, thunk, thunkLen);
    DWORD oldPage = 0;
    if (::VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &oldPage) == 0) {
        std::fprintf(stderr, "[page-free] refuse : VirtualProtect thunk (%lu), code du jeu intact\n", ::GetLastError());
        std::fflush(stderr);
        ::VirtualFree(page, 0, MEM_RELEASE);
        g_mode = 0;
        return;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), page, thunkLen);

    unsigned char jump[32] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};   // jmp [rip+0]
    const auto    target   = reinterpret_cast<uint64_t>(page);
    std::memcpy(jump + 6, &target, 8);                               //   dq thunk
    for (size_t i = 14; i < variant->patchLen; i++) { jump[i] = 0x90; }   // nops (jamais atteints)
    const size_t jumpLen = variant->patchLen;

    DWORD oldSite = 0;
    if (::VirtualProtect(site, jumpLen, PAGE_EXECUTE_READWRITE, &oldSite) == 0) {
        std::fprintf(stderr, "[page-free] refuse : VirtualProtect site (%lu), code du jeu intact\n", ::GetLastError());
        std::fflush(stderr);
        g_mode = 0;
        return;   // la page du thunk n'est jamais atteinte : sans effet
    }
    std::memcpy(site, jump, jumpLen);
    ::VirtualProtect(site, jumpLen, oldSite, &oldSite);
    ::FlushInstructionCache(::GetCurrentProcess(), site, jumpLen);

    std::fprintf(stderr, "[page-free] hook pose mode=%d code %s : free du jeu a .elf0+0x%llx, thunk %zu o a 0x%llx (%s)\n",
                 g_mode, variant->name, static_cast<unsigned long long>(site - section), thunkLen,
                 static_cast<unsigned long long>(target), g_mode == 1 ? "NoteGameFree actif" : "compteurs seuls");
    std::fflush(stderr);
}

// Initialisation statique : chargement du PRX, avant la premiere execution du code invite (comme res-patch).
struct PageFreeHookAtLoad {
    PageFreeHookAtLoad() { Install(); }
};
[[maybe_unused]] PageFreeHookAtLoad g_pageFreeHookAtLoad;

} // namespace
