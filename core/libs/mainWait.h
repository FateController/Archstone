// mainWait.h - levier 45 "main-wait" : chrono des appels BLOQUANTS du fil principal du jeu
// (le fil qui a appele sceVideoOutSubmitFlip en dernier), par fonction, en ms par image.
//
// PAS DE SECTION PARTAGEE : une section creee par CreateFileMapping/MapViewOfFile peut tomber
// DANS la plage de la memoire invitee ; le gestionnaire de pages la reprend ensuite et la
// premiere ecriture (armed=1 depuis sceVideoOutSubmitFlip) part en 0xC0000005.
// Ici : les compteurs sont des STATIQUES de libkernel, et libSceVideoOut appelle libkernel par
// ses exports nommes (MainWaitActive_nid_no_patch / MainWaitAdd_nid_no_patch / MainWaitNoteFlip_nid_no_patch,
// meme mecanisme que HostStandardErrorFile_nid_no_patch : le suffixe empeche le patch en NID, le nom reel
// reste dans la table d exports), resolus une fois par
// GetProcAddress. Un seul bloc de compteurs pour tout le processus, sans mapping.
//
// Armement : APS5_MAIN_WAIT=1 dans l'environnement, lu une fois, sur le fil de SubmitFlip.
// Rapport  : une ligne [main-wait] toutes les 10 s, imprimee par ce meme fil (aucun thread cree).
//
// Header-only cote consommateur : aucun fichier a ajouter aux CMakeLists. Le seul TU qui definit
// ARCH_MAINWAIT_OWNER est libkernel/Time/Time.cpp : c'est lui qui possede les compteurs.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace MainWait {

constexpr int kSites = 12;
constexpr int64_t kArmAfterFrames = 300;  // on n arme qu apres l init video (voir MainWaitNoteFlip)

inline const char* SiteName(int site) {
    switch (site) {
        case 0: return "pthread_cond_wait";
        case 1: return "pthread_cond_timedwait";
        case 2: return "pthread_mutex_lock";
        case 3: return "sem_wait";
        case 4: return "sceKernelWaitEqueue";
        case 5: return "sceKernelUsleep";
        case 6: return "sceKernelNanosleep";
        case 7: return "sceKernelWaitEventFlag";
        case 8: return "sceVideoOutWaitVblank";
        case 9: return "sceVideoOutSubmitFlip";
        case 10: return "sceVideoOutGetFlipStatus";
        case 11: return "autre";
        default: return "?";
    }
}

inline int64_t Now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Sortie BRUTE (WriteFile) et non stdio : imprimer depuis le fil de SubmitFlip avec fprintf passe
// par le wrapper --wrap=__mingw_fprintf des prx et fige ce fil (jeu vivant, frames=0).
#if defined(_WIN32)
inline void* OutFile() {
    static HANDLE handle = INVALID_HANDLE_VALUE;
    static bool   tried  = false;
    if (!tried) {
        tried  = true;
        handle = CreateFileA("D:\\Games\\DS-Remake-Recomp\\liaison\\main-wait.txt", FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    return handle;
}
inline void Emit(const char* text, int len) {
    HANDLE h = static_cast<HANDLE>(OutFile());
    if (h == INVALID_HANDLE_VALUE || len <= 0) {
        return;
    }
    DWORD wrote = 0;
    WriteFile(h, text, static_cast<DWORD>(len), &wrote, nullptr);
}
#else
inline void Emit(const char*, int) {}
#endif


#ifdef ARCH_MAINWAIT_OWNER
// =====================================================================================
//  Cote libkernel : les compteurs, les exports, le rapport.
// =====================================================================================
struct Counters {
    std::atomic<int32_t>  armed{0};
    std::atomic<uint32_t> flip_thread{0};
    std::atomic<int64_t>  frames{0};
    std::atomic<int64_t>  last_flip_ns{0};
    std::atomic<int64_t>  site_ns[kSites];
    std::atomic<int64_t>  site_count[kSites];
};

inline Counters& C() {
    static Counters counters;
    return counters;
}

inline void ReportIfDue();

inline bool ArmFromEnv() {
    static std::atomic<int> checked{0};
    Counters&               c = C();
    if (c.armed.load(std::memory_order_relaxed) != 0) {
        return true;
    }
    if (checked.exchange(1, std::memory_order_relaxed) != 0) {
        return c.armed.load(std::memory_order_relaxed) != 0;
    }
    const char* text = std::getenv("APS5_MAIN_WAIT");
    const bool  on   = (text != nullptr && text[0] == '1');
    if (on) {
        c.armed.store(1, std::memory_order_relaxed);
        char line[192];
        const int n = std::snprintf(line, sizeof(line), "[main-wait] levier 45 arme (APS5_MAIN_WAIT=%s) pid=%lu\n",
                                    text, static_cast<unsigned long>(GetCurrentProcessId()));
        Emit(line, n);
        c.last_flip_ns.store(Now(), std::memory_order_relaxed);
    } else {
        char line[192];
        const int n = std::snprintf(line, sizeof(line), "[main-wait] APS5_MAIN_WAIT=%s -> levier 45 inerte\n",
                                    text == nullptr ? "(absent)" : text);
        Emit(line, n);
    }
    return on;
}

extern "C" int MainWaitActive_nid_no_patch(void) {
    const Counters& c = C();
    if (c.armed.load(std::memory_order_relaxed) == 0) {
        return 0;
    }
    const uint32_t thread = static_cast<uint32_t>(GetCurrentThreadId());
    return (thread != 0 && thread == c.flip_thread.load(std::memory_order_relaxed)) ? 1 : 0;
}

extern "C" void MainWaitAdd_nid_no_patch(int site, long long ns, long long count) {
    Counters& c = C();
    if (c.armed.load(std::memory_order_relaxed) == 0 || site < 0 || site >= kSites) {
        return;
    }
    c.site_ns[site].fetch_add(ns, std::memory_order_relaxed);
    c.site_count[site].fetch_add(count, std::memory_order_relaxed);
}

extern "C" void MainWaitNoteFlip_nid_no_patch(void) {
    Counters& c = C();
    // Le compteur d images tourne MEME desarme : on n arme qu apres kArmAfterFrames flips, donc
    // une fois l initialisation video terminee. Armer au tout premier flip (t=9 s, pendant que le
    // pilote video cree sa fenetre) figeait le jeu : plus aucune image soumise, gpu-idle 100 %.
    const int64_t total = c.frames.fetch_add(1, std::memory_order_relaxed) + 1;
    if (c.armed.load(std::memory_order_relaxed) == 0) {
        if (total < kArmAfterFrames || !ArmFromEnv()) {
            return;
        }
    }
    c.flip_thread.store(static_cast<uint32_t>(GetCurrentThreadId()), std::memory_order_relaxed);
    c.last_flip_ns.store(Now(), std::memory_order_relaxed);
    ReportIfDue();
}

inline bool Active() { return MainWaitActive_nid_no_patch() != 0; }
inline void Add(int site, int64_t ns, int64_t count = 1) {
    MainWaitAdd_nid_no_patch(site, static_cast<long long>(ns), static_cast<long long>(count));
}
inline void OnFlip() { MainWaitNoteFlip_nid_no_patch(); }

// Rapport toutes les 10 s, imprime par le fil de SubmitFlip (aucun thread dedie).
struct ReportState {
    int64_t prev_ns[kSites]    = {};
    int64_t prev_count[kSites] = {};
    int64_t prev_frames        = 0;
    int64_t prev_time          = 0;
};

inline ReportState& State() {
    static ReportState state;
    return state;
}

inline void ReportIfDue() {
    const int64_t now = Now();
    ReportState&  st  = State();
    Counters&     c   = C();
    if (st.prev_time == 0) {
        st.prev_time   = now;
        st.prev_frames = c.frames.load(std::memory_order_relaxed);
        for (int i = 0; i < kSites; i++) {
            st.prev_ns[i]    = c.site_ns[i].load(std::memory_order_relaxed);
            st.prev_count[i] = c.site_count[i].load(std::memory_order_relaxed);
        }
        return;
    }
    const int64_t window = now - st.prev_time;
    if (window < 10000000000LL) {
        return;
    }
    const int64_t frames = c.frames.load(std::memory_order_relaxed) - st.prev_frames;
    const double  secs   = static_cast<double>(window) / 1e9;
    if (frames <= 0) {
        char line[192];
        const int n = std::snprintf(line, sizeof(line), "[main-wait] fenetre=%.1f s frames=0 (aucun flip soumis)\n", secs);
        Emit(line, n);
        st.prev_time = now;
        for (int i = 0; i < kSites; i++) {
            st.prev_ns[i]    = c.site_ns[i].load(std::memory_order_relaxed);
            st.prev_count[i] = c.site_count[i].load(std::memory_order_relaxed);
        }
        return;
    }

    double  ms_img[kSites] = {};
    int64_t calls[kSites]  = {};
    double  blocked_ms     = 0.0;
    int64_t total_calls    = 0;
    for (int i = 0; i < kSites; i++) {
        const int64_t ns  = c.site_ns[i].load(std::memory_order_relaxed);
        const int64_t cnt = c.site_count[i].load(std::memory_order_relaxed);
        ms_img[i]         = static_cast<double>(ns - st.prev_ns[i]) / 1e6 / static_cast<double>(frames);
        calls[i]          = cnt - st.prev_count[i];
        blocked_ms += ms_img[i];
        total_calls += calls[i];
        st.prev_ns[i]    = ns;
        st.prev_count[i] = cnt;
    }
    const double per_frame = static_cast<double>(window) / 1e6 / static_cast<double>(frames);
    const double fps       = static_cast<double>(frames) / secs;

    int order[kSites];
    for (int i = 0; i < kSites; i++) {
        order[i] = i;
    }
    for (int i = 1; i < kSites; i++) {
        const int key = order[i];
        int       k   = i - 1;
        while (k >= 0 && ms_img[order[k]] < ms_img[key]) {
            order[k + 1] = order[k];
            k--;
        }
        order[k + 1] = key;
    }
    char top[512];
    int  len   = 0;
    int  shown = 0;
    for (int i = 0; i < kSites && shown < 10; i++) {
        const int site = order[i];
        if (ms_img[site] <= 0.0) {
            break;
        }
        const int w = std::snprintf(top + len, sizeof(top) - static_cast<std::size_t>(len), "%s%s=%.2f (n=%lld)",
                                    shown == 0 ? "" : " | ", SiteName(site), ms_img[site],
                                    static_cast<long long>(calls[site]));
        if (w <= 0 || len + w >= static_cast<int>(sizeof(top))) {
            break;
        }
        len += w;
        shown++;
    }
    char line[1024];
    const int n = std::snprintf(line, sizeof(line),
                 "[main-wait] fenetre=%.1f s frames=%lld fps=%.1f exec=%.2f ms/img bloque=%.2f ms/img "
                 "appels=%lld | %s\n",
                 secs, static_cast<long long>(frames), fps, per_frame - blocked_ms, blocked_ms,
                 static_cast<long long>(total_calls), shown == 0 ? "(aucune attente instrumentee)" : top);
    Emit(line, n);
    st.prev_time   = now;
    st.prev_frames = c.frames.load(std::memory_order_relaxed);
}

struct Scope {
    int     site = 0;
    int64_t t0   = 0;
    bool    on   = false;
    explicit Scope(int s) : site(s) {
        if (Active()) {
            on = true;
            t0 = Now();
        }
    }
    ~Scope() {
        if (on) {
            Add(site, Now() - t0, 1);
        }
    }
    Scope(const Scope&)            = delete;
    Scope& operator=(const Scope&) = delete;
};

#else
// =====================================================================================
//  Cote libSceVideoOut : appelle libkernel.prx par ses exports nommes.
// =====================================================================================
typedef int (*FnActive)(void);
typedef void (*FnAdd)(int, long long, long long);
typedef void (*FnFlip)(void);

inline void* Sym(const char* name) {
#if defined(_WIN32)
    static HMODULE module = GetModuleHandleW(L"libkernel.prx");
    if (module == nullptr) {
        module = GetModuleHandleW(L"libkernel");
    }
    if (module == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<void*>(GetProcAddress(module, name));
#else
    (void)name;
    return nullptr;
#endif
}

inline FnActive FnOfActive() {
    static FnActive fn = reinterpret_cast<FnActive>(Sym("MainWaitActive_nid_no_patch"));
    return fn;
}
inline FnAdd FnOfAdd() {
    static FnAdd fn = reinterpret_cast<FnAdd>(Sym("MainWaitAdd_nid_no_patch"));
    return fn;
}
inline FnFlip FnOfFlip() {
    static FnFlip fn = reinterpret_cast<FnFlip>(Sym("MainWaitNoteFlip_nid_no_patch"));
    return fn;
}

inline bool Active() {
    const FnActive fn = FnOfActive();
    return fn != nullptr && fn() != 0;
}
inline void Add(int site, int64_t ns, int64_t count = 1) {
    const FnAdd fn = FnOfAdd();
    if (fn != nullptr) {
        fn(site, static_cast<long long>(ns), static_cast<long long>(count));
    }
}
inline void OnFlip() {
    const FnFlip fn = FnOfFlip();
    if (fn != nullptr) {
        fn();
    }
}

struct Scope {
    int     site = 0;
    int64_t t0   = 0;
    bool    on   = false;
    explicit Scope(int s) : site(s) {
        if (Active()) {
            on = true;
            t0 = Now();
        }
    }
    ~Scope() {
        if (on) {
            Add(site, Now() - t0, 1);
        }
    }
    Scope(const Scope&)            = delete;
    Scope& operator=(const Scope&) = delete;
};
#endif

}  // namespace MainWait
