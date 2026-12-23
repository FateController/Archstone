// NativeRes.cpp - levier 36 : resolution native demandee a l'invite.
//
// Le jeu demande 3840x2160 au VideoOut invite ; le presentateur upscale ensuite vers l'ecran du
// joueur. Patcher le binaire (descripteurs, table de modes) ne change pas la taille demandee :
// elle vient de l'invite. Ici on substitue cette taille AU POINT D'ENTREE de l'API, en amont de
// cfg.width/height (donc du presentateur et de sceVideoOutGetResolutionStatus) : l'invite alloue
// et rend a la taille choisie, plus aucun upscale.
//
// Valeur : APS5_NATIVE_RES (env), sinon liaison\native-res.txt. 0 (defaut) = inchange.

#include "prx/libSceVideoOut/include/NativeRes.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace VideoOut::NativeRes {
namespace {

enum class Status { Absent, Disarmed, Armed };

struct Parsed {
    Status status = Status::Absent;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

constexpr std::size_t kSourceMax = 40;
constexpr std::size_t kLoggedMax = 8;

std::atomic<unsigned long long> g_substitutions{0};
std::mutex g_logMutex;

// Memoire de la taille REELLEMENT appliquee aux buffers : w << 32 | h, 0 = aucune. Le statut de
// resolution est lu a chaque image : lecture atomique, aucun verrou sur le chemin chaud.
std::atomic<std::uint64_t> g_appliedPacked{0};
// Derniere valeur de statut journalisee (w << 32 | h), initialisee a une valeur impossible pour
// que la premiere valeur reelle soit journalisee une fois.
std::atomic<std::uint64_t> g_statusLogged{~0ull};

constexpr std::uint64_t PackSize(std::uint32_t width, std::uint32_t height) noexcept {
    return (static_cast<std::uint64_t>(width) << 32) | static_cast<std::uint64_t>(height);
}

struct LoggedSubstitution {
    char source[kSourceMax] = {};
    std::uint32_t requestedWidth = 0;
    std::uint32_t requestedHeight = 0;
    std::uint32_t appliedWidth = 0;
    std::uint32_t appliedHeight = 0;
};

std::array<LoggedSubstitution, kLoggedMax> g_logged{};
std::size_t g_loggedCount = 0;
unsigned long long g_lastReportedTotal = 0;
bool g_refusedGrowth = false;
bool g_reportedMode = false;

void Lowercase(std::string& text) {
    for (char& character : text) {
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    }
}

std::string Trimmed(const char* text) {
    if (text == nullptr) return {};
    std::string line(text);
    const auto begin = line.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    const auto end = line.find_last_not_of(" \t\r\n");
    return line.substr(begin, end - begin + 1);
}

// Memes chemins candidats que le lanceur (Tune.cpp) : cwd, dossier de l'exe et ses deux parents,
// plus les variantes a slash pour les executions hors Windows (tests hote).
bool ReadLeverText(std::string& out) {
    constexpr int kMaxCandidates = 10;
    char candidates[kMaxCandidates][512] = {};
    int count = 0;
    std::snprintf(candidates[count++], 512, "liaison\\native-res.txt");
    std::snprintf(candidates[count++], 512, "..\\liaison\\native-res.txt");
    std::snprintf(candidates[count++], 512, "..\\..\\liaison\\native-res.txt");
    std::snprintf(candidates[count++], 512, "liaison/native-res.txt");
    std::snprintf(candidates[count++], 512, "../liaison/native-res.txt");
    std::snprintf(candidates[count++], 512, "../../liaison/native-res.txt");
#if defined(_WIN32)
    char executable[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, executable, MAX_PATH) != 0) {
        if (char* slash = std::strrchr(executable, '\\'); slash != nullptr) {
            *slash = 0;
            if (count + 3 <= kMaxCandidates) {
                std::snprintf(candidates[count++], 512, "%s\\liaison\\native-res.txt", executable);
                std::snprintf(candidates[count++], 512, "%s\\..\\liaison\\native-res.txt", executable);
                std::snprintf(candidates[count++], 512, "%s\\..\\..\\liaison\\native-res.txt", executable);
            }
        }
    }
#endif
    for (int index = 0; index < count; ++index) {
        std::ifstream file(candidates[index]);
        if (!file) continue;
        std::string line;
        while (std::getline(file, line)) {
            const std::string trimmed = Trimmed(line.c_str());
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') continue;
            out = trimmed;
            return true;
        }
        return false;
    }
    return false;
}

Parsed Parse(const std::string& raw) {
    Parsed parsed;
    std::string text = raw;
    Lowercase(text);
    if (text == "0x0") {
        parsed.status = Status::Disarmed;
        return parsed;
    }
    if (text.empty() || text == "0" || text == "-" || text == "off" || text == "non" || text == "none" ||
        text == "native" || text == "passthrough" || text == "inchange") {
        parsed.status = Status::Disarmed;
        return parsed;
    }
    static const struct {
        const char* text;
        std::uint32_t width;
        std::uint32_t height;
    } kKnown[] = {
        {"1920x1080", 1920, 1080},
        {"2560x1440", 2560, 1440},
        {"3840x2160", 3840, 2160},
        {"1080p", 1920, 1080},
        {"1440p", 2560, 1440},
        {"2160p", 3840, 2160},
        {"wqhd", 2560, 1440},
        {"qhd", 2560, 1440},
        {"4k", 3840, 2160},
        {"uhd", 3840, 2160},
    };
    for (const auto& entry : kKnown) {
        if (text != entry.text) continue;
        parsed.status = Status::Armed;
        parsed.width = entry.width;
        parsed.height = entry.height;
        return parsed;
    }
    std::fprintf(stderr, "[native-res] valeur non supportee \"%s\" : levier inactif (accepte 1920x1080|2560x1440|3840x2160|0)\n", text.c_str());
    std::fflush(stderr);
    return parsed;
}

// Le ratio demande est conserve : ratio identique a 1 % pres -> la cible telle quelle, sinon
// "contain" dans la cible (paires, comme toutes les tailles scan-out).
void FitContain(std::uint32_t requestedWidth, std::uint32_t requestedHeight, std::uint32_t targetWidth,
                std::uint32_t targetHeight, std::uint32_t* width, std::uint32_t* height) {
    const double requestedRatio = static_cast<double>(requestedWidth) / static_cast<double>(requestedHeight);
    const double targetRatio = static_cast<double>(targetWidth) / static_cast<double>(targetHeight);
    if (std::fabs(requestedRatio - targetRatio) <= 0.01 * targetRatio) {
        *width = targetWidth;
        *height = targetHeight;
        return;
    }
    if (requestedRatio > targetRatio) {
        *width = targetWidth;
        *height = static_cast<std::uint32_t>(std::lround(static_cast<double>(targetWidth) / requestedRatio));
    } else {
        *height = targetHeight;
        *width = static_cast<std::uint32_t>(std::lround(static_cast<double>(targetHeight) * requestedRatio));
    }
    *width &= ~1u;
    *height &= ~1u;
    if (*width == 0) *width = targetWidth & ~1u;
    if (*height == 0) *height = targetHeight & ~1u;
}

void LogSubstitution(const char* source, std::uint32_t requestedWidth, std::uint32_t requestedHeight,
                     std::uint32_t appliedWidth, std::uint32_t appliedHeight, unsigned long long total) {
    const double delta = static_cast<double>(appliedWidth) * appliedHeight /
                             (static_cast<double>(requestedWidth) * requestedHeight) - 1.0;
    std::lock_guard lock(g_logMutex);
    std::fprintf(stderr, "[native-res] demande=%ux%u applique=%ux%u delta=%+.1f%% source=%s\n", requestedWidth,
                 requestedHeight, appliedWidth, appliedHeight, delta * 100.0, source);
    std::fprintf(stderr, "[native-res] total substitutions=%llu\n", total);
    g_lastReportedTotal = total;
    std::fflush(stderr);
}

// Une seule ligne par (source, taille demandee, taille appliquee) : l'API interroge le statut de
// resolution a chaque image, on ne noie pas stderr. Le compteur, lui, compte tout.
bool AlreadyLogged(const char* source, std::uint32_t requestedWidth, std::uint32_t requestedHeight,
                   std::uint32_t appliedWidth, std::uint32_t appliedHeight) {
    std::lock_guard lock(g_logMutex);
    for (std::size_t index = 0; index < g_loggedCount; ++index) {
        const auto& entry = g_logged[index];
        if (entry.requestedWidth == requestedWidth && entry.requestedHeight == requestedHeight &&
            entry.appliedWidth == appliedWidth && entry.appliedHeight == appliedHeight &&
            std::strncmp(entry.source, source, kSourceMax) == 0) {
            return true;
        }
    }
    if (g_loggedCount < kLoggedMax) {
        auto& entry = g_logged[g_loggedCount++];
        std::snprintf(entry.source, kSourceMax, "%s", source);
        entry.requestedWidth = requestedWidth;
        entry.requestedHeight = requestedHeight;
        entry.appliedWidth = appliedWidth;
        entry.appliedHeight = appliedHeight;
    }
    return false;
}

void LogRefusedGrowth(const char* source, std::uint32_t requestedWidth, std::uint32_t requestedHeight,
                      std::uint32_t appliedWidth, std::uint32_t appliedHeight) {
    std::lock_guard lock(g_logMutex);
    if (g_refusedGrowth) return;
    g_refusedGrowth = true;
    std::fprintf(stderr,
                 "[native-res] refuse cible=%ux%u > demande=%ux%u (source=%s) : l'invite a alloue pour %ux%u\n",
                 appliedWidth, appliedHeight, requestedWidth, requestedHeight, source, requestedWidth,
                 requestedHeight);
    std::fflush(stderr);
}

}  // namespace

namespace {
constexpr Mode originalOutput {};
constexpr Mode output1440 {true, 2560, 1440};
std::atomic<const Mode*> requestedOutput {nullptr};
std::atomic<const Mode*> activeOutput {nullptr};
}
void RequestOutput(bool use1440) noexcept {
    requestedOutput.store(use1440 ? &output1440 : &originalOutput);
}
const Mode& NextOutput() noexcept {
    const auto* target = requestedOutput.load();
    return target ? *target : Configured();
}
void CommitOutput(const Mode& mode) noexcept {
    if (&mode == &originalOutput || &mode == &output1440) activeOutput.store(&mode);
}
const Mode& Configured() noexcept {
    if (const auto* active = activeOutput.load()) return *active;
    static const Mode kMode = [] {
        Mode mode;
        bool decided = false;
        const char* source = "";
        if (const char* env = std::getenv("APS5_NATIVE_RES")) {
            const Parsed parsed = Parse(Trimmed(env));
            // Une valeur explicite (dont 0) tranche : le fichier n'est alors pas lu. Une valeur
            // non supportee est refusee plus haut et laisse la main a liaison\native-res.txt.
            decided = parsed.status != Status::Absent;
            if (parsed.status == Status::Armed) {
                mode.armed = true;
                mode.width = parsed.width;
                mode.height = parsed.height;
                source = "env APS5_NATIVE_RES";
            }
        }
        if (!decided) {
            std::string text;
            if (ReadLeverText(text)) {
                const Parsed parsed = Parse(text);
                if (parsed.status == Status::Armed) {
                    mode.armed = true;
                    mode.width = parsed.width;
                    mode.height = parsed.height;
                    source = "liaison\\native-res.txt";
                }
            }
        }
        if (mode.armed) {
            std::fprintf(stderr, "[native-res] arme %ux%u (%s)\n", mode.width, mode.height, source);
            std::fflush(stderr);
            std::atexit(&ReportTotal);
        }
        return mode;
    }();
    return kMode;
}

bool Substitute(std::uint32_t* width, std::uint32_t* height, const char* source) noexcept {
    return SubstituteFor(Configured(), width, height, source);
}
bool SubstituteFor(const Mode& mode, std::uint32_t* width, std::uint32_t* height, const char* source) noexcept {
    if (width == nullptr || height == nullptr || source == nullptr) return false;
    
    if (!mode.armed) return false;
    const std::uint32_t requestedWidth = *width;
    const std::uint32_t requestedHeight = *height;
    if (requestedWidth == 0 || requestedHeight == 0) return false;
    std::uint32_t appliedWidth = 0;
    std::uint32_t appliedHeight = 0;
    FitContain(requestedWidth, requestedHeight, mode.width, mode.height, &appliedWidth, &appliedHeight);
    if (appliedWidth == requestedWidth && appliedHeight == requestedHeight) return false;
    const std::uint64_t requestedPixels = static_cast<std::uint64_t>(requestedWidth) * requestedHeight;
    const std::uint64_t appliedPixels = static_cast<std::uint64_t>(appliedWidth) * appliedHeight;
    if (appliedPixels > requestedPixels) {
        LogRefusedGrowth(source, requestedWidth, requestedHeight, appliedWidth, appliedHeight);
        return false;
    }
    const auto total = g_substitutions.fetch_add(1) + 1;
    *width = appliedWidth;
    *height = appliedHeight;
    if (!AlreadyLogged(source, requestedWidth, requestedHeight, appliedWidth, appliedHeight)) {
        LogSubstitution(source, requestedWidth, requestedHeight, appliedWidth, appliedHeight, total);
    }
    return true;
}

void ReportModeOnly(const char* source, std::uint64_t mode) noexcept {
    if (!Configured().armed) return;
    std::lock_guard lock(g_logMutex);
    if (g_reportedMode) return;
    g_reportedMode = true;
    std::fprintf(stderr, "[native-res] mode=%llu non porteur de taille, inchange (source=%s)\n",
                 static_cast<unsigned long long>(mode), source != nullptr ? source : "?");
    std::fflush(stderr);
}

// Levier 36 : memoire de la taille effectivement appliquee. Aucune substitution acceptee -> 0.
void SetAppliedSize(std::uint32_t width, std::uint32_t height) noexcept {
    if (!Configured().armed || width == 0 || height == 0) return;
    g_appliedPacked.store(PackSize(width, height), std::memory_order_relaxed);
}

void ClearAppliedSize() noexcept {
    g_appliedPacked.store(0, std::memory_order_relaxed);
}

// Levier 36 : ce que sceVideoOutGetResolutionStatus annonce. Toujours une taille REELLE : la
// derniere taille appliquee aux buffers si elle existe, sinon celle que l'invite a enregistree
// (deja dans *width/*height, via cfg->width/height qui suit CommitBufferGroup). La cible du levier
// n'est jamais annoncee seule : une cible refusee (pitch trop court, cible plus grande que la
// demande) n'a pas ete allouee par l'invite, l'annoncer decrirait une surface inexistante.
// Desarme, ou arme sans substitution appliquee : rien n'est ecrit, comportement d'origine.
void StatusSize(std::uint32_t* width, std::uint32_t* height) noexcept {
    if (width == nullptr || height == nullptr) return;
    const Mode& mode = Configured();
    if (!mode.armed) return;
    const std::uint64_t appliedPacked = g_appliedPacked.load(std::memory_order_relaxed);
    if (appliedPacked != 0) {
        *width = static_cast<std::uint32_t>(appliedPacked >> 32);
        *height = static_cast<std::uint32_t>(appliedPacked & 0xffffffffull);
    }
    const std::uint32_t statusWidth = *width;
    const std::uint32_t statusHeight = *height;
    // Une ligne par valeur de statut, jamais une par image : l'API interroge le statut a chaque
    // frame. Le reste des compteurs (substitutions, refus, total) n'est pas touche.
    const std::uint64_t key = PackSize(statusWidth, statusHeight);
    if (g_statusLogged.exchange(key, std::memory_order_relaxed) == key) return;
    std::lock_guard lock(g_logMutex);
    std::fprintf(stderr, "[native-res] statut=%ux%u (applique=%ux%u, demande=%ux%u)\n", statusWidth,
                 statusHeight, static_cast<std::uint32_t>(appliedPacked >> 32),
                 static_cast<std::uint32_t>(appliedPacked & 0xffffffffull), mode.width, mode.height);
    std::fflush(stderr);
}

void ReportTotal() noexcept {
    if (!Configured().armed) return;
    const auto total = g_substitutions.load();
    std::lock_guard lock(g_logMutex);
    // La ligne est deja emise par chaque substitution nouvelle : on ne la repete pas quand le
    // compteur n'a pas bouge (fermeture de port puis atexit, par exemple).
    if (total == g_lastReportedTotal) return;
    g_lastReportedTotal = total;
    std::fprintf(stderr, "[native-res] total substitutions=%llu\n", total);
    std::fflush(stderr);
}

}  // namespace VideoOut::NativeRes
