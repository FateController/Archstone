// SpinBackoffAtLoad.cpp - portage du patch Idle de ArchGPU (loader/demonsSoulsIdle.cpp, ARCH_SPIN_BACKOFF_US,
// 50 us par defaut chez Arch) : les workers du job system du jeu dorment N us a chaque tour de leur boucle
// d'attente de travail, au lieu de tourner a 100 % d'un coeur.
//
// Pourquoi (Claude, 05/12) : avec l'exe 1.07 (test-107), au gel, 12 fils invites tournent a ~100 % dans cette
// boucle (DSRemake.exe+0x84b6ff..0x84bb9d) sur les 12 unites logiques du Ryzen 5 7600X, le fil du processeur de
// commandes reste « Ready » et le GPU est inactif 87 % du temps. ArchGPU fait 60 fps avec ce meme code 1.07 et
// ce patch actif par defaut. Le portage precedent (IdlePatch.cpp, levier J2) est exclu du build : il posait le
// patch A CHAUD depuis le fil de tune.txt pendant que les workers executaient le site (gels).
//
// Ici : pose UNIQUEMENT au chargement du PRX (initialisation statique, avant toute execution du code invite).
//   Site = la sequence de la boucle  `pause ; mov r15, [rbx+r14*8+0xe10] ; call <helper TSC>`  (15 octets),
//   trouvee par signature dans .elf0 (une seule occurrence : 1.05 a .elf0 image +0x8310c7, 1.07 a +0x84b6fd),
//   cible du call validee (rdtsc ; shl rdx,32 ; or rax,rdx ; ret). Seule branche vers cette zone : vers son
//   DEBUT (verifie au desassemblage, 1.07 : je 0x84b6fd depuis 0x84b6c3) -> on remplace les 15 octets par un
//   saut absolu (jmp [rip+0] ; dq thunk ; nop).
//   Thunk : pause ; mov r15,[rbx+r14*8+0xe10] ; sauvegarde complete (drapeaux, volatiles SysV, SSE), pile
//   realignee a 16, appel Win64 de la pause ; restauration ; call du helper TSC d'origine ; jmp site+15.
//
// Levier : APS5_SPIN_BACKOFF_LOAD = microsecondes de pause par tour (lu une fois au chargement).
//   0 ou absent (DEFAUT) : inerte, aucune lecture memoire, aucun journal.  Valeur de Arch : 50.
// Journal : [spin-load] a la pose, puis tours comptes toutes les 30 s.
//
// Second patch du meme portage (WaitForWork de Arch) : APS5_IDLE_WAIT_LOAD = microsecondes (0/absent = inerte ;
// Arch = 50). Site = l'appel du poll de travail dans la boucle d'inactivite des workers (motif IdleCall complet de
// Arch, retrouve tel quel dans nos deux exes : 1.05 image +0x830f2d, 1.07 +0x84b58d) :
//   mov rdi,rbx ; mov rsi,r14 ; mov qword [rbp-0x38],0 ; call poll   (19 o)   puis   test al,al ; je <boucle>
// Les 19 octets sont remplaces par un saut absolu (14 o) + 5 nops ; aucune branche ne vise leur interieur
// (desassemblage : seule la boucle `je` revient AVANT le bloc). Thunk : les 3 mov d'origine, call poll, puis si
// AL == 0 (rien a faire) sommeil de N us (registres, drapeaux, SSE sauvegardes ; AL conserve), retour a bloc+19
// (le `test al,al` d'origine). Journal [idle-load].

#include <windows.h>
#include <immintrin.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "../../../../Archstone-Sources/core/libs/aps5FrameTrace.h"   // [frame-trace]

static int EnvInt(const char* nom) {
    const char* v = std::getenv(nom);
    return v != nullptr ? std::atoi(v) : 0;
}
std::atomic<int> g_aps5_veilleurs {EnvInt("APS5_VEILLEURS")};   // [veilleurs] 0 = comportement d'origine
std::atomic<int> g_aps5_pause0 {EnvInt("APS5_PAUSE0_US")};

namespace {

constexpr int kVeilleursMax = 8;
struct alignas(64) Place { std::atomic<uint32_t> tid {0}; std::atomic<int64_t> vu {0}; };
Place g_places[kVeilleursMax];

int64_t Qpc() { LARGE_INTEGER t; ::QueryPerformanceCounter(&t); return t.QuadPart; }
int64_t QpcParUs() {
    static const int64_t f = [] { LARGE_INTEGER x; ::QueryPerformanceFrequency(&x); return x.QuadPart / 1000000 > 0 ? x.QuadPart / 1000000 : 1; }();
    return f;
}
void PauseActive(int us) {
    const int64_t fin = Qpc() + us * QpcParUs();
    do { for (int i = 0; i < 8; i++) { _mm_pause(); } } while (Qpc() < fin);
}
// Vrai si ce fil veille (il a deja fait sa courte pause) ; une place est libre si son fil n'a pas sonde depuis 40 us (il travaille).
bool Veille() {
    const int k = g_aps5_veilleurs.load(std::memory_order_relaxed);
    if (k <= 0) { return false; }
    const uint32_t moi = ::GetCurrentThreadId();
    const int64_t  t   = Qpc();
    const int      n   = k < kVeilleursMax ? k : kVeilleursMax;
    int            a_moi = -1;
    for (int i = 0; i < n; i++) {
        if (g_places[i].tid.load(std::memory_order_relaxed) == moi) { a_moi = i; break; }
    }
    if (a_moi < 0) {
        for (int i = 0; i < n && a_moi < 0; i++) {
            uint32_t avant = g_places[i].tid.load(std::memory_order_relaxed);
            if (t - g_places[i].vu.load(std::memory_order_relaxed) > 40 * QpcParUs() &&
                g_places[i].tid.compare_exchange_strong(avant, moi, std::memory_order_acq_rel)) {
                a_moi = i;
            }
        }
        if (a_moi < 0) { return false; }
    }
    g_places[a_moi].vu.store(t, std::memory_order_relaxed);
    PauseActive(2);
    return true;
}

constexpr const char* kSpinSeqPat = "f3 90 4e 8b bc f3 10 0e 00 00 e8 ?? ?? ?? ??";
constexpr const char* kTscHelper  = "0f 31 48 c1 e2 20 48 09 d0 c3";
constexpr size_t      kSeqLen     = 15;   // pause (2) + mov r15,[...] (8) + call rel32 (5)
constexpr size_t      kCallAt     = 10;

int                   g_us = 0;
std::atomic<uint64_t> g_tours {0};
std::atomic<int64_t>  g_next_report {0};
int                   g_idle_us = 0;
std::atomic<uint64_t> g_idle_waits {0};

thread_local HANDLE t_timer      = nullptr;   // HANDLE : type trivial, aucun destructeur thread_local
thread_local bool   t_timerTried = false;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

// Appele par le thunk, sur le worker, a chaque tour de sa boucle d'attente (ABI Win64).
extern "C" void Aps5SpinBackoffAtLoad() {
    APS5_FT_SCOPE(14, 15, 0);   // [frame-trace] pause du jeu (spin)
    g_tours.fetch_add(1, std::memory_order_relaxed);
    if (const int us = g_aps5_pause0.load(std::memory_order_relaxed); us > 0) { PauseActive(us); return; }   // [veilleurs]
    if (!t_timerTried) {
        t_timerTried = true;
        t_timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    bool slept = false;
    if (t_timer != nullptr) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(g_us) * 10;   // relatif, unites de 100 ns
        if (::SetWaitableTimer(t_timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
            ::WaitForSingleObject(t_timer, INFINITE);
            slept = true;
        }
    }
    if (!slept) { ::Sleep(0); }

    const int64_t now  = NowMs();
    int64_t       next = g_next_report.load(std::memory_order_relaxed);
    if (next != 0 && now >= next && g_next_report.compare_exchange_strong(next, now + 30000)) {
        std::fprintf(stderr, "[spin-load] %d us : %llu tours de boucle d'attente en 30 s\n", g_us,
                     static_cast<unsigned long long>(g_tours.exchange(0, std::memory_order_relaxed)));
        std::fflush(stderr);
    } else if (next == 0) {
        g_next_report.compare_exchange_strong(next, now + 30000);
    }
}


// Appele par le thunk du poll quand il n'a rien trouve (ABI Win64).
extern "C" void Aps5IdleWaitAtLoad() {
    if (Veille()) { return; }   // [veilleurs]
    APS5_FT_SCOPE(12, 13, 0);   // [frame-trace] jeu sans travail
    g_idle_waits.fetch_add(1, std::memory_order_relaxed);
    if (!t_timerTried) {
        t_timerTried = true;
        t_timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    bool slept = false;
    if (t_timer != nullptr) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(g_idle_us) * 10;
        if (::SetWaitableTimer(t_timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
            ::WaitForSingleObject(t_timer, INFINITE);
            slept = true;
        }
    }
    if (!slept) { ::Sleep(0); }
    const int64_t now  = NowMs();
    int64_t       next = g_next_report.load(std::memory_order_relaxed);
    if (next != 0 && now >= next && g_next_report.compare_exchange_strong(next, now + 30000)) {
        std::fprintf(stderr, "[idle-load] %d us : %llu attentes de travail en 30 s (spin-load : %llu tours)\n", g_idle_us,
                     static_cast<unsigned long long>(g_idle_waits.exchange(0, std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_tours.exchange(0, std::memory_order_relaxed)));
        std::fflush(stderr);
    } else if (next == 0) {
        g_next_report.compare_exchange_strong(next, now + 30000);
    }
}

namespace {

struct Emit {
    unsigned char b[256];
    size_t        n = 0;
    void          u8(unsigned v) { b[n++] = static_cast<unsigned char>(v); }
    void          bytes(std::initializer_list<unsigned> v) {
        for (unsigned x: v) { u8(x); }
    }
    void imm64(uint64_t v) {
        for (int i = 0; i < 8; i++) { u8(static_cast<unsigned>((v >> (8 * i)) & 0xFFu)); }
    }
};

size_t EmitThunk(unsigned char* out, unsigned char* site, uint64_t helper) {
    Emit e;
    e.bytes({0xF3, 0x90});                                       // pause                      (original)
    for (size_t i = 2; i < kCallAt; i++) { e.u8(site[i]); }      // mov r15,[rbx+r14*8+0xe10]   (original, 8 o)
    e.u8(0x9C);                                                  // pushfq
    e.u8(0x55);                                                  // push rbp
    e.bytes({0x48, 0x89, 0xE5});                                 // mov rbp, rsp
    e.bytes({0x48, 0x83, 0xE4, 0xF0});                           // and rsp, -16   (alignement connu)
    e.bytes({0x50, 0x51, 0x52, 0x56, 0x57});                     // push rax rcx rdx rsi rdi
    e.bytes({0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});   // push r8 r9 r10 r11       (72 o -> RSP = 8 mod 16)
    e.bytes({0x48, 0x81, 0xEC, 0x28, 0x02, 0x00, 0x00});         // sub rsp, 0x228            (-> 0 mod 16)
    e.bytes({0x48, 0x0F, 0xAE, 0x44, 0x24, 0x20});               // fxsave64 [rsp+0x20]       (shadow space en dessous)
    e.u8(0x48);
    e.u8(0xB8);
    e.imm64(reinterpret_cast<uint64_t>(&Aps5SpinBackoffAtLoad)); // mov rax, pause
    e.bytes({0xFF, 0xD0});                                       // call rax
    e.bytes({0x48, 0x0F, 0xAE, 0x4C, 0x24, 0x20});               // fxrstor64 [rsp+0x20]
    e.bytes({0x48, 0x81, 0xC4, 0x28, 0x02, 0x00, 0x00});         // add rsp, 0x228
    e.bytes({0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58});   // pop r11 r10 r9 r8
    e.bytes({0x5F, 0x5E, 0x5A, 0x59, 0x58});                     // pop rdi rsi rdx rcx rax
    e.bytes({0x48, 0x89, 0xEC});                                 // mov rsp, rbp
    e.u8(0x5D);                                                  // pop rbp
    e.u8(0x9D);                                                  // popfq
    e.u8(0x48);
    e.u8(0xB8);
    e.imm64(helper);                                             // mov rax, helper TSC (rax est son resultat)
    e.bytes({0xFF, 0xD0});                                       // call rax                  (original : call helper)
    e.bytes({0xFF, 0x25, 0x00, 0x00, 0x00, 0x00});               // jmp [rip+0]
    e.imm64(reinterpret_cast<uint64_t>(site + kSeqLen));         //   -> site + 15
    std::memcpy(out, e.b, e.n);
    return e.n;
}


// Thunk du poll : les 3 mov d'origine, call poll ; si AL == 0 : sommeil ; puis retour a bloc + 19 (test al,al).
// Arrivee par jmp depuis le corps de la fonction : alignement de pile inconnu, realigne explicitement.
size_t EmitIdleThunk(unsigned char* out, unsigned char* block, uint64_t poll) {
    Emit e;
    for (size_t i = 0; i < 14; i++) { e.u8(block[i]); }         // mov rdi,rbx ; mov rsi,r14 ; mov qword [rbp-0x38],0
    e.u8(0x48);
    e.u8(0xB8);
    e.imm64(poll);                                               // mov rax, poll
    e.bytes({0xFF, 0xD0});                                       // call rax        (comme le call d'origine)
    e.bytes({0x84, 0xC0});                                       // test al, al
    const size_t jnzAt = e.n;
    e.bytes({0x75, 0x00});                                       // jnz done        (rel8, ecrit plus bas)
    e.u8(0x9C);                                                  // pushfq
    e.u8(0x55);                                                  // push rbp
    e.bytes({0x48, 0x89, 0xE5});                                 // mov rbp, rsp
    e.bytes({0x48, 0x83, 0xE4, 0xF0});                           // and rsp, -16
    e.bytes({0x50, 0x51, 0x52, 0x56, 0x57});                     // push rax rcx rdx rsi rdi
    e.bytes({0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});   // push r8 r9 r10 r11   (-> 8 mod 16)
    e.bytes({0x48, 0x81, 0xEC, 0x28, 0x02, 0x00, 0x00});         // sub rsp, 0x228        (-> 0 mod 16)
    e.bytes({0x48, 0x0F, 0xAE, 0x44, 0x24, 0x20});               // fxsave64 [rsp+0x20]
    e.u8(0x48);
    e.u8(0xB8);
    e.imm64(reinterpret_cast<uint64_t>(&Aps5IdleWaitAtLoad));    // mov rax, sommeil
    e.bytes({0xFF, 0xD0});                                       // call rax
    e.bytes({0x48, 0x0F, 0xAE, 0x4C, 0x24, 0x20});               // fxrstor64 [rsp+0x20]
    e.bytes({0x48, 0x81, 0xC4, 0x28, 0x02, 0x00, 0x00});         // add rsp, 0x228
    e.bytes({0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58});   // pop r11 r10 r9 r8
    e.bytes({0x5F, 0x5E, 0x5A, 0x59, 0x58});                     // pop rdi rsi rdx rcx rax  (AL = resultat du poll)
    e.bytes({0x48, 0x89, 0xEC});                                 // mov rsp, rbp
    e.u8(0x5D);                                                  // pop rbp
    e.u8(0x9D);                                                  // popfq
    e.b[jnzAt + 1] = static_cast<unsigned char>(e.n - (jnzAt + 2));   // done:
    e.bytes({0xFF, 0x25, 0x00, 0x00, 0x00, 0x00});               // jmp [rip+0]
    e.imm64(reinterpret_cast<uint64_t>(block + 19));             //   -> test al,al d'origine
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

void Refuse(const char* why) {
    std::fprintf(stderr, "[spin-load] refuse : %s, code du jeu intact\n", why);
    std::fflush(stderr);
    g_us = 0;
}

void InstallSpin() {
    const char* text = std::getenv("APS5_SPIN_BACKOFF_LOAD");
    g_us             = text != nullptr ? std::atoi(text) : 0;
    if (g_us <= 0 || g_us > 5000) {
        g_us = 0;
        return;   // inerte : aucune lecture, aucun journal
    }

    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return Refuse("en-tete DOS"); }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return Refuse("en-tete NT"); }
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
    if (section == nullptr) { return Refuse("section .elf0 introuvable"); }

    unsigned char pat[32] = {};
    unsigned char msk[32] = {};
    unsigned char hel[16] = {};
    unsigned char hm[16]  = {};
    const size_t  plen    = ParsePattern(kSpinSeqPat, pat, msk, sizeof(pat));
    const size_t  hlen    = ParsePattern(kTscHelper, hel, hm, sizeof(hel));
    unsigned char* site   = nullptr;
    unsigned char* helper = nullptr;
    unsigned       hits   = 0;
    for (size_t i = 0; i + plen <= size; i++) {
        if (section[i] != pat[0]) { continue; }
        size_t j = 1;
        while (j < plen && (section[i + j] & msk[j]) == (pat[j] & msk[j])) { j++; }
        if (j != plen) { continue; }
        int32_t rel = 0;
        std::memcpy(&rel, section + i + kCallAt + 1, 4);
        unsigned char* target = section + i + kCallAt + 5 + rel;
        if (target < section || target + hlen > section + size || std::memcmp(target, hel, hlen) != 0) { continue; }
        hits++;
        site   = section + i;
        helper = target;
    }
    if (hits != 1) {
        char why[64];
        std::snprintf(why, sizeof(why), "%u site(s) au lieu de 1", hits);
        return Refuse(why);
    }

    unsigned char thunk[256] = {};
    const size_t  thunkLen   = EmitThunk(thunk, site, reinterpret_cast<uint64_t>(helper));
    auto* page = static_cast<unsigned char*>(::VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (page == nullptr) { return Refuse("VirtualAlloc"); }
    std::memcpy(page, thunk, thunkLen);
    DWORD oldPage = 0;
    if (::VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &oldPage) == 0) {
        ::VirtualFree(page, 0, MEM_RELEASE);
        return Refuse("VirtualProtect thunk");
    }
    ::FlushInstructionCache(::GetCurrentProcess(), page, thunkLen);

    unsigned char jump[kSeqLen] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};   // jmp [rip+0]
    const auto    target        = reinterpret_cast<uint64_t>(page);
    std::memcpy(jump + 6, &target, 8);                                    //   dq thunk
    jump[14] = 0x90;                                                      // nop (jamais atteint)
    DWORD oldSite = 0;
    if (::VirtualProtect(site, kSeqLen, PAGE_EXECUTE_READWRITE, &oldSite) == 0) { return Refuse("VirtualProtect site"); }
    std::memcpy(site, jump, kSeqLen);
    ::VirtualProtect(site, kSeqLen, oldSite, &oldSite);
    ::FlushInstructionCache(::GetCurrentProcess(), site, kSeqLen);

    std::fprintf(stderr, "[spin-load] pose %d us : boucle d'attente a .elf0+0x%llx, helper TSC .elf0+0x%llx, thunk %zu o a 0x%llx\n",
                 g_us, static_cast<unsigned long long>(site - section), static_cast<unsigned long long>(helper - section),
                 thunkLen, static_cast<unsigned long long>(target));
    std::fflush(stderr);
}


void InstallIdle() {
    const char* text = std::getenv("APS5_IDLE_WAIT_LOAD");
    g_idle_us        = text != nullptr ? std::atoi(text) : 0;
    if (g_idle_us <= 0 || g_idle_us > 5000) {
        g_idle_us = 0;
        return;   // inerte
    }
    auto refuse = [](const char* why) {
        std::fprintf(stderr, "[idle-load] refuse : %s, code du jeu intact\n", why);
        std::fflush(stderr);
        g_idle_us = 0;
    };
    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return refuse("en-tete DOS"); }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return refuse("en-tete NT"); }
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
    if (section == nullptr) { return refuse("section .elf0 introuvable"); }

    // Motif IdleCall complet de Arch (loader/demonsSoulsIdle.h) + prologue du poll (taille de cadre libre).
    unsigned char pat[64] = {}, msk[64] = {}, pro[32] = {}, pm[32] = {};
    const size_t  plen = ParsePattern("48 89 df 4c 89 f6 48 c7 45 c8 00 00 00 00 e8 ?? ?? ?? ?? 84 c0 74 d7 "
                                      "4c 8b 7d c8 49 8b b7 90 00 00 00 48 85 f6 74", pat, msk, sizeof(pat));
    const size_t  prlen = ParsePattern("55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? ?? ?? 4c 8b 35", pro, pm,
                                       sizeof(pro));
    unsigned char* block = nullptr;
    unsigned char* poll  = nullptr;
    unsigned       hits  = 0;
    for (size_t i = 0; i + plen <= size; i++) {
        if (section[i] != pat[0]) { continue; }
        size_t j = 1;
        while (j < plen && (section[i + j] & msk[j]) == (pat[j] & msk[j])) { j++; }
        if (j != plen) { continue; }
        int32_t rel = 0;
        std::memcpy(&rel, section + i + 15, 4);
        unsigned char* target = section + i + 19 + rel;
        if (target < section || target + prlen > section + size) { continue; }
        bool ok = true;
        for (size_t k = 0; k < prlen; k++) { ok = ok && (target[k] & pm[k]) == (pro[k] & pm[k]); }
        if (!ok) { continue; }
        hits++;
        block = section + i;
        poll  = target;
    }
    if (hits != 1) {
        char why[64];
        std::snprintf(why, sizeof(why), "%u site(s) au lieu de 1", hits);
        return refuse(why);
    }

    unsigned char thunk[256] = {};
    const size_t  thunkLen   = EmitIdleThunk(thunk, block, reinterpret_cast<uint64_t>(poll));
    auto* page = static_cast<unsigned char*>(::VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (page == nullptr) { return refuse("VirtualAlloc"); }
    std::memcpy(page, thunk, thunkLen);
    DWORD oldPage = 0;
    if (::VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &oldPage) == 0) {
        ::VirtualFree(page, 0, MEM_RELEASE);
        return refuse("VirtualProtect thunk");
    }
    ::FlushInstructionCache(::GetCurrentProcess(), page, thunkLen);

    unsigned char jump[19] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};   // jmp [rip+0]
    const auto    target   = reinterpret_cast<uint64_t>(page);
    std::memcpy(jump + 6, &target, 8);                                //   dq thunk
    for (size_t i = 14; i < sizeof(jump); i++) { jump[i] = 0x90; }    // nops (jamais atteints)
    DWORD oldSite = 0;
    if (::VirtualProtect(block, sizeof(jump), PAGE_EXECUTE_READWRITE, &oldSite) == 0) { return refuse("VirtualProtect site"); }
    std::memcpy(block, jump, sizeof(jump));
    ::VirtualProtect(block, sizeof(jump), oldSite, &oldSite);
    ::FlushInstructionCache(::GetCurrentProcess(), block, sizeof(jump));

    std::fprintf(stderr, "[idle-load] pose %d us : appel du poll a .elf0+0x%llx, poll .elf0+0x%llx, thunk %zu o a 0x%llx\n",
                 g_idle_us, static_cast<unsigned long long>(block + 14 - section),
                 static_cast<unsigned long long>(poll - section), thunkLen, static_cast<unsigned long long>(target));
    std::fflush(stderr);
}

// Initialisation statique : chargement du PRX, avant la premiere execution du code invite.
struct SpinBackoffAtLoad {
    SpinBackoffAtLoad() {
        InstallSpin();
        InstallIdle();
    }
};
[[maybe_unused]] SpinBackoffAtLoad g_spinBackoffAtLoad;

} // namespace
