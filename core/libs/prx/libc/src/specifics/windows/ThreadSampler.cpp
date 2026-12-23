// Echantillonneur de piles v2 — ne compte QUE les fils qui ont reellement consomme du CPU.
//
// v1 mesurait du temps d'attente : 94,7 % des echantillons tombaient dans ntdll, sur l'instruction
// `syscall` des thunks d'attente (NtWaitForSingleObject, NtDelayExecution...), parce que tous les
// fils etaient echantillonnes, y compris ceux qui dormaient. Le chiffre obtenu decrivait donc
// l'attente et non le travail.
//
// v2 : un fil n'est retenu que si GetThreadTimes (noyau + utilisateur) a avance depuis le tick
// precedent. On lit ensuite RIP + 8 mots de pile, on resout (module, offset) et on enregistre la
// signature de pile avec le nom du fil (GetThreadDescription).
//
// Activation (inactif par defaut) : APS5_SAMPLE_MS, APS5_SAMPLE_SECS, APS5_SAMPLE_OUT,
// APS5_SAMPLE_DEPTH (defaut 8).

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct ModuleRange {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    char          name[64] {};
};

struct Signature {
    std::uint32_t tid   = 0;
    std::uint32_t count = 0;
    char          name[48] {};
    int           n     = 0;
    std::uint64_t frames[16] {};
};

constexpr std::size_t kMaxMods = 512;

ModuleRange           g_modules[kMaxMods] {};
std::size_t           g_moduleCount = 0;
std::map<std::string, std::uint32_t>     g_counts;
std::map<std::uint32_t, std::uint64_t>   g_lastCpu;
std::map<std::uint32_t, std::string>     g_names;
std::mutex            g_lock;
std::atomic<std::uint64_t> g_sampled {0};
std::atomic<std::uint64_t> g_skipped {0};
std::map<std::uint32_t, std::uint64_t> g_cpuDelta;      // 100 ns cumules par fil
std::map<std::uint32_t, std::uint32_t> g_threadSamples; // echantillons retenus par fil
bool                  g_started = false;

std::uint64_t EnvironmentNumber(const char* name, std::uint64_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') return fallback;
    return std::strtoull(value, nullptr, 10);
}

std::uint64_t FileTimeValue(const FILETIME& ft) {
    return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

void RefreshModules() {
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32W entry {};
    entry.dwSize = sizeof(entry);
    std::size_t count = 0;
    if (Module32FirstW(snap, &entry)) {
        do {
            if (count >= kMaxMods) break;
            auto& range = g_modules[count++];
            range.base  = reinterpret_cast<std::uint64_t>(entry.modBaseAddr);
            range.size  = static_cast<std::uint64_t>(entry.modBaseSize);
            char narrow[64] {};
            WideCharToMultiByte(CP_UTF8, 0, entry.szModule, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
            std::snprintf(range.name, sizeof(range.name), "%s", narrow);
        } while (Module32NextW(snap, &entry));
    }
    CloseHandle(snap);
    g_moduleCount = count;
}

const ModuleRange* FindModule(std::uint64_t rip) {
    const ModuleRange* best = nullptr;
    for (std::size_t i = 0; i < g_moduleCount; i++) {
        const auto& range = g_modules[i];
        if (rip >= range.base && rip < range.base + range.size) {
            if (best == nullptr || range.base > best->base) best = &range;
        }
    }
    return best;
}

bool Printable(std::uint64_t address, std::size_t bytes) {
    MEMORY_BASIC_INFORMATION info {};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == 0) return false;
    if (info.State != MEM_COMMIT) return false;
    if ((info.Protect & PAGE_GUARD) != 0 || (info.Protect & PAGE_NOACCESS) != 0) return false;
    const std::uint64_t end = reinterpret_cast<std::uint64_t>(info.BaseAddress) + info.RegionSize;
    return address + bytes <= end;
}

std::string ThreadName(HANDLE thread, std::uint32_t tid) {
    auto it = g_names.find(tid);
    if (it != g_names.end()) return it->second;
    std::string name;
    using DescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    const auto description = reinterpret_cast<DescriptionFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription")));
    if (description != nullptr) {
        PWSTR wide = nullptr;
        if (SUCCEEDED(description(thread, &wide)) && wide != nullptr) {
            char narrow[128] {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
            if (n > 0) name.assign(narrow, static_cast<std::size_t>(n - 1));
            LocalFree(wide);
        }
    }
    if (name.empty()) {
        char fallback[24] {};
        std::snprintf(fallback, sizeof(fallback), "tid%u", tid);
        name = fallback;
    }
    g_names[tid] = name;
    return name;
}

void Dump(const char* path, std::uint64_t periodMs, std::uint64_t seconds, int depth) {
    std::vector<Signature> rows;
    rows.reserve(g_counts.size());
    // Les signatures sont stockees en chaine dans la cle : on les re-decompose pour l'affichage.
    for (const auto& kv : g_counts) {
        const std::string& key = kv.first;
        Signature row {};
        row.count = kv.second;
        std::size_t start = 0;
        // cle = "<tid>|<nom>|<addr0>|<addr1>|..."
        std::vector<std::uint64_t> addresses;
        int field = 0;
        while (start <= key.size() && field < 3 + 16) {
            const std::size_t sep = key.find('|', start);
            const std::string token = key.substr(start, sep == std::string::npos ? std::string::npos : sep - start);
            if (field == 0) row.tid = static_cast<std::uint32_t>(std::strtoul(token.c_str(), nullptr, 10));
            else if (field == 1) std::snprintf(row.name, sizeof(row.name), "%s", token.c_str());
            else if (!token.empty()) addresses.push_back(std::strtoull(token.c_str(), nullptr, 16));
            field++;
            if (sep == std::string::npos) break;
            start = sep + 1;
        }
        row.n = static_cast<int>(addresses.size());
        for (int i = 0; i < row.n && i < 16; i++) row.frames[i] = addresses[static_cast<std::size_t>(i)];
        rows.push_back(row);
    }
    std::sort(rows.begin(), rows.end(), [](const Signature& a, const Signature& b) { return a.count > b.count; });

    std::FILE* out = std::fopen(path, "wb");
    if (out == nullptr) return;
    const std::uint64_t total = g_sampled.load();
    std::fprintf(out, "# v2 fils-actifs echantillons=%llu ignores=%llu periode=%llu ms duree=%llu s profondeur=%d\n",
                 static_cast<unsigned long long>(total),
                 static_cast<unsigned long long>(g_skipped.load()),
                 static_cast<unsigned long long>(periodMs),
                 static_cast<unsigned long long>(seconds), depth);
    for (const auto& row : rows) {
        std::fprintf(out, "%8u %6.2f%% tid=%u nom=\"%s\"",
                     row.count,
                     total == 0 ? 0.0 : 100.0 * static_cast<double>(row.count) / static_cast<double>(total),
                     row.tid, row.name);
        for (int i = 0; i < row.n; i++) {
            const ModuleRange* range = FindModule(row.frames[i]);
            if (range != nullptr) {
                std::fprintf(out, " %s+0x%llx", range->name,
                             static_cast<unsigned long long>(row.frames[i] - range->base));
            } else {
                std::fprintf(out, " ?+0x%llx", static_cast<unsigned long long>(row.frames[i]));
            }
            if (i + 1 < row.n) std::fputc('<', out), std::fputc('-', out);
        }
        std::fputc('\n', out);
    }
    std::fclose(out);
}

void Loop() {
    const std::uint64_t periodMs = std::max<std::uint64_t>(1, EnvironmentNumber("APS5_SAMPLE_MS", 2));
    const std::uint64_t seconds  = std::max<std::uint64_t>(1, EnvironmentNumber("APS5_SAMPLE_SECS", 20));
    const int           depth    = static_cast<int>(std::min<std::uint64_t>(16, EnvironmentNumber("APS5_SAMPLE_DEPTH", 8)));
    const char*         outPath  = std::getenv("APS5_SAMPLE_OUT");
    if (outPath == nullptr || *outPath == '\0') return;

    RefreshModules();
    const auto deadline    = GetTickCount64() + seconds * 1000;
    const auto startTick    = GetTickCount64();
    auto       nextCsv      = startTick + 20000;
    const auto selfPid     = GetCurrentProcessId();
    const auto selfTid     = GetCurrentThreadId();
    auto       nextRefresh = GetTickCount64() + 5000;
    // CSV periodique : une ligne par fil toutes les 20 s (temps, tid, nom, ms CPU cumules,
    // echantillons). C'est ce qui permet de separer une fenetre immobile d'une fenetre en
    // mouvement dans un seul run, sans relancer le jeu.
    const std::string csvPath = std::string(outPath) + ".csv";
    std::FILE* csv = std::fopen(csvPath.c_str(), "w");
    if (csv != nullptr) {
        std::fprintf(csv, "t_ms,tid,nom,cpu_ms,echantillons\n");
        std::fflush(csv);
    }

    while (GetTickCount64() < deadline) {
        if (GetTickCount64() > nextRefresh) { RefreshModules(); nextRefresh = GetTickCount64() + 5000; }

        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 entry {};
            entry.dwSize = sizeof(entry);
            if (Thread32First(snap, &entry)) {
                do {
                    if (entry.th32OwnerProcessID != selfPid || entry.th32ThreadID == selfTid) continue;
                    const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                                     THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
                    if (thread == nullptr) continue;

                    FILETIME created {}, exited {}, kernel {}, user {};
                    if (GetThreadTimes(thread, &created, &exited, &kernel, &user) == 0) {
                        CloseHandle(thread);
                        continue;
                    }
                    const std::uint64_t cpu = FileTimeValue(kernel) + FileTimeValue(user);
                    auto previous = g_lastCpu.find(entry.th32ThreadID);
                    // Premier passage : on enregistre la reference sans echantillonner, sinon un fil
                    // deja charge serait compte a tort comme actif sur ce tick.
                    const std::uint64_t delta = (previous == g_lastCpu.end()) ? 0 : cpu - previous->second;
                    g_lastCpu[entry.th32ThreadID] = cpu;
                    if (delta == 0) {
                        g_skipped.fetch_add(1, std::memory_order_relaxed);
                        CloseHandle(thread);
                        continue;
                    }

                    std::uint64_t frames[16] {};
                    int           count = 0;
                    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                        CONTEXT context {};
                        context.ContextFlags = CONTEXT_CONTROL;
                        if (GetThreadContext(thread, &context)) {
                            frames[count++] = static_cast<std::uint64_t>(context.Rip);
                            const std::uint64_t sp = static_cast<std::uint64_t>(context.Rsp);
                            for (int i = 1; i < depth; i++) {
                                const std::uint64_t slot = sp + static_cast<std::uint64_t>(i) * 8;
                                if (!Printable(slot, sizeof(std::uint64_t))) break;
                                const auto candidate = *reinterpret_cast<const std::uint64_t*>(slot);
                                if (FindModule(candidate) != nullptr) frames[count++] = candidate;
                            }
                        }
                        ResumeThread(thread);
                    }
                    const std::string name = ThreadName(thread, entry.th32ThreadID);
                    CloseHandle(thread);
                    if (count == 0) continue;

                    std::string key;
                    char head[96] {};
                    std::snprintf(head, sizeof(head), "%u|%s|", entry.th32ThreadID, name.c_str());
                    key = head;
                    for (int i = 0; i < count; i++) {
                        char part[32] {};
                        std::snprintf(part, sizeof(part), "%llx",
                                      static_cast<unsigned long long>(frames[i]));
                        if (i != 0) key += "|";
                        key += part;
                    }
                    {
                        std::lock_guard<std::mutex> guard(g_lock);
                        g_counts[key]++;
                        g_cpuDelta[entry.th32ThreadID] += delta;
                        g_threadSamples[entry.th32ThreadID]++;
                    }
                    g_sampled.fetch_add(1, std::memory_order_relaxed);
                } while (Thread32Next(snap, &entry));
            }
            CloseHandle(snap);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(periodMs));

        if (csv != nullptr && GetTickCount64() >= nextCsv) {
            nextCsv = GetTickCount64() + 20000;
            const std::uint64_t nowTick = GetTickCount64() - startTick;
            std::vector<std::pair<std::uint32_t, std::uint64_t>> snapshot;
            {
                std::lock_guard<std::mutex> guard(g_lock);
                for (const auto& kv : g_cpuDelta) snapshot.push_back({kv.first, kv.second});
            }
            std::sort(snapshot.begin(), snapshot.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
            for (const auto& row : snapshot) {
                char name[48] {};
                auto it = g_names.find(row.first);
                std::snprintf(name, sizeof(name), "%s", it == g_names.end() ? "?" : it->second.c_str());
                std::fprintf(csv, "%llu,%u,\"%s\",%.3f,%u\n",
                             static_cast<unsigned long long>(nowTick), row.first, name,
                             static_cast<double>(row.second) / 10000.0,
                             g_threadSamples[row.first]);
            }
            std::fflush(csv);
        }
    }
    Dump(outPath, periodMs, seconds, depth);
    if (csv != nullptr) { std::fclose(csv); csv = nullptr; }
    std::fprintf(stderr, "[sampler-v2] %llu echantillons actifs, %llu ignores -> %s\n",
                 static_cast<unsigned long long>(g_sampled.load()),
                 static_cast<unsigned long long>(g_skipped.load()), outPath);
    std::fflush(stderr);
}

} // namespace

void StartThreadSampler() {
    if (g_started) return;
    if (EnvironmentNumber("APS5_SAMPLE_MS", 0) == 0) return;
    g_started = true;
    std::thread(Loop).detach();
}
