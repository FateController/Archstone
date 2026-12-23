// ThreadDump.cpp - photo de TOUS les fils du processus au moment d'un gel (Claude, 05/12).
//
// But : le gel des 23 min (05/12 19h, partie de Fate) montre emis - execute = 1220 fige, cp: WaitForExecution, sans
// DEVICE_LOST. Les compteurs [exec-gel] disent QUE ca bloque, pas OU. Ici, au premier [exec-gel], chaque fil est
// suspendu un par un, juste le temps de copier son contexte (RIP, RSP) et 64 Kio de sa pile dans un tampon prealloue,
// puis aussitot relache. Aucune allocation, aucun printf, aucun verrou pendant qu'un fil est suspendu (il pourrait
// tenir le tas ou le verrou du CRT). L'analyse se fait apres : les mots de pile qui tombent dans une section
// executable d'un module charge (ou de l'exe : code du jeu .elf0) sont des adresses de retour probables, imprimees en
// module+offset. Assez pour nommer la fonction qui attend (WaitForSingleObject, SleepConditionVariable...) et qui
// l'appelle dans notre moteur ou dans le jeu.
//
// Ligne : [thread-dump] <raison> puis, par fil : [thread-dump] fil <tid> "<nom>" rip=<module+off> pile: ...
// Une seule photo par processus (la premiere raison gagne). Cout nul tant qu'aucun gel n'est detecte.

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>

namespace {

struct ExecRange {
    uintptr_t begin;
    uintptr_t end;
    char      name[40];
};

constexpr int    kMaxRanges     = 512;
constexpr int    kMaxThreads    = 256;
constexpr size_t kStackWords    = 8192;   // 64 Kio
constexpr int    kMaxPrinted    = 28;

ExecRange        g_ranges[kMaxRanges];
int              g_rangeCount = 0;
uint64_t         g_stack[kStackWords];
std::atomic<int> g_done {0};

void CollectRanges() {
    g_rangeCount = 0;
    HMODULE mods[1024];
    DWORD   needed = 0;
    if (::EnumProcessModules(::GetCurrentProcess(), mods, sizeof(mods), &needed) == 0) { return; }
    const DWORD count = needed / sizeof(HMODULE);
    for (DWORD m = 0; m < count && g_rangeCount < kMaxRanges; m++) {
        auto* base = reinterpret_cast<unsigned char*>(mods[m]);
        auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) { continue; }
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) { continue; }
        char path[MAX_PATH] = {};
        ::GetModuleFileNameA(mods[m], path, MAX_PATH);
        const char* leaf = std::strrchr(path, '\\');
        leaf             = leaf != nullptr ? leaf + 1 : path;
        auto* sec        = IMAGE_FIRST_SECTION(nt);
        for (unsigned s = 0; s < nt->FileHeader.NumberOfSections && g_rangeCount < kMaxRanges; s++) {
            if ((sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) { continue; }
            ExecRange& r = g_ranges[g_rangeCount++];
            r.begin      = reinterpret_cast<uintptr_t>(base + sec[s].VirtualAddress);
            r.end        = reinterpret_cast<uintptr_t>(base + sec[s].VirtualAddress + sec[s].Misc.VirtualSize);
            std::snprintf(r.name, sizeof(r.name), "%s", leaf);   // offsets imprimes relatifs au module (ModuleBase)
        }
    }
}

const ExecRange* Find(uintptr_t a) {
    for (int i = 0; i < g_rangeCount; i++) {
        if (a >= g_ranges[i].begin && a < g_ranges[i].end) { return &g_ranges[i]; }
    }
    return nullptr;
}

uintptr_t ModuleBase(uintptr_t a) {
    HMODULE h = nullptr;
    if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(a), &h) == 0) {
        return 0;
    }
    return reinterpret_cast<uintptr_t>(h);
}

void Describe(uintptr_t a, char* out, size_t size) {
    const ExecRange* r = Find(a);
    if (r == nullptr) {
        std::snprintf(out, size, "%llx", static_cast<unsigned long long>(a));
        return;
    }
    std::snprintf(out, size, "%s+0x%llx", r->name, static_cast<unsigned long long>(a - ModuleBase(a)));
}

void DescribeReal(uintptr_t a, char* out, size_t size) {
    if (a == 0) { std::snprintf(out, size, "0"); return; }
    if (Find(a) != nullptr) { Describe(a, out, size); return; }
    MEMORY_BASIC_INFORMATION mi {};
    if (::VirtualQuery(reinterpret_cast<LPCVOID>(a), &mi, sizeof(mi)) != 0 && mi.AllocationBase != nullptr) {
        std::snprintf(out, size, "alloc=%llx+0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mi.AllocationBase)),
                      static_cast<unsigned long long>(a - reinterpret_cast<uintptr_t>(mi.AllocationBase)));
        return;
    }
    std::snprintf(out, size, "%llx", static_cast<unsigned long long>(a));
}

void ThreadName(char* out, size_t size) {
    out[0] = 0;
    PWSTR w = nullptr;
    if (FAILED(::GetThreadDescription(::GetCurrentThread(), &w)) || w == nullptr) { return; }
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out, static_cast<int>(size), nullptr, nullptr);
    ::LocalFree(w);
}

struct RipCount {
    uint64_t rip;
    uint32_t count;
};
RipCount   g_rips[128];
uint64_t   g_ripNotes = 0;
std::mutex g_rip_lock;

void NoteRip(uint64_t rip) {
    std::lock_guard<std::mutex> l(g_rip_lock);
    g_ripNotes++;
    for (auto& r : g_rips) {
        if (r.count != 0 && r.rip == rip) { r.count++; return; }
    }
    for (auto& r : g_rips) {
        if (r.count == 0) { r.rip = rip; r.count = 1; return; }
    }
    if ((g_ripNotes % 500) != 0) { return; }
    // top 10 des RIP reels
    for (int k = 0; k < 10; k++) {
        RipCount* best = nullptr;
        for (auto& r : g_rips) {
            if (r.count != 0 && (best == nullptr || r.count > best->count)) { best = &r; }
        }
        if (best == nullptr) { break; }
        char d[96];
        DescribeReal(static_cast<uintptr_t>(best->rip), d, sizeof(d));
        std::fprintf(stderr, "[rip-reel-top] %5ux %s\n", best->count, d);
        best->count = 0;
    }
    std::fflush(stderr);
}

} // namespace

// [gel-diag] pas de __declspec(dllexport) : il reduisait la table d exports du PRX a ce seul
// symbole (10 951 -> 1). Externe, il est exporte comme les autres par la table automatique.
extern "C" void Aps5DumpAllThreads(const char* why) {
    if (g_done.exchange(1) != 0) { return; }
    CollectRanges();
    DWORD tids[kMaxThreads];
    int   threads = 0;
    HANDLE snap   = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { return; }
    THREADENTRY32 te;
    te.dwSize = sizeof(te);
    const DWORD pid = ::GetCurrentProcessId(), self = ::GetCurrentThreadId();
    if (::Thread32First(snap, &te) != 0) {
        do {
            if (te.th32OwnerProcessID == pid && te.th32ThreadID != self && threads < kMaxThreads) { tids[threads++] = te.th32ThreadID; }
        } while (::Thread32Next(snap, &te) != 0);
    }
    ::CloseHandle(snap);
    std::fprintf(stderr, "[thread-dump] %s : %d fils\n", why != nullptr ? why : "?", threads);
    for (int t = 0; t < threads; t++) {
        HANDLE h = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, tids[t]);
        if (h == nullptr) { continue; }
        CONTEXT ctx;
        std::memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        size_t words     = 0;
        bool   ok        = false;
        if (::SuspendThread(h) != static_cast<DWORD>(-1)) {
            if (::GetThreadContext(h, &ctx) != 0) {
                // copie brute de la pile (borne a la region valide), rien d'autre pendant la suspension
                MEMORY_BASIC_INFORMATION mbi;
                if (::VirtualQuery(reinterpret_cast<void*>(ctx.Rsp), &mbi, sizeof(mbi)) != 0) {
                    const auto top   = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                    const auto avail = (top - ctx.Rsp) / 8;
                    words            = avail < kStackWords ? avail : kStackWords;
                    std::memcpy(g_stack, reinterpret_cast<const void*>(ctx.Rsp), words * 8);
                }
                ok = true;
            }
            ::ResumeThread(h);
        }
        wchar_t* wname = nullptr;
        char     name[64] = "-";
        using GetDesc = HRESULT(WINAPI*)(HANDLE, PWSTR*);
        static auto getDesc = reinterpret_cast<GetDesc>(reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
        if (getDesc != nullptr && SUCCEEDED(getDesc(h, &wname)) && wname != nullptr) {
            std::snprintf(name, sizeof(name), "%ls", wname);
            ::LocalFree(wname);
        }
        ::CloseHandle(h);
        if (!ok) { continue; }
        char line[4096];
        char item[96];
        Describe(ctx.Rip, item, sizeof(item));
        int n = std::snprintf(line, sizeof(line), "[thread-dump] fil %lu \"%s\" rip=%s pile:", tids[t], name, item);
        int printed = 0;
        for (size_t w = 0; w < words && printed < kMaxPrinted && n < static_cast<int>(sizeof(line)) - 100; w++) {
            if (Find(static_cast<uintptr_t>(g_stack[w])) == nullptr) { continue; }
            Describe(static_cast<uintptr_t>(g_stack[w]), item, sizeof(item));
            n += std::snprintf(line + n, sizeof(line) - n, " %s", item);
            printed++;
        }
        std::fprintf(stderr, "%s\n", line);
    }
    std::fflush(stderr);
}

// ---------------------------------------------------------------------------------------------
// [faute-pile] levier 44 (wait-site) : d'ou viennent les fautes de LECTURE du fil GPU qui forcent un
// telechargement synchrone (site d'attente 26, ~170 x 7 ms / 10 s au Nexus, mesure de Fate 05/12 23h05) ?
// Chaque faute capture sa pile (RtlCaptureStackBackTrace traverse le cadre d'exception) ; les piles
// identiques sont comptees et les 4 plus frequentes imprimees toutes les 10 s. Inerte a 0.
// ---------------------------------------------------------------------------------------------
#include <mutex>
extern "C" int Aps5TuneGet(int slot);
extern "C" uint64_t Aps5GetFaultRip();   // [faute-pile] bufferCache.cpp (t_fault_rip, ContextRecord->Rip)

namespace {
struct FaultStack {
    uint64_t hash;
    uint32_t count;
    uint16_t depth;
    void*    frames[24];
    uint64_t vaddr;          // [faute-pile v2] derniere adresse de donnee fautive
    uint64_t real_rip;       // [faute-pile] RIP reel de l instruction fautive (ContextRecord->Rip)
    DWORD    tid;            // [faute-pile] fil fautif
    char     tname[48];      // [faute-pile] nom du fil (GetThreadDescription)
    uint64_t scan[12];       // mots de pile pointant dans du code, au-dessus du cadre d exception
    uint8_t  scanCount;
};
FaultStack       g_fs[64];
std::mutex       g_fs_lock;
ULONGLONG        g_fs_next = 0;
bool             g_fs_ranges = false;
} // namespace

extern "C" void Aps5ReadFaultStackNote(uint64_t fault_vaddr) {
    static const bool on = Aps5TuneGet(44) != 0;
    if (!on) { return; }
    void*        frames[24];
    const USHORT depth = ::RtlCaptureStackBackTrace(0, 24, frames, nullptr);
    uint64_t     h     = 1469598103934665603ull;
    for (USHORT i = 0; i < depth; i++) { h = (h ^ reinterpret_cast<uintptr_t>(frames[i])) * 1099511628211ull; }
    std::lock_guard<std::mutex> lock(g_fs_lock);
    FaultStack* slot = nullptr;
    for (auto& s : g_fs) {
        if (s.count != 0 && s.hash == h) { slot = &s; break; }
    }
    if (slot == nullptr) {
        for (auto& s : g_fs) {
            if (s.count == 0) { slot = &s; break; }
        }
        if (slot != nullptr) {
            slot->hash  = h;
            slot->depth = depth;
            std::memcpy(slot->frames, frames, sizeof(void*) * depth);
        }
    }
    if (slot != nullptr) {
        slot->count++;
        slot->vaddr    = fault_vaddr;
        slot->real_rip = Aps5GetFaultRip();
        slot->tid      = ::GetCurrentThreadId();
        ThreadName(slot->tname, sizeof(slot->tname));
        NoteRip(slot->real_rip);
        // [faute-pile v2] la pile du code invite ne se deroule pas (pas d unwind) : on parcourt 48 Kio
        // au-dessus du cadre courant et on garde les 12 premiers mots qui tombent dans un module (hors
        // ceux deja dans la pile capturee) -> qui, chez nous, a appele ce code invite.
        if (!g_fs_ranges) { CollectRanges(); g_fs_ranges = true; }
        volatile uint64_t marker = 0;
        const auto* sp = reinterpret_cast<const uint64_t*>(const_cast<uint64_t*>(&marker));
        NT_TIB* tib = reinterpret_cast<NT_TIB*>(::NtCurrentTeb());
        const auto* top = reinterpret_cast<const uint64_t*>(tib->StackBase);
        slot->scanCount = 0;
        for (const uint64_t* w = sp; w < top && w < sp + 6144 && slot->scanCount < 12; w++) {
            const uintptr_t v = static_cast<uintptr_t>(*w);
            if (Find(v) == nullptr) { continue; }
            bool known = false;
            for (USHORT i = 0; i < depth; i++) { if (reinterpret_cast<uintptr_t>(frames[i]) == v) { known = true; break; } }
            if (!known) { slot->scan[slot->scanCount++] = v; }
        }
    }
    const ULONGLONG now = ::GetTickCount64();
    if (g_fs_next == 0) { g_fs_next = now + 10000; return; }
    if (now < g_fs_next) { return; }
    g_fs_next = now + 10000;
    if (!g_fs_ranges) { CollectRanges(); g_fs_ranges = true; }
    for (int k = 0; k < 4; k++) {
        FaultStack* best = nullptr;
        for (auto& s : g_fs) {
            if (s.count != 0 && (best == nullptr || s.count > best->count)) { best = &s; }
        }
        if (best == nullptr) { break; }
        char line[2048];
        int  n = std::snprintf(line, sizeof(line), "[faute-pile] %ux :", best->count);
        for (uint16_t i = 0; i < best->depth && n > 0 && n < static_cast<int>(sizeof(line)) - 80; i++) {
            char d[96];
            Describe(reinterpret_cast<uintptr_t>(best->frames[i]), d, sizeof(d));
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), " %s", d);
        }
        std::fprintf(stderr, "%s\n", line);
        // [rb-attrib] (Claude 06/12) rip = frames[0], l appelant immediat de la capture ; l ancien
        // cadre (frames[depth-1], entree de fil) garde son sens sous ret= ; r1 = frames[1] tranche au run.
        const uintptr_t rip = best->depth > 0 ? reinterpret_cast<uintptr_t>(best->frames[0]) : 0;
        const uintptr_t ret = best->depth > 0 ? reinterpret_cast<uintptr_t>(best->frames[best->depth - 1]) : 0;
        const uintptr_t r1  = best->depth > 1 ? reinterpret_cast<uintptr_t>(best->frames[1]) : 0;
        MEMORY_BASIC_INFORMATION mi{}, md{}, mm{};
        ::VirtualQuery(reinterpret_cast<LPCVOID>(rip), &mi, sizeof(mi));
        ::VirtualQuery(reinterpret_cast<LPCVOID>(best->vaddr), &md, sizeof(md));
        ::VirtualQuery(reinterpret_cast<LPCVOID>(ret), &mm, sizeof(mm));
        n = std::snprintf(line, sizeof(line), "[faute-pile]   rip=%llx r1=%llx ret=%llx ret_alloc=%llx+0x%llx octets=",
                          static_cast<unsigned long long>(rip), static_cast<unsigned long long>(r1),
                          static_cast<unsigned long long>(ret),
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mm.AllocationBase)),
                          static_cast<unsigned long long>(ret - reinterpret_cast<uintptr_t>(mm.AllocationBase)));
        for (int b = -8; b < 16 && n > 0 && n < static_cast<int>(sizeof(line)) - 8; b++) {
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), "%02x", reinterpret_cast<const uint8_t*>(rip)[b]);
            if (b == -1) { n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), "|"); }
        }
        // [rb-attrib] region = base de REGION (md.BaseAddress) : alloc(=AllocationBase) + taille(=RegionSize)
        // ne se composent pas et faisaient lire faux dans 100 % des blocs.
        n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n),
                           " donnee=%llx region=%llx taille=%llx res=%llx pile:",
                           static_cast<unsigned long long>(best->vaddr),
                           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(md.BaseAddress)),
                           static_cast<unsigned long long>(md.RegionSize),
                           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(md.AllocationBase)));
        for (uint8_t i = 0; i < best->scanCount && n > 0 && n < static_cast<int>(sizeof(line)) - 80; i++) {
            char d[96];
            Describe(static_cast<uintptr_t>(best->scan[i]), d, sizeof(d));
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), " %s", d);
        }
        std::fprintf(stderr, "%s\n", line);
        char dr[96], dr2[96];
        DescribeReal(static_cast<uintptr_t>(best->real_rip), dr, sizeof(dr));
        DescribeReal(static_cast<uintptr_t>(best->real_rip + 16), dr2, sizeof(dr2));
        char tb[48];
        std::snprintf(tb, sizeof(tb), "%s", best->tname[0] != 0 ? best->tname : "(sans nom)");
        n = std::snprintf(line, sizeof(line), "[faute-pile]   rip_reel=%s tid=%lu fil=\"%s\" fin16=%s code=",
                          dr, static_cast<unsigned long>(best->tid), tb, dr2);
        for (int b = 0; b < 16 && n > 0 && n < static_cast<int>(sizeof(line)) - 8; b++) {
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), "%02x",
                               reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(best->real_rip))[b]);
        }
        std::fprintf(stderr, "%s\n", line);
        best->count = 0;   // imprimee : on repart a zero pour la fenetre suivante
    }
    for (auto& s : g_fs) { s.count = 0; }
    std::fflush(stderr);
}
