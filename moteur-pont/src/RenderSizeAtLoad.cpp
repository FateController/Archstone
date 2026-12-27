// RenderSizeAtLoad.cpp - taille du rendu 3D de Demon's Souls, portage de KytyPS5 (loader/demonsSoulsRenderSize.cpp,
// GPL-2, commit 65433d2). Le mode Performance calcule la 3D en 2560x1440 puis la reconstruit en 3840x2160 ; seule la
// taille de la 3D change ici, l'interface et la sortie restent en 4K.
// Reglage : KYTY_RENDER_HEIGHT, ou render-height.txt dans APS5_LEVER_DIR (480 a 2160, 16:9). Absent, 0 ou taille d'origine : inerte.
// Pose au chargement du PRX, avant tout code invite. Les trois endroits sont verifies avant la moindre ecriture.

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <initializer_list>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "PerformanceSize.hpp"
#include "../../../../Archstone-Sources/core/ModesUpscaling.hpp"
#ifndef APS5_PERFORMANCE_TEST
extern "C" void Aps5BeginImageRenewal(uint32_t, uint32_t, bool);
#endif

#ifndef APS5_PERFORMANCE_TEST
#include "OmbresLampes.inc"   // [ombres-moyen]
#endif

namespace {

uint32_t kWidths[5] {1600, 1920, 2560, 3840, 2688};
uint32_t kHeights[5] {900, 1080, 1440, 2160, 1512};
constexpr int      kPerformance = 2;

struct Range { unsigned char* begin; size_t size; };

std::vector<Range> Sections() {
    std::vector<Range> out;
    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    if (base == nullptr) { return out; }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto* s   = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        // decoupe en regions lisibles : une section peut avoir des pages reservees
        unsigned char* at  = base + s[i].VirtualAddress;
        unsigned char* end = at + s[i].Misc.VirtualSize;
        while (at < end) {
            MEMORY_BASIC_INFORMATION info {};
            if (::VirtualQuery(at, &info, sizeof(info)) == 0) { break; }
            auto*      stop = std::min(end, static_cast<unsigned char*>(info.BaseAddress) + info.RegionSize);
            const bool ok   = info.State == MEM_COMMIT && (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0;
            if (ok && !out.empty() && out.back().begin + out.back().size == at) {
                out.back().size += static_cast<size_t>(stop - at);
            } else if (ok) {
                out.push_back({at, static_cast<size_t>(stop - at)});
            }
            at = stop;
        }
    }
    return out;
}

bool Inside(const std::vector<Range>& all, const unsigned char* p, size_t n) {
    return std::any_of(all.begin(), all.end(), [&](const Range& r) { return p >= r.begin && p + n <= r.begin + r.size; });
}

bool HoldsPair(const std::vector<Range>& all, const unsigned char* p, uint32_t w, uint32_t h) {
    uint32_t pair[2] {};
    if (!Inside(all, p, sizeof(pair))) { return false; }
    std::memcpy(pair, p, sizeof(pair));
    return pair[0] == w && pair[1] == h;
}

unsigned char* UniqueData(const std::vector<Range>& all, const void* data, size_t n) {
    unsigned char* found = nullptr;
    const auto*    key   = static_cast<const unsigned char*>(data);
    for (const auto& r: all) {
        auto* end = r.begin + r.size;
        for (auto* at = std::search(r.begin, end, key, key + n); at != end; at = std::search(at + 1, end, key, key + n)) {
            if (found != nullptr) { return nullptr; }
            found = at;
        }
    }
    return found;
}

uint32_t Requested() {
    if (const char* v = std::getenv("KYTY_RENDER_HEIGHT"); v != nullptr && *v != 0) { return static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
    const char* dir = std::getenv("APS5_LEVER_DIR");
    if (dir == nullptr) { return 0; }
    uint32_t height = 0;
    if (FILE* f = std::fopen((std::string(dir) + "\\render-height.txt").c_str(), "r"); f != nullptr) {
        if (std::fscanf(f, "%u", &height) != 1) { height = 0; }
        std::fclose(f);
    }
    return height;
}

std::atomic<uint32_t> g_installed_height{0};
PerformanceSize::Request request;
struct PerformanceData {
    unsigned char *pair, *width, *height;
    PerformanceSize::Size expected;
};
PerformanceData preset {};
std::atomic<bool> live{false};
bool livePro = false;

// Width and height can share a page. Windows can report PAGE_WRITECOPY
// after the first VirtualProtect on an image, before the first store.
bool UpdatePreset(PerformanceSize::Size next, bool loading = false) {
    using PerformanceSize::Size;
    unsigned char* fields[] = {preset.pair, preset.width, preset.height};
    const size_t lengths[] = {sizeof(Size), sizeof(uint32_t), sizeof(uint32_t)};
    DWORD original[3] {};
    unsigned acquired = 0;
    for (; acquired < 3; ++acquired) {
        auto* ptr = fields[acquired];
        MEMORY_BASIC_INFORMATION page {};
        const bool mapped = ptr && VirtualQuery(ptr, &page, sizeof(page)) && page.State == MEM_COMMIT;
        const bool ordinary = page.Protect == PAGE_READONLY || page.Protect == PAGE_READWRITE;
        const bool image = loading && page.Type == MEM_IMAGE && page.Protect == PAGE_WRITECOPY;
        if (!mapped || reinterpret_cast<uintptr_t>(ptr) % lengths[acquired] ||
            (!ordinary && !image) ||
            !VirtualProtect(ptr, lengths[acquired], PAGE_READWRITE, &original[acquired])) {
            std::fprintf(stderr, "[rendu-3d] champ=%u protection=%lx type=%lx erreur=%lu\n",
                         acquired, page.Protect, page.Type, GetLastError());
            break;
        }
    }
    const bool valid = acquired == 3 &&
        !std::memcmp(preset.pair, &preset.expected, sizeof(Size)) &&
        !std::memcmp(preset.width, &preset.expected.width, sizeof(uint32_t)) &&
        !std::memcmp(preset.height, &preset.expected.height, sizeof(uint32_t));
    if (acquired == 3 && !valid) std::fprintf(stderr, "[rendu-3d] valeurs modifiees avant pose\n");
    if (valid) {
        std::memcpy(preset.width, &next.width, sizeof(uint32_t));
        std::memcpy(preset.height, &next.height, sizeof(uint32_t));
        std::memcpy(preset.pair, &next, sizeof(Size));
        preset.expected = next;
    }
    bool restored = true;
    while (acquired) {
        --acquired;
        DWORD ignored;
        if (!VirtualProtect(fields[acquired], lengths[acquired], original[acquired], &ignored)) restored = false;
    }
    if (!restored) std::fprintf(stderr, "[rendu-3d] restauration protection incomplete\n");
    return valid && restored;
}

// [taa] A chaque image, le jeu choisit lui-meme entre son TAA et la reconstruction Pro (DLSS / FSR chez nous) avec un
// petit test (VA jeu 0xa53700, trois appels : gigue, finesse, traitement) : « mode 5 et hauteur 3D >= seuil ». Le seuil vit
// dans notre section .3dmode (build-same-mode.py) : le changer suffit pour passer de l'un a l'autre sans redemarrer.
constexpr float kSeuilReconstruction = 160.0f, kSeuilTaa = 1.0e9f;
float* g_seuil = nullptr;

// [cadre-2612] la section se deplace avec la conversion protegee : on la cherche par son nom
bool DansSection3d(unsigned char* base, const unsigned char* p) {
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto* s = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        if (std::memcmp(s[i].Name, ".3dmode", 8) == 0) return p >= base + s[i].VirtualAddress && p < base + s[i].VirtualAddress + 0x200;
    return false;
}
float* TrouverSeuil(const std::vector<Range>& all) {
    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* code = base + 0xa63700;
    constexpr unsigned char debut[] {0x48,0x8d,0x05,0x81,0x72,0x4b,0x02,0x48,0x8b,0x00,0x83,0x78,0x3c,0x05,0x75,0x15,0x48,0x8b,0x46,0x50,0xc5,0xfa,0x10,0x40,0x04,0xc5,0xf8,0x2e,0x05};
    constexpr unsigned char fin[] {0x0f,0x93,0xc0,0xc3,0x31,0xc0,0xc3};
    if (base == nullptr || !Inside(all, code, 40) || std::memcmp(code, debut, sizeof(debut)) != 0 || std::memcmp(code + 33, fin, sizeof(fin)) != 0) return nullptr;
    int32_t d = 0;
    std::memcpy(&d, code + 29, 4);
    auto* p = code + 33 + d;
    float v = 0;
    if (!Inside(all, p, 4) || !DansSection3d(base, p)) return nullptr;   // notre section, jamais une constante partagee du jeu
    std::memcpy(&v, p, 4);
    return v == 720.0f ? reinterpret_cast<float*>(p) : nullptr;
}
bool PoserSeuil(float v) {
    DWORD avant = 0, ignore = 0;
    if (g_seuil == nullptr || !VirtualProtect(g_seuil, 4, PAGE_EXECUTE_READWRITE, &avant)) return false;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(g_seuil), std::bit_cast<LONG>(v));
    VirtualProtect(g_seuil, 4, avant, &ignore);
    return true;
}

// [taa-alpha] (Claude 22/12) En chemin Pro, le jeu cree les deux images de sortie du TAA (kRTT_TemporalAA_Color_Out_A / B, VA 0x916b7b et
// 0x916bbe) au format 22 = 11_11_10, sans alpha. Son TAA range pourtant dans l'alpha l'etiquette de chaque pixel et refuse l'historique
// quand elle ne correspond pas : bords bruts du personnage et image qui tremble. En chemin normal il utilise le format 1 = 16_16_16_16.
// On met ce format-la. ARCHSTONE_TAA_ALPHA=0 garde celui du jeu.
void SortieTaaAvecAlpha(const std::vector<Range>& all) {
    if (const char* v = std::getenv("ARCHSTONE_TAA_ALPHA"); v != nullptr && v[0] == '0') return;
    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    constexpr unsigned char attendu[] {0x41,0xb8,1,0,0,0,0x41,0xb9,0x16,0,0,0,0x41,0x56,0x50,0x6a,0,0x6a,0,0xe8};
    int faits = 0;
    unsigned char* sites[] {base + 0x926b75, base + 0x926bb8};
    for (auto* p: sites) if (base == nullptr || !Inside(all, p, sizeof(attendu)) || std::memcmp(p, attendu, sizeof(attendu)) != 0) { std::fprintf(stderr, "[taa-alpha] code du jeu non reconnu, rien change\n"); return; }
    for (auto* p: sites) {
        DWORD avant = 0, ignore = 0;
        if (!VirtualProtect(p + 8, 4, PAGE_EXECUTE_READWRITE, &avant)) continue;
        p[8] = 1;
        VirtualProtect(p + 8, 4, avant, &ignore);
        ::FlushInstructionCache(::GetCurrentProcess(), p, 16);
        faits++;
    }
    std::fprintf(stderr, "[taa-alpha] sorties du TAA avec alpha : %d sur 2\n", faits);
}

// [sortie] L'executable d'Archstone sort en 2560x1440. Cette taille vit dans une paire de constantes (modes 3 et 5), deux creations d'images
// et une table. Tout est verifie avant la moindre ecriture ; au moindre doute la sortie reste en 1440p.
uint32_t g_sortie = 1440;

// [sortie-direct] (Fate, 22/12 22h06) Changer la taille de l'image finale en pleine partie. Le jeu relit deja toutes ses tailles quand il
// refait ses images (VA 0x90a600) ; il ne manquait que les deux images d'ecran, creees une seule fois au demarrage. On les cree donc a la
// taille de l'ecran, et le jeu en recoit une « vue » a la taille choisie avec sa propre fonction (VA 0x8ff080, celle de ses vues 1080p).
// Gestionnaire (VA 0x2f0a988) : +0x18 et +0x20 = images des modes 3 a 5, +8 et +0x10 = vues des modes 1 et 2, jamais utilises ici.
// ARCHSTONE_SORTIE_DIRECT=0 : comme avant, au prochain lancement seulement.
uint32_t g_ecran = 0;          // hauteur des deux images creees, 0 = changement en direct indisponible
bool     g_ecranVues = false;  // les grandes images sont en +8 et +0x10, le jeu a demarre sur les vues
constexpr uint32_t kTaillesEcran[] {1080, 1440, 1800, 2160};

uint32_t HauteurEcran() {
    const auto user = ::LoadLibraryW(L"user32.dll");
    using Lire = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*);
    const auto lire = user != nullptr ? reinterpret_cast<Lire>(::GetProcAddress(user, "EnumDisplaySettingsW")) : nullptr;
    DEVMODEW mode {};
    mode.dmSize = sizeof(mode);
    if (lire == nullptr || !lire(nullptr, ENUM_CURRENT_SETTINGS, &mode) || mode.dmPelsHeight == 0) return 0;
    const uint32_t place = std::min<uint32_t>(mode.dmPelsHeight, mode.dmPelsWidth * 9u / 16u + 4u);   // memes regles que Sortie.ps1
    uint32_t h = 0;
    for (const uint32_t t: kTaillesEcran) if (t <= place) h = t;
    return h;
}

// code attendu autour des deux creations : largeur puis hauteur de la vue, rangement de l'image, rangement de la vue
bool CodeEcranReconnu(const std::vector<Range>& all, const unsigned char* base) {
    struct Code { uint32_t rva; unsigned char octets[8]; size_t n; };
    static constexpr Code codes[] {{0x91b00e, {0xba, 0x80, 7, 0, 0}, 5}, {0x91b013, {0xb9, 0x38, 4, 0, 0}, 5}, {0x91b020, {0x48, 0x89, 0x43, 0x18}, 4}, {0x91b029, {0x48, 0x89, 0x43, 0x08}, 4},
                                   {0x91b0b4, {0xba, 0x80, 7, 0, 0}, 5}, {0x91b0b9, {0xb9, 0x38, 4, 0, 0}, 5}, {0x91b0c6, {0x48, 0x89, 0x43, 0x20}, 4}, {0x91b0cf, {0x48, 0x89, 0x43, 0x10}, 4},
                                   {0x90f080, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56}, 8}, {0x91a600, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56}, 8}};
    for (const auto& c: codes) if (base == nullptr || !Inside(all, base + c.rva, c.n) || std::memcmp(base + c.rva, c.octets, c.n) != 0) return false;
    return true;
}
bool Ecrire(unsigned char* p, const void* v, size_t n) {
    DWORD avant = 0, ignore = 0;
    if (!VirtualProtect(p, n, PAGE_EXECUTE_READWRITE, &avant)) return false;
    std::memcpy(p, v, n);
    VirtualProtect(p, n, avant, &ignore);
    return true;
}
bool PoserSortie(const std::vector<Range>& all, bool pro) {
    const uint32_t h = ModesUpscaling::Sortie();
    const uint32_t w = ModesUpscaling::Largeur(h);
    // les deux images creees au demarrage servent d'abord a l'ecran titre du moteur, en 1080p : jamais plus petites (arret vu en 720p, 22/12 12h35)
    const uint32_t pw = std::max(w, 1920u), ph = std::max(h, 1080u);
    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    const char* voulu = std::getenv("ARCHSTONE_SORTIE_DIRECT");
    const bool direct = pro && (voulu == nullptr || voulu[0] != '0') && CodeEcranReconnu(all, base);
    const uint32_t eh = direct ? std::max(ph, HauteurEcran()) : ph, ew = eh == ph ? pw : ModesUpscaling::Largeur(eh);
    struct Champ { uint32_t rva, avant, apres; };
    const Champ champs[] {{0x2509550, 2560, w}, {0x2509554, 1440, h}, {0x91af75, 2560, ew}, {0x91af7a, 1440, eh}, {0x91b062, 2560, ew}, {0x91b067, 1440, eh},
                          {0x251eb78, 2560, w}, {0x251eb80, 2560, w}, {0x251eb8c, 1440, h}, {0x251eb94, 1440, h},
                          {0x251eb50, 2560, pro ? 2560 : w}, {0x251eb64, 1440, pro ? 1440 : h}};
    for (const auto& c: champs) {
        uint32_t v = 0;
        if (base != nullptr && Inside(all, base + c.rva, 4)) { std::memcpy(&v, base + c.rva, 4); }
        if (v != c.avant) {
            std::fprintf(stderr, "[sortie] %x vaut %u au lieu de %u : sortie gardee en 1440p\n", c.rva, v, c.avant);
            SetEnvironmentVariableA("ARCHSTONE_PRO_OUTPUT", "1440");
            return false;
        }
    }
    int faits = 0;
    for (const auto& c: champs) {
        DWORD avant = 0, ignore = 0;
        auto* p = base + c.rva;
        if (!VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &avant)) { continue; }
        std::memcpy(p, &c.apres, 4);
        VirtualProtect(p, 4, avant, &ignore);
        faits++;
    }
    if (direct && faits == static_cast<int>(std::size(champs))) {
        if (eh != ph) {   // le jeu demarre sur une vue a la taille choisie ; les grandes images vont dans les cases des modes 1 et 2
            constexpr unsigned char c8 = 0x08, c10 = 0x10, c18 = 0x18, c20 = 0x20;
            g_ecranVues = Ecrire(base + 0x91b00f, &pw, 4) && Ecrire(base + 0x91b014, &ph, 4) && Ecrire(base + 0x91b0b5, &pw, 4) && Ecrire(base + 0x91b0ba, &ph, 4) &&
                          Ecrire(base + 0x91b023, &c8, 1) && Ecrire(base + 0x91b02c, &c18, 1) && Ecrire(base + 0x91b0c9, &c10, 1) && Ecrire(base + 0x91b0d2, &c20, 1);
        }
        if (eh == ph || g_ecranVues) {
            g_ecran = eh;
            char texte[16] {};
            std::snprintf(texte, sizeof(texte), "%u", eh);
            SetEnvironmentVariableA("ARCHSTONE_SORTIE_MAX", texte);   // F1 : au-dela, au prochain lancement
        }
        std::fprintf(stderr, "[sortie-direct] images d'ecran en %ux%u, jeu en %ux%u : %s\n", ew, eh, pw, ph, g_ecran != 0 ? "changement en jeu pret" : "ECHEC");
    }
    ::FlushInstructionCache(::GetCurrentProcess(), base + 0x91af00, 0x300);
    if (!pro) { kWidths[kPerformance] = w; kHeights[kPerformance] = h; }
    g_sortie = h;
    std::fprintf(stderr, "[sortie] image finale en %ux%u (%d champs sur %d)\n", w, h, faits, static_cast<int>(std::size(champs)));
    return true;
}

void ApplySize(const std::vector<Range>& all, uint32_t height, bool pro) {
    PoserSortie(all, pro);
    const char* libre = std::getenv("ARCHSTONE_3D_LIBRE");   // [greffe2] sans la voie PS5 Pro, la 3D peut rester plus petite que la sortie (comme KytyPS5-DSW, 720 vers 1080)
    const bool  garde = libre != nullptr && libre[0] == '1';
    if ((!pro && !garde) || height > g_sortie) { height = height != 0 ? g_sortie : 0; }   // lancement TAA : la 3D est a la taille de la sortie
    if (pro) {
        SortieTaaAvecAlpha(all);
        g_seuil = TrouverSeuil(all);
        const bool pret = PoserSeuil(kSeuilReconstruction);
        SetEnvironmentVariableA("APS5_TAA_LIVE", pret ? "1" : nullptr);
        std::fprintf(stderr, "[taa] bascule TAA / reconstruction en jeu : %s\n", pret ? "prete (reconstruction des 160 lignes)" : "indisponible, seuil non reconnu");
        if (!pret && height != 0 && height < 720) height = std::min(720u, g_sortie);   // sous le seuil d'origine, le jeu dessine dans un coin de l'ecran
    }
    const int mode = pro ? 4 : kPerformance;
    const char* opt = std::getenv("APS5_RES_LIVE");
    const bool enableLive = opt && !std::strcmp(opt, "1");
    if (!height && enableLive) height = kHeights[mode];
    if (!height || (height == kHeights[mode] && !enableLive)) return;
    if (!ModesUpscaling::HauteurPermise(height)) {
        std::fprintf(stderr, "[rendu-3d] hauteur %u refusee (160 a 2160)\n", height);
        return;
    }
    const uint32_t width = ((height * 16u / 9u) + 4u) / 8u * 8u;
    unsigned char* constant = nullptr;
    int            sites    = 0;
    bool           unique   = true;
    for (const auto& r: all) {
        for (size_t i = 0; i + 17 <= r.size; i++) {
            auto* p = r.begin + i;
            if (p[0] != 0xC5 || p[1] != 0xFB || p[2] != 0x10 || p[3] != 0x0D || p[8] != 0xC5 || p[9] != 0xFB || p[10] != 0x10 || p[11] != 0x05) { continue; }
            if (pro ? (r.size - i < 21 || p[16] != 0xC6 || p[17] != 0x45 || p[19] != 1 || p[20] != 0xEB)
                    : p[16] != 0xEB) continue;
            int32_t output = 0, render = 0;
            std::memcpy(&output, p + 4, 4);
            std::memcpy(&render, p + 12, 4);
            auto* o = p + 8 + output;
            auto* d = p + 16 + render;
            if (!HoldsPair(all, o, ModesUpscaling::Largeur(g_sortie), g_sortie) ||
                !HoldsPair(all, d, kWidths[mode], kHeights[mode])) { continue; }
            sites++;
            if (constant != nullptr && constant != d) { unique = false; }
            constant = d;
        }
    }
    auto* widths  = UniqueData(all, kWidths, sizeof(kWidths));
    auto* heights = UniqueData(all, kHeights, sizeof(kHeights));
    if (sites != 2 || constant == nullptr || !unique || widths == nullptr || heights == nullptr) {
        std::fprintf(stderr, "[rendu-3d] reglages video non reconnus (cas=%d unique=%d largeurs=%d hauteurs=%d) : taille originale gardee\n", sites, unique ? 1 : 0,
                     widths != nullptr, heights != nullptr);
        std::fflush(stderr);
        return;
    }
    preset = {constant, widths + mode * 4, heights + mode * 4, {kWidths[mode], kHeights[mode]}};
    const bool unchanged = height == kHeights[mode];
    const bool ok = unchanged || UpdatePreset({width, height}, true);
    if (ok && !unchanged) { g_installed_height = height; }
    if (ok && enableLive) {
        livePro = pro;
        char initial[16]{};
        std::snprintf(initial,sizeof(initial),"%u",height);
        SetEnvironmentVariableA("APS5_RES_INITIAL",initial);
        SetEnvironmentVariableA("APS5_RES_MODE",pro ? "5" : "3");
        live.store(true);
        SetEnvironmentVariableA("APS5_RES_READY", "1");
    }
    std::fprintf(stderr, "[rendu-3d] 3D en %ux%u mode %d (%d endroits) : %s\n", width, height, mode + 1, sites, ok ? "pose" : "ECHEC");
    std::fflush(stderr);
}

void Install() {
    const auto height = Requested();
    const char* pro = std::getenv("APS5_SUPER_RES_LOAD");
    if (height || std::getenv("APS5_RES_LIVE") || ModesUpscaling::Sortie() != 1440) ApplySize(Sections(), height, pro && std::atoi(pro) == 1);
}

struct RenderSizeAtLoad {
    RenderSizeAtLoad() { Install(); }
};
#ifndef APS5_PERFORMANCE_TEST
[[maybe_unused]] RenderSizeAtLoad g_renderSizeAtLoad;
[[maybe_unused]] const bool g_ombresLampes = (Ombres::Installer(), true);   // [ombres-moyen]
#endif

} // namespace

// hauteur de la 3D posee, 0 = celle du jeu (samplerCache.cpp : finesse des textures)
extern "C" uint32_t Aps5RenderHeight() { return g_installed_height; }

// 1 : le jeu utilise son propre TAA (la 3D doit deja etre a la taille de sortie) ; 0 : reconstruction DLSS / FSR.
extern "C" int Aps5SeuilTaa_nid_no_patch(int taa) { return PoserSeuil(taa != 0 ? kSeuilTaa : kSeuilReconstruction) ? 1 : 0; }

namespace {
// Fil du jeu, ecran vide : le jeu attend sceVideoOutIsFlipPending juste avant de relire ses tailles et de reenregistrer ses images d'ecran.
bool VuesEcran(unsigned char* base, uint32_t w, uint32_t h) {
    using CreerVue = void* (__attribute__((sysv_abi)) *)(void* image, uint32_t niveau, uint32_t largeur, uint32_t hauteur, uint32_t profondeur);
    static void* grandes[2] {};
    static std::vector<std::array<uint64_t, 3>> connues;   // hauteur, vue 0, vue 1 : une taille deja vue ne recree rien
    unsigned char* g = nullptr;
    std::memcpy(&g, base + 0x2f1a988, sizeof(g));
    if (g == nullptr) return false;
    if (grandes[0] == nullptr) {
        const size_t a = g_ecranVues ? 0x08 : 0x18;
        void* lues[2] {};
        std::memcpy(lues, g + a, sizeof(lues));
        for (void* t: lues) {   // largeur et hauteur de l'image, lues comme le jeu (VA 0x900e10 et 0x900e20)
            uint32_t taille[2] {};
            if (t == nullptr) return false;
            std::memcpy(taille, static_cast<unsigned char*>(t) + 0x264, sizeof(taille));
            if (taille[1] != g_ecran) { std::fprintf(stderr, "[sortie-direct] image d'ecran %ux%u au lieu de %u lignes : refus\n", taille[0], taille[1], g_ecran); return false; }
        }
        std::memcpy(grandes, lues, sizeof(grandes));
    }
    void* vues[2] {grandes[0], grandes[1]};
    if (h != g_ecran) {
        const auto deja = std::find_if(connues.begin(), connues.end(), [&](const auto& c) { return c[0] == h; });
        if (deja != connues.end()) {
            vues[0] = reinterpret_cast<void*>((*deja)[1]);
            vues[1] = reinterpret_cast<void*>((*deja)[2]);
        } else {
            const auto creer = reinterpret_cast<CreerVue>(base + 0x90f080);
            for (int i = 0; i < 2; i++) vues[i] = creer(grandes[i], 0, w, h, 1);
            if (vues[0] == nullptr || vues[1] == nullptr) return false;
            connues.push_back({h, reinterpret_cast<uint64_t>(vues[0]), reinterpret_cast<uint64_t>(vues[1])});
        }
    }
    std::memcpy(g + 0x18, vues, sizeof(vues));
    return true;
}
bool SortieEnDirect(uint32_t h) {
    if (g_ecran == 0 || h < 480 || h > g_ecran || h % 2 != 0) return false;
    if (h == g_sortie) return true;
    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    const uint32_t w = ModesUpscaling::Largeur(h), aw = ModesUpscaling::Largeur(g_sortie), ah = g_sortie;
    struct Champ { uint32_t rva, avant, apres; };
    const Champ champs[] {{0x2509550, aw, w}, {0x2509554, ah, h}, {0x251eb78, aw, w}, {0x251eb80, aw, w}, {0x251eb8c, ah, h}, {0x251eb94, ah, h}};
    for (const auto& c: champs) {
        uint32_t v = 0;
        std::memcpy(&v, base + c.rva, 4);
        if (v != c.avant) { std::fprintf(stderr, "[sortie-direct] %x vaut %u au lieu de %u : refus\n", c.rva, v, c.avant); return false; }
    }
    if (!VuesEcran(base, std::max(w, 1920u), std::max(h, 1080u))) return false;
    for (const auto& c: champs) if (!Ecrire(base + c.rva, &c.apres, 4)) return false;
    char texte[16] {};
    std::snprintf(texte, sizeof(texte), "%u", h);
    SetEnvironmentVariableA("ARCHSTONE_PRO_OUTPUT", texte);
    g_sortie = h;
    std::fprintf(stderr, "[sortie-direct] image finale en %ux%u\n", w, h);
    return true;
}
} // namespace

extern "C" int Aps5LiveBoundary_nid_no_patch(uint32_t height);
// Meme instant que Aps5LiveBoundary : la sortie d'abord, puis la 3D. 0 = rien n'a change, l'ancienne sortie reste.
extern "C" int Aps5LiveSortie_nid_no_patch(uint32_t height, uint32_t sortie) {
    if (!live.load() || !ModesUpscaling::HauteurPermise(height) || height > sortie || !SortieEnDirect(sortie)) return 0;
    return Aps5LiveBoundary_nid_no_patch(height);
}

// Only called after a blank flip and an empty queue on the submitting thread.
extern "C" int Aps5LiveBoundary_nid_no_patch(uint32_t height) {
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;
    if (!ModesUpscaling::HauteurPermise(height) || busy.test_and_set()) return 0;
    const PerformanceSize::Size next{((height * 16u / 9u + 4u) / 8u) * 8u, height};
    const bool changed = preset.expected != next;
    const bool ok = live.load() && (!changed || UpdatePreset(next));
    if (ok) {
        g_installed_height.store(height);
#ifndef APS5_PERFORMANCE_TEST
        Aps5BeginImageRenewal(next.width,next.height,livePro);
#endif
    } else {
        live.store(false);
        SetEnvironmentVariableA("APS5_RES_READY", nullptr);
    }
    busy.clear();
    return ok ? 1 : 0;
}

#ifdef APS5_PERFORMANCE_TEST
extern "C" bool Aps5RequestPerformanceSize(uint32_t height) {
    return live.load() && request.Choose(height);
}
extern "C" __declspec(dllexport) void Aps5PerformanceBoundary() {
    if (!live.load()) return;
    const auto size = request.Take();
    if (!size.height || size == preset.expected) return;
    const bool ok = UpdatePreset(size);
    if (!ok) live.store(false);
    std::fprintf(stderr, "[rendu-3d] Performance %ux%u : %s\n", size.width, size.height,
                 ok ? "prereglage prepare, rendu non confirme" : "refus, mise a jour desactivee");
}
#endif
