// TimeStepAtLoad.cpp - temps de simulation du jeu au-dessus de 60 fps (Claude, nuit du 21/12).
//
// Constat (essais A/B/C du 21/12, Fate) : au-dessus de 60 fps le jeu accelere ; en dessous, vitesse normale.
// Lecture du code (DSRemake.exe 1.07, D9461F15, fonction .elf0 VMA 0xb380e0, appelee une fois par image depuis
// 0xb37f77 avec le gestionnaire de temps) :
//   step = (float)[rendu+0x229800] / [globals+0x28]   (globals+0x28 = cadence cible, la meme que le compteur FPS
//          du jeu 0xb347d6 utilise pour sa couleur) -> 1/60 s en mode 60 ;
//   dt   = temps reel ecoule (horloge 0x841b70), puis, si un drapeau de config vaut 1, quantifie en multiples de step
//          avec un accumulateur de derive ;
//   dt   = max(dt, gameMinDeltaTime) ; si gameMinDeltaTime < 0, le minimum est step (vblendvps 0xb38247) ;
//   dt   = min(dt, gameMaxDeltaTime).
// Donc dt ne descend jamais sous 1/60 s : a 70 fps le jeu simule 70 x 1/60 s par seconde -> +17 %. Coherent avec
// A (horloge 165 Hz), B et C (cible Unlocked, prise en compte reelle inconnue).
//
// Deux leviers, inertes par defaut (aucune lecture, aucun journal) :
//   APS5_TIME_DIAG=1 : les deux accumulateurs de debogage de la fonction (seuls lecteurs/ecrivains : 0xb3827f-0xb3829b)
//     cumulent desormais dt (au lieu de step) et le temps reel ; un fil imprime toutes les 5 s
//     [temps-jeu] vitesse = d(somme dt) / d(somme reel) (1,00 = vitesse normale), et les valeurs de
//     gameMinDeltaTime / gameMaxDeltaTime lues dans le jeu (preuve qu'une option de lancement est prise).
//   APS5_TIME_MIN0=1 : le minimum par defaut (step) devient 0 (vblendvps -> vxorps xmm0 + nop), donc
//     dt = temps reel quand gameMinDeltaTime est negatif (defaut). N'agit pas si l'option est >= 0.
// Site trouve par motif unique (112 o, deplacements RIP masques). Absent ou ambigu = rien pose, code du jeu intact.

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

// 0xb38233..0xb382a3 : clamp min/max de dt, stockage, accumulateurs, epilogue.
const char* kSite =
    "48 8b 05 ?? ?? ?? ?? c5 d8 57 e4 c5 fa 10 00 c5 fa c2 e4 01 c4 e3 79 4a c1 40 c5 f8 2e c3 76 09 c5 f8 28 d8 "
    "c5 fa 11 43 20 48 8b 05 ?? ?? ?? ?? c5 fa 10 00 c5 f8 2e d8 76 09 c5 f8 28 d8 c5 fa 11 43 20 c5 fa 11 5b 24 "
    "c5 f2 5a c1 c5 fb 58 05 ?? ?? ?? ?? c5 eb 58 0d ?? ?? ?? ?? c5 fb 11 05 ?? ?? ?? ?? c5 fb 11 0d ?? ?? ?? ?? "
    "5b 41 5e 5d";
constexpr size_t kMinPtrInsn = 0x00;   // mov rax,[rip+d] -> float* gameMinDeltaTime
constexpr size_t kMaxPtrInsn = 0x29;   // mov rax,[rip+d] -> float* gameMaxDeltaTime
constexpr size_t kBlend      = 0x14;   // vblendvps xmm0,xmm0,xmm1,xmm4 (6 o)
constexpr size_t kCvt        = 0x48;   // vcvtss2sd xmm0,xmm1,xmm1 (4 o)
constexpr size_t kSumA       = 0x4c;   // vaddsd xmm0,xmm0,[rip+d] (8 o) -> somme (step, puis dt)
constexpr size_t kSumB       = 0x54;   // vaddsd xmm1,xmm2,[rip+d] (8 o) -> somme du temps reel
constexpr size_t kStoreB     = 0x64;   // vmovsd [rip+d],xmm1 (8 o) : DIAG y range le gestionnaire de temps (rbx)

struct Pattern {
    unsigned char b[160] = {};
    unsigned char m[160] = {};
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

// Adresse visee par l'operande RIP d'une instruction (deplacement a la fin, sans immediat).
unsigned char* RipTarget(unsigned char* insn, size_t len) {
    int32_t d = 0;
    std::memcpy(&d, insn + len - 4, 4);
    return insn + len + d;
}

bool Write(unsigned char* at, const unsigned char* bytes, size_t n) {
    DWORD old = 0;
    if (::VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old) == 0) { return false; }
    std::memcpy(at, bytes, n);
    ::VirtualProtect(at, n, old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), at, n);
    return true;
}

double* g_sumDt  = nullptr;
double* g_sumReal = nullptr;
float** g_minPP  = nullptr;
float** g_maxPP  = nullptr;
double  g_lastAt = 0;
// [temps-images] 21/12 13h Claude : APS5_TIME_FRAMES=<fichier> : une ligne par image « instant_QPC_s duree_ms »
// (QPC = time.perf_counter de Python sous Windows), ecrite toutes les 5 s, pour la macro de rotation.
FILE*   g_framesFile = nullptr;
double  QpcSeconds() {
    static const double freq = [] { LARGE_INTEGER f; ::QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart); }();
    LARGE_INTEGER c; ::QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / freq;
}   // 21/12 Claude : dernier instant d'image vu (tm+0x10)

// Gestionnaire de temps (rbx de la fonction), range par le jeu a chaque image dans l'accumulateur B (DIAG).
// Champs lus : +0x20 / +0x24 = dt de l'image (s), +0x28 = derive accumulee ; drapeau de quantification = *(*(tm)+0x2d50).
void Reporter() {
    using clock = std::chrono::steady_clock;
    double lastDt = 0;
    auto   lastT  = clock::now();
    bool   first  = true;
    for (;;) {
        // 5 s d'echantillons a ~0,5 ms : dt mini / maxi vus, nombre de valeurs distinctes
        float dtMin = 1e9f, dtMax = 0.0f, last = -1.0f;
        int   changes = 0, below = 0;
        unsigned char flag = 0xEE;
        // 21/12 Claude : duree reelle de chaque image = ecart entre deux valeurs de tm+0x10 (instant de l'image, ecrit
        // a 0xb38189) ; images longues et temps coupe par gameMaxDeltaTime (= temps du monde perdu, ralenti).
        int    frames = 0, over33 = 0, over50 = 0, over100 = 0;
        double frameSum = 0, cutSum = 0, worst = 0;
        const float* mxp = g_maxPP ? *reinterpret_cast<float* volatile*>(g_maxPP) : nullptr;
        const double cap = mxp ? static_cast<double>(*mxp) : 0.1;
        std::vector<std::pair<double, float>> frameLog;
        const auto until = clock::now() + std::chrono::seconds(5);
        while (clock::now() < until) {
            auto* tm = *reinterpret_cast<unsigned char* volatile*>(g_sumReal);
            if (tm != nullptr && reinterpret_cast<uintptr_t>(tm) > 0x10000) {
                const double at = *reinterpret_cast<volatile double*>(tm + 0x10);
                if (at != g_lastAt) {
                    if (g_lastAt > 0 && at > g_lastAt) {
                        const double e = at - g_lastAt;
                        frames++; frameSum += e;
                        if (e > 0.0334) { over33++; }
                        if (e > 0.050) { over50++; }
                        if (e > cap) { over100++; cutSum += e - cap; }
                        if (e > worst) { worst = e; }
                        if (g_framesFile != nullptr) { frameLog.emplace_back(QpcSeconds(), static_cast<float>(e * 1000.0)); }
                    }
                    g_lastAt = at;
                }
                const float dt = *reinterpret_cast<volatile float*>(tm + 0x24);
                if (dt != last) {
                    changes++;
                    last = dt;
                    if (dt < dtMin) { dtMin = dt; }
                    if (dt > dtMax) { dtMax = dt; }
                    if (dt < 1.0f / 61.0f) { below++; }
                }
                auto* cfg = *reinterpret_cast<unsigned char* volatile*>(tm);
                if (cfg != nullptr) {
                    auto* pf = *reinterpret_cast<unsigned char* volatile*>(cfg + 0x2d50);
                    if (pf != nullptr) { flag = *reinterpret_cast<volatile unsigned char*>(pf); }
                }
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (g_framesFile != nullptr && !frameLog.empty()) {
            for (const auto& [t, ms] : frameLog) { std::fprintf(g_framesFile, "%.4f %.2f\n", t, ms); }
            std::fflush(g_framesFile);
        }
        const double sdt = *reinterpret_cast<volatile double*>(g_sumDt);
        const auto   now = clock::now();
        const double real = std::chrono::duration<double>(now - lastT).count();
        const float* mn  = *reinterpret_cast<float* volatile*>(g_minPP);
        const float* mx  = *reinterpret_cast<float* volatile*>(g_maxPP);
        if (!first) {
            std::fprintf(stderr, "[temps-jeu] vitesse=%.3f (jeu %.3f s / reel %.3f s) dt min=%.2f ms max=%.2f ms valeurs=%d sous-1/61=%d quantif=%d gameMinDeltaTime=%g gameMaxDeltaTime=%g\n",
                         (sdt - lastDt) / real, sdt - lastDt, real, dtMin * 1000.0f, dtMax * 1000.0f, changes, below, int(flag),
                         mn ? static_cast<double>(*mn) : -999.0, mx ? static_cast<double>(*mx) : -999.0);
            std::fprintf(stderr, "[temps-images] images=%d (%.1f/s) reel_images=%.3f s >33ms=%d >50ms=%d >max=%d coupe=%.3f s pire=%.1f ms\n",
                         frames, frames / real, frameSum, over33, over50, over100, cutSum, worst * 1000.0);
            std::fflush(stderr);
        }
        first  = false;
        lastDt = sdt;
        lastT  = now;
    }
}

bool Lever(const char* name) {
    const char* text = std::getenv(name);
    return text != nullptr && std::atoi(text) == 1;
}

void Install() {
    const bool diag = Lever("APS5_TIME_DIAG");
    const bool min0 = Lever("APS5_TIME_MIN0");
    const char* reelText = std::getenv("ARCHSTONE_TEMPS_REEL");
    const bool  reel     = reelText == nullptr || reelText[0] != '0';
    if (!diag && !min0 && !reel) { return; }   // inerte
    const Section s = FindElf0();
    if (s.base == nullptr) {
        std::fprintf(stderr, "[temps-jeu] refuse : section .elf0 introuvable, code du jeu intact\n");
        return;
    }
    const auto found = FindAll(s, Pattern(kSite), 2);
    if (found.size() != 1) {
        std::fprintf(stderr, "[temps-jeu] refuse : %zu site(s) trouve(s) (1 attendu), code du jeu intact\n", found.size());
        return;
    }
    unsigned char* site = found[0];
    // [dette-temps] (Fate, 22/12 17h42 : le jeu commence parfois au ralenti avec de bons FPS ; cinematique qui accelere, voix en avance)
    // Avec TargetFramesPerSecond=Unlocked, le jeu arrondit la duree de chaque image a un pas de 1/120 s et note l'ecart dans tm+0x28. Une image ne
    // vaut jamais moins d'un pas : au-dessus de 120 FPS (menus) le jeu va trop vite et l'ecart devient une dette sans limite, rendue ensuite en
    // avancant d'un seul pas par image. Mesure (neuf12) : vitesse 1,20 a 144 FPS, puis 0,50 a 60 FPS, puis 1,00 une fois la dette rendue.
    // Le saut « pas d'arrondi » (jne) devient toujours pris : duree = temps reel, toujours borne par gameMin / gameMaxDeltaTime.
    // ARCHSTONE_TEMPS_REEL=0 garde le code du jeu.
    if (reel) {
        unsigned char* saut = site - 0x98;   // 80 38 01 | 0f 85 rel32 : cmp byte [rax],1 ; jne apres l'arrondi
        const bool connu = saut - 3 >= s.base && saut[-3] == 0x80 && saut[-2] == 0x38 && saut[-1] == 0x01 && saut[0] == 0x0F && saut[1] == 0x85 &&
                           saut[2] == 0x7D && saut[3] == 0 && saut[4] == 0 && saut[5] == 0;
        static const unsigned char kToujours[2] = {0x90, 0xE9};   // nop ; jmp rel32 (meme longueur, meme arrivee)
        const bool ok = connu && Write(saut, kToujours, sizeof(kToujours));
        std::fprintf(stderr, "[dette-temps] duree reelle de chaque image : %s\n", ok ? "posee" : "REFUSEE, code du jeu intact");
    }
    g_minPP   = reinterpret_cast<float**>(RipTarget(site + kMinPtrInsn, 7));
    g_maxPP   = reinterpret_cast<float**>(RipTarget(site + kMaxPtrInsn, 7));
    g_sumDt   = reinterpret_cast<double*>(RipTarget(site + kSumA, 8));
    g_sumReal = reinterpret_cast<double*>(RipTarget(site + kSumB, 8));
    if (min0) {
        static const unsigned char kXor[6] = {0xC5, 0xF8, 0x57, 0xC0, 0x66, 0x90};   // vxorps xmm0,xmm0,xmm0 ; nop
        const bool ok = Write(site + kBlend, kXor, sizeof(kXor));
        std::fprintf(stderr, "[temps-jeu] minimum par defaut = 0 (APS5_TIME_MIN0) : %s, site .elf0+0x%llx\n",
                     ok ? "pose" : "REFUSE", static_cast<unsigned long long>(site + kBlend - s.base));
    }
    if (diag) {
        static const unsigned char kCvtDt[4] = {0xC5, 0xE2, 0x5A, 0xC3};   // vcvtss2sd xmm0,xmm3,xmm3 (dt)
        // vmovsd [rip+B],xmm1 -> mov [rip+B],rbx ; nop : B garde le pointeur du gestionnaire de temps
        unsigned char storeTm[8] = {0x48, 0x89, 0x1D, 0, 0, 0, 0, 0x90};
        const auto d = static_cast<int32_t>(reinterpret_cast<int64_t>(g_sumReal) - reinterpret_cast<int64_t>(site + kStoreB + 7));
        std::memcpy(storeTm + 3, &d, 4);
        *reinterpret_cast<volatile double*>(g_sumReal) = 0.0;
        const bool ok = Write(site + kStoreB, storeTm, sizeof(storeTm)) && Write(site + kCvt, kCvtDt, sizeof(kCvtDt));
        std::fprintf(stderr, "[temps-jeu] mesure de vitesse (APS5_TIME_DIAG) : %s, site .elf0+0x%llx\n",
                     ok ? "posee" : "REFUSEE", static_cast<unsigned long long>(site - s.base));
        if (const char* fp = std::getenv("APS5_TIME_FRAMES"); ok && fp != nullptr && fp[0] != '\0') {
            g_framesFile = std::fopen(fp, "w");
            std::fprintf(stderr, "[temps-images] journal image par image : %s %s\n", fp, g_framesFile ? "ouvert" : "NON ouvert");
        }
        if (ok) { std::thread(Reporter).detach(); }
    }
    std::fflush(stderr);
}

struct TimeStepAtLoad {
    TimeStepAtLoad() { Install(); }
};
[[maybe_unused]] TimeStepAtLoad g_timeStepAtLoad;

} // namespace
