// IdlePatch.cpp - levier 36 « spin-backoff » : portage de ArchGPU loader/demonsSoulsIdle.cpp.
//
// Le code du jeu (recompile dans notre DSRemake.exe) fait tourner ses workers dans une boucle
// d'attente de travail :
//   - au site SpinCall : `pause`, lecture du dernier passage, puis appel du helper TSC (rdtsc)
//                        pour mesurer depuis combien de temps le worker tourne a vide ;
//   - au site IdleCall : appel du poll de travail.
// Sans patch, un worker qui n'a rien a faire repart immediatement dans la boucle et se bat pour le
// verrou qui protege les files : mesure du 29/11, 18,63 ms/img (54,5 % du fil 10256, adresse
// exe+0x83113a) — PROFIL-FIL-GPU.md.
//
// ArchGPU patche ces sites a l'execution pour inserer ARCH_SPIN_BACKOFF_US (50 us) : le worker dort
// au lieu de marteler. On fait pareil ici, sur notre image :
//   - sites trouves PAR SIGNATURE (prefixe ArchGPU jusqu'a l'opcode d'appel), puis valides par le
//     prologue de leur CIBLE (poll / helper TSC) — insensible a une recompilation ;
//   - thunks ecrits dans une page allouee a moins de 2 Go du site (rel32), page remise en
//     PAGE_EXECUTE_READ apres ecriture ;
//   - ABI : le code du jeu est SysV, la pause est du C++ Windows x64. Le thunk sauve tous les
//     volatiles SysV, les drapeaux et l'etat SSE, ET reserve les 32 octets de shadow space Win64
//     (sous la zone fxsave, sinon l'appele ecrase MXCSR/XMM au retour) ;
//   - la pause est un VRAI sommeil : timer d'attente a haute resolution (100 ns), pas un
//     SwitchToThread qui ne rend la main que si un fil est pret.
//
// Deux leviers, independants, poses a chaud par le fil de tune.txt (Tune.cpp, Loop, 500 ms) :
//   - slot 36 « spin-backoff » (APS5_SPIN_BACKOFF) : N us de pause au site SpinCall, 0 = aucun
//     patch (defaut). C'est la boucle chaude.
//   - slot 14 « idle-backoff » (APS5_IDLE_BACKOFF) : N us de pause au site IdleCall, 0 = aucun
//     patch (defaut). OFF tant que le contrat de retour du poll (AL) n'est pas verifie.

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>


extern "C" int Aps5TuneGet(int slot);

namespace {

constexpr int kSpinSlot = 36;   // spin-backoff
constexpr int kIdleSlot = 14;   // idle-backoff

// Signatures : on garde de ArchGPU (loader/demonsSoulsIdle.h) la partie qui identifie le SITE,
// c'est-a-dire le prefixe jusqu'a l'opcode d'appel. La suite du motif chez Arch decrit la
// restauration des registres apres l'appel, qui depend du compilateur : dans notre eboot recompile
// elle differe (mesure du 29/11 : a 0x830f2d notre code fait `mov rdi,rbx ; call ; cmp byte [rbx],0 ;
// jne` et non `... ; test al,al ; jne`). On valide donc la CIBLE a la place, ce qui est plus solide :
// le poll de travail et le helper TSC ont des prologues caracteristiques.
constexpr const char* kIdleCallPat = "48 89 df 4c 89 f6 48 c7 45 c8 00 00 00 00 e8";
constexpr int kIdleCallAt = 14;   // l'appel est a cet offset dans le motif
constexpr const char* kSpinCallPat = "f3 90 4e 8b bc f3 10 0e 00 00 e8";
constexpr int kSpinCallAt = 10;
constexpr const char* kPollHeadPat = "55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec";
constexpr const char* kTscHelperPat = "0f 31 48 c1 e2 20 48 09 d0 c3";

std::atomic<int>      g_spinUs{0};
std::atomic<int>      g_idleUs{0};
std::atomic<uint64_t> g_spinTours{0};
std::atomic<uint64_t> g_idleTours{0};

bool           g_searched = false;
bool           g_spinOn = false;
bool           g_idleOn = false;
unsigned char* g_idleSite = nullptr;
unsigned char* g_spinSite = nullptr;
void*          g_cave = nullptr;
unsigned char* g_mod = nullptr;
IMAGE_NT_HEADERS64* g_nt = nullptr;
size_t         g_spinThunkLen = 0;
size_t         g_idleThunkLen = 0;
unsigned char  g_spinThunk[96] = {};
unsigned char  g_idleThunk[96] = {};
unsigned char  g_idleOrig[5] = {};
unsigned char  g_spinOrig[5] = {};
uint64_t       g_lastReport = 0;
uint64_t       g_lastSpin = 0;
uint64_t       g_lastIdle = 0;

// ---------------------------------------------------------------------------
// Pause : vrai sommeil de N microsecondes, timer d'attente a haute resolution (100 ns).
// Un HANDLE par fil appelant (thread_local). Si la creation echoue : Sleep(0).
// ---------------------------------------------------------------------------
thread_local HANDLE t_timer = nullptr;
thread_local bool   t_timerTried = false;

void SleepMicroNoSpin(int us) {
    if (us <= 0) { return; }
    if (!t_timerTried) {
        t_timerTried = true;
        t_timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_ALL_ACCESS);
    }
    if (t_timer != nullptr) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(us) * 10;   // relatif, en unites de 100 ns
        if (::SetWaitableTimer(t_timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
            ::WaitForSingleObject(t_timer, INFINITE);
            return;
        }
    }
    ::Sleep(0);
}

} // namespace

// Points d'entree appeles par les thunks (declares avant les generateurs de code).
extern "C" void Aps5SpinBackoff() {
    g_spinTours.fetch_add(1, std::memory_order_relaxed);
    SleepMicroNoSpin(g_spinUs.load(std::memory_order_relaxed));
}

extern "C" void Aps5IdleBackoff() {
    g_idleTours.fetch_add(1, std::memory_order_relaxed);
    SleepMicroNoSpin(g_idleUs.load(std::memory_order_relaxed));
}

namespace {

// ---------------------------------------------------------------------------
// Generation de code.
// ---------------------------------------------------------------------------
struct Emit {
    unsigned char b[192];
    size_t        n = 0;
    void u8(unsigned v) { b[n++] = static_cast<unsigned char>(v); }
    void bytes(std::initializer_list<unsigned> v) { for (unsigned x : v) { u8(x); } }
    void imm64(uint64_t v) { for (int i = 0; i < 8; i++) { u8(static_cast<unsigned>((v >> (8 * i)) & 0xFFu)); } }
    void u32(uint32_t v) { for (int i = 0; i < 4; i++) { u8(static_cast<unsigned>((v >> (8 * i)) & 0xFFu)); } }

    // Sauve drapeaux + volatiles SysV + etat SSE, appelle la pause, restaure tout.
    // Entree : RSP = 8 mod 16.
    //   pushfq (8) + 9 push (72) = 80 o  =>  RSP = 8 mod 16
    //   sub 0x228 (552 o, = 8 mod 16)   =>  RSP = 0 mod 16
    //   fxsave64 [rsp+0x20]             =>  adresse 16-alignee, et [rsp+0x00..0x20) laisse libre
    //                                       comme SHADOW SPACE Win64 de l'appele (32 octets
    //                                       ecrasables a [rsp+8..rsp+0x28]).
    void SaveCallRestore(void* fn) {
        u8(0x9C);                                                     // pushfq
        bytes({0x50, 0x51, 0x52, 0x56, 0x57});                        // push rax rcx rdx rsi rdi
        bytes({0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});      // push r8 r9 r10 r11
        bytes({0x48, 0x81, 0xEC, 0x28, 0x02, 0x00, 0x00});            // sub rsp, 0x228
        bytes({0x48, 0x0F, 0xAE, 0x44, 0x24, 0x20});                  // fxsave64 [rsp+0x20]
        u8(0x48); u8(0xB8); imm64(reinterpret_cast<uint64_t>(fn));   // mov rax, fn
        bytes({0xFF, 0xD0});                                          // call rax
        bytes({0x48, 0x0F, 0xAE, 0x4C, 0x24, 0x20});                  // fxrstor64 [rsp+0x20]
        bytes({0x48, 0x81, 0xC4, 0x28, 0x02, 0x00, 0x00});            // add rsp, 0x228
        bytes({0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58});      // pop r11 r10 r9 r8
        bytes({0x5F, 0x5E, 0x5A, 0x59, 0x58});                        // pop rdi rsi rdx rcx rax
        u8(0x9D);                                                     // popfq
    }
};

// Thunk du site SpinCall : pause, puis appelle le VRAI helper TSC et rend son resultat tel quel
// (RAX = TSC, RDX = poids fort), exactement comme si l'appel n'avait pas ete detourne.
size_t EmitSpinThunk(unsigned char* out, void* tscHelper) {
    Emit e;
    e.SaveCallRestore(reinterpret_cast<void*>(&Aps5SpinBackoff));
    e.u8(0x48); e.u8(0xB8); e.imm64(reinterpret_cast<uint64_t>(tscHelper));   // mov rax, helper
    e.bytes({0xFF, 0xD0});                                                    // call rax
    e.u8(0xC3);                                                               // ret
    std::memcpy(out, e.b, e.n);
    return e.n;
}

// Thunk du site IdleCall : appelle le poll d'origine, puis pause. OFF par defaut : le contrat de
// retour du poll (AL) n'est pas verifie dans notre recompilé (notre code teste [rbx] apres l'appel).
size_t EmitIdleThunk(unsigned char* out, void* thunkAddr, void* poll) {
    Emit e;
    e.bytes({0x48, 0x83, 0xEC, 0x08});         // sub rsp, 8        (RSP 8 -> 0 mod 16)
    e.u8(0xE8);                               // call poll
    const size_t relAt = e.n;
    e.u32(0);                                 // rel32, ecrit apres
    e.bytes({0x48, 0x83, 0xC4, 0x08});         // add rsp, 8
    e.SaveCallRestore(reinterpret_cast<void*>(&Aps5IdleBackoff));
    e.u8(0xC3);                               // ret
    // rel32 de l'appel du poll
    const uintptr_t next  = reinterpret_cast<uintptr_t>(thunkAddr) + relAt + 4;
    const int64_t   rel   = static_cast<int64_t>(reinterpret_cast<uintptr_t>(poll)) - static_cast<int64_t>(next);
    const int32_t   rel32 = static_cast<int32_t>(rel);
    std::memcpy(e.b + relAt, &rel32, 4);
    std::memcpy(out, e.b, e.n);
    return e.n;
}

// ---------------------------------------------------------------------------
// Recherche par signature dans l'image de l'exe.
// ---------------------------------------------------------------------------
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
        if (*p == ' ') { p++; continue; }
        if (p[0] == '?' && p[1] == '?') {
            bytes[n] = 0; mask[n] = 0x00; n++; p += 2; continue;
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

unsigned char* FindPattern(unsigned char* base, size_t size, const unsigned char* pat,
                          const unsigned char* mask, size_t plen) {
    if (plen == 0 || size < plen) { return nullptr; }
    const size_t last = size - plen;
    for (size_t i = 0; i <= last; i++) {
        size_t j = 0;
        while (j < plen && (base[i + j] & mask[j]) == (pat[j] & mask[j])) { j++; }
        if (j == plen) { return base + i; }
    }
    return nullptr;
}

bool Matches(unsigned char* at, const char* text) {
    unsigned char pat[32] = {};
    unsigned char msk[32] = {};
    const size_t  n = ParsePattern(text, pat, msk, sizeof(pat));
    if (n == 0) { return false; }
    for (size_t i = 0; i < n; i++) {
        if ((at[i] & msk[i]) != (pat[i] & msk[i])) { return false; }
    }
    return true;
}

// Grotte de code : on ne peut PAS allouer a moins de 2 Go du site (mesure du 29/11 : tous les
// VirtualAlloc a adresse fixe echouent en 487 sur 32 944 essais — l'espace d'adressage autour de
// l'exe est reserve par l'emulateur ; l'allocation libre atterrit a 1 To, hors de portee du rel32).
// On ecrit donc les thunks DANS l'image, dans le bourrage de la section executable : suite de
// 0xCC (int3, jamais executee) ou de 0x00 en fin de section. Distance au site : quelques centaines
// de Ko au plus, donc rel32 toujours bon.
struct Cave {
    unsigned char* at = nullptr;
    size_t         len = 0;
    const char*    kind = "";
};

Cave FindCodeCave(unsigned char* mod, IMAGE_NT_HEADERS64* nt, size_t need) {
    Cave  best;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if ((sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) { continue; }
        unsigned char* p = mod + sec[i].VirtualAddress;
        const size_t   n = sec[i].Misc.VirtualSize;
        if (n < need) { continue; }

        // (a) suites de 0xCC seules
        size_t run = 0;
        size_t runStart = 0;
        for (size_t k = 0; k < n; k++) {
            if (p[k] == 0xCC) {
                if (run == 0) { runStart = k; }
                run++;
                if (run > best.len) { best.at = p + runStart; best.len = run; best.kind = "0xCC"; }
            } else {
                run = 0;
            }
        }
        // (b) bourrage de fin de section (0x00 ou 0xCC jusqu'a la fin)
        size_t tail = 0;
        while (tail < n && (p[n - 1 - tail] == 0x00 || p[n - 1 - tail] == 0xCC)) { tail++; }
        if (tail > best.len) { best.at = p + (n - tail); best.len = tail; best.kind = "fin de section"; }
    }
    if (best.len < need) { return Cave{}; }
    // on garde la plus grande suite, alignee sur 16 octets
    const uintptr_t a0 = reinterpret_cast<uintptr_t>(best.at);
    const uintptr_t a  = (a0 + 15) & ~static_cast<uintptr_t>(15);
    best.len -= (a - a0);
    best.at   = reinterpret_cast<unsigned char*>(a);
    if (best.len < need) { return Cave{}; }
    return best;
}

void SearchSites() {
    // Lecture seule : on localise les deux sites et on s'arrete la. Aucune ecriture, aucune
    // VirtualProtect. Tant que le levier est a 0, le processus doit rester exactement celui
    // d'avant (regle du 29/11 : le correctif ne doit rien toucher s'il n'est pas demande).
    if (g_searched) { return; }
    g_searched = true;

    g_mod = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_mod);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return; }
    g_nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_mod + dos->e_lfanew);
    if (g_nt->Signature != IMAGE_NT_SIGNATURE) { return; }
    const size_t size = g_nt->OptionalHeader.SizeOfImage;

    unsigned char idlePat[64] = {};
    unsigned char idleMsk[64] = {};
    unsigned char spinPat[64] = {};
    unsigned char spinMsk[64] = {};
    const size_t  idleLen = ParsePattern(kIdleCallPat, idlePat, idleMsk, sizeof(idlePat));
    const size_t  spinLen = ParsePattern(kSpinCallPat, spinPat, spinMsk, sizeof(spinPat));

    unsigned char* idleHit = FindPattern(g_mod, size, idlePat, idleMsk, idleLen);
    unsigned char* spinHit = FindPattern(g_mod, size, spinPat, spinMsk, spinLen);

    if (idleHit != nullptr) {
        unsigned char* site = idleHit + kIdleCallAt;
        if (site[0] == 0xE8) {
            int32_t rel = 0;
            std::memcpy(&rel, site + 1, 4);
            auto* target = site + 5 + rel;
            if (Matches(target, kPollHeadPat)) { g_idleSite = site; }
        }
    }
    if (spinHit != nullptr) {
        unsigned char* site = spinHit + kSpinCallAt;
        if (site[0] == 0xE8) {
            int32_t rel = 0;
            std::memcpy(&rel, site + 1, 4);
            auto* target = site + 5 + rel;
            if (Matches(target, kTscHelperPat)) { g_spinSite = site; }
        }
    }

    const uintptr_t mbase = reinterpret_cast<uintptr_t>(g_mod);
    std::fprintf(stderr,
                 "[spin-backoff] image=%p taille=0x%llx | IdleCall=%s site=+0x%llx (%p) | SpinCall=%s "
                 "site=+0x%llx (%p) | boucle du verrou = site SpinCall+0x69 = +0x%llx | levier 0 = rien "
                 "n'est ecrit\n",
                 reinterpret_cast<void*>(g_mod), static_cast<unsigned long long>(size),
                 g_idleSite != nullptr ? "trouve" : "ABSENT",
                 g_idleSite != nullptr ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_idleSite) - mbase) : 0ull,
                 reinterpret_cast<void*>(g_idleSite), g_spinSite != nullptr ? "trouve" : "ABSENT",
                 g_spinSite != nullptr ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_spinSite) - mbase) : 0ull,
                 reinterpret_cast<void*>(g_spinSite),
                 g_spinSite != nullptr
                     ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_spinSite) - mbase + 0x69)
                     : 0ull);
    std::fflush(stderr);
}

// Preparation : grotte de code, emission des thunks, protection. Appelee UNIQUEMENT quand un
// levier passe > 0, jamais au demarrage.
bool Prepare() {
    if (g_cave != nullptr) { return true; }
    if (g_idleSite == nullptr || g_spinSite == nullptr || g_nt == nullptr) { return false; }

    const Cave grotte = FindCodeCave(g_mod, g_nt, 192);
    if (grotte.at == nullptr) {
        std::fprintf(stderr, "[spin-backoff] REFUS : aucune grotte de 192 octets dans le bourrage de .text\n");
        std::fflush(stderr);
        return false;
    }
    g_cave = grotte.at;
    auto* cave = static_cast<unsigned char*>(g_cave);

    // La grotte est dans l'image (lecture-execution) : on l'ouvre en ecriture AVANT d'y ecrire.
    DWORD oldProt = 0;
    const size_t kCaveSpan = 0x400;
    if (::VirtualProtect(cave, kCaveSpan, PAGE_EXECUTE_READWRITE, &oldProt) == FALSE) {
        std::fprintf(stderr, "[spin-backoff] REFUS : grotte non inscriptible (err=%lu)\n", GetLastError());
        std::fflush(stderr);
        g_cave = nullptr;
        return false;
    }

    int32_t spinRel = 0;
    std::memcpy(&spinRel, g_spinSite + 1, 4);
    void* tscHelper = g_spinSite + 5 + spinRel;
    g_spinThunkLen  = EmitSpinThunk(cave, tscHelper);

    int32_t idleRel = 0;
    std::memcpy(&idleRel, g_idleSite + 1, 4);
    void* poll      = g_idleSite + 5 + idleRel;
    g_idleThunkLen  = EmitIdleThunk(cave + g_spinThunkLen, cave + g_spinThunkLen, poll);

    std::memcpy(g_spinThunk, cave, g_spinThunkLen);
    std::memcpy(g_idleThunk, cave + g_spinThunkLen, g_idleThunkLen);
    const size_t used = g_spinThunkLen + g_idleThunkLen;
    ::FlushInstructionCache(::GetCurrentProcess(), cave, used);
    DWORD back = 0;
    ::VirtualProtect(cave, kCaveSpan, PAGE_EXECUTE_READ, &back);

    std::memcpy(g_idleOrig, g_idleSite, 5);
    std::memcpy(g_spinOrig, g_spinSite, 5);

    std::fprintf(stderr,
                 "[spin-backoff] thunks prets : grotte=%p (%zu o dispo, %s) spin=%p (%zu o) idle=%p (%zu o) -> poll=%p\n",
                 static_cast<void*>(grotte.at), grotte.len, grotte.kind,
                 static_cast<void*>(cave), g_spinThunkLen, static_cast<void*>(cave + g_spinThunkLen),
                 g_idleThunkLen, poll);
    std::fflush(stderr);
    return true;
}

void Dump5(const char* what, const unsigned char* p) {
    std::fprintf(stderr, "%s %02x %02x %02x %02x %02x", what, p[0], p[1], p[2], p[3], p[4]);
}

bool WriteCall(const char* label, unsigned char* site, const unsigned char* thunk,
               const unsigned char* expected, size_t expectedLen) {
    if (site == nullptr || thunk == nullptr) {
        std::fprintf(stderr, "[spin-backoff] POSE refusee (%s) : pointeur nul (site=%p thunk=%p)\n",
                     label, static_cast<const void*>(site), static_cast<const void*>(thunk));
        std::fflush(stderr);
        return false;
    }
    const size_t cmpLen = expectedLen < 32 ? expectedLen : 32;
    if (expected == nullptr || std::memcmp(thunk, expected, cmpLen) != 0) {
        std::fprintf(stderr, "[spin-backoff] POSE refusee (%s) : les octets a %p ne sont pas le thunk genere\n",
                     label, static_cast<const void*>(thunk));
        std::fflush(stderr);
        return false;
    }
    const int64_t rel = static_cast<int64_t>(reinterpret_cast<uintptr_t>(thunk)) -
                        static_cast<int64_t>(reinterpret_cast<uintptr_t>(site) + 5);
    if (rel > 0x7FFFFFFFLL || rel < -0x80000000LL) {
        std::fprintf(stderr, "[spin-backoff] POSE refusee (%s) : thunk hors de portee rel32 (%lld)\n",
                     label, static_cast<long long>(rel));
        std::fflush(stderr);
        return false;
    }
    DWORD old = 0;
    if (::VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old) == FALSE) {
        std::fprintf(stderr, "[spin-backoff] POSE refusee (%s) : VirtualProtect code (err=%lu)\n",
                     label, GetLastError());
        std::fflush(stderr);
        return false;
    }
    unsigned char before[5];
    std::memcpy(before, site, 5);
    site[0] = 0xE8;
    const int32_t r = static_cast<int32_t>(rel);
    std::memcpy(site + 1, &r, 4);
    ::FlushInstructionCache(::GetCurrentProcess(), site, 5);
    DWORD back = 0;
    ::VirtualProtect(site, 5, old, &back);

    std::fprintf(stderr, "[spin-backoff] POSE %s : site=%p thunk=%p rel32=%lld\n",
                 label, static_cast<void*>(site), const_cast<void*>(static_cast<const void*>(thunk)),
                 static_cast<long long>(rel));
    Dump5("  avant :", before);
    Dump5("  apres :", site);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
    return true;
}

void RestoreSite(unsigned char* site, const unsigned char* orig) {
    DWORD old = 0;
    if (::VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old) == FALSE) { return; }
    std::memcpy(site, orig, 5);
    ::FlushInstructionCache(::GetCurrentProcess(), site, 5);
    DWORD back = 0;
    ::VirtualProtect(site, 5, old, &back);
}

} // namespace

// ---------------------------------------------------------------------------
// Appele par le fil de tune.txt toutes les 500 ms : pose / retire / met a jour chaque site.
// ---------------------------------------------------------------------------
extern "C" void Aps5IdlePatchTick() {
    SearchSites();
    if (g_idleSite == nullptr || g_spinSite == nullptr) { return; }
    auto* cave = static_cast<unsigned char*>(g_cave);

    // --- site SpinCall : levier 36 ---
    const int spinUs = Aps5TuneGet(kSpinSlot);
    if (spinUs > 0) {
        g_spinUs.store(spinUs, std::memory_order_relaxed);
        if (!g_spinOn) {
            if (!Prepare()) { return; }
            auto* spinThunk = static_cast<unsigned char*>(g_cave);   // relu APRES Prepare
            g_spinOn = WriteCall("spin", g_spinSite, spinThunk, g_spinThunk, g_spinThunkLen);
            std::fprintf(stderr, "[spin-backoff] mode spin = %d us (%s)\n", spinUs,
                         g_spinOn ? "pose" : "echec");
            (void)cave;
            std::fflush(stderr);
            g_lastReport = ::GetTickCount64();
            g_lastSpin   = g_spinTours.load(std::memory_order_relaxed);
        }
    } else if (g_spinOn) {
        RestoreSite(g_spinSite, g_spinOrig);
        g_spinOn = false;
        g_spinUs.store(0, std::memory_order_relaxed);
        std::fprintf(stderr, "[spin-backoff] RETIRE spin : octets d'origine remis\n");
        std::fflush(stderr);
    }

    // --- site IdleCall : levier 14 (OFF par defaut) ---
    const int idleUs = Aps5TuneGet(kIdleSlot);
    if (idleUs > 0) {
        g_idleUs.store(idleUs, std::memory_order_relaxed);
        if (!g_idleOn) {
            if (!Prepare()) { return; }
            auto* idleThunk = static_cast<unsigned char*>(g_cave) + g_spinThunkLen;   // relu APRES Prepare
            g_idleOn = WriteCall("idle", g_idleSite, idleThunk, g_idleThunk, g_idleThunkLen);
            std::fprintf(stderr, "[spin-backoff] mode idle = %d us (%s)\n", idleUs,
                         g_idleOn ? "pose" : "echec");
            std::fflush(stderr);
        }
    } else if (g_idleOn) {
        RestoreSite(g_idleSite, g_idleOrig);
        g_idleOn = false;
        g_idleUs.store(0, std::memory_order_relaxed);
        std::fprintf(stderr, "[spin-backoff] RETIRE idle : octets d'origine remis\n");
        std::fflush(stderr);
    }

    // --- compteur / 10 s, seulement quand le site chaud est pose ---
    if (g_spinOn) {
        const uint64_t now = ::GetTickCount64();
        if (now - g_lastReport >= 10000) {
            const uint64_t s = g_spinTours.load(std::memory_order_relaxed);
            const uint64_t i = g_idleTours.load(std::memory_order_relaxed);
            std::fprintf(stderr,
                         "[spin-backoff] mode=%d us tours_spin=%llu tours_idle=%llu (par 10 s)\n",
                         g_spinUs.load(std::memory_order_relaxed),
                         static_cast<unsigned long long>(s - g_lastSpin),
                         static_cast<unsigned long long>(i - g_lastIdle));
            std::fflush(stderr);
            g_lastReport = now;
            g_lastSpin   = s;
            g_lastIdle   = i;
        }
    }
}
