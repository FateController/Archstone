#include "ShadersPro.hpp"
#include "prx/libkernel/File/include/MenuF1.hpp"
#include <atomic>
#include "prx/libkernel/include/Api.hpp"
#include "prx/libc/include/Api.hpp"
#include <algorithm>
#include "prx/libc/include/HostThread.hpp"
#include <optional>
#include <cstdlib>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <deque>
#include <condition_variable>
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/FilesystemError.hpp"
#include "prx/libc/include/PreciseWait.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/WindowsVerbatimPath.hpp"
#include "prx/libkernel/Apr/include/AprCommandBuffer.hpp"
#include "prx/libkernel/Apr/include/AmmPool.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/File/include/NativeStat.hpp"
#include "prx/libkernel/Equeue/Equeue.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include "Paquet.hpp"
#endif

namespace {

constexpr int GUEST_ENOENT = 2;
constexpr int GUEST_EFAULT = 14;
constexpr int GUEST_ENOTSUP = 45;
constexpr int GUEST_EINVAL = 22;
constexpr int GUEST_ENAMETOOLONG = 63;

struct AprFile {
    std::filesystem::path path;
    std::uint64_t size;
    int iconId = -1;
    std::uint64_t date = 0;   // [paquet-0110] derniere modification, 0 inconnue
};

#ifdef _WIN32
// [icones-apr] (24/12) Suivi direct des 24 buttonicons/_ps5/ps4_*.ctxr lus par APR -> memoire partagee locale
// lue par libSceAgcDriver (IconesBoutons::MatchAprAddress), zero dependance NID.
namespace icones_apr {
struct Slot { std::uint64_t addr; std::uint64_t size; std::int32_t icon_id; std::int32_t pad; };
struct Table { std::atomic<std::uint32_t> write_idx; std::uint32_t reserved; Slot slots[128]; };
inline int MatchPath(const std::filesystem::path& p) {
    const auto fn = p.filename().string();
    if (fn.size() < 10 || fn.size() > 32) return -1;
    std::string lo;
    lo.reserve(fn.size());
    for (char c : fn) lo.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    if (lo.compare(0, 4, "ps4_") != 0 || lo.compare(lo.size() - 5, 5, ".ctxr") != 0) return -1;
    static constexpr const char* kNames[24] = {
        "ps4_button_circle.ctxr", "ps4_button_cross.ctxr", "ps4_button_square.ctxr", "ps4_button_triangle.ctxr",
        "ps4_dpad_d.ctxr", "ps4_dpad_l.ctxr", "ps4_dpad_lr.ctxr", "ps4_dpad_r.ctxr", "ps4_dpad_u.ctxr",
        "ps4_dpad_ud.ctxr", "ps4_l1.ctxr", "ps4_l2.ctxr", "ps4_l3.ctxr", "ps4_options.ctxr", "ps4_r1.ctxr",
        "ps4_r2.ctxr", "ps4_r3.ctxr", "ps4_share.ctxr", "ps4_stick_l.ctxr", "ps4_stick_r.ctxr",
        "ps4_touchpad.ctxr", "ps4_touchpad_left.ctxr", "ps4_touchpad_right.ctxr", "ps4_touchpad_swipe.ctxr"
    };
    for (int i = 0; i < 24; ++i) {
        if (lo == kNames[i]) return i;
    }
    return -1;
}
inline Table* GetTable() {
    static Table* tbl = []() -> Table* {
        char name[64];
        std::snprintf(name, sizeof(name), "Local\\ArchstoneBtnIcons_%lu", static_cast<unsigned long>(GetCurrentProcessId()));
        HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Table), name);
        if (!h) return nullptr;
        void* v = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Table));
        if (!v) { CloseHandle(h); return nullptr; }
        std::memset(v, 0, sizeof(Table));
        return static_cast<Table*>(v);
    }();
    return tbl;
}
// [mondes-0114] Le monde dont le jeu lit la carte (mXX_YY_ZZ_WW.arealoadlist -> 0xXXYYZZWW), pour le moteur (SceneTags::Enter) : `reserved`.
inline std::uint32_t NoterMonde(const std::filesystem::path& p) {
    constexpr std::wstring_view kFin = L".arealoadlist";
    const std::wstring& n = p.native();
    if (n.size() < kFin.size() + 12 || n.compare(n.size() - kFin.size(), kFin.size(), kFin) != 0) return 0;
    const wchar_t* c = n.data() + n.size() - kFin.size() - 12;   // mXX_YY_ZZ_WW
    if (c[0] != L'm') return 0;
    std::uint32_t monde = 0;
    for (const int i : {1, 2, 4, 5, 7, 8, 10, 11}) {
        if (c[i] < L'0' || c[i] > L'9') return 0;
        monde = monde << 4u | static_cast<std::uint32_t>(c[i] - L'0');
    }
    if (auto* tbl = GetTable(); tbl != nullptr && monde != 0) __atomic_store_n(&tbl->reserved, monde, __ATOMIC_RELEASE);
    return monde;
}
inline void NoterLecture(int iconId, std::uint64_t offset, std::uint64_t size, std::uint64_t dest) {
    if (iconId < 0 || iconId >= 24 || size < 0x4000u) return;
    if (auto* tbl = GetTable()) {
        const std::uint32_t idx = tbl->write_idx.fetch_add(1, std::memory_order_acq_rel);
        tbl->slots[idx & 127u] = {dest, size, iconId, 0};
        static std::atomic<std::uint32_t> logged_mask {0};
        if ((logged_mask.fetch_or(1u << iconId, std::memory_order_relaxed) & (1u << iconId)) == 0) {
            std::fprintf(stderr, "[icones-apr] lu id=%d off=0x%llx size=0x%llx -> 0x%llx\n",
                         iconId, static_cast<unsigned long long>(offset),
                         static_cast<unsigned long long>(size), static_cast<unsigned long long>(dest));
            std::fflush(stderr);
        }
    }
}
}   // namespace icones_apr
#endif

std::mutex& g_filesLock = *new std::mutex();
// [apr-async] (Claude, 08/12) piles des fils du jeu au Nexus : un fil BPE bloque 92 % dans sceKernelAprSubmitCommandBuffer
// -> _readFile (lecture executee DANS le fil appelant), un autre 99 % dans sceKernelAprResolveFilepathsToIdsAndFileSizes.
// Sur PS5 la soumission APR est asynchrone. APS5_APR_ASYNC=1 : toujours passer par le fil de la file.
// APS5_APR_RESOLVE_CACHE=1 : chemin invite deja resolu -> id et taille sans refaire la resolution hote.
static bool Aps5AprAsync() { static const bool on = [] { const char* v = std::getenv("APS5_APR_ASYNC"); return v != nullptr && std::atoi(v) != 0; }(); return on; }
static bool Aps5AprResolveCache() { static const bool on = [] { const char* v = std::getenv("APS5_APR_RESOLVE_CACHE"); return v != nullptr && std::atoi(v) != 0; }(); return on; }
std::unordered_map<std::string, std::pair<std::uint32_t, std::uint64_t>>& g_resolveCache = *new std::unordered_map<std::string, std::pair<std::uint32_t, std::uint64_t>>();
std::vector<AprFile>& g_files = *new std::vector<AprFile>();
std::unordered_map<std::string, std::uint32_t>& g_idsByPath = *new std::unordered_map<std::string, std::uint32_t>();

// File sizes by directory, listed on first use. Titles resolve thousands of package paths at startup,
// and one size query per path took over 20 s; a listing costs one directory read. Names are compared
// case-insensitively, like the host file system.
std::mutex& g_directoriesLock = *new std::mutex();
struct FileFacts { std::uint64_t size = 0, date = 0; };
std::unordered_map<std::string, std::unordered_map<std::string, FileFacts>>& g_directories = *new std::unordered_map<std::string, std::unordered_map<std::string, FileFacts>>();

std::string _foldCase(std::string text) {
    for (auto& character : text) {
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    }
    return text;
}

std::filesystem::path _hostPath(const std::filesystem::path& path) {
    std::error_code error;
    auto verbatim = NativeVerbatimPath_nid_no_patch(path, error);
    return error ? path : verbatim;
}

bool _fileSize(const std::filesystem::path& path, std::uint64_t& bytes, std::uint64_t& date) {
    date = 0;
    {
        std::lock_guard lock(g_directoriesLock);
        const auto directory = _foldCase(path.parent_path().string());
        auto listed = g_directories.find(directory);
        if (listed == g_directories.end()) {
            std::unordered_map<std::string, FileFacts> sizes;
#ifdef _WIN32
            // The find data carries each size; std::filesystem would query every entry again.
            WIN32_FIND_DATAW entry{};
            const HANDLE find = FindFirstFileExW((_hostPath(path.parent_path()) / L"*").c_str(), FindExInfoBasic, &entry, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (find != INVALID_HANDLE_VALUE) {
                do {
                    if ((entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) continue;
                    const auto size = (static_cast<std::uint64_t>(entry.nFileSizeHigh) << 32u) | entry.nFileSizeLow;
                    const auto modified = (static_cast<std::uint64_t>(entry.ftLastWriteTime.dwHighDateTime) << 32u) | entry.ftLastWriteTime.dwLowDateTime;
                    sizes.emplace(_foldCase(std::filesystem::path(entry.cFileName).string()), FileFacts{size, modified});
                } while (FindNextFileW(find, &entry));
                FindClose(find);
            }
#else
            std::error_code error;
            for (std::filesystem::directory_iterator it(path.parent_path(), error), end; !error && it != end; it.increment(error)) {
                std::error_code entryError;
                if (!it->is_regular_file(entryError)) continue;
                const auto size = it->file_size(entryError);
                if (!entryError) sizes.emplace(_foldCase(it->path().filename().string()), FileFacts{size, 0});
            }
#endif
            listed = g_directories.emplace(directory, std::move(sizes)).first;
        }
        if (const auto file = listed->second.find(_foldCase(path.filename().string())); file != listed->second.end()) {
            bytes = file->second.size;
            date = file->second.date;
            return true;
        }
    }
    // Not in the listing (created since, or an unusual name): ask the file system directly.
    std::error_code error;
    if (!std::filesystem::is_regular_file(_hostPath(path), error)) return false;
    FileStat stat{};
    File::FillFileStat(path, &stat);
    bytes = static_cast<std::uint64_t>(stat.st_size);
    return true;
}

int _fail(int guestErrno) {
    *__error_nid_postfix() = guestErrno;
    return -1;
}

#ifdef _WIN32
// [lecture-vive] (24/12) Architecture 2 etages 100% sure (zero HostWrite concurrent -> zero risque BSOD) :
//   1) Cache poignees LRU 2048 (CloseHandle hors verrou) + fin de fichier propre sans repli std::ifstream ;
//   2) Avance : chauffe connus (fichiers-lus.txt) EN PREMIER, puis demandes en LIFO (niveau en cours), et pre-charge
//      les petits fichiers <= 64 Kio (57 % du jeu) dans un cache RAM hote borne a 256 Mio ;
//   3) Pipeline 2 etages : 6 fils lisent UNIQUEMENT en RAM hote (budget 128 Mio), puis 1 SEUL fil de validation
//      ordonne FIFO fait GuestArena::HostWrite + memcpy (quelques us) + WriteAddress/EventQueue.
namespace lecture {
bool On() { static const bool on = [] { const char* v = std::getenv("ARCHSTONE_LECTURE_VIVE"); return v == nullptr || v[0] != '0'; }(); return on; }
bool ParSubOn() { static const bool on = [] { const char* v = std::getenv("ARCHSTONE_LECTURE_PAR"); return On() && (v == nullptr || v[0] != '0'); }(); return on; }
inline std::atomic<std::uint64_t> g_hits {0}, g_misses {0}, g_ram_hits {0}, g_replis {0}, g_sub_par {0}, g_sub_inflight_max {0}, g_wait_calls {0};
// [paquet-0110] les petits fichiers du jeu dans un seul (Paquet.hpp)
// (dans son propre dossier : « vider le cache » renomme celui des shaders, et l'archive, jusqu'a 3 Gio, y resterait en double)
paquet::Paquet& petits() {
    static paquet::Paquet& p = *new paquet::Paquet([] { const wchar_t* d = _wgetenv(L"ARCHSTONE_PAQUET_DOSSIER"); return std::wstring(d != nullptr && *d != 0 ? d : L"_PipelineCache"); }());
    return p;
}
inline std::atomic<std::uint64_t> g_paquet_hits {0}, g_avance_ouverts {0};
using Poignee = std::shared_ptr<void>;
Poignee Ouvert(std::uint32_t id, const std::filesystem::path& chemin) {
    constexpr std::size_t MaxPoignees = 2048;
    struct Entree {
        Poignee poignee;
        std::list<std::uint32_t>::iterator ordre;
    };
    static std::mutex& verrou = *new std::mutex();
    static auto& lru = *new std::list<std::uint32_t>();
    static auto& tous = *new std::unordered_map<std::uint32_t, Entree>();
    {
        std::lock_guard garde(verrou);
        if (const auto deja = tous.find(id); deja != tous.end()) {
            lru.splice(lru.begin(), lru, deja->second.ordre);
            g_hits.fetch_add(1, std::memory_order_relaxed);
            return deja->second.poignee;
        }
    }
    const HANDLE h = CreateFileW(_hostPath(chemin).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    Poignee p(h, [](void* raw) { if (raw != nullptr && raw != INVALID_HANDLE_VALUE) CloseHandle(static_cast<HANDLE>(raw)); });
    g_misses.fetch_add(1, std::memory_order_relaxed);
    std::vector<Poignee> aFermer;
    {
        std::lock_guard garde(verrou);
        if (const auto deja = tous.find(id); deja != tous.end()) {
            lru.splice(lru.begin(), lru, deja->second.ordre);
            return deja->second.poignee;
        }
        while (tous.size() >= MaxPoignees && !lru.empty()) {
            const auto oldId = lru.back();
            lru.pop_back();
            if (const auto it = tous.find(oldId); it != tous.end()) {
                aFermer.push_back(std::move(it->second.poignee));
                tous.erase(it);
            }
        }
        lru.push_front(id);
        tous.emplace(id, Entree{p, lru.begin()});
    }
    return p;   // aFermer detruit hors verrou -> CloseHandle jamais sous mutex
}
bool Lire(HANDLE h, std::uint64_t offset, char* vers, std::uint64_t taille, std::uint64_t tailleFichier) {
    constexpr std::uint64_t Bloc = 1024u * 1024u;
    static thread_local std::vector<char> tampon;
    if (tampon.size() < std::min(taille, Bloc)) tampon.resize(static_cast<std::size_t>(std::min(taille, Bloc)));
    for (std::uint64_t lu = 0; lu < taille;) {
        const auto voulu = static_cast<DWORD>(std::min(taille - lu, Bloc));
        OVERLAPPED ou {};
        ou.Offset = static_cast<DWORD>(offset + lu); ou.OffsetHigh = static_cast<DWORD>((offset + lu) >> 32u);
        DWORD recu = 0;
        if (ReadFile(h, tampon.data(), voulu, &recu, &ou) == 0) {
            if (GetLastError() == ERROR_HANDLE_EOF && offset + lu >= tailleFichier) {
                std::memset(vers + lu, 0, static_cast<std::size_t>(taille - lu));
                return true;
            }
            return false;
        }
        if (recu != 0) std::memcpy(vers + lu, tampon.data(), recu);
        lu += recu;
        if (recu != voulu) {
            if (offset + lu >= tailleFichier) {
                std::memset(vers + lu, 0, static_cast<std::size_t>(taille - lu));
                return true;
            }
            return false;
        }
    }
    return true;
}
// Cache RAM hote borne (256 Mio) pour petits fichiers <= 64 Kio pre-charges par Avance (57 % des fichiers du jeu).
struct CacheRam {
    static constexpr std::size_t MaxOctets = 256u * 1024u * 1024u;
    static constexpr std::size_t MaxFichier = 64u * 1024u;
    struct Bloc { std::vector<char> donnees; std::list<std::string>::iterator ordre; };
    std::mutex m;
    std::list<std::string> lru;
    std::unordered_map<std::string, Bloc> map;
    std::size_t octets = 0;
    void Poser(const std::string& cle, std::vector<char>&& data) {
        if (data.empty() || data.size() > MaxFichier) return;
        std::lock_guard l(m);
        if (map.contains(cle)) return;
        while (octets + data.size() > MaxOctets && !lru.empty()) {
            const auto& vieux = lru.back();
            if (const auto it = map.find(vieux); it != map.end()) { octets -= it->second.donnees.size(); map.erase(it); }
            lru.pop_back();
        }
        const auto n = data.size();
        lru.push_front(cle);
        map.emplace(cle, Bloc{std::move(data), lru.begin()});
        octets += n;
    }
    bool LireDepuis(const std::string& cle, std::uint64_t offset, char* vers, std::uint64_t taille) {
        std::lock_guard l(m);
        const auto it = map.find(cle);
        if (it == map.end()) return false;
        const auto& d = it->second.donnees;
        const std::uint64_t dispo = offset < d.size() ? std::min<std::uint64_t>(taille, d.size() - offset) : 0;
        if (dispo != 0) std::memcpy(vers, d.data() + offset, static_cast<std::size_t>(dispo));
        if (dispo < taille) std::memset(vers + dispo, 0, static_cast<std::size_t>(taille - dispo));
        lru.splice(lru.begin(), lru, it->second.ordre);
        g_ram_hits.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
};
CacheRam& cacheRam() { static CacheRam& c = *new CacheRam(); return c; }
// [calme-0110] Les ouvertures en avance ne servent qu'aux chargements. Avant, la file des fichiers seulement NOMMES par le jeu
// (jusqu'a 65 536) continuait a se vider pendant la partie : l'antivirus analysait chacun, deux coeurs pris en continu (partie21, 27/12).
// ARCHSTONE_OUVRE_CALME=0 : comme avant.
std::atomic<std::uint64_t> g_octets_lus {0};
struct Calme {
    using Horloge = std::chrono::steady_clock;
    static constexpr double DebitChargement = 60.0 * 1048576.0;   // octets par seconde ; une partie en lit bien moins
    const bool actif = [] { const char* v = std::getenv("ARCHSTONE_OUVRE_CALME"); return v == nullptr || v[0] != '0'; }();
    const Horloge::time_point depart = Horloge::now();
    Horloge::time_point repere = depart, finCharge = depart + std::chrono::seconds(60);   // le demarrage compte comme un chargement
    std::uint64_t avant = 0;
    bool Permis() {   // appele sous Avance::verrou
        if (!actif) return true;
        const auto t = Horloge::now();
        if (const double s = std::chrono::duration<double>(t - repere).count(); s >= 1.0) {
            const auto o = g_octets_lus.load(std::memory_order_relaxed);
            if (static_cast<double>(o - avant) / s >= DebitChargement) finCharge = std::max(finCharge, t + std::chrono::seconds(3));
            avant = o; repere = t;
        }
        return t < finCharge;
    }
};
// [ouvre-avance] (24/12) 6 fils basse priorite : connus (fichiers-lus.txt) EN PREMIER sans pause (~3 s),
// puis demandes (_resolve) en LIFO (dernier niveau nomme en priorite), + pre-chargement RAM des <= 64 Kio.
struct Avance {
    std::mutex verrou;
    std::condition_variable reveil;
    std::deque<std::pair<std::uint32_t, std::filesystem::path>> demandes;
    std::vector<std::string> connus;
    std::size_t prochain = 0;
    std::unordered_map<std::string, bool> notes;
    std::size_t nonFlushes = 0;
    std::atomic<std::uint64_t> faits {0};
    bool actif = false;
    Calme calme;
    // [lus-monde-0114] Les fichiers lus, notes par monde (_PipelineCache/lus-<monde>.txt ; 00000000 : avant tout monde). Au demarrage, ceux
    // de TOUS les mondes deja vus etaient ouverts d'avance (130 000 : disque et antivirus pris 60 a 70 s pendant que le jeu se charge).
    // Maintenant : ceux d'avant tout monde, puis, des que le jeu lit la carte d'un monde, ceux de ce monde-la. Un monde sans liste :
    // rien (ARCHSTONE_LUS_SANS_LISTE=1 : la liste de tous, comme avant). ARCHSTONE_LUS_MONDE=0 : comme avant partout.
    const bool parMonde = [] { const char* v = std::getenv("ARCHSTONE_LUS_MONDE"); return v == nullptr || v[0] != '0'; }();
    const bool toutSansListe = [] { const char* v = std::getenv("ARCHSTONE_LUS_SANS_LISTE"); return v != nullptr && v[0] == '1'; }();
    std::uint32_t voulu = 0, monde = 0;          // (sous verrou) le monde signale, celui de `ici`
    std::unordered_set<std::string> ici, ouverts;   // la liste de `monde` ; deja ouverts d'avance cette fois
    std::ofstream suiteIci;
    std::size_t iciNonFlushes = 0;
    std::chrono::steady_clock::time_point debutListe = std::chrono::steady_clock::now();
    static std::string NomListe(std::uint32_t id) { char n[64]; std::snprintf(n, sizeof n, "_PipelineCache/lus-%08x.txt", id); return n; }
    static std::vector<std::string> LireListe(const std::string& nom) {
        std::vector<std::string> l;
        if (std::ifstream f(nom); f) for (std::string t; std::getline(f, t);) if (!t.empty()) l.push_back(std::move(t));
        return l;
    }
    void Prendre(std::uint32_t id, std::vector<std::string>&& liste) {   // sous verrou (ou avant les fils)
        monde = id;
        ici.clear();
        suiteIci = std::ofstream(NomListe(id), std::ios::app);
        iciNonFlushes = 0;
        std::vector<std::string> a;
        for (auto& t : liste) if (ici.insert(t).second && !ouverts.contains(t)) a.push_back(std::move(t));
        // [lus-monde2-0114] Un monde encore sans liste : rien n'est ouvert d'avance (le jeu ouvre ce qu'il lit, comme chez un joueur neuf). La
        // liste de tous les mondes y prenait l'antivirus 60 a 70 s : robot du 28/12, 106 s jusqu'au jeu contre 40, pire image 1 094 ms contre 31.
        if (ici.empty() && toutSansListe) {
            for (const auto& [t, oui] : notes) if (!ouverts.contains(t)) a.push_back(t);
        }
        connus = std::move(a);
        prochain = 0;
        debutListe = std::chrono::steady_clock::now();
        calme.finCharge = std::max(calme.finCharge, debutListe + std::chrono::seconds(60));   // un monde se charge
    }
    bool enPause = false;
    std::uint64_t epargnes = 0;
    Avance() {
        const char* v = std::getenv("ARCHSTONE_OUVRE_AVANCE");
        if (!On() || (v != nullptr && v[0] == '0')) return;
        actif = true;
        if (std::ifstream liste("_PipelineCache/fichiers-lus.txt"); liste) for (std::string l; std::getline(liste, l);) if (!l.empty() && notes.emplace(l, true).second) connus.push_back(l);
        if (parMonde) {
            if (auto l = LireListe(NomListe(0)); !l.empty()) Prendre(0, std::move(l));
            else {   // premiere fois
                suiteIci = std::ofstream(NomListe(0), std::ios::app);
                if (!toutSansListe) connus.clear();
            }
        }
        for (int i = 0; i < 6; ++i) std::thread([this, i] { Travail(i == 0); }).detach();
    }
    static void Chauffer(HANDLE h, const std::string& cle) {
        LARGE_INTEGER sz {};
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && static_cast<std::size_t>(sz.QuadPart) <= CacheRam::MaxFichier) {
            std::vector<char> buf(static_cast<std::size_t>(sz.QuadPart));
            DWORD recu = 0;
            if (ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &recu, nullptr) != 0 && recu == buf.size()) {
                cacheRam().Poser(cle, std::move(buf));
            }
        }
    }
    // [calme-0110] Un seul fil pour les fichiers seulement nommes : a six, l'antivirus etait noye et les vraies lectures du jeu attendaient
    // (24 000 ouvertures inutiles pendant un seul changement de monde, 27/12 14h36). `nommes` : ce fil-la.
    void Travail(bool nommes) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            std::pair<std::uint32_t, std::filesystem::path> d; std::string connu; bool dernier = false;
            {
                std::unique_lock l(verrou);
                reveil.wait(l, [&] { return prochain < connus.size() || (nommes && (!demandes.empty() || voulu != monde)); });
                if (nommes && voulu != monde) {   // [lus-monde-0114]
                    const auto id = voulu;
                    l.unlock();
                    auto liste = LireListe(NomListe(id));
                    l.lock();
                    const auto n = liste.size();
                    Prendre(id, std::move(liste));
                    std::fprintf(stderr, "[lus-monde] %08x : %zu fichiers notes, %zu a ouvrir\n", id, n, connus.size());
                    l.unlock();
                    reveil.notify_all();
                    continue;
                }
                if (!calme.Permis()) {
                    if (!enPause) { enPause = true; std::fprintf(stderr, "[calme-0110] ouvertures en avance suspendues : %zu connus et %zu nommes restent, %llu faites, %llu deja connus epargnes\n", connus.size() - prochain, demandes.size(), static_cast<unsigned long long>(faits.load()), static_cast<unsigned long long>(epargnes)); }
                    l.unlock();
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    continue;
                }
                enPause = false;
                if (prochain < connus.size()) { connu = connus[prochain++]; dernier = prochain == connus.size(); if (parMonde) ouverts.insert(connu); }
                else { d = std::move(demandes.back()); demandes.pop_back(); }   // LIFO : niveau courant d'abord
            }
            if (!connu.empty()) {
                if (petits().Contient(paquet::Nom(connu))) {}   // [paquet-0110] lu dans l'archive : rien a ouvrir
                else if (const HANDLE h = CreateFileA(connu.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr); h != INVALID_HANDLE_VALUE) {
                    g_avance_ouverts.fetch_add(1, std::memory_order_relaxed);
                    Chauffer(h, connu);
                    CloseHandle(h);
                }
                if (dernier) { std::lock_guard l(verrou); std::fprintf(stderr, "[ouvre-avance] %zu fichiers connus verifies en %.1f s\n", connus.size(), std::chrono::duration<double>(std::chrono::steady_clock::now() - debutListe).count()); }
                continue;
            }
            if (const HANDLE h = CreateFileW(_hostPath(d.second).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr); h != INVALID_HANDLE_VALUE) {
                Chauffer(h, d.second.string());
                CloseHandle(h);
            }
            ++faits;
        }
    }
    void Nommer(std::uint32_t id, const std::filesystem::path& p) {
        if (!actif) return;
        {
            std::lock_guard l(verrou);
            // [calme-0110] Un fichier seulement nomme n'est plus ouvert d'avance : meme a un seul fil, l'antivirus qui l'analyse fait attendre
            // les vraies lectures (banc-tempete : 99 % a 47 ms contre 1,7). Les fichiers deja lus une fois sont ouverts au demarrage.
            if (calme.actif) { ++epargnes; return; }
            if (demandes.size() >= 65536) demandes.pop_front();
            demandes.emplace_back(id, p);
        }
        reveil.notify_all();   // un seul des six fils prend les nommes
    }
    void Lu(const std::filesystem::path& p) {   // retenu pour la prochaine fois (flush groupe par 256)
        const auto id = icones_apr::NoterMonde(p);   // [mondes-0114]
        if (!actif) return;
        std::lock_guard l(verrou);
        if (parMonde && id != 0 && id != voulu) { voulu = id; reveil.notify_all(); }
        const auto t = p.string();
        if (parMonde && voulu == monde && ici.insert(t).second) {
            suiteIci << t << '\n';
            if (++iciNonFlushes >= 256) { iciNonFlushes = 0; suiteIci.flush(); }
        }
        if (!notes.emplace(t, true).second) return;
        static std::ofstream suite("_PipelineCache/fichiers-lus.txt", std::ios::app);
        suite << t << '\n';
        if (++nonFlushes >= 256) { nonFlushes = 0; suite.flush(); }
    }
};
Avance& avance() { static Avance& a = *new Avance(); return a; }
struct Mesure {   // temps passe dans les lectures, tous fils confondus
    std::chrono::steady_clock::time_point debut = std::chrono::steady_clock::now();
    std::uint64_t octets;
    explicit Mesure(std::uint64_t n) : octets(n) {}
    ~Mesure() {
        static std::atomic<std::uint64_t> total {0}, nombre {0}, micros {0};
        static std::atomic<std::int64_t> dernier {0};
        const auto fin = std::chrono::steady_clock::now();
        g_octets_lus.fetch_add(octets, std::memory_order_relaxed);   // [calme-0110]
        total += octets; ++nombre; micros += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(fin - debut).count());
        const auto t = std::chrono::duration_cast<std::chrono::milliseconds>(fin.time_since_epoch()).count();
        auto avant = dernier.load();
        if (t - avant < 5000 || !dernier.compare_exchange_strong(avant, t)) return;
        const auto o = total.exchange(0), n = nombre.exchange(0), us = micros.exchange(0);
        const auto hits = g_hits.exchange(0), misses = g_misses.exchange(0), rh = g_ram_hits.exchange(0), replis = g_replis.exchange(0);
        const auto spar = g_sub_par.exchange(0), smax = g_sub_inflight_max.exchange(0), waits = g_wait_calls.exchange(0);
        std::fprintf(stderr, "[lecture] %.1f Mio, %llu lectures, %.0f ms dedans, en %.1f s (cache=%llu/%llu ram=%llu repli=%llu subpar=%llu inflight=%llu waits=%llu paquet=%llu avance=%llu)\n",
            double(o) / 1048576.0, static_cast<unsigned long long>(n), double(us) / 1000.0,
            avant == 0 ? 0.0 : double(t - avant) / 1000.0,
            static_cast<unsigned long long>(hits), static_cast<unsigned long long>(hits + misses),
            static_cast<unsigned long long>(rh), static_cast<unsigned long long>(replis),
            static_cast<unsigned long long>(spar), static_cast<unsigned long long>(smax), static_cast<unsigned long long>(waits),
            static_cast<unsigned long long>(g_paquet_hits.exchange(0)), static_cast<unsigned long long>(g_avance_ouverts.exchange(0)));
        static std::atomic<unsigned> dits {0};
        if (dits.fetch_add(1) % 6 == 5) petits().Dire();
    }
};
// Etage 1+2 : 6 fils de lecture en RAM hote (zero HostWrite/VirtualProtect), puis 1 SEUL fil de validation FIFO.
struct LectureHote {
    Apr::ReadFileCommand cmd;
    std::vector<char> data;
    bool ok = false;
};
struct LotPipeline {
    std::vector<std::uint8_t> commands;
    std::vector<LectureHote> lectures;
    std::uint32_t id = 0;
    std::size_t octetsReserves = 0;
    bool pret = false;
    void (*valider)(LotPipeline&) = nullptr;
};
struct PipelineLecture {
    static constexpr int N = 6;
    static constexpr std::size_t BudgetMax = 128u * 1024u * 1024u;
    std::mutex m;
    std::condition_variable cv_io, cv_commit, cv_budget, cv_vide;
    std::deque<std::shared_ptr<LotPipeline>> fileIo;
    std::deque<std::shared_ptr<LotPipeline>> fileCommit;
    std::size_t budgetUtilise = 0;
    std::size_t actifs = 0;
    void (*lireHote)(LotPipeline&) = nullptr;
    PipelineLecture() {
        for (int i = 0; i < N; ++i) std::thread([this] {
            for (;;) {
                std::shared_ptr<LotPipeline> lot;
                void (*fn)(LotPipeline&) = nullptr;
                {
                    std::unique_lock l(m);
                    cv_io.wait(l, [&] { return !fileIo.empty(); });
                    lot = std::move(fileIo.front());
                    fileIo.pop_front();
                    fn = lireHote;
                }
                if (fn != nullptr) fn(*lot);
                {
                    std::lock_guard l(m);
                    lot->pret = true;
                }
                cv_commit.notify_one();
            }
        }).detach();
        std::thread([this] {
            for (;;) {
                std::shared_ptr<LotPipeline> lot;
                {
                    std::unique_lock l(m);
                    cv_commit.wait(l, [&] { return !fileCommit.empty() && fileCommit.front()->pret; });
                    lot = std::move(fileCommit.front());
                    fileCommit.pop_front();
                }
                if (lot->valider != nullptr) lot->valider(*lot);
                const auto lib = lot->octetsReserves;
                lot->lectures.clear();
                {
                    std::lock_guard l(m);
                    budgetUtilise -= lib;
                    --actifs;
                    if (actifs == 0 && fileCommit.empty()) cv_vide.notify_all();
                }
                cv_budget.notify_all();
            }
        }).detach();
    }
    void Soumettre(std::shared_ptr<LotPipeline> lot, void (*fnLire)(LotPipeline&)) {
        const auto besoin = lot->octetsReserves;
        {
            std::unique_lock l(m);
            cv_budget.wait(l, [&] { return budgetUtilise == 0 || budgetUtilise + besoin <= BudgetMax; });
            lireHote = fnLire;
            budgetUtilise += besoin;
            ++actifs;
            const std::uint64_t cur = actifs;
            std::uint64_t prev = g_sub_inflight_max.load(std::memory_order_relaxed);
            while (cur > prev && !g_sub_inflight_max.compare_exchange_weak(prev, cur, std::memory_order_relaxed)) {}
            fileCommit.push_back(lot);
            fileIo.push_back(std::move(lot));
        }
        g_sub_par.fetch_add(1, std::memory_order_relaxed);
        cv_io.notify_one();
    }
    void AttendreFin() {
        std::unique_lock l(m);
        cv_vide.wait(l, [&] { return actifs == 0 && fileCommit.empty(); });
    }
};
PipelineLecture& pipeline() { static PipelineLecture& p = *new PipelineLecture(); return p; }
}   // namespace lecture
#endif

bool _resolve(const char* guestPath, std::uint32_t* id, std::uint64_t* size) {
    if (!guestPath) return false;
    if (Aps5AprResolveCache()) {   // [apr-async]
        std::lock_guard lock(g_filesLock);
        if (const auto hit = g_resolveCache.find(guestPath); hit != g_resolveCache.end()) {
            if (id) *id = hit->second.first;
            if (size) *size = hit->second.second;
            return true;
        }
    }
    std::filesystem::path hostPath;
    if (ResolvePathError_nid_no_patch(guestPath, hostPath) != 0) return false;
    MenuF1::Rediriger(hostPath);   // [menu-f1]
    std::uint64_t bytes = 0, date = 0;
    if (!_fileSize(hostPath, bytes, date)) return false;
    std::lock_guard lock(g_filesLock);
    const auto key = hostPath.string();
    auto found = g_idsByPath.find(key);
    if (found == g_idsByPath.end()) {
        found = g_idsByPath.emplace(key, static_cast<std::uint32_t>(g_files.size())).first;
#ifdef _WIN32
        lecture::avance().Nommer(found->second, hostPath);   // [ouvre-avance]
#endif
        const int iconId =
#ifdef _WIN32
            icones_apr::MatchPath(hostPath);
#else
            -1;
#endif
        g_files.push_back({std::move(hostPath), bytes, iconId, date});
    }
    if (Aps5AprResolveCache()) g_resolveCache.emplace(guestPath, std::pair<std::uint32_t, std::uint64_t>{found->second, bytes});   // [apr-async]
    if (id) *id = found->second;
    if (size) *size = bytes;
    return true;
}

AprFile _file(std::uint32_t id) {
    std::lock_guard lock(g_filesLock);
    if (id >= g_files.size()) throw std::runtime_error("APR: unknown file id " + std::to_string(id));
    return g_files[id];
}

bool _known(std::uint32_t id) {
    std::lock_guard lock(g_filesLock);
    return id < g_files.size();
}

constexpr std::uint32_t INVALID_FILE_ID = 0xFFFFFFFFu;
constexpr int SCE_KERNEL_ERROR_ENOENT = static_cast<int>(0x80020002);

struct PathPrefix {
    bool fits = true;
    std::string text;
};

int _copyPrefix(const char* prefix, PathPrefix& copy) {
    if (!prefix) return 0;
    const int error = CopyGuestPath_nid_no_patch(prefix, copy.text);
    if (error != 0 && error != GUEST_ENAMETOOLONG) return error;
    copy.fits = error == 0;
    return 0;
}

int _entryPath(const PathPrefix& prefix, const char** paths, uint32_t index, std::string& path) {
    path.clear();
    const char* entry = nullptr;
    if (!GuestCopyIn_nid_no_patch(&entry, paths + index, sizeof(entry))) return GUEST_EFAULT;
    if (!entry || !prefix.fits) return 0;
    std::string tail;
    const int error = CopyGuestPath_nid_no_patch(entry, tail);
    if (error != 0 && error != GUEST_ENAMETOOLONG) return error;
    if (error == 0) path = prefix.text + tail;
    return 0;
}

template <typename T>
bool _store(T* destination, T value) {
    return GuestCopyOut_nid_no_patch(destination, &value, sizeof(value));
}

bool _resolveShader(const std::string& path, std::uint32_t* id, std::uint64_t* size) {   // [shaders-pro]
    static const bool tout = [] { const char* v = std::getenv("ARCHSTONE_SHADERS_PRO"); return v != nullptr && v[0] == '1'; }();
    if (!tout) {
        if (const auto normal = ShadersPro::VersionNormale(path); !normal.empty() && _resolve(normal.c_str(), id, size)) {
            static std::atomic<unsigned> n{0};
            const unsigned k = ++n;
            if (k == 1 || k % 100 == 0) { std::fprintf(stderr, "[shaders-pro] %u shaders PS5 normaux a la place des PS5 Pro (%s)\n", k, normal.c_str()); std::fflush(stderr); }
            return true;
        }
    }
    return _resolve(path.c_str(), id, size);
}

int _resolveForEach(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, int* results) {
    if (!paths || !ids) return _fail(GUEST_EINVAL);
    PathPrefix copiedPrefix;
    if (const int error = count != 0 ? _copyPrefix(prefix, copiedPrefix) : 0) return _fail(error);
    std::uint32_t resolvedCount = 0;
    for (uint32_t index = 0; index < count; ++index) {
        std::string path;
        if (const int error = _entryPath(copiedPrefix, paths, index, path)) return _fail(error);
        std::uint32_t id = INVALID_FILE_ID;
        std::uint64_t size = 0;
        const bool resolved = !path.empty() && _resolveShader(path, &id, sizes ? &size : nullptr);
        if (!resolved) {
            id = INVALID_FILE_ID;
            size = 0;
        }
        if (!_store(&ids[index], id) || (sizes && !_store(&sizes[index], size))) return _fail(GUEST_EFAULT);
        if (resolved) ++resolvedCount;
        if (results && !_store(&results[index], resolved ? 0 : SCE_KERNEL_ERROR_ENOENT)) return _fail(GUEST_EFAULT);
    }
    return static_cast<int>(resolvedCount);
}

int _resolveAll(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, uint32_t* error_index) {
    PathPrefix copiedPrefix;
    if (const int error = count != 0 ? _copyPrefix(prefix, copiedPrefix) : 0) return _fail(error);
    for (uint32_t index = 0; index < count; ++index) {
        std::string path;
        if (const int error = _entryPath(copiedPrefix, paths, index, path)) return _fail(error);
        std::uint32_t id = INVALID_FILE_ID;
        std::uint64_t size = 0;
        const bool resolved = !path.empty() && _resolveShader(path, &id, sizes ? &size : nullptr);
        if (!resolved) {
            id = INVALID_FILE_ID;
            size = 0;
        }
        if (!_store(&ids[index], id) || (sizes && !_store(&sizes[index], size))) return _fail(GUEST_EFAULT);
        if (!resolved) {
            if (error_index && !_store(error_index, index)) return _fail(GUEST_EFAULT);
            return _fail(GUEST_ENOENT);
        }
    }
    return 0;
}

std::optional<AprFile> _findFile(std::uint32_t id) {
    std::lock_guard lock(g_filesLock);
    if (id >= g_files.size()) return std::nullopt;
    return g_files[id];
}


int _readFile(const Apr::ReadFileCommand& command) {
    static const bool trace = std::getenv("APS5_TRACE_APR") != nullptr;
    const auto found = _findFile(command.fileId);
    const auto failed = [&](int status, const char* why) {
        if (trace) std::fprintf(stderr, "[apr] read of file %u failed: %s (0x%x)\n", command.fileId, why, static_cast<unsigned>(status));
        return status;
    };
    if (!found) return failed(SCE_KERNEL_ERROR_ENOENT, "unknown file id");
    const auto& file = *found;
    if (trace) std::fprintf(stderr, "[apr] read %s offset=0x%llx size=0x%llx -> 0x%llx\n", file.path.string().c_str(), static_cast<unsigned long long>(command.offset), static_cast<unsigned long long>(command.size), static_cast<unsigned long long>(command.destination));
#ifdef _WIN32
    const lecture::Mesure mesure(command.size);
    if (lecture::On() && command.size != 0) {
        const auto cle = file.path.string();
        if (const GuestArena::HostWrite place(reinterpret_cast<void*>(command.destination), command.size); place.Open()) {
            if (lecture::cacheRam().LireDepuis(cle, command.offset, reinterpret_cast<char*>(command.destination), command.size)) { lecture::avance().Lu(file.path); icones_apr::NoterLecture(file.iconId, command.offset, command.size, command.destination); return 0; }
            if (lecture::petits().Lire(paquet::Nom(cle), file.date, file.size, command.offset, reinterpret_cast<char*>(command.destination), command.size)) { lecture::g_paquet_hits.fetch_add(1, std::memory_order_relaxed); lecture::avance().Lu(file.path); icones_apr::NoterLecture(file.iconId, command.offset, command.size, command.destination); return 0; }
            if (const auto p = lecture::Ouvert(command.fileId, file.path); p != nullptr) {
                if (lecture::Lire(static_cast<HANDLE>(p.get()), command.offset, reinterpret_cast<char*>(command.destination), command.size, file.size)) { lecture::avance().Lu(file.path); icones_apr::NoterLecture(file.iconId, command.offset, command.size, command.destination); return 0; }
            }
        }
        lecture::g_replis.fetch_add(1, std::memory_order_relaxed);
    }
#endif
    const auto hostPath = _hostPath(file.path);
    std::ifstream stream(hostPath, std::ios::binary);
    if (!stream) {
        std::error_code missing;
        return failed(std::filesystem::exists(hostPath, missing) ? SCE_KERNEL_ERROR_EIO : SCE_KERNEL_ERROR_ENOENT, "cannot open the file");
    }
    stream.seekg(static_cast<std::streamoff>(command.offset));
    const GuestArena::HostWrite destination(reinterpret_cast<void*>(command.destination), command.size);
    if (!destination.Open()) return failed(SCE_KERNEL_ERROR_EFAULT, "the destination is not writable guest memory");
    std::vector<char> staging(static_cast<std::size_t>(std::min<std::uint64_t>(command.size, 64u * 1024u)));
    std::uint64_t read = 0;
    while (read < command.size) {
        const auto wanted = static_cast<std::streamsize>(std::min<std::uint64_t>(command.size - read, staging.size()));
        stream.read(staging.data(), wanted);
        const auto obtained = static_cast<std::uint64_t>(stream.gcount());
        if (obtained != 0) std::memcpy(reinterpret_cast<char*>(command.destination) + read, staging.data(), static_cast<std::size_t>(obtained));
        read += obtained;
        if (stream.bad()) return failed(SCE_KERNEL_ERROR_EIO, "the host read failed");
        if (obtained != static_cast<std::uint64_t>(wanted)) break;
    }
    if (read != command.size) {
        std::error_code sizeError;
        const auto fileSize = std::filesystem::file_size(hostPath, sizeError);
        if (!stream.eof() || sizeError || command.offset + read < fileSize) return failed(SCE_KERNEL_ERROR_EIO, "the read came back short before the end of the file");
        std::memset(reinterpret_cast<char*>(command.destination) + read, 0, static_cast<std::size_t>(command.size - read));
    }
#ifdef _WIN32
    icones_apr::NoterLecture(file.iconId, command.offset, command.size, command.destination);
#endif
    return 0;
}

std::string _addressText(std::uint64_t address) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(address));
    return text;
}

void _storeGuestAddress(std::uint64_t address, std::uint64_t value) {
    if (!GuestCopyOut_nid_no_patch(reinterpret_cast<void*>(address), &value, sizeof(value)))
        throw std::runtime_error("APR: the write address " + _addressText(address) + " is not writable guest memory");
    std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(address)).store(value, std::memory_order_release);
}

std::uint64_t _loadGuestAddress(std::uint64_t address) {
    std::uint64_t value = 0;
    if (!GuestCopyIn_nid_no_patch(&value, reinterpret_cast<const void*>(address), sizeof(value)))
        throw std::runtime_error("APR: the wait address " + _addressText(address) + " is not readable guest memory");
    return value;
}

void _writeAddress(const Apr::WriteAddressCommand& command) {
    if (command.flags != 0) throw std::runtime_error("APR: WriteAddress flags " + std::to_string(command.flags) + " not implemented");
    _storeGuestAddress(command.address, command.value);
}

std::array<std::atomic<std::uint32_t>, 256> g_counters{};

std::mutex& g_counterWrites = *new std::mutex();

std::uint32_t _counter(std::uint32_t index) {
    return g_counters[index % g_counters.size()].load(std::memory_order_acquire);
}

struct CounterField {
    std::uint32_t bits;
    std::uint32_t shift;
};

CounterField _counterField(Apr::CounterAccess access) {
    const auto value = static_cast<std::uint32_t>(access);
    if (value == 0) return {64, 0};
    if (value == 1) return {32, 0};
    if (value < 4) return {16, (value - 2) * 16};
    if (value < 8) return {8, (value - 4) * 8};
    throw std::runtime_error("APR: counter access " + std::to_string(value) + " not implemented");
}

std::uint64_t _fieldMask(std::uint32_t bits) {
    return bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1u;
}

std::uint64_t _readCounter(std::uint32_t index, Apr::CounterAccess access) {
    const auto field = _counterField(access);
    if (field.bits == 64) return _counter(index) | static_cast<std::uint64_t>(_counter(index + 1u)) << 32u;
    return (_counter(index) >> field.shift) & _fieldMask(field.bits);
}

std::uint64_t _applyCounterOperation(Apr::CounterOperation operation, std::uint64_t current, std::uint64_t value) {
    switch (operation) {
        case Apr::CounterOperation::Store: return value;
        case Apr::CounterOperation::AtomicOr: return current | value;
        case Apr::CounterOperation::AtomicAndComplement: return current & ~value;
        case Apr::CounterOperation::AtomicXor: return current ^ value;
        case Apr::CounterOperation::AtomicAdd: return current + value;
    }
    throw std::runtime_error("APR: counter operation " + std::to_string(static_cast<std::uint32_t>(operation)) + " not implemented");
}

void _writeCounter(const Apr::WriteCounterCommand& command) {
    const auto field = _counterField(command.access);
    const std::lock_guard lock(g_counterWrites);
    const std::uint64_t current = _readCounter(command.counter, command.access);
    const std::uint64_t next = _applyCounterOperation(command.operation, current, command.value) & _fieldMask(field.bits);
    auto& low = g_counters[command.counter % g_counters.size()];
    if (field.bits == 64) {
        g_counters[(command.counter + 1u) % g_counters.size()].store(static_cast<std::uint32_t>(next >> 32u), std::memory_order_release);
        low.store(static_cast<std::uint32_t>(next), std::memory_order_release);
        return;
    }
    const auto mask = static_cast<std::uint32_t>(_fieldMask(field.bits) << field.shift);
    const auto bits = static_cast<std::uint32_t>(next << field.shift);
    low.store((low.load(std::memory_order_relaxed) & ~mask) | bits, std::memory_order_release);
}

bool _waitSatisfied(std::uint32_t compare, std::uint64_t value, std::uint64_t reference) {
    constexpr std::uint64_t sign = std::uint64_t{1} << 63u;
    switch (compare) {
        case 0: return value == reference;
        case 1: return value > reference;
        case 2: return value < reference;
        case 3: return value != reference;
        case 4: return value - reference < sign;
        case 5: return (value ^ sign) > (reference ^ sign);
        case 6: return (value ^ sign) < (reference ^ sign);
        default: throw std::runtime_error("APR: wait compare function " + std::to_string(compare) + " not implemented");
    }
}

template<class TCommand>
TCommand _read(const Apr::CommandBufferObject& buffer, std::uint32_t cursor) {
    Apr::CommandHeader header;
    std::memcpy(&header, buffer.base + cursor, sizeof(header));
    if (header.bytes < sizeof(TCommand)) throw std::runtime_error("APR: truncated command payload (opcode " + std::to_string(static_cast<std::uint32_t>(header.opcode)) + ", has " + std::to_string(header.bytes) + ", needs " + std::to_string(sizeof(TCommand)) + ")");
    TCommand command;
    std::memcpy(&command, buffer.base + cursor, sizeof(command));
    return command;
}

constexpr std::uint64_t AmmRangeBytes = 256ull << 30;
constexpr std::uint64_t AmmMultimapRangeBytes = 32ull << 30;
constexpr std::uint64_t AmmReservedBytes = AmmRangeBytes + AmmMultimapRangeBytes;
constexpr std::uint64_t AmmRangeAlignment = 64ull << 30;
constexpr int GuestMapFixed = 0x10;
constexpr int GuestMapNoOverwrite = 0x80;

static_assert(AmmPool::PageBytes == PS5_PAGE_SIZE);

using AmmPage = AmmPool::Page;

struct AmmState : AmmPool::Records {
    std::mutex lock;
    std::uintptr_t base = 0;
    std::set<std::uintptr_t> prt;
};

AmmState& _amm() {
    static auto& state = *new AmmState();
    return state;
}

std::uintptr_t _ammBase(AmmState& state) {
    if (state.base == 0) {
        std::uintptr_t arenaBase = 0;
        std::size_t arenaBytes = 0;
        GuestArena::GuestArenaRange_nid_postfix(&arenaBase, &arenaBytes);
        if (arenaBase == 0 || arenaBytes < AmmReservedBytes) throw std::runtime_error("AMM: the guest address space arena cannot hold the virtual address range");
        const auto top = GuestArena::GuestArenaHighestFree_nid_no_patch(AmmReservedBytes, AmmRangeAlignment);
        if (top == 0) throw std::runtime_error("AMM: the guest address space arena has no free virtual address range");
        void* address = reinterpret_cast<void*>(top);
        if (DoReserveVirtual(&address, AmmReservedBytes, GuestMapFixed | GuestMapNoOverwrite, 0) != 0) throw std::runtime_error("AMM: cannot reserve the virtual address range");
        state.base = reinterpret_cast<std::uintptr_t>(address);
    }
    return state.base;
}

void _ammCheckRange(AmmState& state, std::uint64_t address, std::uint64_t size) {
    const auto base = _ammBase(state);
    if (address < base || size > AmmReservedBytes || address - base > AmmReservedBytes - size) throw std::runtime_error("AMM: range outside the AMM virtual address range");
}

int _ammHostProtection(std::int32_t protection) {
    int host = protection & 0x33;
    if ((protection & 0x140) != 0) host |= 1;
    if ((protection & 0x280) != 0) host |= 3;
    if ((host & 2) != 0) host |= 1;
    return host;
}

void _returnPoolPages(AmmState& state, std::uint64_t offset, std::uint64_t bytes) {
    AmmPool::ReturnPages(state, offset, bytes);
}

bool _tryTakePoolPages(AmmState& state, std::uint64_t bytes, std::uint64_t& offset) {
    return AmmPool::TryTakeRun(state, bytes, offset);
}

void _addPage(AmmState& state, std::uint64_t address, const AmmPage& page) {
    AmmPool::AddPage(state, address, page);
}

void _releasePage(AmmState& state, const AmmPage& page) {
    if (!page.pooled) return;
    const auto uses = state.pooledUses.find(page.physical);
    if (--uses->second == 0) {
        state.pooledUses.erase(uses);
        _returnPoolPages(state, page.physical, PS5_PAGE_SIZE);
    }
}

class AmmPageReferences {
public:
    AmmPageReferences(AmmState& state, const std::vector<AmmPage>& pages) : state(state), pages(pages) {
        for (const auto& page : pages) {
            if (page.pooled) ++state.pooledUses.find(page.physical)->second;
        }
    }

    AmmPageReferences(const AmmPageReferences&) = delete;
    AmmPageReferences& operator=(const AmmPageReferences&) = delete;

    ~AmmPageReferences() {
        for (const auto& page : pages) _releasePage(state, page);
    }

private:
    AmmState& state;
    const std::vector<AmmPage>& pages;
};

void _forgetPages(AmmState& state, std::uint64_t address, std::uint64_t size) {
    for (auto it = state.pages.lower_bound(address); it != state.pages.end() && it->first < address + size;) {
        _releasePage(state, it->second);
        it = state.pages.erase(it);
    }
}

std::vector<AmmPage> _mappedPages(AmmState& state, std::uint64_t address, std::uint64_t size) {
    std::vector<AmmPage> pages;
    for (std::uint64_t offset = 0; offset < size; offset += PS5_PAGE_SIZE) {
        const auto found = state.pages.find(address + offset);
        if (found == state.pages.end()) throw std::runtime_error("AMM: range is not fully mapped");
        pages.push_back(found->second);
    }
    return pages;
}

void _reserve(std::uint64_t address, std::uint64_t size) {
    void* target = reinterpret_cast<void*>(address);
    if (DoReserveVirtual(&target, size, GuestMapFixed, 0) != 0) throw std::runtime_error("AMM: cannot return the range to the reservation");
}

void _mapRun(std::uint64_t address, std::uint64_t physical, std::uint64_t size, std::int32_t protection) {
    void* target = reinterpret_cast<void*>(address);
    if (DoMapDirect(&target, size, _ammHostProtection(protection), GuestMapFixed, static_cast<std::int64_t>(physical), 0) != 0) throw std::runtime_error("AMM: map failed");
}

void _mapPages(AmmState& state, std::uint64_t address, const std::vector<AmmPage>& pages) {
    for (std::size_t first = 0; first < pages.size();) {
        std::size_t last = first + 1;
        while (last < pages.size() && pages[last].physical == pages[last - 1].physical + PS5_PAGE_SIZE && pages[last].protection == pages[first].protection) ++last;
        _mapRun(address + first * PS5_PAGE_SIZE, pages[first].physical, (last - first) * PS5_PAGE_SIZE, pages[first].protection);
        for (std::size_t index = first; index < last; ++index) _addPage(state, address + index * PS5_PAGE_SIZE, pages[index]);
        first = last;
    }
}

void _clearPrt(AmmState& state, std::uint64_t address, std::uint64_t size) {
    state.prt.erase(state.prt.lower_bound(address), state.prt.lower_bound(address + size));
}

void _requirePrt(AmmState& state, std::uint64_t address, std::uint64_t size) {
    for (std::uint64_t offset = 0; offset < size; offset += PS5_PAGE_SIZE) {
        if (!state.prt.contains(address + offset)) throw std::runtime_error("AMM: range is not a PRT range");
    }
}

void _zeroPrt(std::uint64_t address, std::uint64_t size) {
    constexpr int GpuRead = 0x10;
    void* target = reinterpret_cast<void*>(address);
    if (DoMapZero(&target, size, GpuRead, GuestMapFixed) != 0) throw std::runtime_error("AMM: cannot map the unbacked PRT pages");
}

void _ammUnmap(const Apr::AmmUnmapCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _clearPrt(state, command.address, command.size);
    _reserve(command.address, command.size);
}

void _ammMapAsPrt(const Apr::AmmUnmapCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _zeroPrt(command.address, command.size);
    for (std::uint64_t offset = 0; offset < command.size; offset += PS5_PAGE_SIZE) state.prt.insert(command.address + offset);
}

void _ammUnmapToPrt(const Apr::AmmUnmapCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _requirePrt(state, command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _zeroPrt(command.address, command.size);
}

void _ammAllocatePrt(const Apr::AmmProtectCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _requirePrt(state, command.address, command.size);
    for (std::uint64_t offset = 0; offset < command.size;) {
        const auto address = command.address + offset;
        const bool backed = state.pages.contains(address);
        std::uint64_t end = offset + PS5_PAGE_SIZE;
        while (end < command.size && state.pages.contains(command.address + end) == backed) end += PS5_PAGE_SIZE;
        const auto bytes = end - offset;
        if (backed) {
            for (std::uint64_t page = 0; page < bytes; page += PS5_PAGE_SIZE) {
                auto& entry = state.pages[address + page];
                entry.type = command.type;
                entry.protection = command.protection;
            }
            if (DoMprotect(reinterpret_cast<void*>(address), bytes, _ammHostProtection(command.protection)) != 0) throw std::runtime_error("AMM: protection change failed");
        } else {
            try {
                AmmPool::MapScattered(state, address, bytes, command.type, command.protection, [&](std::uint64_t at, std::uint64_t physical, std::uint64_t size) { _mapRun(at, physical, size, command.protection); });
            } catch (...) {
                _zeroPrt(address, bytes);
                throw;
            }
        }
        offset = end;
    }
}

void _ammMap(const Apr::AmmMapCommand& command, bool direct) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _reserve(command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _clearPrt(state, command.address, command.size);
    std::uint64_t physical = direct ? command.directOffset : 0;
    if (!direct && !_tryTakePoolPages(state, command.size, physical)) {
        try {
            AmmPool::MapScattered(state, command.address, command.size, command.type, command.protection, [&](std::uint64_t address, std::uint64_t physicalRun, std::uint64_t size) { _mapRun(address, physicalRun, size, command.protection); });
        } catch (...) {
            _reserve(command.address, command.size);
            throw;
        }
        return;
    }
    try {
        _mapRun(command.address, physical, command.size, command.protection);
    } catch (...) {
        _reserve(command.address, command.size);
        if (!direct) _returnPoolPages(state, physical, command.size);
        throw;
    }
    for (std::uint64_t offset = 0; offset < command.size; offset += PS5_PAGE_SIZE) _addPage(state, command.address + offset, {physical + offset, command.type, command.protection, !direct});
}

void _ammRemap(const Apr::AmmRemapCommand& command, bool alias, bool intoPrt) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _ammCheckRange(state, command.source, command.size);
    if ((alias || intoPrt) && command.address < command.source + command.size && command.source < command.address + command.size) throw std::runtime_error("AMM: remap onto its own source range");
    if (intoPrt) _requirePrt(state, command.address, command.size);
    auto pages = _mappedPages(state, command.source, command.size);
    for (auto& page : pages) page.protection = command.protection;
    const AmmPageReferences references(state, pages);
    if (!alias) {
        _reserve(command.source, command.size);
        _forgetPages(state, command.source, command.size);
        _clearPrt(state, command.source, command.size);
    }
    _reserve(command.address, command.size);
    _forgetPages(state, command.address, command.size);
    if (!intoPrt) _clearPrt(state, command.address, command.size);
    _mapPages(state, command.address, pages);
}

void _ammProtect(const Apr::AmmProtectCommand& command, bool type) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    auto pages = _mappedPages(state, command.address, command.size);
    for (std::size_t index = 0; index < pages.size(); ++index) {
        auto& page = pages[index];
        page.protection = (page.protection & ~command.mask) | (command.protection & command.mask);
        if (type) page.type = command.type;
        state.pages[command.address + index * PS5_PAGE_SIZE] = page;
    }
    for (std::size_t first = 0; first < pages.size();) {
        const int host = _ammHostProtection(pages[first].protection);
        std::size_t last = first + 1;
        while (last < pages.size() && _ammHostProtection(pages[last].protection) == host) ++last;
        if (DoMprotect(reinterpret_cast<void*>(command.address + first * PS5_PAGE_SIZE), (last - first) * PS5_PAGE_SIZE, host) != 0) throw std::runtime_error("AMM: protection change failed");
        first = last;
    }
}

struct ReadCursor {
    bool valid = false;
    std::uint32_t fileId = 0;
    std::uint64_t nextDestination = 0;
    std::uint64_t nextOffset = 0;
};

void _readResolved(Apr::Opcode opcode, Apr::ReadFileCommand command, ReadCursor& read, int& status) {
    if (opcode != Apr::Opcode::ReadFile) {
        if (!read.valid) throw std::runtime_error("APR: gather or scatter read without a preceding read");
        command.fileId = read.fileId;
        if (opcode == Apr::Opcode::ReadFileGather) command.destination = read.nextDestination;
        if (opcode == Apr::Opcode::ReadFileScatter) command.offset = read.nextOffset;
    }
    if (const int failure = _readFile(command); failure != 0 && status == 0) status = failure;
    read = {true, command.fileId, command.destination + command.size, command.offset + command.size};
}

struct Deferred {
    std::uint32_t cursor = 0;
    ReadCursor read;
    int status = 0;
};

std::optional<Deferred> _execute(const Apr::CommandBufferObject& buffer, int& status, std::uint32_t start = 0, ReadCursor read = {}, bool defer = false) {
    std::uint32_t cursor = start;
    while (cursor < buffer.offset) {
        if (buffer.offset - cursor < Apr::NopHeaderBytes) throw std::runtime_error("APR: truncated command buffer");
        std::uint32_t first;
        std::memcpy(&first, buffer.base + cursor, sizeof(first));
        if (Apr::IsNopHeader(first)) {
            const std::uint32_t bytes = Apr::NopDwords(first) * Apr::NopHeaderBytes;
            if (bytes > buffer.offset - cursor) throw std::runtime_error("APR: malformed command");
            cursor += bytes;
            continue;
        }
        if (cursor + sizeof(Apr::CommandHeader) > buffer.offset) throw std::runtime_error("APR: truncated command buffer");
        Apr::CommandHeader header;
        std::memcpy(&header, buffer.base + cursor, sizeof(header));
        if ((first & 0xffu) == static_cast<std::uint32_t>(Apr::Opcode::CompactReadFileGather)) {
            if (sizeof(Apr::CompactReadFileGatherCommand) > buffer.offset - cursor) throw std::runtime_error("APR: truncated compact gather command");
            Apr::CompactReadFileGatherCommand command;
            std::memcpy(&command, buffer.base + cursor, sizeof(command));
            const auto offset = static_cast<std::uint64_t>(command.opcodeAndOffsetHigh >> 8u) << 32u | command.offsetLow;
            if (offset >= 0x10000000000ull) throw std::runtime_error("APR: malformed compact gather offset");
            _readResolved(Apr::Opcode::ReadFileGather, Apr::ReadFileCommand{{}, 0, 0, 0, static_cast<std::uint64_t>(command.sizeMinusOne) + 1u, offset}, read, status);
            cursor += sizeof(command);
            continue;
        }
        if (header.bytes < sizeof(header) || header.bytes > buffer.offset - cursor) throw std::runtime_error("APR: malformed command");
        switch (header.opcode) {
        case Apr::Opcode::PushMarker:
        case Apr::Opcode::PopMarker:
        case Apr::Opcode::SetMarker:
            break;
        case Apr::Opcode::ReadFile:
        case Apr::Opcode::ReadFileGather:
        case Apr::Opcode::ReadFileScatter:
        case Apr::Opcode::ReadFileGatherScatter:
            _readResolved(header.opcode, _read<Apr::ReadFileCommand>(buffer, cursor), read, status);
            break;
        case Apr::Opcode::ResetGatherScatterState:
            read = {};
            break;
        case Apr::Opcode::AmmMap:
        case Apr::Opcode::AmmMapDirect:
            _ammMap(_read<Apr::AmmMapCommand>(buffer, cursor), header.opcode == Apr::Opcode::AmmMapDirect);
            break;
        case Apr::Opcode::AmmUnmap:
            _ammUnmap(_read<Apr::AmmUnmapCommand>(buffer, cursor));
            break;
        case Apr::Opcode::AmmRemap:
        case Apr::Opcode::AmmMultiMap:
            _ammRemap(_read<Apr::AmmRemapCommand>(buffer, cursor), header.opcode == Apr::Opcode::AmmMultiMap, false);
            break;
        case Apr::Opcode::AmmRemapIntoPrt:
            _ammRemap(_read<Apr::AmmRemapCommand>(buffer, cursor), false, true);
            break;
        case Apr::Opcode::AmmMapAsPrt:
            _ammMapAsPrt(_read<Apr::AmmUnmapCommand>(buffer, cursor));
            break;
        case Apr::Opcode::AmmUnmapToPrt:
            _ammUnmapToPrt(_read<Apr::AmmUnmapCommand>(buffer, cursor));
            break;
        case Apr::Opcode::AmmAllocatePaForPrt:
            _ammAllocatePrt(_read<Apr::AmmProtectCommand>(buffer, cursor));
            break;
        case Apr::Opcode::AmmModifyProtect:
        case Apr::Opcode::AmmModifyMtypeProtect:
            _ammProtect(_read<Apr::AmmProtectCommand>(buffer, cursor), header.opcode == Apr::Opcode::AmmModifyMtypeProtect);
            break;
        case Apr::Opcode::MapEnd:
            break;
        case Apr::Opcode::WriteAddress: {
            const auto command = _read<Apr::WriteAddressCommand>(buffer, cursor);
            _writeAddress(command);
            break;
        }
        case Apr::Opcode::WriteCounter: {
            _writeCounter(_read<Apr::WriteCounterCommand>(buffer, cursor));
            break;
        }
        case Apr::Opcode::WaitOnAddress:
        case Apr::Opcode::WaitOnCounter: {
            const auto command = _read<Apr::WaitCommand>(buffer, cursor);
            const bool counter = header.opcode == Apr::Opcode::WaitOnCounter;
            const std::uint32_t unused = counter ? 64u - _counterField(command.access).bits : 0u;
            if (!counter) static_cast<void>(_loadGuestAddress(command.address));
            const auto current = [&]() -> std::uint64_t {
                if (counter) return _readCounter(command.counter, command.access);
                return std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(command.address)).load(std::memory_order_acquire);
            };
            const std::uint64_t reference = (command.reference & command.mask) << unused;
            if (defer && !_waitSatisfied(command.compare, (current() & command.mask) << unused, reference)) return Deferred{cursor, read, status};
            while (!_waitSatisfied(command.compare, (current() & command.mask) << unused, reference)) PreciseSleepUs(50);
            break;
        }
        case Apr::Opcode::WriteKernelEventQueue: {
            const auto command = _read<Apr::WriteKernelEventQueueCommand>(buffer, cursor);
            EqueueTriggerEvent_nid_postfix(static_cast<KernelEqueue>(command.equeue), static_cast<uintptr_t>(command.ident), EVFILT_AMPR, reinterpret_cast<void*>(command.data));

            break;
        }
        case Apr::Opcode::WriteAddressFromTimeCounter: {
            const auto command = _read<Apr::WriteAddressFromCounterCommand>(buffer, cursor);
            _storeGuestAddress(command.address, sceKernelGetProcessTimeCounter());
            break;
        }
        case Apr::Opcode::WriteAddressFromCounter:
        case Apr::Opcode::WriteAddressFromCounterPair: {
            const auto command = _read<Apr::WriteAddressFromCounterCommand>(buffer, cursor);
            std::uint64_t value = _counter(command.counter0);
            if (header.opcode == Apr::Opcode::WriteAddressFromCounterPair) value |= static_cast<std::uint64_t>(_counter(command.counter1)) << 32u;
            _storeGuestAddress(command.address, value);
            break;
        }
        default:
            throw std::runtime_error("APR: unknown opcode " + std::to_string(static_cast<std::uint32_t>(header.opcode)));
        }
        cursor += header.bytes;
    }
    return std::nullopt;
}

}

extern "C" {

int AmmGiveDirectMemory_nid_no_patch(std::int64_t searchStart, std::int64_t searchEnd, std::size_t size, std::size_t alignment, int usage, std::int64_t* offset) {
    if (!offset || (usage != 0 && usage != 1)) return SCE_KERNEL_ERROR_EINVAL;
    const int result = sceKernelAllocateDirectMemory(searchStart, searchEnd, size, alignment, 0, offset);
    if (result != 0 || usage == 0) return result;
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _returnPoolPages(state, static_cast<std::uint64_t>(*offset), size);
    return 0;
}

void AmmVirtualAddressRanges_nid_no_patch(std::uint64_t* start, std::uint64_t* end, std::uint64_t* multimapStart, std::uint64_t* multimapEnd) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    const auto base = _ammBase(state);
    if (start) *start = base;
    if (end) *end = base + AmmRangeBytes;
    if (multimapStart) *multimapStart = base + AmmRangeBytes;
    if (multimapEnd) *multimapEnd = base + AmmReservedBytes;
}

struct AprQueue {
    std::mutex submit;
    std::mutex mutex;
    std::condition_variable ready;
    struct Work {
        std::vector<std::uint8_t> commands;
        Deferred resume;
        std::uint32_t id = 0;
    };
    std::deque<Work> pending;
    bool running = false;
};

struct AprCompletion {
    std::mutex mutex;
    std::condition_variable done;
    std::set<std::uint32_t> outstanding;
    std::map<std::uint32_t, int> failures;
    std::uint32_t issued = 0;
};

constexpr std::size_t MaxRecordedFailures = 4096;

AprCompletion& _completion(bool amm) {
    static AprCompletion* const completions[2] = {new AprCompletion(), new AprCompletion()};
    return *completions[amm ? 1 : 0];
}

void _complete(bool amm, std::uint32_t id, int status) {
    auto& completion = _completion(amm);
    {
        std::lock_guard lock(completion.mutex);
        completion.outstanding.erase(id);
        if (status != 0) {
            completion.failures[id] = status;
            while (completion.failures.size() > MaxRecordedFailures) completion.failures.erase(completion.failures.begin());
        }
    }
    completion.done.notify_all();
}

AprQueue* _startQueue(bool amm) {
    auto* created = new AprQueue();
    Libc::StartHostThread([created, amm] {
        for (;;) {
            AprQueue::Work work;
            {
                std::unique_lock lock(created->mutex);
                created->ready.wait(lock, [&] { return !created->pending.empty(); });
                work = std::move(created->pending.front());
                created->pending.pop_front();
                created->running = true;
            }
            int status = work.resume.status;
            try {
                const auto bytes = static_cast<std::uint32_t>(work.commands.size());
                _execute(Apr::CommandBufferObject{Apr::BufferType::Generic, 0, bytes, 0, bytes, work.commands.data()}, status, work.resume.cursor, work.resume.read);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "APR: %s\n", error.what());
                std::fflush(stderr);
                std::abort();
            }
            {
                std::lock_guard lock(created->mutex);
                created->running = false;
            }
            _complete(amm, work.id, status);
        }
    }).detach();
    return created;
}

AprQueue& _queue(bool amm, std::uint32_t priority) {
    if (amm) {
        static AprQueue* const ammQueue = _startQueue(true);
        return *ammQueue;
    }
    static std::mutex& queuesLock = *new std::mutex();
    static std::map<std::uint32_t, AprQueue*>& queues = *new std::map<std::uint32_t, AprQueue*>();
    std::lock_guard lock(queuesLock);
    auto& queue = queues[priority];
    if (queue == nullptr) queue = _startQueue(false);
    return *queue;
}

#ifdef _WIN32
std::shared_ptr<lecture::LotPipeline> _preparerLotPureRead(const std::uint8_t* base, std::uint32_t bytes, std::uint32_t id) {
    auto lot = std::make_shared<lecture::LotPipeline>();
    lot->id = id;
    ReadCursor read {};
    std::uint32_t cursor = 0;
    std::size_t totalOctets = 0;
    const auto ajouter = [&](Apr::Opcode op, Apr::ReadFileCommand cmd) -> bool {
        if (op != Apr::Opcode::ReadFile) {
            if (!read.valid) return false;
            cmd.fileId = read.fileId;
            if (op == Apr::Opcode::ReadFileGather) cmd.destination = read.nextDestination;
            if (op == Apr::Opcode::ReadFileScatter) cmd.offset = read.nextOffset;
        }
        read = {true, cmd.fileId, cmd.destination + cmd.size, cmd.offset + cmd.size};
        if (cmd.size > 64u * 1024u * 1024u) return false;
        totalOctets += static_cast<std::size_t>(cmd.size);
        lot->lectures.push_back({cmd, {}, false});
        return true;
    };
    while (cursor < bytes) {
        if (bytes - cursor < Apr::NopHeaderBytes) return nullptr;
        std::uint32_t first;
        std::memcpy(&first, base + cursor, sizeof(first));
        if (Apr::IsNopHeader(first)) {
            const std::uint32_t n = Apr::NopDwords(first) * Apr::NopHeaderBytes;
            if (n > bytes - cursor) return nullptr;
            cursor += n;
            continue;
        }
        if (cursor + sizeof(Apr::CommandHeader) > bytes) return nullptr;
        Apr::CommandHeader header;
        std::memcpy(&header, base + cursor, sizeof(header));
        if ((first & 0xffu) == static_cast<std::uint32_t>(Apr::Opcode::CompactReadFileGather)) {
            if (sizeof(Apr::CompactReadFileGatherCommand) > bytes - cursor) return nullptr;
            Apr::CompactReadFileGatherCommand cmd;
            std::memcpy(&cmd, base + cursor, sizeof(cmd));
            const auto offset = static_cast<std::uint64_t>(cmd.opcodeAndOffsetHigh >> 8u) << 32u | cmd.offsetLow;
            if (offset >= 0x10000000000ull) return nullptr;
            if (!ajouter(Apr::Opcode::ReadFileGather, Apr::ReadFileCommand{{}, 0, 0, 0, static_cast<std::uint64_t>(cmd.sizeMinusOne) + 1u, offset})) return nullptr;
            cursor += sizeof(cmd);
            continue;
        }
        if (header.bytes < sizeof(header) || header.bytes > bytes - cursor) return nullptr;
        switch (header.opcode) {
        case Apr::Opcode::PushMarker:
        case Apr::Opcode::PopMarker:
        case Apr::Opcode::SetMarker:
        case Apr::Opcode::WriteAddress:
        case Apr::Opcode::WriteCounter:
        case Apr::Opcode::WriteKernelEventQueue:
        case Apr::Opcode::WriteAddressFromTimeCounter:
        case Apr::Opcode::WriteAddressFromCounter:
        case Apr::Opcode::WriteAddressFromCounterPair:
            break;
        case Apr::Opcode::ResetGatherScatterState:
            read = {};
            break;
        case Apr::Opcode::ReadFile:
        case Apr::Opcode::ReadFileGather:
        case Apr::Opcode::ReadFileScatter:
        case Apr::Opcode::ReadFileGatherScatter: {
            if (header.bytes < sizeof(Apr::ReadFileCommand)) return nullptr;
            Apr::ReadFileCommand cmd;
            std::memcpy(&cmd, base + cursor, sizeof(cmd));
            if (!ajouter(header.opcode, cmd)) return nullptr;
            break;
        }
        default:
            return nullptr;
        }
        cursor += header.bytes;
    }
    if (lot->lectures.empty() || totalOctets > 64u * 1024u * 1024u) return nullptr;
    lot->commands.assign(base, base + bytes);
    lot->octetsReserves = totalOctets;
    return lot;
}
void _lireLotHote(lecture::LotPipeline& lot) {
    // Etage 1 (6 fils) : UNIQUEMENT lecture disque/RAM hote, ZERO acces memoire invitee ni VirtualProtect !
    for (auto& l : lot.lectures) {
        const lecture::Mesure mesure(l.cmd.size);
        if (l.cmd.size == 0) { l.ok = true; continue; }
        const auto found = _findFile(l.cmd.fileId);
        if (!found) continue;
        l.data.resize(static_cast<std::size_t>(l.cmd.size));
        const auto cle = found->path.string();
        if (lecture::cacheRam().LireDepuis(cle, l.cmd.offset, l.data.data(), l.cmd.size)) {
            if (l.cmd.offset == 0 && l.cmd.size >= found->size) lecture::petits().Retenir(paquet::Nom(cle), found->date, l.data.data(), found->size);
            lecture::avance().Lu(found->path);
            l.ok = true;
            continue;
        }
        const auto nom = found->size <= paquet::FichierMax ? paquet::Nom(cle) : std::string {};
        if (!nom.empty() && lecture::petits().Lire(nom, found->date, found->size, l.cmd.offset, l.data.data(), l.cmd.size)) {
            lecture::g_paquet_hits.fetch_add(1, std::memory_order_relaxed);
            lecture::avance().Lu(found->path);
            l.ok = true;
            continue;
        }
        if (const auto p = lecture::Ouvert(l.cmd.fileId, found->path); p != nullptr) {
            if (lecture::Lire(static_cast<HANDLE>(p.get()), l.cmd.offset, l.data.data(), l.cmd.size, found->size)) {
                if (!nom.empty() && l.cmd.offset == 0 && l.cmd.size >= found->size) lecture::petits().Retenir(nom, found->date, l.data.data(), found->size);
                lecture::avance().Lu(found->path);
                l.ok = true;
                continue;
            }
        }
        l.data.clear();
    }
}
void _validerLotFifo(lecture::LotPipeline& lot) {
    // Etage 2 (1 SEUL fil FIFO) : GuestArena::HostWrite + memcpy rapide + ecritures/evenements dans l'ordre exact !
    int status = 0;
    std::size_t idxLect = 0;
    const auto bytes = static_cast<std::uint32_t>(lot.commands.size());
    const auto* base = lot.commands.data();
    std::uint32_t cursor = 0;
    const auto copierUne = [&]() {
        auto& l = lot.lectures[idxLect++];
        if (l.ok) {
            if (l.cmd.size != 0) {
                const GuestArena::HostWrite place(reinterpret_cast<void*>(l.cmd.destination), l.cmd.size);
                if (place.Open()) {
                    std::memcpy(reinterpret_cast<void*>(l.cmd.destination), l.data.data(), static_cast<std::size_t>(l.cmd.size));
                    if (const auto f = _findFile(l.cmd.fileId)) {
                        icones_apr::NoterLecture(f->iconId, l.cmd.offset, l.cmd.size, l.cmd.destination);
                    }
                } else if (status == 0) {
                    status = SCE_KERNEL_ERROR_EFAULT;
                }
            }
        } else {
            lecture::g_replis.fetch_add(1, std::memory_order_relaxed);
            if (const int failure = _readFile(l.cmd); failure != 0 && status == 0) status = failure;
        }
    };
    try {
        Apr::CommandBufferObject buf{Apr::BufferType::Generic, 0, bytes, 0, bytes, const_cast<std::uint8_t*>(base)};
        while (cursor < bytes) {
            std::uint32_t first;
            std::memcpy(&first, base + cursor, sizeof(first));
            if (Apr::IsNopHeader(first)) { cursor += Apr::NopDwords(first) * Apr::NopHeaderBytes; continue; }
            Apr::CommandHeader header;
            std::memcpy(&header, base + cursor, sizeof(header));
            if ((first & 0xffu) == static_cast<std::uint32_t>(Apr::Opcode::CompactReadFileGather)) {
                copierUne();
                cursor += sizeof(Apr::CompactReadFileGatherCommand);
                continue;
            }
            switch (header.opcode) {
            case Apr::Opcode::PushMarker:
            case Apr::Opcode::PopMarker:
            case Apr::Opcode::SetMarker:
            case Apr::Opcode::ResetGatherScatterState:
                break;
            case Apr::Opcode::ReadFile:
            case Apr::Opcode::ReadFileGather:
            case Apr::Opcode::ReadFileScatter:
            case Apr::Opcode::ReadFileGatherScatter:
                copierUne();
                break;
            case Apr::Opcode::WriteAddress:
                _writeAddress(_read<Apr::WriteAddressCommand>(buf, cursor));
                break;
            case Apr::Opcode::WriteCounter:
                _writeCounter(_read<Apr::WriteCounterCommand>(buf, cursor));
                break;
            case Apr::Opcode::WriteKernelEventQueue: {
                const auto cmd = _read<Apr::WriteKernelEventQueueCommand>(buf, cursor);
                EqueueTriggerEvent_nid_postfix(static_cast<KernelEqueue>(cmd.equeue), static_cast<uintptr_t>(cmd.ident), EVFILT_AMPR, reinterpret_cast<void*>(cmd.data));
                break;
            }
            case Apr::Opcode::WriteAddressFromTimeCounter: {
                const auto cmd = _read<Apr::WriteAddressFromCounterCommand>(buf, cursor);
                _storeGuestAddress(cmd.address, sceKernelGetProcessTimeCounter());
                break;
            }
            case Apr::Opcode::WriteAddressFromCounter:
            case Apr::Opcode::WriteAddressFromCounterPair: {
                const auto cmd = _read<Apr::WriteAddressFromCounterCommand>(buf, cursor);
                std::uint64_t value = _counter(cmd.counter0);
                if (header.opcode == Apr::Opcode::WriteAddressFromCounterPair) value |= static_cast<std::uint64_t>(_counter(cmd.counter1)) << 32u;
                _storeGuestAddress(cmd.address, value);
                break;
            }
            default:
                break;
            }
            cursor += header.bytes;
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "APR: %s\n", error.what());
        std::fflush(stderr);
        std::abort();
    }
    _complete(false, lot.id, status);
}
#endif

std::optional<std::uint32_t> _submit(const std::uint8_t* base, std::uint32_t bytes, bool amm, std::uint32_t priority = 0, std::uint32_t* guestId = nullptr, std::uint32_t* guestResult = nullptr) {
    auto& queue = _queue(amm, priority);
    auto& completion = _completion(amm);
    std::lock_guard submitLock(queue.submit);
    std::uint32_t id;
    {
        std::lock_guard lock(completion.mutex);
        id = ++completion.issued;
        completion.outstanding.insert(id);
    }
    const std::uint32_t succeeded = 0;
    if ((guestId && !GuestCopyOut_nid_no_patch(guestId, &id, sizeof(id))) || (guestResult && !GuestCopyOut_nid_no_patch(guestResult, &succeeded, sizeof(succeeded)))) {
        _complete(amm, id, 0);
        return std::nullopt;
    }
    bool queued;
    {
        std::lock_guard lock(queue.mutex);
        queued = queue.running || !queue.pending.empty();
    }
#ifdef _WIN32
    if (!amm && !queued && lecture::ParSubOn()) {
        if (auto lot = _preparerLotPureRead(base, bytes, id)) {
            lot->valider = &_validerLotFifo;
            lecture::pipeline().Soumettre(std::move(lot), &_lireLotHote);
            return id;
        }
    }
    if (lecture::ParSubOn()) lecture::pipeline().AttendreFin();
#endif
    const auto enqueue = [&](Deferred resume) {
        {
            std::lock_guard lock(queue.mutex);
            queue.pending.push_back({std::vector<std::uint8_t>(base, base + bytes), resume, id});
        }
        queue.ready.notify_one();
    };
    if (queued || Aps5AprAsync()) {   // [apr-async] soumission asynchrone comme sur PS5
        enqueue({});
        return id;
    }
    int status = 0;
    if (const auto deferred = _execute(Apr::CommandBufferObject{Apr::BufferType::Generic, 0, bytes, 0, bytes, const_cast<std::uint8_t*>(base)}, status, 0, {}, true)) {
        enqueue(*deferred);
        return id;
    }
    _complete(amm, id, status);
    return id;
}

int _submissionStatus(std::uint32_t id, bool amm, bool wait) {
    auto& completion = _completion(amm);
    std::unique_lock lock(completion.mutex);
    if (wait) completion.done.wait(lock, [&] { return id > completion.issued || !completion.outstanding.contains(id); });
    const auto failure = completion.failures.find(id);
    return failure == completion.failures.end() ? 0 : failure->second;
}

void _waitSubmitted(std::uint32_t id, bool amm) {
    _submissionStatus(id, amm, true);
}

std::uint32_t AmmSubmit_nid_no_patch(void* base, std::uint32_t bytes) {
    return *_submit(static_cast<const std::uint8_t*>(base), bytes, true);
}

bool AmmSubmitted_nid_no_patch(std::uint32_t id) {
    if (id == 0) return false;
    {
        auto& completion = _completion(true);
        std::lock_guard lock(completion.mutex);
        if (id > completion.issued) return false;
    }
    _waitSubmitted(id, true);
    return true;
}

int APS5_VABI sceKernelAprResolveFilepathsToIds(const char** paths, uint32_t count, uint32_t* ids, uint32_t* error_index) {
    if (!paths || !ids) return _fail(GUEST_EINVAL);
    return _resolveAll(nullptr, paths, count, ids, nullptr, error_index);
}

int APS5_VABI sceKernelAprResolveFilepathsToIdsAndFileSizes(const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, uint32_t* error_index) {
    if (!paths || !ids || !sizes) return _fail(GUEST_EINVAL);
    return _resolveAll(nullptr, paths, count, ids, sizes, error_index);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, uint32_t* error_index) {
    if (!prefix || !paths || !ids) return _fail(GUEST_EINVAL);
    return _resolveAll(prefix, paths, count, ids, sizes, error_index);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIds(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint32_t* error_index) {
    return sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes(prefix, paths, count, ids, nullptr, error_index);
}

int APS5_VABI sceKernelAprGetFileSize(uint32_t id, uint64_t* size) {
    if (!_known(id)) return _fail(GUEST_ENOTSUP);
    if (!size) return _fail(GUEST_EINVAL);
    const std::uint64_t bytes = _file(id).size;
    if (!GuestCopyOut_nid_no_patch(size, &bytes, sizeof(bytes))) return _fail(GUEST_EFAULT);
    return 0;
}

int APS5_VABI sceKernelAprGetFileStat(uint32_t id, FileStat* stat) {
    if (!_known(id)) return _fail(GUEST_ENOTSUP);
    if (!stat) return _fail(GUEST_EINVAL);
    FileStat result{};
    File::FillFileStat(_file(id).path, &result);
    if (!GuestCopyOut_nid_no_patch(stat, &result, sizeof(result))) return _fail(GUEST_EFAULT);
    return 0;
}

std::optional<std::vector<std::uint8_t>> _guestCommands(const Apr::CommandBufferObject& object) {
    if (object.offset > object.size) return std::nullopt;
    std::vector<std::uint8_t> commands;
    try {
        commands.resize(object.offset);
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    }
    if (object.offset != 0 && !GuestCopyIn_nid_no_patch(commands.data(), object.base, object.offset)) return std::nullopt;
    return commands;
}

int _submitGuest(const Apr::CommandBufferObject* buffer, uint32_t priority, uint32_t* id, uint32_t* result) {
    if (!buffer) return _fail(GUEST_EINVAL);
    Apr::CommandBufferObject object{};
    if (!GuestCopyIn_nid_no_patch(&object, buffer, sizeof(object))) return _fail(GUEST_EFAULT);
    const auto commands = _guestCommands(object);
    if (!commands) return _fail(GUEST_EFAULT);
    if (!_submit(commands->data(), static_cast<std::uint32_t>(commands->size()), false, priority, id, result)) return _fail(GUEST_EFAULT);
    return 0;
}

int APS5_VABI sceKernelAprSubmitCommandBuffer(const Apr::CommandBufferObject* buffer, uint32_t priority) {
    return _submitGuest(buffer, priority, nullptr, nullptr);
}

int APS5_VABI sceKernelAprSubmitCommandBufferAndGetId(const Apr::CommandBufferObject* buffer, uint32_t priority, uint32_t* id) {
    if (!id) return _fail(GUEST_EINVAL);
    return _submitGuest(buffer, priority, id, nullptr);
}

int APS5_VABI sceKernelAprSubmitCommandBufferAndGetResult(const Apr::CommandBufferObject* buffer, uint32_t priority, uint32_t* result, uint32_t* id) {
    if (!result) return _fail(GUEST_EINVAL);
    if (!id) return _fail(GUEST_EINVAL);
    return _submitGuest(buffer, priority, id, result);
}

int APS5_VABI sceKernelAprWaitCommandBuffer(uint32_t id) {
#ifdef _WIN32
    lecture::g_wait_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    return _submissionStatus(id, false, true);
}

int APS5_VABI sceKernelAprResolveFilepathsToIdsForEach(const char** paths, uint32_t count, uint32_t* ids, int* results) {
    return _resolveForEach(nullptr, paths, count, ids, nullptr, results);
}

int APS5_VABI sceKernelAprResolveFilepathsToIdsAndFileSizesForEach(const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, int* results) {
    if (!sizes) return _fail(GUEST_EINVAL);
    return _resolveForEach(nullptr, paths, count, ids, sizes, results);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsForEach(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, int* results) {
    if (!prefix) return _fail(GUEST_EINVAL);
    return _resolveForEach(prefix, paths, count, ids, nullptr, results);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, int* results) {
    if (!prefix || !sizes) return _fail(GUEST_EINVAL);
    return _resolveForEach(prefix, paths, count, ids, sizes, results);
}

bool _validWriteRange(std::uint64_t address, std::uint64_t size) {
    constexpr std::uint64_t pageMask = 0x3FFFu;
    return address != 0u && size != 0u && ((address | size) & pageMask) == 0u && address + size > address;
}

bool _validWriteProtection(std::uint64_t protection) {
    return (protection & ~0x3F3ULL) == 0u;
}

int APS5_VABI sceKernelWriteModifyMtypeProtectCommand(void* dst, std::uint64_t address, std::uint64_t size, std::uint64_t type, std::uint64_t protection, std::uint64_t mask, std::uint64_t* outSize) {
    if (!_validWriteRange(address, size) || !_validWriteProtection(protection) || !_validWriteProtection(mask)) return SCE_KERNEL_ERROR_EINVAL;
    const Apr::AmmProtectCommand command{{Apr::Opcode::AmmModifyMtypeProtect, sizeof(command)}, address, size, static_cast<std::int32_t>(type), static_cast<std::int32_t>(protection), static_cast<std::int32_t>(mask), 0};
    if (dst && !GuestCopyOut_nid_no_patch(dst, &command, sizeof(command))) return SCE_KERNEL_ERROR_EFAULT;
    const std::uint64_t commandSize = sizeof(command);
    if (outSize && !GuestCopyOut_nid_no_patch(outSize, &commandSize, sizeof(commandSize))) return SCE_KERNEL_ERROR_EFAULT;
    return 0;
}

int APS5_VABI sceKernelWriteRemapIntoPrtCommand(std::uint32_t* dst, std::uint64_t address, std::uint64_t source, std::uint64_t size, int protection, int opcode, std::uint64_t* outSize) {
    if (!_validWriteRange(address, size) || !_validWriteRange(source, size) || !_validWriteProtection(static_cast<std::uint32_t>(protection))) return SCE_KERNEL_ERROR_EINVAL;
    const Apr::AmmRemapCommand command{{Apr::Opcode::AmmRemapIntoPrt, sizeof(command)}, address, source, size, protection, opcode ? opcode : 1011};
    if (dst && !GuestCopyOut_nid_no_patch(dst, &command, sizeof(command))) return SCE_KERNEL_ERROR_EFAULT;
    const std::uint64_t commandSize = sizeof(command);
    if (outSize && !GuestCopyOut_nid_no_patch(outSize, &commandSize, sizeof(commandSize))) return SCE_KERNEL_ERROR_EFAULT;
    return 0;
}

}
