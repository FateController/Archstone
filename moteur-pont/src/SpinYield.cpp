#include "../../../../Archstone-Sources/core/arch/common/ThreadTag.hpp"
#include "prx/libSceAgcDriver/ArchstoneBridge/src/SpinYield.hpp"
#include <atomic>
#include <cstdint>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#endif

namespace ArchShim::SpinYield {

// Nombre de pipelines graphiques reellement construites depuis le demarrage. Lu par la ligne
// [spin-yield] toutes les 10 s : la difference entre deux lignes donne le nombre de compilations
// par seconde, ce qui separe "le jeu compile en mouvement" de "le cout est ailleurs".
std::atomic<std::uint64_t> g_aps5PerfPipelines{0};
std::atomic<std::uint64_t>& Aps5PerfPipelines() { return g_aps5PerfPipelines; }

bool Enabled() {
    static const bool on = [] {
        const char* text = std::getenv("APS5_GUEST_SPIN_YIELD");
        return text != nullptr && text[0] != '\0' && text[0] != '0';
    }();
    return on;
}

bool WatchEnabled() {
    static const bool on = [] {
        const char* text = std::getenv("APS5_CPU_WRITER_WATCH");
        return text != nullptr && text[0] != '\0' && text[0] != '0';
    }();
    return on;
}

// Hysteresis du parcage (etape 1 du plan du 20/11) : un worker ne se pare qu'apres K echecs
// CONSECUTIFS de tryPop ; un pop reussi remet son compteur a zero.
// MESUREE NEUTRE (20/11 13:34, K=8) : parks reste a ~10 000/s (contre ~11 500/s sans hysteresis)
// et le compteur par worker sature apres les K premiers echecs, donc le parcage redevient
// immediat : la cadence de parcs est fixee par le timeout de 1 ms, pas par la decision de parquer.
// DEFAUT 0 = parcage au premier echec = comportement d'hier. Opt-in : liaison\guest-spin-k.txt.
// Lecture stricte : chiffres seuls, 1..64 ; absent ou invalide -> 0 (baseline).
// Timeout d'attente du chemin park, en ms. 0..16, defaut 1.
std::uint64_t SpinWaitMs() {
    static const std::uint64_t wait_ms = [] {
        const char* text = std::getenv("APS5_GUEST_SPIN_WAIT_MS");
        if (text == nullptr || text[0] == '\0') return std::uint64_t{1};
        std::uint64_t value = 0;
        for (const char* p = text; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9') return std::uint64_t{1};
            value = value * 10 + static_cast<std::uint64_t>(*p - '0');
            if (value > 16) return std::uint64_t{1};
        }
        return value;
    }();
    return wait_ms;
}

// Mode signal : auto-reset (defaut) ou semaphore. Un auto-reset PERD le signal si aucun worker
// n'attend encore ; le worker qui se parque juste apres dort jusqu'au timeout de 1 ms alors qu'un
// job l'attendait (2/3 des parks finissent par timeout). Un semaphore conserve le jeton : plus de
// reveil perdu, sans aucun spin supplementaire. Opt-in : liaison\spin-semaphore.txt = 1.
std::uint64_t SpinUseSemaphore() {
    static const std::uint64_t use = [] {
        const char* text = std::getenv("APS5_SPIN_SEMAPHORE");
        if (text == nullptr || text[0] != '1') return std::uint64_t{0};
        return std::uint64_t{1};
    }();
    return use;
}

std::uint64_t HysteresisK() {
    static const std::uint64_t k = [] {
        const char* text = std::getenv("APS5_GUEST_SPIN_K");
        if (text == nullptr || text[0] == '\0') return std::uint64_t{0};
        std::uint64_t value = 0;
        for (const char* p = text; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9') return std::uint64_t{0};
            value = value * 10 + static_cast<std::uint64_t>(*p - '0');
            if (value > 64) return std::uint64_t{0};
        }
        return value;
    }();
    return k;
}

#ifdef _WIN32
namespace {

// Ordonnanceur de jobs invite (liaison\spin-loop.txt + analyse A du 19/11) :
// - worker loop : fn 0x830EC0, tete 0x830F20 ; SEUL appelant de tryPop.
// - site d'appel tryPop : 0x830F3B = E8 E0 02 00 00 (call 0x831220), suivi de 84 C0 (test al,al).
// - tryPop B = 0x831220..0x831A65 : retour 0 = AUCUN verrou ni claim tenu (claims soldes avant
//   retour, B ne touche jamais [sched+0xE88]) -> yield apres retour 0 sur.
// - ABI System V : rdi=sched, rsi=&item, bool dans al ; pas de red zone dans la boucle.
// Mode 1 (prefere) : patch du call 5 octets vers un wrapper proche (< 2 Gio), B intact.
// Mode 2 (repli, si aucune allocation proche : run du 19/11 19:49, toutes les ancrages occupes) :
// detour absolu 14 octets sur l'entree de B (prologue 20 octets relocatables voles vers un
// trampoline), threads suspendus + rip redirige s'il est dans la fenetre volee.
constexpr std::uint64_t TryPopGuestVa = 0x831220;
constexpr std::uint64_t CallSiteGuestVa = 0x830F3B;
constexpr std::size_t StolenBytes = 20;
const unsigned char CallSiteBytes[5] = {0xE8, 0xE0, 0x02, 0x00, 0x00};
const unsigned char TryPopPrologue[StolenBytes] = {
    0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x48, 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00};

std::uint8_t* exeBase = nullptr;
std::uint64_t exeSize = 0;
std::uint8_t* ntdllBase = nullptr;
std::uint64_t ntdllSize = 0;
std::uint64_t tryPopAddr = 0;
std::uint64_t spinLow = 0, spinHigh = 0;
std::once_flag modulesOnce;

verrous::mutex installMutex;
bool detourTried = false;
std::atomic<bool> detourInstalled{false};
std::atomic<std::uint64_t>* armedFlag = nullptr;
std::atomic<std::uint64_t>* counterParks = nullptr;
std::atomic<std::uint64_t>* counterWakes = nullptr;
std::atomic<std::uint64_t>* counterSignals = nullptr;
std::atomic<std::uint64_t>* counterParked = nullptr;
std::atomic<std::uint64_t>* counterSkips = nullptr;
std::atomic<std::uint64_t>* counterBelow = nullptr; // echecs absorbes sous le seuil K
std::atomic<std::uint64_t>* counterKValue = nullptr;
HANDLE workEvent = nullptr;

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
GetThreadDescriptionFn pGetThreadDescription = nullptr;

std::uint64_t ModuleSize(HMODULE module) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const std::uint8_t*>(module) + dos->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

void EnsureModules() {
    std::call_once(modulesOnce, [] {
        exeBase = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
        exeSize = ModuleSize(reinterpret_cast<HMODULE>(exeBase));
        ntdllBase = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(L"ntdll.dll"));
        if (ntdllBase != nullptr) ntdllSize = ModuleSize(reinterpret_cast<HMODULE>(ntdllBase));
        // Plage spin de l'ordonnanceur invite : worker loop 0x830F20, A 0x830FE0, B 0x831220,
        // plus les deux autres verrous spin+usleep(1) vers 0x831B25/0x831C15.
        spinLow = reinterpret_cast<std::uint64_t>(exeBase) + 0x830F20;
        spinHigh = reinterpret_cast<std::uint64_t>(exeBase) + 0x831D00;
        if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll"); k32 != nullptr)
            pGetThreadDescription = reinterpret_cast<GetThreadDescriptionFn>(reinterpret_cast<void*>(GetProcAddress(k32, "GetThreadDescription")));
    });
}

void CurrentThreadName(char* out, std::size_t cap) {
    out[0] = '-';
    out[1] = '\0';
    if (pGetThreadDescription == nullptr) return;
    PWSTR wide = nullptr;
    if (FAILED(pGetThreadDescription(GetCurrentThread(), &wide)) || wide == nullptr) return;
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, static_cast<int>(cap), nullptr, nullptr);
    LocalFree(wide);
}

// ---- Watchpoints materiels (Dr1-Dr3 ; Dr0 appartient au ReturnBreak de libkernel) ----

struct WatchSlot {
    std::atomic<std::uint64_t> address{0};
    std::size_t bytes = 0;
    int dr = 0; // 1..3
    std::atomic<DWORD> writerTid{0};
    std::atomic<std::uint64_t> fires{0};
    std::uint64_t nSpin = 0, nGuest = 0, nParked = 0, nHle = 0, nSamples = 0;
    std::chrono::steady_clock::time_point lastSample{};
};
WatchSlot watchSlots[3];
verrous::mutex watchMutex;
std::atomic<bool> vehRegistered{false};
std::atomic<int> writerLines{0}, stateLines{0};
std::chrono::steady_clock::time_point lastRefresh{};
std::chrono::steady_clock::time_point lastStats{};

LONG CALLBACK WriterVeh(PEXCEPTION_POINTERS ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    // Dr0 (bit 0) = ReturnBreak de libkernel : priorite absolue, on ne consomme jamais ses evenements.
    if ((c->Dr6 & 1u) != 0) return EXCEPTION_CONTINUE_SEARCH;
    const auto hits = c->Dr6 & 0xEu;
    if (hits == 0) return EXCEPTION_CONTINUE_SEARCH;
    for (auto& s : watchSlots) {
        const auto addr = s.address.load(std::memory_order_acquire);
        if (addr == 0 || (hits & (1ull << s.dr)) == 0) continue;
        s.writerTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
        const auto fires = s.fires.fetch_add(1, std::memory_order_relaxed) + 1;
        if (writerLines.load(std::memory_order_relaxed) < 400) {
            writerLines.fetch_add(1, std::memory_order_relaxed);
            char name[160];
            CurrentThreadName(name, sizeof name);
            const std::uint64_t rip = c->Rip;
            const std::uint64_t value = s.bytes == 8
                ? *reinterpret_cast<volatile std::uint64_t*>(addr)
                : *reinterpret_cast<volatile std::uint32_t*>(addr);
            const bool inExe = rip >= reinterpret_cast<std::uint64_t>(exeBase) && rip < reinterpret_cast<std::uint64_t>(exeBase) + exeSize;
            std::fprintf(stderr, "[cpu-writer] addr=0x%llx tid=%lu name=%s rip=0x%llx (%s+0x%llx) val=0x%llx fires=%llu\n",
                         static_cast<unsigned long long>(addr), static_cast<unsigned long>(s.writerTid.load(std::memory_order_relaxed)), name,
                         static_cast<unsigned long long>(rip), inExe ? "exe" : "host",
                         static_cast<unsigned long long>(rip - reinterpret_cast<std::uint64_t>(exeBase)),
                         static_cast<unsigned long long>(value), static_cast<unsigned long long>(fires));
        }
        c->Dr6 &= ~0xEull;
        c->EFlags |= 0x10000u; // RF : ne pas redeclencher sur l'instruction suivante
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void RegisterVeh() {
    bool expected = false;
    if (vehRegistered.compare_exchange_strong(expected, true))
        AddVectoredExceptionHandler(1, WriterVeh);
}

// Applique les slots armes a un thread suspendu, en preservant Dr0 et ses bits Dr7 (ReturnBreak).
void ApplySlotToThread(HANDLE thread, const WatchSlot& s) {
    const auto addr = s.address.load(std::memory_order_acquire);
    if (addr == 0) return;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(thread, &ctx)) return;
    const int n = s.dr;
    std::uint64_t at = addr;
    std::uint64_t lenBits = 3; // 4 octets
    if (s.bytes == 8 && (at & 7u) == 0) lenBits = 2; // 8 octets
    else at &= ~3ull;
    const std::uint64_t mask = (1ull << (2 * n)) | (0xFull << (16 + 4 * n));
    ctx.Dr7 = (ctx.Dr7 & ~mask) | (1ull << (2 * n)) | (1ull << (16 + 4 * n)) | (lenBits << (18 + 4 * n));
    (&ctx.Dr0)[n] = at;
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    SetThreadContext(thread, &ctx);
}

void ApplyWatchToAll() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    const DWORD selfPid = GetCurrentProcessId();
    const DWORD selfTid = GetCurrentThreadId();
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != selfPid || te.th32ThreadID == selfTid) continue;
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (thread == nullptr) continue;
            if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                for (auto& s : watchSlots) ApplySlotToThread(thread, s);
                ResumeThread(thread);
            }
            CloseHandle(thread);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

void SampleWriter(WatchSlot& s) {
    const DWORD tid = s.writerTid.load(std::memory_order_relaxed);
    if (tid == 0) return;
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (thread == nullptr) return;
    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(thread, &ctx)) {
            const std::uint64_t rip = ctx.Rip;
            if (rip >= spinLow && rip < spinHigh) ++s.nSpin;
            else if (rip >= reinterpret_cast<std::uint64_t>(exeBase) && rip < reinterpret_cast<std::uint64_t>(exeBase) + exeSize) ++s.nGuest;
            else if (ntdllBase != nullptr && rip >= reinterpret_cast<std::uint64_t>(ntdllBase) && rip < reinterpret_cast<std::uint64_t>(ntdllBase) + ntdllSize) ++s.nParked;
            else ++s.nHle;
            ++s.nSamples;
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
}

// ---- Wrapper tryPop : emetteur de code x64 ----

struct Emitter {
    std::vector<std::uint8_t> code;
    std::vector<std::pair<std::size_t, int>> dataFixups; // position du disp32, offset donnees
    std::vector<std::pair<std::size_t, std::string>> labelFixups; // position du rel8, label
    std::vector<std::pair<std::size_t, std::string>> nearFixups;  // position du rel32, label
    std::map<std::string, std::size_t> labels;

    void b(std::initializer_list<std::uint8_t> bytes) { code.insert(code.end(), bytes); }
    void dataRef(std::initializer_list<std::uint8_t> prefix, int dataOffset) {
        b(prefix);
        dataFixups.emplace_back(code.size(), dataOffset);
        for (int i = 0; i < 4; ++i) code.push_back(0);
    }
    void jz(const char* label) { b({0x74}); labelFixups.emplace_back(code.size(), label); code.push_back(0); }
    void jnz(const char* label) { b({0x75}); labelFixups.emplace_back(code.size(), label); code.push_back(0); }
    void jmp(const char* label) { b({0xEB}); labelFixups.emplace_back(code.size(), label); code.push_back(0); }
    // Variantes rel32 : le bloc d'hysteresis fait depasser 127 octets aux sauts du wrapper.
    void jzNear(const char* label) { b({0x0F, 0x84}); nearFixups.emplace_back(code.size(), label); for (int i = 0; i < 4; ++i) code.push_back(0); }
    void jnzNear(const char* label) { b({0x0F, 0x85}); nearFixups.emplace_back(code.size(), label); for (int i = 0; i < 4; ++i) code.push_back(0); }
    void jbNear(const char* label) { b({0x0F, 0x82}); nearFixups.emplace_back(code.size(), label); for (int i = 0; i < 4; ++i) code.push_back(0); }
    void jmpNear(const char* label) { b({0xE9}); nearFixups.emplace_back(code.size(), label); for (int i = 0; i < 4; ++i) code.push_back(0); }
    void label(const char* name) { labels[name] = code.size(); }
};

// Donnees du hook (meme allocation que le code, disp32 rip-relatifs) :
// 0 armed(u64) 8 workEvent 16 SwitchToThread 24 WaitForSingleObjectEx 32 SetEvent
// 40 parks 48 wakes 56 signals 64 callTarget (B direct en mode 1, trampoline en mode 2)
// 72 parked (occupation courante, seul juge pour signaler) 80 skips (signaux evites)
// 88 kValue (APS5_GUEST_SPIN_K ; 0 = parcage immediat = comportement d'hier)
// 96..607 compteurs d'echecs consecutifs, 64 cases indexees par (tid >> 2) & 63 : une collision
//         entre deux workers ne peut que RETARDER un parcage, jamais l'avancer (le pire cas est
//         un pop reussi de l'un qui remet a zero le compteur de l'autre).
// 608 below (echecs absorbes par l'hysteresis, compteur de diagnostic)
constexpr int DataSize = 624;
constexpr int CountersOffset = 96;
constexpr int KValueOffset = 88;
constexpr int BelowOffset = 608;
constexpr int WaitMsOffset = 616; // timeout d'attente du park (ms), APS5_GUEST_SPIN_WAIT_MS

bool FitsRel32(std::uint64_t from, std::uint64_t to) {
    const auto delta = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from);
    return delta >= -2147483647LL && delta <= 2147483647LL;
}

// Granularite du timeout de park. Sans timeBeginPeriod, un timeout de 1 ms est arrondi au
// tick d'horloge superieur : ~15,6 ms a 64 Hz (mesure Windows 11 x64, p50). Le park ne dort
// donc pas 1 ms mais jusqu'a 15,6 ms, ce qui est du meme ordre que la frame (54 ms a 18,5 fps).
// Appel unique par process (static), desarme au dechargement. Levier : APS5_GUEST_SPIN_TICK=0.
void RaiseTimerResolution() {
    static const bool raised = [] {
        const char* off = std::getenv("APS5_GUEST_SPIN_TICK");
        if (off != nullptr && off[0] == '0') {
            std::fprintf(stderr, "[spin-yield] timeBeginPeriod(1) desactive par APS5_GUEST_SPIN_TICK=0\n");
            return false;
        }
        const bool ok = ::timeBeginPeriod(1) == TIMERR_NOERROR;
        std::fprintf(stderr, "[spin-yield] timeBeginPeriod(1) %s (tick 1 ms, granularite du park)\n",
                     ok ? "applique" : "REFUSE");
        return ok;
    }();
    (void)raised;
}

void InstallDetour() {
    std::lock_guard lock(installMutex);
    if (detourTried) return;
    detourTried = true;
    RaiseTimerResolution();
    EnsureModules();
    std::uint8_t* site = exeBase + CallSiteGuestVa;
    if (std::memcmp(site, CallSiteBytes, sizeof CallSiteBytes) != 0) {
        std::fprintf(stderr, "[spin-yield] ECHEC: site d'appel exe+0x%llx != E8 E0 02 00 00 (vu %02x %02x %02x %02x %02x)\n",
                     static_cast<unsigned long long>(CallSiteGuestVa), site[0], site[1], site[2], site[3], site[4]);
        return;
    }
    std::uint8_t* target = exeBase + TryPopGuestVa;
    if (std::memcmp(target, TryPopPrologue, StolenBytes) != 0) {
        std::fprintf(stderr, "[spin-yield] ECHEC: prologue tryPop exe+0x%llx inattendu\n", static_cast<unsigned long long>(TryPopGuestVa));
        return;
    }
    tryPopAddr = reinterpret_cast<std::uint64_t>(target);
    const std::uint64_t siteAddr = reinterpret_cast<std::uint64_t>(site);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    const auto pSwitchToThread = reinterpret_cast<void*>(GetProcAddress(k32, "SwitchToThread"));
    const auto pWaitForSingleObjectEx = reinterpret_cast<void*>(GetProcAddress(k32, "WaitForSingleObjectEx"));
    const bool useSemaphore = SpinUseSemaphore() != 0;
    const auto pSetEvent = reinterpret_cast<void*>(GetProcAddress(k32, "SetEvent"));
    const auto pSignal = useSemaphore ? reinterpret_cast<void*>(GetProcAddress(k32, "ReleaseSemaphore")) : pSetEvent;
    if (pSwitchToThread == nullptr || pWaitForSingleObjectEx == nullptr || pSetEvent == nullptr || pSignal == nullptr) {
        std::fprintf(stderr, "[spin-yield] ECHEC: imports kernel32 introuvables\n");
        return;
    }
    workEvent = useSemaphore ? CreateSemaphoreW(nullptr, 0, 0x7FFFFFFF, nullptr)
                             : CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (workEvent == nullptr) {
        std::fprintf(stderr, "[spin-yield] ECHEC: creation de l'objet de reveil\n");
        return;
    }
    std::fprintf(stderr, "[spin-yield] reveil = %s\n",
                 useSemaphore ? "semaphore (jeton conserve, pas de perte)" : "evenement auto-reset");

    Emitter e;
    e.b({0x48, 0x83, 0xEC, 0x08});             // sub rsp,8 (alignement System V : entree rsp%16==8)
    e.dataRef({0xFF, 0x15}, 64);               // call [rip+callTarget] (B direct ou trampoline)
    e.b({0x84, 0xC0});                         // test al,al
    e.jzNear("failure");
    e.label("success");
    e.b({0x0F, 0xB6, 0xC0});                   // movzx eax,al : resultat de B
    e.b({0x89, 0x04, 0x24});                   // mov [rsp],eax : sauve le retour de B (al sera ecrase par armed/SetEvent)
    e.dataRef({0x0F, 0xB6, 0x05}, 0);          // movzx eax, byte [rip+armed]
    e.b({0x84, 0xC0});
    e.jzNear("done_success");
    // Hysteresis : un pop reussi remet a zero le compteur d'echecs de CE worker (TEB.ClientId).
    e.b({0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00}); // mov rax, gs:[0x30] (TEB)
    e.b({0x48, 0x8B, 0x40, 0x48});             // mov rax,[rax+0x48] (UniqueThread)
    e.b({0x48, 0xC1, 0xE8, 0x02});             // shr rax,2
    e.b({0x25, 0x3F, 0x00, 0x00, 0x00});       // and eax,63
    e.dataRef({0x48, 0x8D, 0x15}, CountersOffset); // lea rdx,[rip+counters]
    e.b({0x48, 0xC7, 0x04, 0xC2, 0x00, 0x00, 0x00, 0x00}); // mov qword [rdx+rax*8],0
    // Correctif A : ne signaler que si des workers sont REELLEMENT parques. `parked` est tenu par
    // les workers eux-memes (inc avant l'attente, dec apres) : c'est l'occupation exacte, pas
    // l'ecart parks-wakes (les reveils par timeout 1 ms ne comptent pas dans wakes).
    e.dataRef({0x48, 0x8B, 0x05}, 72);         // mov rax,[rip+parked]
    e.b({0x48, 0x85, 0xC0});                   // test rax,rax
    e.jzNear("no_parked");
    e.dataRef({0xF0, 0x48, 0xFF, 0x05}, 56);   // lock inc [signals]
    e.b({0x48, 0x83, 0xEC, 0x20});             // sub rsp,0x20 (shadow space Win64)
    e.dataRef({0x48, 0x8B, 0x0D}, 8);          // mov rcx,[workEvent]
    if (useSemaphore) {
        e.b({0xBA, 0x01, 0x00, 0x00, 0x00});   // mov edx,1 (lReleaseCount)
        e.b({0x45, 0x33, 0xC0});               // xor r8d,r8d (lpPreviousCount = nullptr)
    }
    e.dataRef({0xFF, 0x15}, 32);               // call [pSignal] : SetEvent ou ReleaseSemaphore(h,1,null)
    e.b({0x48, 0x83, 0xC4, 0x20});
    e.jmpNear("done_success");
    e.label("no_parked");
    e.dataRef({0xF0, 0x48, 0xFF, 0x05}, 80);   // lock inc [skips] : signal evite
    e.label("done_success");
    e.b({0x8B, 0x04, 0x24});                   // mov eax,[rsp] : restaure le retour de B (pas celui de SetEvent)
    e.b({0x48, 0x83, 0xC4, 0x08});
    e.b({0xC3});
    e.label("failure");
    e.dataRef({0x0F, 0xB6, 0x05}, 0);          // movzx eax, byte [rip+armed]
    e.b({0x84, 0xC0});
    e.jzNear("done_failure");
    // Hysteresis (APS5_GUEST_SPIN_K, defaut 0) : compteur d'echecs consecutifs par worker.
    // Sous le seuil on rend 0 immediatement (spin pur, aucun SwitchToThread ni attente noyau).
    e.b({0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00}); // mov rax, gs:[0x30] (TEB)
    e.b({0x48, 0x8B, 0x40, 0x48});             // mov rax,[rax+0x48] (UniqueThread)
    e.b({0x48, 0xC1, 0xE8, 0x02});             // shr rax,2
    e.b({0x25, 0x3F, 0x00, 0x00, 0x00});       // and eax,63
    e.dataRef({0x48, 0x8D, 0x15}, CountersOffset); // lea rdx,[rip+counters]
    e.b({0x48, 0x8D, 0x14, 0xC2});             // lea rdx,[rdx+rax*8]
    e.b({0x48, 0x8B, 0x02});                   // mov rax,[rdx]
    e.b({0x48, 0xFF, 0xC0});                   // inc rax
    e.b({0x48, 0x89, 0x02});                   // mov [rdx],rax
    e.dataRef({0x48, 0x8B, 0x0D}, KValueOffset); // mov rcx,[rip+kValue]
    e.b({0x48, 0x85, 0xC9});                   // test rcx,rcx
    e.jzNear("park");                          // K=0 : parcage des le premier echec (hier)
    e.b({0x48, 0x3B, 0xC1});                   // cmp rax,rcx
    e.jbNear("belowK");                        // compteur < K : pas de parcage
    e.jmpNear("park");
    e.label("belowK");
    e.dataRef({0xF0, 0x48, 0xFF, 0x05}, BelowOffset); // lock inc [below]
    e.jmpNear("done_failure");
    e.label("park");
    e.dataRef({0xF0, 0x48, 0xFF, 0x05}, 40);   // lock inc [parks]
    e.b({0x48, 0x83, 0xEC, 0x20});
    e.dataRef({0xFF, 0x15}, 16);               // call [SwitchToThread]
    e.b({0x48, 0x83, 0xC4, 0x20});
    e.dataRef({0xF0, 0x48, 0xFF, 0x05}, 72);   // lock inc [parked] : occupation reelle avant l'attente
    e.b({0x48, 0x83, 0xEC, 0x20});
    e.dataRef({0x48, 0x8B, 0x0D}, 8);          // mov rcx,[workEvent]
    e.dataRef({0x8B, 0x15}, WaitMsOffset);    // mov edx,[rip+waitMs] (APS5_GUEST_SPIN_WAIT_MS)
    e.b({0x45, 0x33, 0xC0});                   // xor r8d,r8d (non alertable)
    e.dataRef({0xFF, 0x15}, 24);               // call [WaitForSingleObjectEx]
    e.b({0x48, 0x83, 0xC4, 0x20});
    e.dataRef({0xF0, 0x48, 0xFF, 0x0D}, 72);   // lock dec [parked] : occupation reelle apres l'attente
    e.b({0x85, 0xC0});                         // test eax,eax (WAIT_OBJECT_0 == 0)
    e.jnzNear("done_failure");
    e.dataRef({0xF0, 0x48, 0xFF, 0x05}, 48);   // lock inc [wakes]
    e.label("done_failure");
    e.b({0x33, 0xC0});                         // xor eax,eax
    e.b({0x48, 0x83, 0xC4, 0x08});
    e.b({0xC3});

    const std::size_t codeSize = e.code.size();
    const std::size_t dataOffset = (codeSize + 7) & ~static_cast<std::size_t>(7);
    const std::size_t tramOffset = dataOffset + DataSize;
    const std::size_t total = tramOffset + StolenBytes + 14;
    // Allocation : mode 1 exige < 2 Gio du site (call rel32). Ancrages, puis scan VirtualQuery
    // des trous MEM_FREE ; sinon mode 2 (detour absolu sur B, allocation ou l'on veut).
    const std::uint64_t hints[] = {
        (reinterpret_cast<std::uint64_t>(exeBase) + exeSize + 0xFFFF) & ~0xFFFFull,
        0x10000000ull, 0x20000000ull, 0x40000000ull, 0x60000000ull,
        0x100000ull, 0x200000ull, 0x300000ull};
    std::uint8_t* base = nullptr;
    bool nearSite = false;
    for (std::uint64_t hint : hints) {
        auto* p = reinterpret_cast<std::uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(hint), total, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (p == nullptr) continue;
        if (FitsRel32(siteAddr + 5, reinterpret_cast<std::uint64_t>(p))) { base = p; nearSite = true; break; }
        VirtualFree(p, 0, MEM_RELEASE);
    }
    if (base == nullptr) {
        const std::uint64_t lo = siteAddr > 0x7FF00000ull ? siteAddr - 0x7FF00000ull : 0x10000ull;
        const std::uint64_t hi = siteAddr + 0x7FF00000ull;
        MEMORY_BASIC_INFORMATION mbi{};
        for (std::uint64_t a = lo; a < hi;) {
            if (VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi) == 0) break;
            const auto regionEnd = reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
            if (mbi.State == MEM_FREE && mbi.RegionSize >= 0x10000) {
                auto* p = reinterpret_cast<std::uint8_t*>(VirtualAlloc(mbi.BaseAddress, total, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
                if (p != nullptr) {
                    if (FitsRel32(siteAddr + 5, reinterpret_cast<std::uint64_t>(p))) { base = p; nearSite = true; break; }
                    VirtualFree(p, 0, MEM_RELEASE);
                }
            }
            if (regionEnd <= a) break;
            a = regionEnd;
        }
    }
    if (base == nullptr) {
        base = reinterpret_cast<std::uint8_t*>(VirtualAlloc(nullptr, total, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        nearSite = false;
    }
    if (base == nullptr) {
        std::fprintf(stderr, "[spin-yield] ECHEC: VirtualAlloc (modes 1 et 2)\n");
        return;
    }
    const std::uint64_t hookAddr = reinterpret_cast<std::uint64_t>(base);
    const std::uint64_t dataAddr = hookAddr + dataOffset;
    const std::uint64_t tramAddr = hookAddr + tramOffset;
    std::memcpy(base, e.code.data(), codeSize);
    for (const auto& [pos, off] : e.dataFixups) {
        const auto disp = static_cast<std::int32_t>(dataAddr + off - (hookAddr + pos + 4));
        std::memcpy(base + pos, &disp, 4);
    }
    for (const auto& [pos, label] : e.labelFixups) {
        const auto targetPos = e.labels.at(label);
        const auto rel = static_cast<std::int64_t>(targetPos) - static_cast<std::int64_t>(pos + 1);
        if (rel < -128 || rel > 127) {
            std::fprintf(stderr, "[spin-yield] ECHEC: saut rel8 hors portee (%lld)\n", static_cast<long long>(rel));
            return;
        }
        base[pos] = static_cast<std::uint8_t>(rel);
    }
    for (const auto& [pos, label] : e.nearFixups) {
        const auto targetPos = e.labels.at(label);
        const auto rel = static_cast<std::int32_t>(static_cast<std::int64_t>(targetPos) - static_cast<std::int64_t>(pos + 4));
        std::memcpy(base + pos, &rel, 4);
    }
    // Trampoline (mode 2) : 20 octets voles + jmp absolu vers B+20. Construit dans les deux modes.
    std::memcpy(base + tramOffset, target, StolenBytes);
    base[tramOffset + StolenBytes] = 0xFF;
    base[tramOffset + StolenBytes + 1] = 0x25;
    std::memset(base + tramOffset + StolenBytes + 2, 0, 4);
    const std::uint64_t resumeAddr = tryPopAddr + StolenBytes;
    std::memcpy(base + tramOffset + StolenBytes + 6, &resumeAddr, 8);
    // Donnees.
    auto* data = reinterpret_cast<std::uint64_t*>(base + dataOffset);
    data[0] = 0; // armed
    data[1] = reinterpret_cast<std::uint64_t>(workEvent);
    data[2] = reinterpret_cast<std::uint64_t>(pSwitchToThread);
    data[3] = reinterpret_cast<std::uint64_t>(pWaitForSingleObjectEx);
    data[4] = reinterpret_cast<std::uint64_t>(pSignal);
    data[5] = 0; // parks
    data[6] = 0; // wakes
    data[7] = 0; // signals
    data[8] = nearSite ? tryPopAddr : tramAddr; // callTarget
    data[9] = 0;  // parked
    data[10] = 0; // skips
    data[11] = HysteresisK(); // kValue (0 = pas d'hysteresis)
    data[77] = SpinWaitMs();  // waitMs : timeout du park (defaut 1)
    data[76] = 0;            // below (echecs absorbes sous le seuil)
    armedFlag = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + 0);
    counterParks = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + 40);
    counterWakes = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + 48);
    counterSignals = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + 56);
    counterParked = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + 72);
    counterSkips = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + 80);
    counterKValue = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + KValueOffset);
    counterBelow = reinterpret_cast<std::atomic<std::uint64_t>*>(base + dataOffset + BelowOffset);

    // Suspendre tous les threads le temps du patch, puis reprendre. Mode 2 : un fil dont rip est
    // dans la fenetre volee [B, B+20) est redirige vers trampoline+(rip-B) (memes octets, meme pile).
    std::vector<HANDLE> held;
    held.reserve(512); // evite une realloc (HeapAlloc) pendant la suspension : un fil suspendu peut tenir le verrou du tas -> deadlock
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "[spin-yield] ECHEC: snapshot threads\n");
        return;
    }
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    const DWORD selfPid = GetCurrentProcessId();
    const DWORD selfTid = GetCurrentThreadId();
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != selfPid || te.th32ThreadID == selfTid) continue;
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (thread == nullptr) continue;
            if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                CloseHandle(thread);
                continue;
            }
            if (!nearSite) {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(thread, &ctx) && ctx.Rip >= tryPopAddr && ctx.Rip < tryPopAddr + StolenBytes) {
                    ctx.Rip = tramAddr + (ctx.Rip - tryPopAddr);
                    ctx.ContextFlags = CONTEXT_CONTROL;
                    SetThreadContext(thread, &ctx);
                }
            }
            held.push_back(thread);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    DWORD oldProtect = 0;
    if (nearSite) {
        const auto patchDisp = static_cast<std::int64_t>(hookAddr) - static_cast<std::int64_t>(siteAddr + 5);
        if (patchDisp < -2147483647LL || patchDisp > 2147483647LL) {
            for (HANDLE thread : held) { ResumeThread(thread); CloseHandle(thread); }
            std::fprintf(stderr, "[spin-yield] ECHEC: patch rel32 hors portee\n");
            return;
        }
        unsigned char patch[5] = {0xE8, 0x00, 0x00, 0x00, 0x00};
        const auto patchDisp32 = static_cast<std::int32_t>(patchDisp);
        std::memcpy(patch + 1, &patchDisp32, 4);
        VirtualProtect(site, sizeof patch, PAGE_EXECUTE_READWRITE, &oldProtect);
        std::memcpy(site, patch, sizeof patch);
        VirtualProtect(site, sizeof patch, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), site, sizeof patch);
    } else {
        unsigned char detour[14] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
        std::memcpy(detour + 6, &hookAddr, 8);
        VirtualProtect(target, StolenBytes, PAGE_EXECUTE_READWRITE, &oldProtect);
        std::memcpy(target, detour, sizeof detour);
        VirtualProtect(target, StolenBytes, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), target, StolenBytes);
    }
    for (HANDLE thread : held) {
        ResumeThread(thread);
        CloseHandle(thread);
    }
    armedFlag->store(1, std::memory_order_release);
    detourInstalled.store(true, std::memory_order_release);
    std::fprintf(stderr, "[spin-yield] %s: site=exe+0x%llx tryPop=exe+0x%llx wrapper=0x%llx tram=0x%llx threads repris=%zu\n",
                 nearSite ? "call-site patche (mode 1)" : "detour B installe (mode 2)",
                 static_cast<unsigned long long>(CallSiteGuestVa), static_cast<unsigned long long>(TryPopGuestVa),
                 static_cast<unsigned long long>(hookAddr), static_cast<unsigned long long>(tramAddr), held.size());
}

// --- budget de spin invite : exe+0x83105C -----------------------------------
// La boucle du worker (0x830FE0) calcule son budget de scrutation en ticks TSC :
//   83105C  add rcx,rcx            ; budget = 2 x le global de seuil (RVA 0x2FC2EB8)
//   83105F  mov [rbp-0x60],rcx     ; budget de spin
// puis 8310DB  cmp rax,[rbp-0x60] / jbe -> re-spin.
// Mesure du 21/11 : 73,5 % des echantillons du thread chaud tiennent en 4 instructions, dont
// 55,5 % sur un seul RDTSC (call exe+0x826D10) ; ~205 parks/frame et ~1,6 M d'iterations par
// frame pour 1,2 ms de travail GPU reel. APS5_SPIN_BUDGET=half|zero reduit cette fenetre.
// Le patch est REFUSE si les octets d'origine ne sont pas exactement 48 01 C9.
constexpr std::uint64_t SpinBudgetSite = 0x83105C;
const std::uint8_t SpinBudgetBytes[3] = {0x48, 0x01, 0xC9};

void InstallSpinBudget() {
    static std::atomic<bool> tried{false};
    if (tried.exchange(true, std::memory_order_acq_rel)) return;
    const char* value = std::getenv("APS5_SPIN_BUDGET");
    if (value == nullptr || value[0] == '\0' || (value[0] == '0' && value[1] == '\0')) return;
    EnsureModules();
    if (exeBase == nullptr) return;
    std::uint8_t* site = exeBase + SpinBudgetSite;
    if (std::memcmp(site, SpinBudgetBytes, sizeof SpinBudgetBytes) != 0) {
        std::fprintf(stderr, "[spin-yield] ECHEC: budget de spin exe+0x%llx != 48 01 C9 (vu %02x %02x %02x)\n",
                     static_cast<unsigned long long>(SpinBudgetSite), site[0], site[1], site[2]);
        return;
    }
    std::uint8_t patch[3] = {0, 0, 0};
    const char* what = nullptr;
    if (std::strcmp(value, "half") == 0) {
        patch[0] = 0x48; patch[1] = 0xD1; patch[2] = 0xE9;   // shr rcx,1 : budget/4
        what = "half (budget /4)";
    } else if (std::strcmp(value, "zero") == 0) {
        patch[0] = 0x31; patch[1] = 0xC9; patch[2] = 0x90;   // xor ecx,ecx ; nop
        what = "zero (park immediat)";
    } else {
        std::fprintf(stderr, "[spin-yield] APS5_SPIN_BUDGET='%s' inconnu (half|zero|0)\n", value);
        return;
    }
    DWORD oldProtect = 0;
    if (VirtualProtect(site, sizeof patch, PAGE_EXECUTE_READWRITE, &oldProtect) == 0) {
        std::fprintf(stderr, "[spin-yield] ECHEC: VirtualProtect sur le budget de spin (err=%lu)\n", GetLastError());
        return;
    }
    std::memcpy(site, patch, sizeof patch);
    VirtualProtect(site, sizeof patch, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof patch);
    std::fprintf(stderr, "[spin-yield] budget de spin: %s applique a exe+0x%llx (%02x %02x %02x)\n",
                 what, static_cast<unsigned long long>(SpinBudgetSite), patch[0], patch[1], patch[2]);
}

} // namespace

void OnWaitBlocked(std::uint64_t address, std::size_t bytes, double blockedMs) {
    const bool yield = Enabled();
    const bool watch = WatchEnabled();
    if (!yield && !watch) return;
    if (blockedMs < 100.0) return;
    EnsureModules();
    if (yield) InstallDetour();
    if (watch) {
        RegisterVeh();
        std::lock_guard lock(watchMutex);
        WatchSlot* slot = nullptr;
        for (auto& s : watchSlots) {
            if (s.address.load(std::memory_order_acquire) == address) { slot = &s; break; }
        }
        if (slot == nullptr) {
            for (auto& s : watchSlots) {
                if (s.address.load(std::memory_order_acquire) == 0) { slot = &s; break; }
            }
        }
        if (slot != nullptr && slot->address.load(std::memory_order_acquire) == 0) {
            slot->bytes = bytes;
            slot->dr = static_cast<int>(slot - watchSlots) + 1;
            slot->address.store(address, std::memory_order_release);
            ApplyWatchToAll();
            std::fprintf(stderr, "[cpu-writer] watch arme addr=0x%llx dr%d bytes=%llu\n",
                         static_cast<unsigned long long>(address), slot->dr, static_cast<unsigned long long>(bytes));
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - lastRefresh > std::chrono::seconds(5)) {
            lastRefresh = now;
            ApplyWatchToAll();
        }
        if (slot != nullptr && slot->writerTid.load(std::memory_order_relaxed) != 0 &&
            now - slot->lastSample > std::chrono::milliseconds(10)) {
            slot->lastSample = now;
            SampleWriter(*slot);
        }
    }
    if (yield && detourInstalled.load(std::memory_order_relaxed)) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastStats > std::chrono::seconds(10)) {
            lastStats = now;
            std::fprintf(stderr, "[spin-yield] armed=%llu parks=%llu wakes=%llu signals=%llu skips=%llu parked=%llu\n",
                         static_cast<unsigned long long>(armedFlag->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterParks->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterWakes->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterSignals->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterSkips->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterParked->load(std::memory_order_relaxed)));
        }
    }
}

void OnWaitExit(std::uint64_t address, double ms) {
    if (!WatchEnabled()) return;
    if (ms < 50.0) return;
    std::lock_guard lock(watchMutex);
    for (auto& s : watchSlots) {
        if (s.address.load(std::memory_order_acquire) != address || s.nSamples == 0) continue;
        if (stateLines.load(std::memory_order_relaxed) < 300) {
            stateLines.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "[cpu-writer-state] addr=0x%llx tid=%lu attente=%.1fms n=%llu spin=%llu guest=%llu parked=%llu hle=%llu fires=%llu\n",
                         static_cast<unsigned long long>(address), static_cast<unsigned long>(s.writerTid.load(std::memory_order_relaxed)), ms,
                         static_cast<unsigned long long>(s.nSamples), static_cast<unsigned long long>(s.nSpin),
                         static_cast<unsigned long long>(s.nGuest), static_cast<unsigned long long>(s.nParked),
                         static_cast<unsigned long long>(s.nHle), static_cast<unsigned long long>(s.fires.load(std::memory_order_relaxed)));
        }
        s.nSpin = s.nGuest = s.nParked = s.nHle = s.nSamples = 0;
        break;
    }
}


// --- ArchMod : armement sur les flips -------------------------------------------------
// En mode arch, libSceAgcDriver ne compile que ArchShim : WaitMemory n'existe pas, donc plus
// d'attente file 0 pour armer. On arme sur le compteur de flips GPU (60 = boot passe), et
// l'installation se fait sur un fil dedie pour ne pas suspendre les threads du fil de flip.
extern "C" {
std::atomic<std::uint64_t> g_archpc_flips{0};
}

void OnFlip() {
    if (!Enabled()) return;
    static std::atomic<std::uint64_t> flips{0};
    static std::atomic<bool> installerStarted{false};
    const auto n = flips.fetch_add(1, std::memory_order_relaxed) + 1;
    g_archpc_flips.store(n, std::memory_order_relaxed);
    if (detourInstalled.load(std::memory_order_relaxed)) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastStats > std::chrono::seconds(10)) {
            lastStats = now;
            std::fprintf(stderr, "[spin-yield] flips=%llu armed=%llu k=%llu parks=%llu below=%llu wakes=%llu signals=%llu skips=%llu parked=%llu pipelines=%llu\n",
                         static_cast<unsigned long long>(n),
                         static_cast<unsigned long long>(armedFlag->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterKValue->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterParks->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterBelow->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterWakes->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterSignals->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterSkips->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(counterParked->load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(Aps5PerfPipelines().load(std::memory_order_relaxed)));
        }
        return;
    }
    if (n < 60) return;
    InstallSpinBudget();                                 // ne depend pas du detour de tryPop
    if (installerStarted.exchange(true, std::memory_order_acq_rel)) return;
    std::thread([] {
        Arch::NameCurrentThread("spin-yield-install");
        EnsureModules();
        InstallDetour();
    }).detach();
}

#else // !_WIN32

void OnWaitBlocked(std::uint64_t, std::size_t, double) {}
void OnWaitExit(std::uint64_t, double) {}
void OnFlip() {}

#endif

} // namespace ArchShim::SpinYield