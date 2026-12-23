// EvCount.cpp - levier 21 "ev-count" : QUI cree les evenements noyau du processus ?
//
// CONTEXTE (liaison/fuite-types-r5.txt, 25/11, run RC1) : la fuite de handles est de type
// Event - 47 102 evenements sur 51 319 handles en 292 s, soit 154,5 creations/s a ~35 i/s
// (~4 par image). Aucun autre type ne monte. Il faut donc attribuer chaque appel de fabrique
// d'evenement a un site appelant (module + offset) et a un debit.
//
// POURQUOI PAS L'IAT (lecon du commit 0410402cbd)
//   Le detour d'IAT sur KERNEL32!CreateEventW ne trouvait pas l'import dans l'image en
//   memoire - alors que objdump -p sur le fichier du PRX le montre (vma 0127a190, hint 00d5).
//   Le chargeur Arch mappe les PRX sans l'en-tete PE (ou sans le repertoire d'import) : il n'y
//   a donc rien a lire a l'adresse de la table d'imports, et le detour d'IAT est mort pour les
//   PRX. On detourne desormais l'ENTREE DE LA FONCTION elle-meme, dans kernel32 / ntdll.
//
// PRINCIPE (SA-EVFIX) - deux voies ; la premiere ne copie AUCUN octet de prologue
//   0. resolution par GetProcAddress(GetModuleHandleA(dll), nom) - jamais par l'IAT ;
//   1. suivi des stubs de renvoi (e9 rel32 / eb rel8 / ff 25 / 48 ff 25), jusqu'a 4 sauts.
//      Sur Windows recent kernel32!CreateEventW est un `ff 25 disp32` de 6 octets qui saute
//      vers kernelbase!CreateEventW : la FONCTION utile est dans kernelbase, mais le POINT
//      D'ENTREE que tout le monde appelle est le stub de kernel32.
//
//   VOIE 1 (prioritaire) - on patche LE STUB, pas la fonction :
//     2. e9 rel32 (5 octets) ecrit sur les 5 premiers octets du stub -> notre detour ; les
//        octets restants du stub (1 ou 2) sont completes par des nop et jamais executes ;
//     3. le detour appelle DIRECTEMENT la destination d'origine du stub (kernelbase!...),
//        pas le stub : appel direct, sans trampoline, sans recursion possible ;
//     4. si le detour n'est pas dans +-2 Go du stub (e9 est un relatif 32 bits), on alloue une
//        page executable proche (VirtualAlloc MEM_RESERVE|MEM_COMMIT, balayage par pas de
//        64 Ko autour du stub), on y ecrit 48 b8 imm64 ff e0, et l'e9 du stub pointe dessus.
//        Aucune page libre dans la portee -> refus explicite, rien n'est ecrit ;
//     5. les 5 ou 6 premiers octets sont verifies (e9 / ff 25 / 48 ff 25) avant tout patch ;
//        si l'entree n'est pas un stub reconnaissable, on bascule sur la voie 2.
//
//   VOIE 2 - pas de stub : copie du prologue (comme SA-EVHOOK)
//     6. lecture de 24 octets, etendue jusqu'a 40 si une instruction est coupee par la
//        fenetre ; decodage jusqu'a couvrir 12 octets entiers par le mini-decodeur
//        d'EvDecode.hpp ; refus si une instruction RIP-relative, un saut, un retour ou un
//        call/jmp indirect commence dans la zone copiee ;
//     7. trampoline : VirtualAlloc RWX, octets d'origine, puis jmp [rip+0] absolu (14 octets,
//        aucun registre touche) ; patch de l'entree : 48 b8 imm64 ff e0 + nop.
//
//   Dans les deux voies : fils du processus suspendus le temps de l'ecriture, VirtualProtect
//   RWX puis restauration, FlushInstructionCache, relecture de controle.
//   Le detour rend le handle INCHANGE et ne fait qu'enregistrer : site (adresse de retour),
//   module+offset, jusqu'a 6 trames de pile (8 capturees, la trame interne du detour ecartee),
//   nombre d'appels, dernier handle. Aucun changement
//   de comportement observable. Le patch est process-global (il porte sur le code de kernel32,
//   pas sur une table privee) : il voit TOUS les createurs du processus - notre PRX,
//   libkernel.prx, l'hote Arch, SDL, le pool de threads.
//
// CIBLES : kernel32!CreateEventW, kernel32!CreateEventExW et, en mode 2, ntdll!NtCreateEvent.
//   SetEvent a ete RETIRE (SA-EVFIX) : son prologue commence par un call RIP-relative
//   (48 ff 15), refus legitime du decodeur, et il ne cree aucun evenement.
//   NtCreateEvent reste en mode 2 : son prologue commence par `syscall`, que le decodeur
//   refuse par principe. L'echec est attendu, logue, et sans effet sur le jeu.
//
// NIVEAUX (levier Tune.cpp slot 21, nom "ev-count", env APS5_EV_COUNT, defaut 0)
//   0 = STRICTEMENT INERTE : ni VirtualProtect, ni VirtualAlloc, ni fil, ni journal, ni lecture
//       de code. Les tables ne sont que du BSS en pages nulles, jamais touchees.
//   1 = detours CreateEventW + CreateEventExW, compteur par site, rapport toutes les 5 s sur
//       stderr (top 10 + 6 trames par site) et fichier <APS5_LEVER_DIR>\evcount-<pid>.txt
//       (top 50, 6 trames). [0] de chaque pile = appelant reel du CreateEventW.
//   2 = idem + detour ntdll!NtCreateEvent (voit les creations internes de kernel32 et du pool
//       de threads ; le retour y est dans kernel32, on remonte d'une trame pour trouver le vrai
//       appelant, et le log le dit).
//   3 = SIMULATION (dry-run) : resolution, decodage et calcul du plan de patch complets, lignes
//       "[ev] PLAN ..." sur stderr, AUCUN VirtualProtect, AUCUN VirtualAlloc, AUCUNE ecriture,
//       aucun detour installe, aucun fil. Passer ensuite a 1 installe pour de vrai.
//
// Le detour ne journalise jamais lui-meme (aucun appel CRT sur le chemin chaud) : tout le
// formatage est fait par le fil de rapport.
//
// Aucun import nouveau : le fichier n'utilise que des fonctions deja presentes dans l'IAT du PRX
// (VirtualAlloc, VirtualProtect, FlushInstructionCache, GetModuleHandleA/W, GetModuleHandleExA,
// GetModuleFileNameA, GetProcAddress, GetSystemInfo, CreateToolhelp32Snapshot, Thread32First/
// Next, OpenThread, SuspendThread, ResumeThread, QueryPerformanceCounter/Frequency, Sleep).
// RtlCaptureStackBackTrace, K32EnumProcessModules, K32GetModuleInformation et
// SetProcessValidCallTargets sont resolus par GetProcAddress (aucun import ajoute).

#include "EvCount.hpp"
#include "EvDecode.hpp"

#include "../../../../../arch/common/ThreadTag.hpp"

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace {

// ---------------------------------------------------------------------------------------------
// Reglages
// ---------------------------------------------------------------------------------------------

constexpr int kSites            = 4096; // table d'adressage ouvert
constexpr int kStackFrames      = 8;    // trames capturees par site (marge de 2)
constexpr int kShownFrames      = 6;    // trames ecrites par site (fichier et stderr)
constexpr std::uintptr_t kSelfWindow = 0x800; // fenetre autour des entrees du detour (~2 Ko)
constexpr int kTopStderr        = 10;   // top 10 sur stderr toutes les 5 s
constexpr int kTopFile          = 50;   // top 50 dans le fichier
constexpr int kPeriodMs         = 5000;
constexpr int kTickMs           = 250;  // granularite de reveil du fil de rapport
constexpr int kNameChars        = 48;
constexpr int kLabelTries       = 64;   // tentatives de resolution avant de marquer "?"
constexpr int kProbeLimit       = 64;
constexpr int kSpinLimit        = 4000;
constexpr int kPatchBytes       = 32;   // fenetre maximale lue et ecrite au prologue (voie 2)
constexpr int kCoverBytes       = 12;   // 48 b8 imm64 ff e0 : octets a couvrir en voie 2
// La fenetre de lecture (24 -> 40 octets) vit dans EvDecode.hpp : kReadWindow / kReadMax.
constexpr int kStubPatchBytes   = 5;    // e9 rel32 : tout le patch de la voie 1
constexpr int kReturnJmpBytes   = 14;   // ff 25 00000000 imm64 (retour du trampoline)
constexpr int kRelayBytes       = 12;   // 48 b8 imm64 ff e0 (page relais de la voie 1)
constexpr int kTrampolineBytes  = 64;
constexpr int kMaxRanges       = 512;
constexpr int kMaxFreeze       = 512;
constexpr int kMaxHops         = 4;    // suivi de stubs e9/eb/ff25
constexpr int kRelaySteps      = 0x8000; // balayage +-2 Go par pas de 64 Ko
constexpr int kKindCount        = 3;    // 0=CreateEventW 1=CreateEventExW 2=NtCreateEvent

constexpr int kKindCreateEventW   = 0;
constexpr int kKindCreateEventExW = 1;
constexpr int kKindNtCreateEvent  = 2;

// ---------------------------------------------------------------------------------------------
// Etat
// ---------------------------------------------------------------------------------------------

struct Label {
    std::uintptr_t address;
    std::uintptr_t base; // 0 = base inconnue
    char           name[kNameChars];
};

struct Site {
    std::uintptr_t     key; // adresse de retour (0 = case libre)
    unsigned long long calls;
    unsigned long long dup;   // creations internes deja comptees au site exterieur
    unsigned long long kind[kKindCount];
    unsigned long long firstMs;
    std::uintptr_t     lastHandle;
    Label              at;
    Label              stack[kStackFrames];
    unsigned short     frames;
    unsigned short     labelTries;
    bool               capturing;
};

Site                            g_sites[kSites];
std::atomic_flag                g_lock{}; // verrou court, jamais tenu pendant un appel loader
std::atomic<int>                g_level{0};
std::atomic<bool>               g_started{false};
std::atomic<bool>               g_exiting{false};
std::atomic<unsigned long long> g_total{0};
std::atomic<unsigned long long> g_skipped{0}; // verrou indisponible ou table pleine
std::atomic<unsigned long long> g_nested{0};
std::atomic<unsigned long long> g_used{0};

unsigned long long g_t0         = 0;
bool               g_hookReady  = false; // au moins un detour pose
bool               g_dirWarned  = false;

// Profondeur d'appel : 1 quand on est a l'interieur d'un original appele par un de nos detours
// (CreateEventExW -> CreateEventW, CreateEventW -> NtCreateEvent). Sert a ne pas compter deux
// fois la meme creation ; ces appels vont dans "dup" et sont affiches comme tels.
thread_local int t_depth = 0;

using CaptureStackFn = USHORT(WINAPI*)(ULONG, ULONG, PVOID*, PULONG);
CaptureStackFn g_capture = nullptr;

std::string g_dir;     // APS5_LEVER_DIR (vide = pas de fichier)
std::string g_extra;   // APS5_EV_COUNT_RANGES tel que lu

// ---------------------------------------------------------------------------------------------
// Utilitaires
// ---------------------------------------------------------------------------------------------

unsigned long long NowMs()
{
    LARGE_INTEGER frequency{};
    LARGE_INTEGER counter{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    if (frequency.QuadPart <= 0 || counter.QuadPart < 0)
    {
        return 0;
    }
    const auto ticks = static_cast<unsigned long long>(counter.QuadPart);
    const auto hz    = static_cast<unsigned long long>(frequency.QuadPart);
    return (ticks * 1000ull) / hz;
}

unsigned long long ElapsedMs()
{
    const unsigned long long now = NowMs();
    return now > g_t0 ? now - g_t0 : 0;
}

bool IsReadable(const void* address, std::size_t bytes)
{
    if (address == nullptr || bytes == 0)
    {
        return false;
    }
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info))
    {
        return false;
    }
    if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
    {
        return false;
    }
    const auto start     = reinterpret_cast<std::uintptr_t>(address);
    const auto regionEnd = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    return start + bytes <= regionEnd;
}

void Widen(const char* text, wchar_t* out, std::size_t capacity)
{
    if (capacity == 0)
    {
        return;
    }
    std::size_t i = 0;
    for (; text[i] != 0 && i + 1 < capacity; ++i)
    {
        out[i] = static_cast<wchar_t>(static_cast<unsigned char>(text[i]));
    }
    out[i] = 0;
}

std::size_t AppendText(char* out, std::size_t size, std::size_t at, const char* text)
{
    while (*text != 0 && at + 1 < size)
    {
        out[at++] = *text++;
    }
    out[at] = 0;
    return at;
}

void FormatHex(const unsigned char* bytes, int count, char* out, std::size_t size)
{
    static const char* const digits = "0123456789abcdef";
    std::size_t              at     = 0;
    for (int i = 0; i < count && at + 3 < size; ++i)
    {
        out[at++] = digits[(bytes[i] >> 4) & 0xF];
        out[at++] = digits[bytes[i] & 0xF];
        out[at++] = ' ';
    }
    out[at != 0 ? at - 1 : 0] = 0;
}

// ---------------------------------------------------------------------------------------------
// Table des modules charges (nom + base + taille), rafraichie par le fil de rapport
//
// On ne peut pas appeler le loader sur le chemin chaud : la table est donc un double tampon
// (ecrivain = fil de rapport, lecteurs = chemin chaud), lu sans verrou par un index atomique.
// Elle ne contient que des modules enregistres aupres du loader Windows ; si Arch mappe un PRX
// sans l'enregistrer, l'adresse n'y est pas et on retombe sur "base d'allocation" (voir
// ResolveLabel) - ce qui reste une identite stable, convertible avec les .map du build.
// ---------------------------------------------------------------------------------------------

struct Range {
    std::uintptr_t base;
    std::uintptr_t end;
    char           name[kNameChars];
};

Range           g_ranges[2][kMaxRanges];
int             g_rangeCount[2] = {0, 0};
std::atomic<int> g_rangesActive{-1};

int RangeCount()
{
    const int active = g_rangesActive.load(std::memory_order_acquire);
    return active < 0 ? 0 : g_rangeCount[active];
}

bool LookupRange(std::uintptr_t address, std::uintptr_t* base, char* name, std::size_t size)
{
    const int active = g_rangesActive.load(std::memory_order_acquire);
    if (active < 0)
    {
        return false;
    }
    int low  = 0;
    int high = g_rangeCount[active] - 1;
    while (low <= high)
    {
        const int mid = (low + high) / 2;
        const Range& range = g_ranges[active][mid];
        if (address < range.base)
        {
            high = mid - 1;
        }
        else if (address >= range.end)
        {
            low = mid + 1;
        }
        else
        {
            *base = range.base;
            std::snprintf(name, size, "%s", range.name);
            return true;
        }
    }
    return false;
}

void SortRanges(Range* ranges, int count)
{
    for (int i = 1; i < count; ++i)
    {
        const Range value = ranges[i];
        int         j     = i - 1;
        while (j >= 0 && ranges[j].base > value.base)
        {
            ranges[j + 1] = ranges[j];
            --j;
        }
        ranges[j + 1] = value;
    }
}

void AddRange(Range* ranges, int* count, std::uintptr_t base, std::uintptr_t size, const char* name)
{
    if (*count >= kMaxRanges || size == 0 || base == 0)
    {
        return;
    }
    Range& range = ranges[*count];
    range.base   = base;
    range.end    = base + size;
    std::snprintf(range.name, kNameChars, "%s", name);
    ++(*count);
}

// APS5_EV_COUNT_RANGES="nom=0xBASE:0xTAILLE;nom2=0xBASE:0xTAILLE"
// Echappatoire pour nommer les images mappees hors du loader Windows (PRX Arch).
void ParseExtraRanges(Range* ranges, int* count)
{
    std::string current;
    for (std::size_t i = 0; i <= g_extra.size(); ++i)
    {
        const char c = i < g_extra.size() ? g_extra[i] : ';';
        if (c != ';')
        {
            if (c != ' ' && c != '\t')
            {
                current.push_back(c);
            }
            continue;
        }
        if (!current.empty())
        {
            const std::size_t equal = current.find('=');
            const std::size_t colon = current.find(':');
            if (equal != std::string::npos && colon != std::string::npos && equal < colon)
            {
                const std::string name  = current.substr(0, equal);
                const std::string base  = current.substr(equal + 1, colon - equal - 1);
                const std::string size  = current.substr(colon + 1);
                const auto        b     = std::strtoull(base.c_str(), nullptr, 0);
                const auto        s     = std::strtoull(size.c_str(), nullptr, 0);
                if (b != 0 && s != 0)
                {
                    AddRange(ranges, count, static_cast<std::uintptr_t>(b),
                             static_cast<std::uintptr_t>(s), name.c_str());
                }
            }
            current.clear();
        }
    }
}

void RefreshRanges()
{
    using EnumModulesFn = BOOL(WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD);
    using ModuleInfoFn  = BOOL(WINAPI*)(HANDLE, HMODULE, void*, DWORD);
    struct ModuleInfoLite {
        void*          base;
        std::uint32_t  size;
        void*          entry;
    };

    Range scratch[kMaxRanges];
    int   count = 0;

    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 != nullptr)
    {
        auto enumModules = reinterpret_cast<EnumModulesFn>(
            reinterpret_cast<void*>(GetProcAddress(kernel32, "K32EnumProcessModules")));
        auto moduleInfo = reinterpret_cast<ModuleInfoFn>(
            reinterpret_cast<void*>(GetProcAddress(kernel32, "K32GetModuleInformation")));
        if (enumModules != nullptr && moduleInfo != nullptr)
        {
            HMODULE modules[512] = {};
            DWORD   needed       = 0;
            if (enumModules(GetCurrentProcess(), modules, sizeof(modules), &needed))
            {
                const int total = static_cast<int>(needed / sizeof(HMODULE));
                const int limit = total < 512 ? total : 512;
                for (int i = 0; i < limit; ++i)
                {
                    ModuleInfoLite info{};
                    if (!moduleInfo(GetCurrentProcess(), modules[i], &info, sizeof(info)))
                    {
                        continue;
                    }
                    char path[MAX_PATH] = {};
                    char name[kNameChars] = {};
                    if (GetModuleFileNameA(modules[i], path, MAX_PATH) > 0)
                    {
                        const char* slash = std::strrchr(path, '\\');
                        std::snprintf(name, kNameChars, "%s", slash != nullptr ? slash + 1 : path);
                    }
                    else
                    {
                        std::snprintf(name, kNameChars, "module@%p",
                                      reinterpret_cast<void*>(info.base));
                    }
                    AddRange(scratch, &count, reinterpret_cast<std::uintptr_t>(info.base),
                             static_cast<std::uintptr_t>(info.size), name);
                }
            }
        }
    }

    ParseExtraRanges(scratch, &count);
    SortRanges(scratch, count);

    const int active = g_rangesActive.load(std::memory_order_acquire);
    const int target = active == 0 ? 1 : 0;
    std::memcpy(g_ranges[target], scratch, sizeof(Range) * static_cast<std::size_t>(count));
    g_rangeCount[target] = count;
    g_rangesActive.store(target, std::memory_order_release);
}

// Module d'une adresse, sans appel au loader : table des modules, puis base d'allocation.
// Rend true si une base a ete trouvee (nom eventuellement vide = image anonyme).
bool LookupModule(std::uintptr_t address, std::uintptr_t* base, char* out, std::size_t size)
{
    out[0] = 0;
    if (LookupRange(address, base, out, size))
    {
        return true;
    }
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) != sizeof(info))
    {
        return false;
    }
    if (info.AllocationBase == nullptr)
    {
        return false;
    }
    *base = reinterpret_cast<std::uintptr_t>(info.AllocationBase);
    return true;
}

// Resolution complete (avec repli loader) : hors chemin chaud uniquement.
void ResolveLabel(std::uintptr_t address, Label* out)
{
    out->address = address;
    out->base    = 0;
    out->name[0] = 0;
    if (address == 0)
    {
        return;
    }
    if (LookupModule(address, &out->base, out->name, kNameChars))
    {
        if (out->name[0] == 0)
        {
            std::snprintf(out->name, kNameChars, "[0x%llx]",
                          static_cast<unsigned long long>(out->base));
        }
        if (out->base != 0)
        {
            return;
        }
    }

    HMODULE    module = nullptr;
    const auto flags  = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    if (!GetModuleHandleExA(flags, reinterpret_cast<LPCSTR>(address), &module) || module == nullptr)
    {
        return;
    }
    char path[MAX_PATH] = {};
    if (GetModuleFileNameA(module, path, MAX_PATH) <= 0)
    {
        return;
    }
    const char* slash = std::strrchr(path, '\\');
    std::snprintf(out->name, kNameChars, "%s", slash != nullptr ? slash + 1 : path);
    out->base = reinterpret_cast<std::uintptr_t>(module);
}

// Variante chemin chaud : uniquement la table des modules (aucun appel au loader, donc aucun
// risque de se bloquer sur le verrou du loader depuis un fil qui cree un evenement).
// Les adresses restees anonymes sont resolues par le fil de rapport (ResolveRows).
void ResolveLabelHot(std::uintptr_t address, Label* out)
{
    out->address  = address;
    out->base     = 0;
    out->name[0]  = 0;
    if (address == 0)
    {
        return;
    }
    if (LookupModule(address, &out->base, out->name, kNameChars) && out->name[0] == 0 && out->base != 0)
    {
        std::snprintf(out->name, kNameChars, "[0x%llx]",
                      static_cast<unsigned long long>(out->base));
    }
}

void FormatLabel(const Label& label, char* out, std::size_t size)
{
    const char* name = label.name[0] != 0 ? label.name : "?";
    if (label.base != 0 && label.address >= label.base)
    {
        std::snprintf(out, size, "%s+0x%llx", name,
                      static_cast<unsigned long long>(label.address - label.base));
        return;
    }
    std::snprintf(out, size, "%s@0x%llx", name, static_cast<unsigned long long>(label.address));
}

bool StartsWithNoCase(const char* text, const char* prefix)
{
    while (*prefix != 0)
    {
        if (*text == 0)
        {
            return false;
        }
        char a = *text++;
        char b = *prefix++;
        if (a >= 'A' && a <= 'Z')
        {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (a != b)
        {
            return false;
        }
    }
    return true;
}

// Verrou court : on n'attend jamais indefiniment. Apres kSpinLimit tours, l'appel est compte
// comme "saute" et rendu : le detour ne peut ni bloquer le jeu ni provoquer un interblocage.
class Guard
{
  public:
    Guard()
    {
        for (int i = 0; i < kSpinLimit; ++i)
        {
            if (!g_lock.test_and_set(std::memory_order_acquire))
            {
                held_ = true;
                return;
            }
            YieldProcessor();
        }
    }
    ~Guard()
    {
        if (held_)
        {
            g_lock.clear(std::memory_order_release);
        }
    }
    Guard(const Guard&)            = delete;
    Guard& operator=(const Guard&) = delete;
    [[nodiscard]] bool held() const { return held_; }

  private:
    bool held_ = false;
};

std::uint32_t HashKey(std::uintptr_t key)
{
    unsigned long long value = static_cast<unsigned long long>(key);
    value ^= value >> 33u;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33u;
    return static_cast<std::uint32_t>(value) & static_cast<std::uint32_t>(kSites - 1);
}

// Sous verrou. Rend la case du site (creee si absente), ou nullptr si la table est pleine.
Site* Slot(std::uintptr_t key)
{
    if (key == 0)
    {
        return nullptr;
    }
    std::uint32_t index = HashKey(key);
    for (int probe = 0; probe < kProbeLimit; ++probe)
    {
        Site& site = g_sites[index];
        if (site.key == key)
        {
            return &site;
        }
        if (site.key == 0)
        {
            std::memset(&site, 0, sizeof(site));
            site.key = key;
            g_used.fetch_add(1, std::memory_order_relaxed);
            return &site;
        }
        index = (index + 1) & static_cast<std::uint32_t>(kSites - 1);
    }
    return nullptr;
}

// Sous verrou. Cherche sans inserer.
Site* Find(std::uintptr_t key)
{
    if (key == 0)
    {
        return nullptr;
    }
    std::uint32_t index = HashKey(key);
    for (int probe = 0; probe < kProbeLimit; ++probe)
    {
        Site& site = g_sites[index];
        if (site.key == key)
        {
            return &site;
        }
        if (site.key == 0)
        {
            return nullptr;
        }
        index = (index + 1) & static_cast<std::uint32_t>(kSites - 1);
    }
    return nullptr;
}

// ---------------------------------------------------------------------------------------------
// Mini-decodeur x64 : il vit dans EvDecode.hpp
//
// Il est sorti de ce fichier par SA-EVFIX pour deux raisons :
//   * il n'a aucune dependance Windows, donc l'auto-test hote (ArchShim/tests/EvDecode.cpp) le
//     compile et le rejoue instruction par instruction sur les prologues reels ;
//   * il porte deux corrections : le modrm avec SIB et mod=01 (disp8) etait ignore, ce qui
//     faisait decoder "48 89 5c 24 08" en 4 octets et decalait toute la suite ; et la fenetre
//     de lecture est etendue (24 -> 40 octets) au lieu de refuser une instruction coupee.
//
// EvDecode::AnalyzePrologue rend kVerdictTruncated quand la fenetre coupe une instruction :
// ici la fenetre est deja la lecture maximale de la page, donc ce cas devient un refus, mais
// il est logue comme "tronque" et non comme "opcode inconnu" - la difference compte en vol.
// ---------------------------------------------------------------------------------------------

constexpr int kReadBytes = EvDecode::kReadMax; // tampon lu (40 octets) avant decodage

// Decode jusqu'a couvrir kCoverBytes (12) octets entiers ; remplit *copied et why.
bool DecodePrologue(const unsigned char* code, int avail, int* copied, char* why, std::size_t whySize)
{
    const EvDecode::Verdict verdict = EvDecode::AnalyzePrologue(code, avail, copied, why, whySize);
    if (verdict == EvDecode::kVerdictOk)
    {
        return true;
    }
    if (verdict == EvDecode::kVerdictTruncated)
    {
        std::snprintf(why, whySize, "prologue tronque (%d octets lisibles, %d requis)", avail,
                      EvDecode::kCoverBytes);
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Detour d'entree de fonction
// ---------------------------------------------------------------------------------------------

constexpr std::int64_t kRel32Min = -2147483648ll; // portee d'un e9 rel32
constexpr std::int64_t kRel32Max = 2147483647ll;

struct Hook {
    const char*   dll;
    const char*   fn;
    int           kind;
    std::uintptr_t stub;      // entree de l'export quand c'est un stub (voie 1), 0 sinon
    void*         target;     // destination finale a viser : dest du stub (v1), corps (v2)
    void*         detour;
    void*         original;   // ce que le detour appelle : dest directe (v1), trampoline (v2)
    void*         relay;      // page relais 48 b8 imm64 ff e0 (voie 1, detour hors portee)
    unsigned char prologue[16];
    unsigned char saved[kPatchBytes];
    int           copied;
    int           stubBytes;
    int           hops;
    int           voie;       // 0 = non installe, 1 = stub, 2 = prologue
    bool          installed;
};

Hook g_hooks[kKindCount] = {
    {"kernel32.dll", "CreateEventW", kKindCreateEventW, 0, nullptr, nullptr, nullptr, nullptr, {}, {}, 0, 0,
     0, 0, false},
    {"kernel32.dll", "CreateEventExW", kKindCreateEventExW, 0, nullptr, nullptr, nullptr, nullptr, {}, {}, 0,
     0, 0, 0, false},
    {"ntdll.dll", "NtCreateEvent", kKindNtCreateEvent, 0, nullptr, nullptr, nullptr, nullptr, {}, {}, 0, 0, 0,
     0, false},
};

// Nom du motif de renvoi a l'entree, ou nullptr.
const char* StubName(const unsigned char* p)
{
    if (p[0] == 0xE9)
    {
        return "e9 rel32";
    }
    if (p[0] == 0xEB)
    {
        return "eb rel8";
    }
    if (p[0] == 0xFF && p[1] == 0x25)
    {
        return "ff 25 disp32";
    }
    if (p[0] == 0x48 && p[1] == 0xFF && p[2] == 0x25)
    {
        return "48 ff 25 disp32";
    }
    return nullptr;
}

// Stub de renvoi ? Rend l'adresse reelle et le nombre d'octets du stub (0 = pas un stub).
std::uintptr_t FollowStub(std::uintptr_t entry, int* stubBytes)
{
    const auto* p = reinterpret_cast<const unsigned char*>(entry);
    if (!IsReadable(p, 16))
    {
        return 0;
    }
    // e9 rel32
    if (p[0] == 0xE9)
    {
        std::int32_t rel = 0;
        std::memcpy(&rel, p + 1, 4);
        *stubBytes = 5;
        return static_cast<std::uintptr_t>(entry + 5 + static_cast<std::intptr_t>(rel));
    }
    // eb rel8
    if (p[0] == 0xEB)
    {
        const auto rel = static_cast<std::int8_t>(p[1]);
        *stubBytes     = 2;
        return static_cast<std::uintptr_t>(entry + 2 + static_cast<std::intptr_t>(rel));
    }
    // ff 25 disp32 : jmp [rip+disp32]
    if (p[0] == 0xFF && p[1] == 0x25)
    {
        std::int32_t disp = 0;
        std::memcpy(&disp, p + 2, 4);
        const auto slot = reinterpret_cast<const void*>(entry + 6 + static_cast<std::intptr_t>(disp));
        if (!IsReadable(slot, sizeof(void*)))
        {
            return 0;
        }
        void* value = nullptr;
        std::memcpy(&value, slot, sizeof(value));
        *stubBytes = 6;
        return reinterpret_cast<std::uintptr_t>(value);
    }
    // 48 ff 25 disp32 : jmp qword ptr [rip+disp32] avec REX.W
    if (p[0] == 0x48 && p[1] == 0xFF && p[2] == 0x25)
    {
        std::int32_t disp = 0;
        std::memcpy(&disp, p + 3, 4);
        const auto slot = reinterpret_cast<const void*>(entry + 7 + static_cast<std::intptr_t>(disp));
        if (!IsReadable(slot, sizeof(void*)))
        {
            return 0;
        }
        void* value = nullptr;
        std::memcpy(&value, slot, sizeof(value));
        *stubBytes = 7;
        return reinterpret_cast<std::uintptr_t>(value);
    }
    return 0;
}

bool InRel32(std::uintptr_t from, std::uintptr_t to)
{
    const std::int64_t delta = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from);
    return delta >= kRel32Min && delta <= kRel32Max;
}

// Nombre d'octets reellement lisibles a partir de address, borne a want. La fenetre s'arrete a
// la fin de la region : c'est ce qui permet de decodier plus loin que 24 octets sans faute.
int ReadableBytes(const void* address, int want)
{
    if (address == nullptr || want <= 0)
    {
        return 0;
    }
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info))
    {
        return 0;
    }
    if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
    {
        return 0;
    }
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    const auto end   = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    if (end <= start)
    {
        return 0;
    }
    const auto span = end - start;
    return span < static_cast<std::uintptr_t>(want) ? static_cast<int>(span) : want;
}

// Filet de securite CFG : si le processus tourne avec Control Flow Guard, un appel indirect vers
// un detour non declare provoque un fast-fail. Resolue a l'execution : aucun import ajoute.
struct CfgTarget {
    std::uintptr_t offset;
    std::uintptr_t flags;
};

using SetValidTargetsFn = BOOL(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, CfgTarget*);

void RegisterCallTarget(void* target)
{
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 == nullptr || target == nullptr)
    {
        return;
    }
    auto setTargets = reinterpret_cast<SetValidTargetsFn>(
        reinterpret_cast<void*>(GetProcAddress(kernel32, "SetProcessValidCallTargets")));
    if (setTargets == nullptr)
    {
        return;
    }
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto pageSize = static_cast<std::uintptr_t>(system.dwPageSize != 0 ? system.dwPageSize : 4096);
    const auto address  = reinterpret_cast<std::uintptr_t>(target);
    auto*      base     = reinterpret_cast<void*>(address & ~(pageSize - 1));
    CfgTarget  entry{address - reinterpret_cast<std::uintptr_t>(base), 1}; // 1 = CFG_CALL_TARGET_VALID
    (void)setTargets(GetCurrentProcess(), base, pageSize, 1, &entry);
}

// Suspension des autres fils du processus le temps d'ecrire le patch : aucun fil ne peut
// executer un prologue a moitie reecrit. Best-effort : si l'enumeration echoue, on patche
// quand meme et on le signale.
class Freeze
{
  public:
    Freeze()
    {
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
        {
            return;
        }
        THREADENTRY32 entry{};
        entry.dwSize  = sizeof(entry);
        const DWORD pid  = GetCurrentProcessId();
        const DWORD self = GetCurrentThreadId();
        enumerated_      = true;
        if (Thread32First(snapshot, &entry))
        {
            do
            {
                if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self)
                {
                    continue;
                }
                if (count_ >= kMaxFreeze)
                {
                    break;
                }
                HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
                if (thread == nullptr)
                {
                    continue;
                }
                if (SuspendThread(thread) == static_cast<DWORD>(-1))
                {
                    CloseHandle(thread);
                    continue;
                }
                handles_[count_++] = thread;
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
    }
    ~Freeze()
    {
        for (int i = 0; i < count_; ++i)
        {
            ResumeThread(handles_[i]);
            CloseHandle(handles_[i]);
        }
    }
    Freeze(const Freeze&)            = delete;
    Freeze& operator=(const Freeze&) = delete;
    [[nodiscard]] bool enumerated() const { return enumerated_; }
    [[nodiscard]] int  suspended() const { return count_; }

  private:
    HANDLE handles_[kMaxFreeze] = {};
    int    count_               = 0;
    bool   enumerated_          = false;
};

// ---------------------------------------------------------------------------------------------
// Voie 1 : patch du stub (5 octets e9 rel32), aucun octet de prologue copie
// ---------------------------------------------------------------------------------------------

// Page relais dans +-2 Go du stub : 48 b8 imm64 ff e0. Rend nullptr si la portee est fermee.
void* AllocateRelayNear(std::uintptr_t stub, void* detour, char* why, std::size_t whySize)
{
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    std::uintptr_t step = static_cast<std::uintptr_t>(system.dwAllocationGranularity);
    if (step < 0x10000)
    {
        step = 0x10000;
    }
    const std::uintptr_t base = stub & ~(step - 1);
    const auto           from = stub + kStubPatchBytes;

    for (int i = 1; i <= kRelaySteps; ++i)
    {
        const std::uintptr_t delta = static_cast<std::uintptr_t>(i) * step;
        for (int sign = -1; sign <= 1; sign += 2)
        {
            if (sign < 0 && delta > base)
            {
                continue;
            }
            const std::uintptr_t candidate = sign < 0 ? base - delta : base + delta;
            if (candidate < 0x10000 || !InRel32(from, candidate))
            {
                continue;
            }
            void* memory = VirtualAlloc(reinterpret_cast<void*>(candidate), 0x1000,
                                        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (memory == nullptr)
            {
                continue;
            }
            unsigned char code[kRelayBytes] = {0x48, 0xB8};
            const auto    target            = reinterpret_cast<std::uint64_t>(detour);
            std::memcpy(code + 2, &target, 8);
            code[10] = 0xFF;
            code[11] = 0xE0;
            std::memcpy(memory, code, sizeof(code));
            FlushInstructionCache(GetCurrentProcess(), memory, sizeof(code));
            return memory;
        }
    }
    std::snprintf(why, whySize, "aucune page libre dans +-2 Go du stub : relais impossible");
    return nullptr;
}

bool PatchStub(Hook& hook, void* destination, char* why, std::size_t whySize)
{
    const auto from = hook.stub + kStubPatchBytes;
    const auto to   = reinterpret_cast<std::uintptr_t>(destination);
    if (!InRel32(from, to))
    {
        std::snprintf(why, whySize, "destination 0x%llx hors portee rel32 du stub 0x%llx",
                      static_cast<unsigned long long>(to), static_cast<unsigned long long>(hook.stub));
        return false;
    }
    unsigned char patch[8];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0]                 = 0xE9;
    const auto rel           = static_cast<std::int32_t>(static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from));
    std::memcpy(patch + 1, &rel, 4);

    Freeze freeze;
    if (!freeze.enumerated())
    {
        std::fprintf(stderr, "[ev] gel des fils indisponible (snapshot) : patch du stub sans arret des fils\n");
    }

    auto*       memory   = reinterpret_cast<void*>(hook.stub);
    const auto  span     = static_cast<SIZE_T>(hook.stubBytes);
    DWORD       previous = 0;
    if (!VirtualProtect(memory, span, PAGE_EXECUTE_READWRITE, &previous))
    {
        std::snprintf(why, whySize, "VirtualProtect RWX refuse sur le stub (err=%lu)",
                      static_cast<unsigned long>(GetLastError()));
        return false;
    }
    std::memcpy(memory, patch, span);
    FlushInstructionCache(GetCurrentProcess(), memory, span);
    DWORD restored = 0;
    VirtualProtect(memory, span, previous, &restored);

    if (std::memcmp(memory, patch, kStubPatchBytes) != 0)
    {
        std::snprintf(why, whySize, "ecriture du stub non persistante");
        return false;
    }
    if (hook.stubBytes > kStubPatchBytes)
    {
        std::fprintf(stderr, "[ev] %s : %d octet(s) residuel(s) du stub completes par nop\n", hook.fn,
                     hook.stubBytes - kStubPatchBytes);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Voie 2 : copie du prologue + trampoline
// ---------------------------------------------------------------------------------------------

void* BuildTrampoline(Hook& hook, char* why, std::size_t whySize)
{
    auto* memory = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, kTrampolineBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (memory == nullptr)
    {
        std::snprintf(why, whySize, "VirtualAlloc refuse pour le trampoline (err=%lu)",
                      static_cast<unsigned long>(GetLastError()));
        return nullptr;
    }
    std::memcpy(memory, hook.saved, static_cast<std::size_t>(hook.copied));
    unsigned char* tail = memory + hook.copied;
    // ff 25 00000000 <imm64> : jmp absolu sans toucher aucun registre (RAX compris : les octets
    // copies ont pu le renseigner).
    tail[0] = 0xFF;
    tail[1] = 0x25;
    const std::uint32_t zero = 0;
    std::memcpy(tail + 2, &zero, 4);
    const auto back = reinterpret_cast<std::uint64_t>(hook.target) +
                      static_cast<std::uint64_t>(hook.copied);
    std::memcpy(tail + 6, &back, 8);
    FlushInstructionCache(GetCurrentProcess(), memory,
                          static_cast<SIZE_T>(hook.copied + kReturnJmpBytes));
    return memory;
}

bool PatchEntry(Hook& hook, char* why, std::size_t whySize)
{
    unsigned char patch[kPatchBytes];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0x48; // mov rax, imm64
    patch[1] = 0xB8;
    const auto detour = reinterpret_cast<std::uint64_t>(hook.detour);
    std::memcpy(patch + 2, &detour, 8);
    patch[10] = 0xFF; // jmp rax
    patch[11] = 0xE0;

    Freeze freeze;
    if (!freeze.enumerated())
    {
        std::fprintf(stderr, "[ev] gel des fils indisponible (snapshot) : patch sans arret des fils\n");
    }

    DWORD previous = 0;
    if (!VirtualProtect(hook.target, static_cast<SIZE_T>(hook.copied), PAGE_EXECUTE_READWRITE,
                        &previous))
    {
        std::snprintf(why, whySize, "VirtualProtect (RWX) refuse sur la cible (err=%lu)",
                      static_cast<unsigned long>(GetLastError()));
        return false;
    }
    std::memcpy(hook.target, patch, static_cast<std::size_t>(hook.copied));
    FlushInstructionCache(GetCurrentProcess(), hook.target, static_cast<SIZE_T>(hook.copied));
    DWORD restored = 0;
    VirtualProtect(hook.target, static_cast<SIZE_T>(hook.copied), previous, &restored);

    if (std::memcmp(hook.target, patch, static_cast<std::size_t>(kCoverBytes)) != 0)
    {
        std::snprintf(why, whySize, "ecriture non persistante");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Resolution commune (mode 1/2 et mode 3 partagent exactement ce calcul)
// ---------------------------------------------------------------------------------------------

struct Resolution {
    bool           ok   = false;
    std::uintptr_t entry = 0;   // GetProcAddress
    std::uintptr_t stub  = 0;   // entree si c'est un stub, 0 sinon
    int            stubBytes = 0;
    std::uintptr_t cursor    = 0; // destination finale
    int            hops      = 0;
    char           why[192]  = {};
};

bool Resolve(const Hook& hook, Resolution* out)
{
    wchar_t wide[MAX_PATH] = {};
    Widen(hook.dll, wide, MAX_PATH);
    HMODULE module = GetModuleHandleW(wide);
    if (module == nullptr)
    {
        std::snprintf(out->why, sizeof(out->why), "%s non charge", hook.dll);
        return false;
    }
    out->entry = reinterpret_cast<std::uintptr_t>(
        reinterpret_cast<void*>(GetProcAddress(module, hook.fn)));
    if (out->entry == 0)
    {
        std::snprintf(out->why, sizeof(out->why), "%s!%s absent des exports", hook.dll, hook.fn);
        return false;
    }
    out->cursor = out->entry;
    for (int hop = 0; hop < kMaxHops; ++hop)
    {
        int                stubBytes = 0;
        const std::uintptr_t next    = FollowStub(out->cursor, &stubBytes);
        if (next == 0 || next == out->cursor)
        {
            break;
        }
        if (hop == 0)
        {
            out->stub      = out->cursor;
            out->stubBytes = stubBytes;
        }
        out->cursor = next;
        ++out->hops;
    }
    out->ok = true;
    return true;
}

// Resolution complete d'une cible puis installation. Voie 1 des qu'un stub de 5 octets ou plus
// est reconnu a l'entree (aucun octet de prologue copie) ; sinon voie 2 sur la destination
// finale. Chaque echec est explique dans why et laisse la cible intacte.
bool InstallHook(Hook& hook, char* why, std::size_t whySize)
{
    Resolution resolution;
    if (!Resolve(hook, &resolution))
    {
        std::snprintf(why, whySize, "%s", resolution.why);
        return false;
    }
    hook.hops     = resolution.hops;
    hook.stub     = resolution.stub;
    hook.stubBytes = resolution.stubBytes;
    hook.target   = reinterpret_cast<void*>(resolution.cursor);

    // ---- voie 1 : le stub est le point d'entree, on le reecrit en e9 rel32
    if (hook.stub != 0 && hook.stubBytes >= kStubPatchBytes)
    {
        hook.voie          = 1;
        void* destination  = hook.detour;
        if (!InRel32(hook.stub + kStubPatchBytes, reinterpret_cast<std::uintptr_t>(hook.detour)))
        {
            std::fprintf(stderr,
                         "[ev] %s : detour 0x%llx hors de +-2 Go du stub 0x%llx, page relais\n",
                         hook.fn, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.detour)),
                         static_cast<unsigned long long>(hook.stub));
            hook.relay = AllocateRelayNear(hook.stub, hook.detour, why, whySize);
            if (hook.relay == nullptr)
            {
                hook.voie = 0;
                return false;
            }
            destination = hook.relay;
        }
        if (!PatchStub(hook, destination, why, whySize))
        {
            if (hook.relay != nullptr)
            {
                VirtualFree(hook.relay, 0, MEM_RELEASE);
                hook.relay = nullptr;
            }
            hook.voie = 0;
            return false;
        }
        hook.original  = hook.target; // appel direct de la destination d'origine du stub, jamais le stub
        hook.installed = true;
        RegisterCallTarget(hook.detour);
        return true;
    }
    if (hook.stub != 0)
    {
        std::fprintf(stderr,
                     "[ev] %s : stub %s de %d octets, trop court pour e9 rel32 (5 requises) : "
                     "voie 2 sur la destination\n",
                     hook.fn, StubName(reinterpret_cast<const unsigned char*>(hook.stub)),
                     hook.stubBytes);
    }

    // Entree qui EST un stub mais dont la cible n'a pas pu etre lue : on ne patche ni le stub
    // (5 octets ecraseraient l'instruction suivante si le motif est eb rel8) ni la fonction
    // (inconnue). Refus explicite plutot qu'un patch a l'aveugle.
    if (hook.hops == 0 &&
        StubName(reinterpret_cast<const unsigned char*>(hook.target)) != nullptr)
    {
        std::snprintf(why, whySize, "stub %s a l'entree mais cible illisible : rien de sur a patcher",
                      StubName(reinterpret_cast<const unsigned char*>(hook.target)));
        hook.voie = 0;
        return false;
    }

    // ---- voie 2 : prologue de la destination finale
    const auto* code     = reinterpret_cast<const unsigned char*>(hook.target);
    const int   readable = ReadableBytes(hook.target, kReadBytes);
    if (readable < EvDecode::kCoverBytes)
    {
        char hex[64] = {};
        FormatHex(code, readable > 0 ? readable : 0, hex, sizeof(hex));
        std::snprintf(why, whySize, "cible 0x%llx illisible (%d octets lisibles) [%s]",
                      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.target)),
                      readable, hex);
        hook.voie = 0;
        return false;
    }
    const int prologueBytes = readable < static_cast<int>(sizeof(hook.prologue))
                                  ? readable
                                  : static_cast<int>(sizeof(hook.prologue));
    std::memcpy(hook.prologue, code, static_cast<std::size_t>(prologueBytes));

    char decodeWhy[96] = {};
    if (!DecodePrologue(code, readable, &hook.copied, decodeWhy, sizeof(decodeWhy)))
    {
        char hex[64] = {};
        FormatHex(hook.prologue, prologueBytes, hex, sizeof(hex));
        std::snprintf(why, whySize, "PROLOGUE REFUSE (%s) [%s]", decodeWhy, hex);
        hook.voie = 0;
        return false;
    }
    std::memcpy(hook.saved, hook.target, static_cast<std::size_t>(hook.copied));

    hook.voie       = 2;
    hook.original   = BuildTrampoline(hook, why, whySize);
    if (hook.original == nullptr)
    {
        hook.voie = 0;
        return false;
    }
    if (!PatchEntry(hook, why, whySize))
    {
        VirtualFree(hook.original, 0, MEM_RELEASE);
        hook.original  = nullptr;
        hook.voie      = 0;
        return false;
    }
    hook.installed = true;
    RegisterCallTarget(hook.detour);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Detours
// ---------------------------------------------------------------------------------------------

using CreateEventWFn   = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);
using CreateEventExWFn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
using NtCreateEventFn  = LONG(NTAPI*)(HANDLE*, ULONG, void*, LONG, unsigned char);

void Record(int kind, std::uintptr_t key, HANDLE handle, bool nested);

HANDLE WINAPI DetourCreateEventW(LPSECURITY_ATTRIBUTES attributes, BOOL manual, BOOL initial,
                                 LPCWSTR name)
{
    auto original = reinterpret_cast<CreateEventWFn>(g_hooks[kKindCreateEventW].original);
    if (original == nullptr)
    {
        SetLastError(ERROR_INVALID_FUNCTION);
        return nullptr;
    }
    const auto site   = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    const bool nested = t_depth > 0;
    ++t_depth;
    const HANDLE handle = original(attributes, manual, initial, name);
    --t_depth;

    if (g_level.load(std::memory_order_relaxed) >= 1)
    {
        Record(kKindCreateEventW, site, handle, nested);
    }
    return handle; // handle inchange : aucun changement de comportement
}

HANDLE WINAPI DetourCreateEventExW(LPSECURITY_ATTRIBUTES attributes, LPCWSTR name, DWORD flags,
                                   DWORD access)
{
    auto original = reinterpret_cast<CreateEventExWFn>(g_hooks[kKindCreateEventExW].original);
    if (original == nullptr)
    {
        SetLastError(ERROR_INVALID_FUNCTION);
        return nullptr;
    }
    const auto site   = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    const bool nested = t_depth > 0;
    ++t_depth;
    const HANDLE handle = original(attributes, name, flags, access);
    --t_depth;

    if (g_level.load(std::memory_order_relaxed) >= 1)
    {
        Record(kKindCreateEventExW, site, handle, nested);
    }
    return handle;
}

// Pour NtCreateEvent le retour immediat est DANS kernel32/kernelbase : on remonte les trames
// jusqu'a la premiere qui n'appartient pas au noyau Windows, et c'est elle le vrai appelant.
std::uintptr_t CallerAboveKernel()
{
    if (g_capture == nullptr)
    {
        return reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    }
    void*          raw[6] = {};
    const unsigned short count = g_capture(1, 6, raw, nullptr);
    for (unsigned short i = 0; i < count; ++i)
    {
        const auto address = reinterpret_cast<std::uintptr_t>(raw[i]);
        std::uintptr_t base = 0;
        char           name[kNameChars] = {};
        if (!LookupModule(address, &base, name, kNameChars))
        {
            return address; // inconnue : on ne peut pas prouver que c'est le noyau
        }
        if (StartsWithNoCase(name, "kernel32") || StartsWithNoCase(name, "kernelbase") ||
            StartsWithNoCase(name, "ntdll") || StartsWithNoCase(name, "win32u"))
        {
            continue;
        }
        return address;
    }
    return count > 0 ? reinterpret_cast<std::uintptr_t>(raw[0])
                     : reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
}

LONG NTAPI DetourNtCreateEvent(HANDLE* handle, ULONG access, void* attributes, LONG type,
                               unsigned char initialState)
{
    auto original = reinterpret_cast<NtCreateEventFn>(g_hooks[kKindNtCreateEvent].original);
    if (original == nullptr)
    {
        return static_cast<LONG>(0xC0000001); // STATUS_UNSUCCESSFUL
    }
    const bool nested = t_depth > 0;
    std::uintptr_t site = 0;
    if (!nested)
    {
        site = CallerAboveKernel();
    }
    ++t_depth;
    const LONG status = original(handle, access, attributes, type, initialState);
    --t_depth;

    if (g_level.load(std::memory_order_relaxed) >= 1)
    {
        Record(kKindNtCreateEvent, site != 0 ? site : reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)),
               (handle != nullptr ? *handle : nullptr), nested);
    }
    return status;
}

// ---------------------------------------------------------------------------------------------
// Comptage
// ---------------------------------------------------------------------------------------------

// ---------------------------------------------------------------------------------------------
// Trames : 8 capturees, 6 ecrites, trame interne du detour ecartee
// ---------------------------------------------------------------------------------------------

// Base du PRX qui contient les detours. 0 = non identifiee : dans ce cas les trames sont
// ecrites telles quelles et [0] reste l'interieur du detour (dit dans le log et l'entete).
std::uintptr_t                  g_selfBase    = 0;
bool                            g_selfKnown   = false;
char                            g_selfText[256] = {};
std::atomic<unsigned long long> g_innerSkipped{0};

void CaptureStack(std::uintptr_t key);

// Une adresse de retour appartient a CE fichier objet si elle tombe a moins de kSelfWindow
// d'un des points d'entree ci-dessous (le detour, son jumeau Ex, celui de Nt, Record et
// CaptureStack). Aucune table de symboles, aucun nom code en dur : uniquement des adresses
// prises a l'edition de liens.
bool IsSelfFrame(std::uintptr_t address)
{
    if (!g_selfKnown || address == 0 || address < g_selfBase)
    {
        return false;
    }
    const std::uintptr_t anchors[] = {
        reinterpret_cast<std::uintptr_t>(&DetourCreateEventW),
        reinterpret_cast<std::uintptr_t>(&DetourCreateEventExW),
        reinterpret_cast<std::uintptr_t>(&DetourNtCreateEvent),
        reinterpret_cast<std::uintptr_t>(&Record),
        reinterpret_cast<std::uintptr_t>(&CaptureStack),
    };
    for (const std::uintptr_t anchor : anchors)
    {
        const std::uintptr_t lo = anchor > kSelfWindow ? anchor - kSelfWindow : 0;
        if (address >= lo && address <= anchor + kSelfWindow)
        {
            return true;
        }
    }
    return false;
}

// Localisation faite une seule fois, hors chemin chaud (installation du levier).
void LocateSelf()
{
    const std::uintptr_t anchors[] = {
        reinterpret_cast<std::uintptr_t>(&DetourCreateEventW),
        reinterpret_cast<std::uintptr_t>(&DetourCreateEventExW),
        reinterpret_cast<std::uintptr_t>(&DetourNtCreateEvent),
        reinterpret_cast<std::uintptr_t>(&Record),
        reinterpret_cast<std::uintptr_t>(&CaptureStack),
    };
    std::uintptr_t lo = anchors[0];
    std::uintptr_t hi = anchors[0];
    for (const std::uintptr_t anchor : anchors)
    {
        if (anchor < lo)
        {
            lo = anchor;
        }
        if (anchor > hi)
        {
            hi = anchor;
        }
    }
    std::uintptr_t base             = 0;
    char           name[kNameChars] = {};
    if (!LookupModule(lo, &base, name, sizeof(name)) || base == 0)
    {
        g_selfKnown = false;
        std::snprintf(g_selfText, sizeof(g_selfText),
                      "plage du detour NON identifiable : trames ecrites telles quelles, "
                      "[0] = interieur du detour (a ignorer)");
        return;
    }
    char place[160] = {};
    Label label{};
    ResolveLabel(hi, &label);
    FormatLabel(label, place, sizeof(place));
    g_selfBase  = base;
    g_selfKnown = true;
    std::snprintf(g_selfText, sizeof(g_selfText),
                  "trame interne ecartee (fenetre EvCount 0x%llx-0x%llx, au-dessus de %s) : "
                  "[0] = appelant reel, [1..%d] = au-dessus",
                  static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi), place,
                  kShownFrames - 1);
}

void CaptureStack(std::uintptr_t key)
{
    Label          frames[kStackFrames] = {};
    unsigned short captured             = 0;
    unsigned short inner                = 0;
    if (g_capture != nullptr)
    {
        void*          raw[kStackFrames] = {};
        // FramesToSkip = 1 : la trame 0 rendue est celle de Record (souvent inline dans le
        // detour), donc l'interieur du detour. Les trames de tete appartenant a ce fichier
        // objet sont ecartees pour que [0] soit l'appelant reel.
        const unsigned short count = g_capture(1, kStackFrames, raw, nullptr);
        const unsigned short got =
            count <= kStackFrames ? count : static_cast<unsigned short>(kStackFrames);
        bool leading = true;
        for (unsigned short i = 0; i < got && captured < kStackFrames; ++i)
        {
            const auto address = reinterpret_cast<std::uintptr_t>(raw[i]);
            // On garde toujours au moins une trame (inner + 1 < got) : une pile entierement
            // interne rendrait alors sa trame la plus profonde, jamais une pile vide.
            if (leading && inner + 1 < got && IsSelfFrame(address))
            {
                ++inner;
                continue;
            }
            leading = false;
            ResolveLabelHot(address, &frames[captured]);
            ++captured;
        }
        if (inner != 0)
        {
            g_innerSkipped.fetch_add(inner, std::memory_order_relaxed);
        }
    }
    Guard guard;
    if (!guard.held())
    {
        return;
    }
    Site* site = Find(key);
    if (site == nullptr)
    {
        return;
    }
    if (captured == 0)
    {
        site->capturing = false; // nouvel essai au prochain appel
        return;
    }
    for (unsigned short i = 0; i < captured; ++i)
    {
        site->stack[i] = frames[i];
    }
    site->frames = captured;
}

// Chemin chaud : appele depuis les detours, sur un fil de jeu.
void Record(int kind, std::uintptr_t key, HANDLE handle, bool nested)
{
    if (nested)
    {
        g_nested.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        g_total.fetch_add(1, std::memory_order_relaxed);
    }

    bool needLabel = false;
    bool needStack = false;
    {
        Guard guard;
        if (!guard.held())
        {
            g_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        Site* site = Slot(key);
        if (site == nullptr)
        {
            g_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (site->calls == 0 && site->dup == 0)
        {
            site->firstMs = ElapsedMs();
        }
        if (nested)
        {
            ++site->dup;
        }
        else
        {
            ++site->calls;
        }
        ++site->kind[kind];
        site->lastHandle = reinterpret_cast<std::uintptr_t>(handle);

        if (site->at.name[0] == 0 && site->labelTries < kLabelTries)
        {
            ++site->labelTries;
            needLabel = true;
        }
        if (site->frames == 0 && !site->capturing && g_capture != nullptr)
        {
            site->capturing = true;
            needStack      = true;
        }
    }

    // Hors verrou : resolution du module (verrou du loader) et capture de pile.
    if (needLabel)
    {
        Label label{};
        ResolveLabelHot(key, &label);
        Guard guard;
        if (guard.held())
        {
            Site* site = Find(key);
            if (site != nullptr && site->at.name[0] == 0 && label.name[0] != 0)
            {
                site->at = label;
            }
        }
    }
    if (needStack)
    {
        CaptureStack(key);
    }
}

// ---------------------------------------------------------------------------------------------
// Installation
// ---------------------------------------------------------------------------------------------

std::atomic<bool> g_installOnce{false};
std::atomic<bool> g_ntTried{false};

const char* KindName(int kind)
{
    switch (kind)
    {
        case kKindCreateEventW: return "cew";
        case kKindCreateEventExW: return "cex";
        case kKindNtCreateEvent: return "nt";
        default: return "?";
    }
}

bool Active(int kind, int mode)
{
    if (kind == kKindNtCreateEvent)
    {
        return mode >= 2;
    }
    return mode >= 1;
}

// Les detours doivent etre cables explicitement : sans cet appel, hook.detour resterait nul et
// le patch d'entree sauterait a l'adresse 0 (bug latent du commit 14884406df, jamais atteint
// parce que le decodage echouait avant).
void WireDetours()
{
    g_hooks[kKindCreateEventW].detour   = reinterpret_cast<void*>(&DetourCreateEventW);
    g_hooks[kKindCreateEventExW].detour = reinterpret_cast<void*>(&DetourCreateEventExW);
    g_hooks[kKindNtCreateEvent].detour  = reinterpret_cast<void*>(&DetourNtCreateEvent);
}

void LogHookLine(const Hook& hook, int mode)
{
    char hex[64] = {};
    FormatHex(hook.prologue, 16, hex, sizeof(hex));
    const auto entry = hook.stub != 0 ? hook.stub
                                      : reinterpret_cast<std::uintptr_t>(hook.target);
    if (hook.installed && hook.voie == 1)
    {
        std::fprintf(stderr,
                     "[ev] cible %s entree=0x%llx voie=1 (stub %s de %d o -> dest 0x%llx) "
                     "patch=e9 rel32 -> detour=0x%llx original=0x%llx mode=%d "
                     "(0 octet de prologue copie, stubs=%d)\n",
                     hook.fn, static_cast<unsigned long long>(entry),
                     StubName(reinterpret_cast<const unsigned char*>(hook.stub)), hook.stubBytes,
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.target)),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.detour)),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.original)),
                     mode, hook.hops);
        return;
    }
    if (hook.installed && hook.voie == 2)
    {
        std::fprintf(stderr,
                     "[ev] cible %s=0x%llx voie=2 (prologue) prologue=%s copie=%d "
                     "trampoline=0x%llx mode=%d (stubs=%d)\n",
                     hook.fn, static_cast<unsigned long long>(entry), hex, hook.copied,
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.original)),
                     mode, hook.hops);
        return;
    }
    if (hook.copied > 0 || hook.voie == 2)
    {
        std::fprintf(stderr, "[ev] cible %s=0x%llx prologue=%s mode=%d : non installe\n", hook.fn,
                     static_cast<unsigned long long>(entry), hex, mode);
        return;
    }
    std::fprintf(stderr, "[ev] cible %s entree=0x%llx mode=%d : non installe (aucun octet lu)\n",
                 hook.fn, static_cast<unsigned long long>(entry), mode);
}

// ---------------------------------------------------------------------------------------------
// Mode 3 : simulation. Meme resolution, meme decodage, meme calcul de patch - et AUCUNE
// ecriture : ni VirtualProtect, ni VirtualAlloc, ni memcpy en memoire de code, ni fil.
// ---------------------------------------------------------------------------------------------

void PlanOne(Hook& hook, int mode)
{
    Resolution resolution;
    if (!Resolve(hook, &resolution))
    {
        std::fprintf(stderr, "[ev] PLAN %-14s : REFUS avant resolution (%s)\n", hook.fn, resolution.why);
        return;
    }

    if (resolution.stub != 0 && resolution.stubBytes >= kStubPatchBytes)
    {
        const auto detour = reinterpret_cast<std::uintptr_t>(hook.detour);
        const bool reach  = InRel32(resolution.stub + kStubPatchBytes, detour);
        std::fprintf(stderr,
                     "[ev] PLAN %-14s voie=1 entree=0x%llx motif=\"%s\" (%d o) dest=0x%llx "
                     "patch=e9 rel32 (%d o, reste %d o en nop) -> detour=0x%llx portee=%s\n",
                     hook.fn, static_cast<unsigned long long>(resolution.stub),
                     StubName(reinterpret_cast<const unsigned char*>(resolution.stub)),
                     resolution.stubBytes, static_cast<unsigned long long>(resolution.cursor),
                     kStubPatchBytes, resolution.stubBytes - kStubPatchBytes,
                     static_cast<unsigned long long>(detour), reach ? "ok (+-2 Go)" : "HORS (relais requis)");
        if (!reach)
        {
            std::fprintf(stderr,
                         "[ev] PLAN %-14s relais : VirtualAlloc MEM_RESERVE|MEM_COMMIT RWX par pas de "
                         "64 Ko autour de 0x%llx, contenu=48 b8 %016llx ff e0 (NON alloue en mode 3)\n",
                         hook.fn, static_cast<unsigned long long>(resolution.stub),
                         static_cast<unsigned long long>(detour));
        }
        std::fprintf(stderr,
                     "[ev] PLAN %-14s original=0x%llx (appel direct, jamais le stub) ; prologue de "
                     "0x%llx non lu, non copie ; aucun trampoline ; stubs suivis=%d\n",
                     hook.fn, static_cast<unsigned long long>(resolution.cursor),
                     static_cast<unsigned long long>(resolution.cursor), resolution.hops);
        return;
    }
    if (resolution.stub != 0)
    {
        std::fprintf(stderr,
                     "[ev] PLAN %-14s stub %s de %d octets : trop court pour e9 rel32 (5 requises), "
                     "voie 2 sur la destination\n",
                     hook.fn, StubName(reinterpret_cast<const unsigned char*>(resolution.stub)),
                     resolution.stubBytes);
    }

    if (resolution.hops == 0 &&
        StubName(reinterpret_cast<const unsigned char*>(resolution.cursor)) != nullptr)
    {
        std::fprintf(stderr,
                     "[ev] PLAN %-14s : REFUS, stub %s a l'entree mais cible illisible (rien de sur "
                     "a patcher)\n",
                     hook.fn, StubName(reinterpret_cast<const unsigned char*>(resolution.cursor)));
        return;
    }
    const auto* code     = reinterpret_cast<const unsigned char*>(resolution.cursor);
    const int   readable = ReadableBytes(reinterpret_cast<const void*>(resolution.cursor), kReadBytes);
    char        hex[64]  = {};
    FormatHex(code, readable < 16 ? (readable > 0 ? readable : 0) : 16, hex, sizeof(hex));
    if (readable < EvDecode::kCoverBytes)
    {
        std::fprintf(stderr,
                     "[ev] PLAN %-14s voie=2 cible=0x%llx : REFUS, %d octet(s) lisibles seulement [%s]\n",
                     hook.fn, static_cast<unsigned long long>(resolution.cursor), readable, hex);
        return;
    }
    int  copied        = 0;
    char decodeWhy[160] = {};
    if (!DecodePrologue(code, readable, &copied, decodeWhy, sizeof(decodeWhy)))
    {
        std::fprintf(stderr, "[ev] PLAN %-14s voie=2 cible=0x%llx prologue=[%s] : REFUS (%s)\n",
                     hook.fn, static_cast<unsigned long long>(resolution.cursor), hex, decodeWhy);
        return;
    }
    std::fprintf(stderr,
                 "[ev] PLAN %-14s voie=2 cible=0x%llx prologue=[%s] copie=%d (>=12) "
                 "trampoline=VirtualAlloc RWX %d o + ff 25 imm64, patch=48 b8 imm64 ff e0 "
                 "(NON alloue, NON ecrit en mode 3)\n",
                 hook.fn, static_cast<unsigned long long>(resolution.cursor), hex, copied,
                 kTrampolineBytes);
}

void Plan()
{
    const int mode = g_level.load(std::memory_order_relaxed);
    WireDetours();
    std::fprintf(stderr, "[ev] PLAN : simulation seule (mode 3) - aucun octet ecrit, aucun detour installe\n");
    for (int kind = 0; kind < kKindCount; ++kind)
    {
        Hook& hook = g_hooks[kind];
        if (!Active(kind, mode))
        {
            std::fprintf(stderr, "[ev] PLAN %-14s : non arme (mode %d requis)\n", hook.fn,
                         kind == kKindNtCreateEvent ? 2 : 1);
            continue;
        }
        PlanOne(hook, mode);
    }
    std::fprintf(stderr,
                 "[ev] PLAN fin : 0 VirtualProtect, 0 VirtualAlloc, 0 ecriture, 0 fil, 0 atexit\n");
    std::fflush(stderr);
}

void Install()
{
    g_t0 = NowMs();

    if (const char* dir = std::getenv("APS5_LEVER_DIR"); dir != nullptr)
    {
        g_dir = dir;
    }
    if (const char* extra = std::getenv("APS5_EV_COUNT_RANGES"); extra != nullptr)
    {
        g_extra = extra;
    }

    if (HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll"); kernel32 != nullptr)
    {
        g_capture = reinterpret_cast<CaptureStackFn>(
            reinterpret_cast<void*>(GetProcAddress(kernel32, "RtlCaptureStackBackTrace")));
    }
    RefreshRanges();

    const int mode = g_level.load(std::memory_order_relaxed);
    WireDetours();
    std::fprintf(stderr,
                 "[ev] mode=%d | cibles : kernel32!CreateEventW, kernel32!CreateEventExW%s | "
                 "%d module(s) connu(s) | voie 1 = patch du stub (0 octet de prologue copie), "
                 "voie 2 = prologue + trampoline\n",
                 mode, mode >= 2 ? ", ntdll!NtCreateEvent" : " (ntdll!NtCreateEvent en mode 2)",
                 RangeCount());
    if (mode >= 3)
    {
        Plan();
        return;
    }

    // Une seule fois, hors chemin chaud : ou est ce fichier objet dans le PRX, pour ecarter
    // la trame du detour des piles capturees.
    LocateSelf();
    std::fprintf(stderr, "[ev] trames : capture %d, ecriture %d ; %s\n", kStackFrames,
                 kShownFrames, g_selfText);
    std::fflush(stderr);

    int installed = 0;
    for (int kind = 0; kind < kKindCount; ++kind)
    {
        Hook& hook = g_hooks[kind];
        if (!Active(kind, mode))
        {
            std::fprintf(stderr, "[ev] %s : non arme (mode %d requis pour ce detour)\n", hook.fn,
                         kind == kKindNtCreateEvent ? 2 : 1);
            continue;
        }
        char why[192] = {};
        if (InstallHook(hook, why, sizeof(why)))
        {
            ++installed;
            LogHookLine(hook, mode);
            continue;
        }
        if (hook.target != nullptr)
        {
            LogHookLine(hook, mode);
        }
        std::fprintf(stderr, "[ev] ECHEC: %s : %s\n", hook.fn, why);
    }

    g_hookReady = installed > 0;
    if (!g_hookReady)
    {
        std::fprintf(stderr, "[ev] ECHEC : aucun detour installe (voir ci-dessus), levier sans effet\n");
        return;
    }
    std::fprintf(stderr, "[ev] %d detour(s) installe(s) ; rapport toutes les 5 s ; fichier : %s\n",
                 installed,
                 g_dir.empty() ? "(APS5_LEVER_DIR absent)" : "evcount-<pid>.txt dans APS5_LEVER_DIR");
    std::fflush(stderr);
}

// Passage 1 -> 2 a chaud : le detour NtCreateEvent s'ajoute sans retoucher les autres.
// Une seule tentative (un refus est definitif : le prologue ne va pas changer en cours de run).
void TryInstallNt()
{
    Hook& hook = g_hooks[kKindNtCreateEvent];
    if (hook.installed || g_ntTried.exchange(true))
    {
        return;
    }
    char why[192] = {};
    const int mode = g_level.load(std::memory_order_relaxed);
    if (InstallHook(hook, why, sizeof(why)))
    {
        LogHookLine(hook, mode);
        std::fprintf(stderr, "[ev] mode 2 : ntdll!NtCreateEvent ajoute a chaud\n");
        std::fflush(stderr);
        return;
    }
    if (hook.target != nullptr)
    {
        LogHookLine(hook, mode);
    }
    std::fprintf(stderr, "[ev] ECHEC: %s : %s\n", hook.fn, why);
    std::fflush(stderr);
}

// ---------------------------------------------------------------------------------------------
// Rapport
// ---------------------------------------------------------------------------------------------

struct Row {
    std::uintptr_t     key;
    unsigned long long calls;
    unsigned long long dup;
    unsigned long long kind[kKindCount];
    unsigned long long firstMs;
    std::uintptr_t     lastHandle;
    Label              at;
    Label              stack[kStackFrames];
    unsigned short     frames;
};

int CollectTop(Row* rows, int capacity, unsigned long long* sites)
{
    int                count     = 0;
    unsigned long long siteCount = 0;
    Guard              guard;
    if (!guard.held())
    {
        *sites = g_used.load(std::memory_order_relaxed);
        return 0;
    }
    for (int i = 0; i < kSites; ++i)
    {
        const Site& site = g_sites[i];
        const unsigned long long weight = site.calls + site.dup;
        if (site.key == 0 || weight == 0)
        {
            continue;
        }
        ++siteCount;
        if (count == capacity && weight <= rows[capacity - 1].calls + rows[capacity - 1].dup)
        {
            continue;
        }
        int position = count < capacity ? count : capacity - 1;
        while (position > 0 && rows[position - 1].calls + rows[position - 1].dup < weight)
        {
            rows[position] = rows[position - 1];
            --position;
        }
        rows[position].key        = site.key;
        rows[position].calls      = site.calls;
        rows[position].dup        = site.dup;
        rows[position].firstMs    = site.firstMs;
        rows[position].lastHandle = site.lastHandle;
        rows[position].at         = site.at;
        rows[position].frames     = site.frames;
        for (int f = 0; f < kKindCount; ++f)
        {
            rows[position].kind[f] = site.kind[f];
        }
        for (int f = 0; f < kStackFrames; ++f)
        {
            rows[position].stack[f] = f < site.frames ? site.stack[f] : Label{};
        }
        if (count < capacity)
        {
            ++count;
        }
    }
    *sites = siteCount;
    return count;
}

double RatePerSecond(const Row& row)
{
    const double seconds = static_cast<double>(ElapsedMs() > row.firstMs ? ElapsedMs() - row.firstMs
                                                                        : 1)
                           / 1000.0;
    const double calls = static_cast<double>(row.calls + row.dup);
    return seconds > 0.0005 ? calls / seconds : calls * 2000.0;
}

void FormatRow(const Row& row, char* out, std::size_t size)
{
    char place[160] = {};
    FormatLabel(row.at, place, sizeof(place));
    std::size_t at = 0;
    at = AppendText(out, size, at, place);
    char detail[128] = {};
    std::snprintf(detail, sizeof(detail), " : %llu appels (%.1f/s)", row.calls + row.dup,
                  RatePerSecond(row));
    at = AppendText(out, size, at, detail);
    for (int kind = 0; kind < kKindCount; ++kind)
    {
        if (row.kind[kind] == 0)
        {
            continue;
        }
        std::snprintf(detail, sizeof(detail), " %s=%llu", KindName(kind), row.kind[kind]);
        at = AppendText(out, size, at, detail);
    }
    if (row.dup != 0)
    {
        std::snprintf(detail, sizeof(detail), " dup=%llu", row.dup);
        (void)AppendText(out, size, at, detail);
    }
}

// Ecriture des trames d'un site : une ligne par trame, module+offset, [0] = appelant reel.
// Meme texte pour stderr et pour le fichier (kShownFrames trames au plus).
void WriteFrames(std::FILE* out, const Row& row, const char* indent)
{
    const int shown = row.frames < kShownFrames ? row.frames : kShownFrames;
    for (int f = 0; f < shown; ++f)
    {
        char place[160] = {};
        FormatLabel(row.stack[f], place, sizeof(place));
        std::fprintf(out, "%s[%d] %s\n", indent, f, place);
    }
}

void WriteFile(const Row* rows, int count, unsigned long long total, unsigned long long sites)
{
    if (g_dir.empty())
    {
        if (!g_dirWarned)
        {
            std::fprintf(stderr, "[ev] APS5_LEVER_DIR absent : pas de fichier evcount-<pid>.txt\n");
            g_dirWarned = true;
        }
        return;
    }
    char path[MAX_PATH] = {};
    std::snprintf(path, sizeof(path), "%s\\evcount-%lu.txt", g_dir.c_str(),
                  static_cast<unsigned long>(GetCurrentProcessId()));
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr)
    {
        if (!g_dirWarned)
        {
            std::fprintf(stderr, "[ev] ECHEC d'ecriture : %s\n", path);
            g_dirWarned = true;
        }
        return;
    }
    const int mode = g_level.load(std::memory_order_relaxed);
    std::fprintf(file, "# evcount - levier 21 (ev-count) - pid=%lu - mode=%d - t=%.1f s\n",
                 static_cast<unsigned long>(GetCurrentProcessId()), mode,
                 static_cast<double>(ElapsedMs()) / 1000.0);
    std::fprintf(file, "# detour d'entree de fonction (SA-EVFIX) : voie 1 = e9 rel32 sur le stub "
                       "de kernel32 (aucun octet de prologue copie) ; voie 2 = prologue + trampoline. "
                       "Aucun IAT n'est lu.\n");
    for (int kind = 0; kind < kKindCount; ++kind)
    {
        const Hook& hook = g_hooks[kind];
        char        hex[64] = {};
        FormatHex(hook.prologue, 16, hex, sizeof(hex));
        const auto  entry   = hook.stub != 0 ? hook.stub
                                             : reinterpret_cast<std::uintptr_t>(hook.target);
        std::fprintf(file,
                     "# %-12s voie=%d entree=0x%llx cible=0x%llx prologue=%s original=0x%llx "
                     "copie=%d stubs=%d etat=%s\n",
                     hook.fn, hook.voie, static_cast<unsigned long long>(entry),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.target)),
                     hex,
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hook.original)),
                     hook.copied, hook.hops, hook.installed ? "installe" : "absent");
    }
    const int ranges = RangeCount();
    std::fprintf(file, "# modules connus : %d\n", ranges);
    const int active = g_rangesActive.load(std::memory_order_acquire);
    if (active >= 0)
    {
        for (int i = 0; i < g_rangeCount[active]; ++i)
        {
            const Range& range = g_ranges[active][i];
            std::fprintf(file, "#   %-32s 0x%llx-0x%llx\n", range.name,
                         static_cast<unsigned long long>(range.base),
                         static_cast<unsigned long long>(range.end));
        }
    }
    std::fprintf(file, "# trames : capture %d, ecriture %d, internes ecartees=%llu ; %s\n",
                 kStackFrames, kShownFrames,
                 g_innerSkipped.load(std::memory_order_relaxed),
                 g_selfText[0] != 0 ? g_selfText
                                    : "plage du detour inconnue : [0] = interieur du detour");
    std::fprintf(file, "total=%llu doublons=%llu sites=%llu table=%d skips=%llu t=%.1f s\n", total,
                 g_nested.load(std::memory_order_relaxed), sites, kSites,
                 g_skipped.load(std::memory_order_relaxed),
                 static_cast<double>(ElapsedMs()) / 1000.0);
    for (int i = 0; i < count; ++i)
    {
        char line[320] = {};
        FormatRow(rows[i], line, sizeof(line));
        std::fprintf(file, "%2d. %s premier a t=%.1f s\n", i + 1, line,
                     static_cast<double>(rows[i].firstMs) / 1000.0);
        WriteFrames(file, rows[i], "    ");
    }
    std::fclose(file);
}

// Resolution complete (loader compris) des lignes retenues : faite par le fil de rapport,
// jamais sur le chemin chaud.
void ResolveRows(Row* rows, int count)
{
    for (int i = 0; i < count; ++i)
    {
        if (rows[i].at.name[0] == 0)
        {
            ResolveLabel(rows[i].at.address, &rows[i].at);
        }
        for (int f = 0; f < rows[i].frames; ++f)
        {
            if (rows[i].stack[f].name[0] == 0)
            {
                ResolveLabel(rows[i].stack[f].address, &rows[i].stack[f]);
            }
        }
    }
}

void Report()
{
    Row                rows[kTopFile] = {};
    unsigned long long sites          = 0;
    int                count          = CollectTop(rows, kTopFile, &sites);
    const unsigned long long total    = g_total.load(std::memory_order_relaxed);
    const unsigned long long dup      = g_nested.load(std::memory_order_relaxed);
    ResolveRows(rows, count);

    std::fprintf(stderr, "[ev] total=%llu doublons=%llu sites=%llu t=%.1f s\n", total, dup, sites,
                 static_cast<double>(ElapsedMs()) / 1000.0);
    if (count == 0)
    {
        std::fprintf(stderr, "[ev] top%d : - (aucun evenement vu)\n", kTopStderr);
    }
    else
    {
        const int shown = count < kTopStderr ? count : kTopStderr;
        for (int i = 0; i < shown; ++i)
        {
            char line[320] = {};
            FormatRow(rows[i], line, sizeof(line));
            std::fprintf(stderr, "[ev] %2d. %s\n", i + 1, line);
            WriteFrames(stderr, rows[i], "[ev]      ");
        }
    }
    std::fflush(stderr);
    WriteFile(rows, count, total, sites);
}

void Loop()
{
    Arch::NameCurrentThread("ev-count");
    unsigned long long lastReport = NowMs();
    while (true)
    {
        Sleep(static_cast<DWORD>(kTickMs));
        if (g_exiting.load(std::memory_order_relaxed))
        {
            return;
        }
        if (g_level.load(std::memory_order_relaxed) < 1)
        {
            continue;
        }
        const unsigned long long now = NowMs();
        if (now - lastReport < static_cast<unsigned long long>(kPeriodMs))
        {
            continue;
        }
        lastReport = now;
        RefreshRanges(); // les modules charges evoluent : on rafraichit hors chemin chaud
        Report();
    }
}

void DumpAtExit()
{
    g_exiting.store(true);
    if (g_level.load(std::memory_order_relaxed) < 1 || !g_hookReady)
    {
        return;
    }
    Row                rows[kTopFile] = {};
    unsigned long long sites          = 0;
    const int          count          = CollectTop(rows, kTopFile, &sites);
    ResolveRows(rows, count);
    WriteFile(rows, count, g_total.load(std::memory_order_relaxed), sites);
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Point d'entree (Tune.cpp, slot 21)
// ---------------------------------------------------------------------------------------------

void Aps5EvCountSetLevel(int level)
{
    if (level < 0)
    {
        level = 0;
    }
    if (level > 3)
    {
        std::fprintf(stderr, "[ev] niveau %d inconnu, 3 (simulation) retenu\n", level);
        level = 3;
    }
    const int previous = g_level.exchange(level, std::memory_order_acq_rel);
    if (previous == level)
    {
        return;
    }
    if (level == 0)
    {
        if (g_hookReady)
        {
            std::fprintf(stderr, "[ev] levier 0 : comptage arrete (detour en place, sans effet de bord)\n");
            std::fflush(stderr);
        }
        return;
    }
    if (previous == 3 && level <= 2)
    {
        // Sortie de simulation : le mode 3 n'a rien installe, on installe pour de vrai.
        std::fprintf(stderr, "[ev] fin de simulation (mode 3 -> %d) : installation reelle\n", level);
        g_installOnce.store(false, std::memory_order_relaxed);
    }
    if (previous == 0 || (previous == 3 && level <= 2))
    {
        // Une seule installation, meme si deux changements de levier arrivent en meme temps.
        if (!g_installOnce.exchange(true))
        {
            Install();
            if (g_hookReady && std::atexit(&DumpAtExit) != 0)
            {
                std::fprintf(stderr, "[ev] atexit indisponible : seul le fichier periodique reste\n");
            }
        }
    }
    else if (g_hookReady)
    {
        if (level >= 3)
        {
            std::fprintf(stderr,
                         "[ev] mode 3 demande apres installation : simulation sans effet (les "
                         "detours restent en place, rien n'est retire)\n");
        }
        else
        {
            std::fprintf(stderr, "[ev] mode=%d (detours deja en place)\n", level);
            if (level == 2)
            {
                TryInstallNt();
            }
        }
    }
    if (g_hookReady && !g_started.exchange(true))
    {
        std::thread(&Loop).detach();
    }
}
