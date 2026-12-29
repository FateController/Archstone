#include "../../../../ArchHud/ArchHud.hpp"
#include "MenuI18n.hpp"
#include <string_view>
#include <unordered_map>
#include "prx/libSceVideoOut/include/VblankSchedule.hpp"   // [vblank-2112]
#include "prx/libSceVideoOut/include/DisplayWindow.hpp"
#include "prx/libSceVideoOut/include/ShaderScreen.hpp"
#include "prx/libSceVideoOut/include/Telemetry.hpp"
#include "prx/libSceVideoOut/include/NativeRes.hpp"
#include "prx/libSceAgcDriver/Execution/include/AspectFit.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceMouse/include/MouseState.hpp"
#include "prx/libkernel/AppMetadata/include/AppMetadata.hpp"
#include "Decoder/Png.hpp"
#ifdef _WIN32
#include "CarteLente.hpp"   // [carte-0114]
#endif
#include "SDL_vulkan.h"
#include <utility>
#include <vector>
#include <array>
#include <cstdint>
#include <emmintrin.h>
#include <algorithm>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <thread>
#include <cstring>
#include <cwchar>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include "SDL_syswm.h"
#include <windows.h>
#include "../../../../FsrLive.hpp"
#include "../../../../ModesUpscaling.hpp"
#include "../../ArchstoneSettings.hpp"
#include "SameMode.hpp"
#include "Touches.hpp"   // [touches-f1]
#include "../../../../ResolutionTrace.hpp"

#include <commctrl.h>
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include <d3d11.h>
#include <dxgi.h>
// [menu-imgui] le backend cache volontairement cette declaration derriere un #if 0 :
// elle doit vivre a la portee globale, pas dans le namespace anonyme du fichier.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

extern "C" bool Aps5MenuCapturesInput();
extern "C" bool Aps5MenuLastInputPad();

namespace {

// [menu-v2] instance de la fenetre et etat plein ecran, pour la ligne PLEIN ECRAN :
// la ligne agit sur la vraie fenetre (DisplayWindow::ToggleFullscreen), pas sur une valeur memorisee.
DisplayWindow* g_v2_window     = nullptr;
bool           g_v2_fullscreen = false;

// Point 15 : la fenetre du jeu appartient a l'hote. Son titre et son icone sont ceux
// d'Archstone, jamais ceux du jeu (param.json titleName / sce_sys/icon0.png).
constexpr const char* WindowCaption = "Archstone";
constexpr const char* WindowIconFileName = "archstone-icon.png";
constexpr const char* WindowIconEnvironment = "APS5_WINDOW_ICON";

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(std::string("DisplayWindow: ") + reason);
}

int initialDisplayIndex() {
    const auto value = std::getenv("ANYPS5_DISPLAY_INDEX");
    if (value == nullptr) return 0;
    char* end = nullptr;
    const auto index = std::strtol(value, &end, 10);
    const auto count = SDL_GetNumVideoDisplays();
    require(end != value && *end == '\0' && index >= 0 && index < count, "ANYPS5_DISPLAY_INDEX is not a connected display index");
    return static_cast<int>(index);
}

std::filesystem::path windowIconPath() {
    if (const char* configured = std::getenv(WindowIconEnvironment); configured != nullptr && *configured != '\0')
        return std::filesystem::path(configured);
    if (const char* base = SDL_GetBasePath(); base != nullptr) return std::filesystem::path(base) / WindowIconFileName;
    return {};
}

// Icone de la fenetre : un PNG Archstone, jamais icon0.png (visuel du jeu).
// Ordre de resolution : APS5_WINDOW_ICON, puis <dossier de l'exe>/archstone-icon.png.
// Une icone absente ou illisible n'empeche pas le demarrage : SDL garde son icone par defaut.
void applyAppIcon(SDL_Window* window) {
    const auto path = windowIconPath();
    if (path.empty()) return;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::fprintf(stderr, "DisplayWindow: no window icon at '%s' (set %s or drop %s next to the executable)\n", path.string().c_str(), WindowIconEnvironment, WindowIconFileName);
        return;
    }
    const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    file.close();
    if (bytes.empty()) {
        std::fprintf(stderr, "DisplayWindow: window icon '%s' is empty\n", path.string().c_str());
        return;
    }
    auto image = Decoder::Png::Decode(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
    if (!image.has_value()) {
        std::fprintf(stderr, "DisplayWindow: window icon '%s' is not a decodable PNG\n", path.string().c_str());
        return;
    }
    SDL_Surface* icon = SDL_CreateRGBSurfaceWithFormatFrom(image->pixels.data(), static_cast<int>(image->width), static_cast<int>(image->height), 32, static_cast<int>(image->width * 4), SDL_PIXELFORMAT_RGBA32);
    if (icon == nullptr) {
        std::fprintf(stderr, "DisplayWindow: %s\n", SDL_GetError());
        return;
    }
    SDL_SetWindowIcon(window, icon);
    SDL_FreeSurface(icon);
}

class SdlHostWindow final : public IHostFullscreenWindow {
public:
    explicit SdlHostWindow(SDL_Window* window) : window(window) {}

    bool IsFullscreen() const override {
        return (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    }

    void SetFullscreen(bool fullscreen) override {
        require(SDL_SetWindowFullscreen(window, fullscreen ? static_cast<Uint32>(SDL_WINDOW_FULLSCREEN_DESKTOP) : 0u) == 0, SDL_GetError());
    }

    HostWindowSize Size() const override {
        HostWindowSize size;
        SDL_GetWindowSize(window, &size.width, &size.height);
        return size;
    }

    void SetSize(HostWindowSize size) override {
        SDL_SetWindowSize(window, size.width, size.height);
    }

    void ShowCursor(bool show) override {
        require(SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE) >= 0, SDL_GetError());
    }

private:
    SDL_Window* window;
};

#ifdef _WIN32
constexpr UINT_PTR DisplayWindowSubclassId = 0x41505335u;
#endif

}

DisplayWindow::~DisplayWindow() {
    Destroy();
}

void DisplayWindow::Ensure(std::uint32_t sourceWidth, std::uint32_t sourceHeight) {
    require(sourceWidth != 0 && sourceHeight != 0, "source extent must be non-zero");
    if (window == nullptr) create(sourceWidth, sourceHeight);
    updateAspectRatio(sourceWidth, sourceHeight);
}

void DisplayWindow::create(std::uint32_t sourceWidth, std::uint32_t sourceHeight) {
    SDL_Rect usable{};
    const auto displayIndex = initialDisplayIndex();
    require(SDL_GetDisplayUsableBounds(displayIndex, &usable) == 0, SDL_GetError());
    require(DisplayWindowInitialSizePercent > 0 && DisplayWindowInitialSizePercent <= 100, "initial window size percent must be between 1 and 100");
    require(usable.w > 0 && usable.h > 0, "usable display extent must be positive");
    const auto boundsWidth = static_cast<std::uint32_t>(static_cast<std::uint64_t>(usable.w) * DisplayWindowInitialSizePercent / 100);
    const auto boundsHeight = static_cast<std::uint32_t>(static_cast<std::uint64_t>(usable.h) * DisplayWindowInitialSizePercent / 100);
    const auto initialSize = AgcDriver::ComputeContainSize_nid_postfix(sourceWidth, sourceHeight, boundsWidth, boundsHeight, true);
    require(initialSize.width >= DisplayWindowMinimumWidth && initialSize.height >= DisplayWindowMinimumHeight, "initial window extent is smaller than the minimum");
    const char* fullscreenSetting = std::getenv("ANYPS5_FULLSCREEN");
    bool unrecognizedFullscreen = false;
    const auto fullscreenMode = ParseHostFullscreenMode(fullscreenSetting, &unrecognizedFullscreen);
    if (unrecognizedFullscreen) std::fprintf(stderr, "%s\n", HostFullscreenWarning(fullscreenSetting).c_str());
    AgcDriverLockVulkanLoader_nid_postfix();
    const auto fullscreenFlag = fullscreenMode == HostFullscreenMode::Borderless ? static_cast<Uint32>(SDL_WINDOW_FULLSCREEN_DESKTOP) : 0u;
    // ANYPS5_WINDOW_WHEN_READY=1 : la fenetre nait cachee et n'est montree qu'a la
    // premiere image reelle (DisplayWindow::Reveal, appele par VideoOutDriver au
    // premier flip d'un tampon). Sans la variable, rien ne change : c'est le
    // comportement historique (fenetre visible des la creation).
    const char* whenReady = std::getenv("ANYPS5_WINDOW_WHEN_READY");
    deferShow = (whenReady != nullptr && whenReady[0] != '\0' && whenReady[0] != '0');
    // [passage-2212] Lance par Archstone : la fenetre reste cachee jusqu'a son ecran de chargement, sinon elle couvre le lanceur en noir.
    if (const HANDLE pret = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\ArchstoneJeuPret"); pret != nullptr) {
        deferShow = true;
        CloseHandle(pret);
    }
    const auto showFlag = deferShow ? static_cast<Uint32>(SDL_WINDOW_HIDDEN) : static_cast<Uint32>(SDL_WINDOW_SHOWN);
    window = SDL_CreateWindow(WindowCaption, SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex), SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex), static_cast<int>(initialSize.width), static_cast<int>(initialSize.height), showFlag | SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | fullscreenFlag);
    AgcDriverUnlockVulkanLoader_nid_postfix();
    require(window != nullptr, SDL_GetError());
    SDL_SetWindowMinimumSize(window, static_cast<int>(DisplayWindowMinimumWidth), static_cast<int>(DisplayWindowMinimumHeight));
    applyAppIcon(window);
    installSubclass();
    hostWindow = std::make_unique<SdlHostWindow>(window);
    fullscreen = std::make_unique<HostFullscreenState>(*hostWindow);
    fullscreen->Adopt(fullscreenMode, HostWindowSize{static_cast<int>(initialSize.width), static_cast<int>(initialSize.height)});
    g_v2_window     = this;
    g_v2_fullscreen = fullscreenMode == HostFullscreenMode::Borderless;
}

void DisplayWindow::Reveal() {
    // [premier-plan] (24/12, demande Fate) passe proprement la fenetre du jeu au premier plan au lancement.
    if (window == nullptr || !deferShow || revealed) return;
    revealed = true;
    SDL_ShowWindow(window);
    SDL_RaiseWindow(window);
    SDL_SysWMinfo wm {};
    SDL_VERSION(&wm.version);
    if (SDL_GetWindowWMInfo(window, &wm) && wm.info.win.window != nullptr) {
        HWND hwnd = wm.info.win.window;
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        BringWindowToTop(hwnd);
    }
}

void DisplayWindow::updateAspectRatio(std::uint32_t sourceWidth, std::uint32_t sourceHeight) {
    aspectWidth = sourceWidth;
    aspectHeight = sourceHeight;
}

void DisplayWindow::Destroy() noexcept {
    if (window == nullptr) return;
    g_v2_window = nullptr;
    if (fullscreen) fullscreen->Release();
    fullscreen.reset();
    hostWindow.reset();
    removeSubclass();
    SDL_DestroyWindow(window);
    window = nullptr;
    revealed = false;
}

SDL_Window* DisplayWindow::Handle() const {
    return window;
}

void DisplayWindow::ToggleFullscreen() {
    require(window != nullptr && fullscreen != nullptr, "window must exist before toggling fullscreen");
    fullscreen->Toggle();
    RefreshCursor();
}

// [f1-souris] le curseur est montre des que le jeu ou le menu F1 lit la souris
void DisplayWindow::RefreshCursor() {
    if (window == nullptr || !fullscreen) return;
    const bool menu = Aps5MenuCapturesInput();
    fullscreen->Refresh(menu || MouseIsOpen_nid_no_patch());
    if (menu) SDL_ShowCursor(Aps5MenuLastInputPad() ? SDL_DISABLE : SDL_ENABLE);
    else if ((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) == 0) SDL_ShowCursor(SDL_ENABLE);
}

void DisplayWindow::DrawableSize(std::uint32_t& width, std::uint32_t& height) const {
    if (window == nullptr) {
        width = 0;
        height = 0;
        return;
    }
    int drawableWidth = 0;
    int drawableHeight = 0;
    SDL_Vulkan_GetDrawableSize(window, &drawableWidth, &drawableHeight);
    width = drawableWidth > 0 ? static_cast<std::uint32_t>(drawableWidth) : 0;
    height = drawableHeight > 0 ? static_cast<std::uint32_t>(drawableHeight) : 0;
}

namespace {
bool TitleEveryFrame() {
#ifdef _WIN32
    return true;
#else
    return std::getenv("APS5_TITLE_EVERY_FRAME") != nullptr;
#endif
}
}

void DisplayWindow::UpdateTitle() {
    require(window != nullptr, "window must exist before updating title");
    static auto fpsStart = std::chrono::steady_clock::now();
    static std::uint64_t fpsFrames = 0;
    static double currentFps = 0.0;
    static const bool everyFrame = TitleEveryFrame();
    static auto titleSet = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    frameNum++;
    fpsFrames++;
    const double elapsed = std::chrono::duration<double>(now - fpsStart).count();
    if (elapsed >= 2.0) {
        currentFps = static_cast<double>(fpsFrames) / elapsed;
        fpsStart = now;
        fpsFrames = 0;
    }
    if (everyFrame || frameNum == 1 || now - titleSet >= std::chrono::seconds(1)) {
        // [titre-fixe] plus de compteur dans la barre de titre : les mesures sont dans la boite FPS
        SDL_SetWindowTitle(window, WindowCaption);
        titleSet = now;
    }
    RefreshCursor();
    if (auto* telemetry = VideoOutTelemetry::Instance(); telemetry != nullptr && (frameNum == 1 || frameNum % 30 == 0)) telemetry->EmitPresent(frameNum, currentFps);
}

void DisplayWindow::installSubclass() {
#ifdef _WIN32
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    require(SDL_GetWindowWMInfo(window, &info) == SDL_TRUE, SDL_GetError());
    require(info.subsystem == SDL_SYSWM_WINDOWS, "unsupported window subsystem");
    const auto attached = SetWindowSubclass(info.info.win.window, reinterpret_cast<SUBCLASSPROC>(&DisplayWindow::windowProc), DisplayWindowSubclassId, reinterpret_cast<DWORD_PTR>(this));
    require(attached != FALSE, "SetWindowSubclass failed");
#endif
}

void DisplayWindow::removeSubclass() noexcept {
#ifdef _WIN32
    if (window == nullptr) return;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(window, &info) != SDL_TRUE) return;
    if (info.subsystem != SDL_SYSWM_WINDOWS) return;
    RemoveWindowSubclass(info.info.win.window, reinterpret_cast<SUBCLASSPROC>(&DisplayWindow::windowProc), DisplayWindowSubclassId);
#endif
}

void DisplayWindow::applyAspectRatio(void* hwnd, std::uintptr_t edge, void* rect) const {
#ifdef _WIN32
    require(aspectWidth != 0 && aspectHeight != 0, "source extent must be non-zero during resize");
    RECT windowBounds{};
    RECT clientBounds{};
    require(GetWindowRect(static_cast<HWND>(hwnd), &windowBounds) != FALSE, "GetWindowRect failed");
    require(GetClientRect(static_cast<HWND>(hwnd), &clientBounds) != FALSE, "GetClientRect failed");
    const auto frameWidth = (windowBounds.right - windowBounds.left) - (clientBounds.right - clientBounds.left);
    const auto frameHeight = (windowBounds.bottom - windowBounds.top) - (clientBounds.bottom - clientBounds.top);
    require(frameWidth >= 0 && frameHeight >= 0, "invalid window frame extent");
    auto* bounds = static_cast<RECT*>(rect);
    const auto clientWidth = bounds->right - bounds->left - frameWidth;
    const auto clientHeight = bounds->bottom - bounds->top - frameHeight;
    require(clientWidth > 0 && clientHeight > 0, "resized client extent must be positive");
    if (edge == WMSZ_TOP || edge == WMSZ_BOTTOM) {
        const auto width = AgcDriver::ComputeWidthForHeight_nid_postfix(aspectWidth, aspectHeight, static_cast<std::uint32_t>(clientHeight));
        bounds->right = bounds->left + static_cast<LONG>(width) + frameWidth;
        return;
    }
    const auto height = AgcDriver::ComputeHeightForWidth_nid_postfix(aspectWidth, aspectHeight, static_cast<std::uint32_t>(clientWidth));
    if (edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) bounds->top = bounds->bottom - static_cast<LONG>(height) - frameHeight;
    else bounds->bottom = bounds->top + static_cast<LONG>(height) + frameHeight;
#else
    static_cast<void>(hwnd);
    static_cast<void>(edge);
    static_cast<void>(rect);
#endif
}

std::intptr_t DisplayWindow::windowProc(void* hwnd, unsigned int message, std::uintptr_t wParam, std::intptr_t lParam, std::uintptr_t subclassId, std::uintptr_t referenceData) {
#ifdef _WIN32
    static_cast<void>(subclassId);
    if (message == WM_SIZING) {
        reinterpret_cast<const DisplayWindow*>(referenceData)->applyAspectRatio(hwnd, wParam, reinterpret_cast<void*>(lParam));
        return TRUE;
    }
    return DefSubclassProc(static_cast<HWND>(hwnd), message, static_cast<WPARAM>(wParam), static_cast<LPARAM>(lParam));
#else
    static_cast<void>(hwnd);
    static_cast<void>(message);
    static_cast<void>(wParam);
    static_cast<void>(lParam);
    static_cast<void>(subclassId);
    static_cast<void>(referenceData);
    return 0;
#endif
}

// ---------------------------------------------------------------------------
// Ecran de progression de la compilation des shaders (levier "shader-screen").
//
// Pendant la precompilation des pipelines, la fenetre existe deja (DisplayWindow, creee
// par VideoOutDriver::presentLoop) mais aucune image Vulkan n'est presentee : rien a
// montrer. libSceAgcDriver recoit l'avancement du moteur (ShowPrecompileNotice /
// ShowManifestProgress) et le publie dans un bloc de memoire partagee nomme ; on le lit
// ici et on le peint en GDI dans la zone cliente, puis on rend la main au premier flip.
//
// Aucun symbole d'un autre PRX n'est appele : le contrat (SharedBlock) est duplique,
// le canal est le bloc nomme. Levier 0 (defaut) : aucun mapping ouvert, aucune lecture,
// aucun dessin, aucune ligne de journal. Hors Windows : inerte.
//
// Cote API : uniquement du C (fopen/fgets, swprintf, GDI, kernel32). Pas de <fstream>,
// pas de std::wstring, pas de std::filesystem : la surface d'import du PRX ne bouge que
// par les quatre fonctions kernel32 du bloc nomme, et aucun import existant ne disparait.
// ---------------------------------------------------------------------------
#ifdef _WIN32
namespace VideoOut {
extern std::atomic<bool> g_generation_adaptative;
extern std::atomic<int> g_live_fps_limit;   // [menu-b9] VideoOutDriver.cpp
extern std::atomic<int> g_live_vblank_hz;   // [vblank-2112] VideoOutDriver.cpp
}
namespace VideoOut::ShaderScreen {

namespace {

// Doit rester IDENTIQUE a KytyShim::ShaderScreen::SharedBlock (cote libSceAgcDriver).
struct SharedBlock {
	std::uint32_t magic;
	std::uint32_t version;
	std::uint32_t seq;            // seqlock : impair pendant une ecriture
	std::uint32_t visible;        // 1 tant qu'une barre est affichee
	std::uint32_t done;           // shaders et pipelines termines
	std::uint32_t total;          // done + ce qui reste
	std::uint32_t pipelines_left;
	std::uint32_t shaders_left;
	// [archstone-screen] compteurs separes publies par le precompilateur (meme ordre que ShaderScreenPublish.hpp).
	std::uint32_t shaders_done;
	std::uint32_t shaders_total;
	std::uint32_t pipelines_done;
	std::uint32_t pipelines_total;
	std::uint32_t elapsed_ms;     // depuis le premier instantane publie
	std::uint32_t notice_done;    // pipelines termines (avis de precompilation)
	std::uint32_t notice_total;   // pipelines au total
	std::uint32_t notice_visible;
	std::uint64_t stamp_ms;       // GetTickCount64() de la derniere ecriture
};
static_assert(sizeof(SharedBlock) == 72, "SharedBlock doit rester identique cote AgcDriver");

constexpr std::uint32_t SharedMagic   = 0x35534353u;   // "SCS5"
constexpr std::uint32_t SharedVersion = 2;
constexpr const wchar_t* SharedName   = L"Local\\ArchstoneShaderScreen_v1";
constexpr std::uint64_t StaleMs       = 4000;          // publieur muet : la precompilation est finie
// [archstone-window] Duree maximale pendant laquelle le panneau reste affiche apres le dernier
// avancement publie. Il recouvre l'ecran noir entre la fin de la precompilation et la premiere
// image du jeu ; au-dela, on rend la fenetre pour ne jamais masquer un jeu qui tourne.
constexpr std::uint64_t WaitHoldMs    = 45000;
constexpr std::uint64_t RepaintMs     = 15;    // [chargement-2212] 60 images par seconde : une image coute 0,2 a 0,6 ms
// Hors panneau visible, le cout doit etre nul : on n'ouvre le bloc nomme qu'une fois par AttachRetryMs,
// on ne le relit qu'une fois par ReadRetryMs, et on renonce definitivement (zero appel systeme) si
// rien n'a jamais ete publie apres GiveUpMs. Un demarrage sans precompilation ne paie rien.
constexpr std::uint64_t AttachRetryMs = 200;
constexpr std::uint64_t ReadRetryMs   = 40;
constexpr std::uint64_t GiveUpMs      = 180000;
constexpr std::uint64_t TextsReloadMs = 2000;
constexpr int TextCount               = 192;
constexpr const char*   LeverDirDefault = "D:\\Games\\DS-Remake-Recomp\\liaison";

// Trois lignes de texte, neutres et parametrables : archstone-progress.txt a cote de
// l'executable, ou APS5_SHADER_PROGRESS_TEXT. Aucun nom de studio, de jeu ou de machine.
struct Texts {
	wchar_t title[TextCount];
	wchar_t counter[TextCount];
	wchar_t detail[TextCount];
};

// [fps-longshot] les temps de trame, un par present (fps_presented chez Longshot) : sert au 1% low
static const int   kFrameRing = 240;
static int         g_frame_ms10[kFrameRing] = {};
static int         g_frame_pos  = 0;
static int         g_frame_fill = 0;
static std::uint64_t g_frame_last = 0;

// [fps-presets] le preset en cours (fps_stats::Level : 0 Off, 1 FPS, 2 Frame time, 3 Graph,
// 4 Breakdown/Detail) et la generation d'images (0 sans, 1 x2)
static int g_level = 1;
// [fps-coin] 0 haut gauche, 1 haut droit, 2 bas gauche, 3 bas droit. Memorise avec le preset
// dans overlay.txt (troisieme champ) : le launcher lit les deux premiers, il ignore le reste.
static int g_fps_corner = 1;

// [hd-output] Levier de sortie HDMI 2.1 du chemin PS5 Pro, a 0 par defaut : lu une fois, journalise,
// et volontairement sans effet pour l'instant (aucun mode de sortie n'est change par ce portage).
// 0 = inchange, 1 = 4K120, 2 = 8K60. Le jour ou un mode sera implemente, c'est ici qu'il se branchera.
[[nodiscard]] int Aps5HdOutput() {
	static const int mode = [] {
		const wchar_t* raw = _wgetenv(L"APS5_HD_OUTPUT");
		if (raw == nullptr || raw[0] == L'\0') {
			return 0;
		}
		const int value = _wtoi(raw);
		return value < 0 ? 0 : (value > 2 ? 2 : value);
	}();
	return mode;
}
static int g_fg    = 0;   // [dlss-g] 0 sans, 1 FSR 3 x2, 2 a 6 = DLSS x2 a x6
static const wchar_t* const kFgNames[2] = { L"", L"FSR 3" };   // [ordre-f2] ce que ce port sait faire

// [gen-images] le moteur graphique lit le reglage et rend le nombre d'images affichees (variables du processus)
static void fgPublish() {
	char v[8];
	const bool adapt = g_fg == 7 || g_fg == 8;   // [gen-adapt] 7 = DLSS adaptatif, 8 = FSR adaptatif
	std::snprintf(v, sizeof(v), "%d", adapt ? 13 + g_fg : g_fg < 2 ? (g_fg > 0 ? 1 : 0) : 10 + g_fg);   // 12 a 16 = DLSS x2 a x6, 20 et 21 = adaptatif
	if (adapt) {   // la cible : la limite d'images du joueur, sinon la frequence de son ecran
		DEVMODEW ecran {};
		ecran.dmSize = sizeof(ecran);
		char t[16];
		std::snprintf(t, sizeof(t), "%d", EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &ecran) && ecran.dmDisplayFrequency > 1 ? static_cast<int>(ecran.dmDisplayFrequency) : 60);
		SetEnvironmentVariableA("APS5_FG_ECRAN", t);
		const int live = ::VideoOut::g_live_fps_limit.load(std::memory_order_relaxed);
		const char* depart = std::getenv("ANYPS5_FPS_LIMIT");
		std::snprintf(t, sizeof(t), "%d", live >= 0 ? live : depart != nullptr ? std::atoi(depart) : 0);
		SetEnvironmentVariableA("APS5_FG_LIMITE", t);
	} else {
		SetEnvironmentVariableA("APS5_FG_PLAFOND", nullptr);
		SetEnvironmentVariableA("APS5_FG_DORT", nullptr);
	}
	::VideoOut::g_generation_adaptative.store(adapt, std::memory_order_relaxed);
	SetEnvironmentVariableA("APS5_FG_VOULU", v);
}
// Nombre de choix a montrer : le moteur dit ce que la carte sait faire (APS5_FG_DLSS_MAX = images entre deux vraies).
static int fgChoices() {
	char v[8]{};
	const auto n = GetEnvironmentVariableA("APS5_FG_DLSS_MAX", v, sizeof(v));
	const int max = n > 0 && n < sizeof(v) ? std::atoi(v) : 0;
	return 2 + (max < 0 ? 0 : (max > 5 ? 5 : max));
}
// [reglages-2212] F1 montre d'abord la technologie, puis le multiplicateur ; g_fg garde le meme codage qu'avant.
static int g_fg_type = 0, g_fg_mult = 0;
static const char* const kFgType[]   = { "Désactivée", "DLSS Frame Generation", "FSR Frame Generation" };
static const char* const kFgTypeF[]  = { "Désactivée", "FSR Frame Generation" };   // carte sans DLSS Frame Generation
static const char* const kFgMult[]   = { "x2", "x3", "x4", "x5", "x6" };
static bool fgRates(int& game, int& generated) {
	char rates[48]{};
	const auto n = GetEnvironmentVariableA("APS5_FG_RATES", rates, sizeof(rates));
	return n && n < sizeof(rates) && std::sscanf(rates, "%d %d", &game, &generated) == 2 &&
	       game >= 0 && generated >= 0;
}

// [barre-lisse] pourcentage affiche, rattrape en douceur (jamais en arriere)
static double g_shown_percent = -1.0;

// [fps-presets] reglage partage avec le launcher : %LOCALAPPDATA%\Archstone\overlay.txt
void overlayConfigPath(wchar_t* out, int n) {
	const wchar_t* lad = _wgetenv(L"LOCALAPPDATA");
	if (lad != nullptr && lad[0] != L'\0') {
		std::swprintf(out, n, L"%ls\\Archstone\\overlay.txt", lad);
	} else {
		std::swprintf(out, n, L"overlay.txt");
	}
}

void loadOverlayConfig() {
	static bool done = false;
	if (done) {
		return;
	}
	done = true;
	fgPublish();
	wchar_t p[512] = {};
	overlayConfigPath(p, 512);
	FILE* f = _wfopen(p, L"r");
	if (f == nullptr) {
		return;
	}
	int lv = 1, fg = 0, coin = 1;
	const int lus = std::fscanf(f, "%d %d %d", &lv, &fg, &coin);
	if (lus >= 2) {
		g_level = lv < 0 ? 0 : (lv > 4 ? 4 : lv);
		// [sans-adaptatif] (Fate, 27/12 00h12 : trop de vraies images perdues) retire des menus ; un ancien choix devient x2
		g_fg    = fg == 7 ? 2 : fg == 8 ? 1 : fg < 0 || fg > 6 ? 0 : fg;
		fgPublish();
		if (lus >= 3) { g_fps_corner = coin < 0 ? 0 : (coin > 3 ? 3 : coin); }
		std::fprintf(stderr, "[fps-presets] reglage lu : preset %d, generation %d, coin %d\n", g_level, g_fg, g_fps_corner);
		std::fflush(stderr);
	}
	std::fclose(f);
}

void saveOverlayConfig() {
	wchar_t p[512] = {};
	overlayConfigPath(p, 512);
	wchar_t dir[512] = {};
	const wchar_t* lad = _wgetenv(L"LOCALAPPDATA");
	if (lad != nullptr) {
		std::swprintf(dir, 512, L"%ls\\Archstone", lad);
		CreateDirectoryW(dir, nullptr);
	}
	FILE* f = _wfopen(p, L"w");
	if (f == nullptr) {
		return;
	}
	std::fprintf(f, "%d %d %d\n", g_level, g_fg, g_fps_corner);
	std::fclose(f);
}

// [fps-ecran] rythme pousse par le pilote, et fenetre de la boite FPS
float g_fps_value = 0.0f;
float g_frame_ms  = 0.0f;
HWND  g_fps_box   = nullptr;

struct State {
	bool          started     = false;
	bool          on          = false;
	bool          finished    = false;
	bool          painted     = false;
	HANDLE        mapping     = nullptr;
	const SharedBlock* view   = nullptr;
	std::uint64_t last_paint  = 0;
	std::uint64_t last_try    = 0;    // dernier essai d'ouverture du bloc nomme (throttle)
	std::uint64_t first_try   = 0;    // premier essai : passe GiveUpMs sans bloc, on renonce
	std::uint64_t last_read   = 0;    // dernier essai de lecture quand rien n'est encore peint
	std::uint64_t last_texts  = 0;    // dernier rechargement de archstone-progress.txt
	bool          texts_loaded = false;
	std::uint64_t stale_since = 0;   // [archstone-window] debut du silence du publieur, panneau garde
	char          saved_title[256];
	Texts         texts;
	// [archstone-screen] la barre ne recule jamais (le total grandit quand le manifeste
	// decouvre des pipelines) et le panneau s'efface des que le compte est complet.
	std::uint32_t peak_percent = 0;
	std::uint32_t last_done    = 0xFFFFFFFFu;
	std::uint32_t last_total   = 0xFFFFFFFFu;
	std::uint64_t full_since   = 0;
};

State& state() {
	static State s;
	return s;
}

std::uint64_t nowMs() {
	return static_cast<std::uint64_t>(GetTickCount64());
}

// [fps-ecran] Boite FPS : coin haut droit, fond #0b0908, filet or #b8975a, chiffre en or, duree
// de trame en gris. Meme palette que le panneau de preparation.
// [fps-presets] 1% low : le 99e centile des temps de trame retenus (fps_stats::kLowWindow chez eux)
int fpsLowMs10() {
	if (g_frame_fill < 8) {
		return 0;
	}
	static int tri[kFrameRing];
	std::memcpy(tri, g_frame_ms10, sizeof(int) * static_cast<size_t>(g_frame_fill));
	std::sort(tri, tri + g_frame_fill);
	int idx = static_cast<int>(static_cast<double>(g_frame_fill - 1) * 0.99);
	if (idx < 0) { idx = 0; }
	if (idx >= g_frame_fill) { idx = g_frame_fill - 1; }
	return tri[idx];
}

// [fps-presets] la hauteur de la boite selon le preset
// sous les ames et la barre de vie du jeu, qui occupent le haut de l'image
int fpsTop(int height) { return height * 9 / 100 > 14 ? height * 9 / 100 : 14; }

// [barre-jeu] (Fate, 26/12 21h54) avancement des shaders pendant la partie, publie par le moteur (0 a 99) ; -1 : rien a montrer
int shadersEnJeu() {
	char       t[8] = {};
	const auto n    = GetEnvironmentVariableA("ARCHSTONE_SHADERS_EN_JEU", t, sizeof(t));
	if (n == 0 || n >= sizeof(t)) { return -1; }
	const int v = std::atoi(t);
	return v < 0 || v > 99 ? -1 : v;
}
constexpr int kBarreShaders = 34;

int fpsBoxHeight(int level) {
	const int barre = shadersEnJeu() >= 0 ? kBarreShaders : 0;
	if (level <= 0) { return barre; }
	if (level == 1) { return 84 + barre; }
	if (level == 2) { return 108 + barre; }
	if (level == 3) { return 186 + barre; }
	return 212 + barre;
}

// [fps-presets] la boite change de taille quand le preset change ; elle reste collee au coin
void resizeFpsBox() {
	if (g_fps_box == nullptr || IsWindow(g_fps_box) == FALSE) {
		return;
	}
	HWND parent = GetParent(g_fps_box);
	if (parent == nullptr) {
		return;
	}
	RECT cl{};
	if (GetClientRect(parent, &cl) == FALSE) {
		return;
	}
	const int w = 250;
	const int h = fpsBoxHeight(g_level);
	extern bool g_fps_force;
	extern void paintFpsBox();
	const int x = (cl.right - cl.left) - w - 16;
	SetWindowPos(g_fps_box, HWND_TOP, x, fpsTop(static_cast<int>(cl.bottom - cl.top)), w, h, SWP_NOACTIVATE | (archHudEnabled() ? 0 : SWP_SHOWWINDOW));
	g_fps_force = true;   // [moitie] sinon la nouvelle surface reste vide
	paintFpsBox();
}

bool g_fps_force = false;   // [moitie] force un redessin complet apres un changement de taille
bool g_fps_under_menu = false;   // [menu-conforme-fps] menu ouvert : le compteur passe sous le bandeau (maquette : top 72, right 20)

// couleur selon la fluidite : vert jade 58 et plus, or 45 et plus, ambre 30 et plus, rouge en dessous
COLORREF fpsColour(double fps) {
	if (fps >= 55.0) { return RGB(122, 206, 146); }
	if (fps >= 50.0) { return RGB(236, 200, 104); }
	if (fps >= 30.0) { return RGB(240, 154, 72); }
	return RGB(232, 92, 78);
}

static bool V2French();
void paintFpsBox() {
	// [boite-econome] rien a repeindre tant que les chiffres ne bougent pas : la composition
	// d'une fenetre superposee sur la swapchain se paie a chaque image
	static int  last_fps = -1, last_ms = -1, last_low = -1, last_lvl = -1, last_fg = -1;
	if (g_fps_force) { last_fps = -1; last_ms = -1; last_low = -1; last_lvl = -1; last_fg = -1; g_fps_force = false; }
	static HFONT f_big   = nullptr;
	static HFONT f_small = nullptr;
	static HFONT f_lab   = nullptr;
	if (f_big == nullptr) {
		f_big   = CreateFontW(-34, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		                      OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		f_small = CreateFontW(-16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		                      OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
		f_lab   = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		                      OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
	}
	HWND hwnd = g_fps_box;
	const int shaders = shadersEnJeu();
	static int last_shaders = -1;
	if (hwnd == nullptr || IsWindow(hwnd) == FALSE || (g_level <= 0 && shaders < 0)) {
		if (last_shaders >= 0 && hwnd != nullptr && !archHudEnabled()) { ShowWindow(hwnd, SW_HIDE); }
		last_shaders = shaders;
        if (archHudEnabled()) ArchHud::hide(false);
		return;
	}
	// [boite-coin] recolle la boite au coin haut droit du client courant (plein ecran compris)
	{
		HWND parent = GetParent(hwnd);
		if (parent != nullptr) {
			RECT cl{};
			if (GetClientRect(parent, &cl) == TRUE) {
				const int bw = 250;
				const int bh = fpsBoxHeight(g_level);
				static const bool hd_dit = [] {
					const int mode = Aps5HdOutput();
					if (mode != 0) {
						std::fprintf(stderr, "[hd-output] levier=%d (%s) : aucun mode de sortie implemente, rien ne change\n",
						             mode, mode == 1 ? "4K120 demande" : "8K60 demande");
						std::fflush(stderr);
					}
					return true;
				}();
				(void)hd_dit;
				const int marge = 16;
				const int bw_p  = cl.right - cl.left;
				const int bh_p  = cl.bottom - cl.top;
				int bx = (g_fps_corner == 0 || g_fps_corner == 2) ? marge : bw_p - bw - marge;
				int by = (g_fps_corner <= 1) ? fpsTop(bh_p) : bh_p - bh - marge;
				if (g_fps_under_menu) {
					// [menu-conforme-fps] comme la maquette : sous le bandeau de 60 px, a droite, echelle hauteur/720
					const float s = static_cast<float>(bh_p) / 720.0f;
					bx = bw_p - bw - static_cast<int>(20.0f * s);
					by = static_cast<int>(72.0f * s);
				}
				RECT cur{};
				GetWindowRect(hwnd, &cur);
				POINT p{cur.left, cur.top};
				ScreenToClient(parent, &p);
				if (p.x != bx || p.y != by || (cur.right - cur.left) != bw || (cur.bottom - cur.top) != bh) {
					SetWindowPos(hwnd, HWND_TOP, bx, by, bw, bh, SWP_NOACTIVATE | SWP_NOZORDER);
				}
			}
		}
	}
	RECT rc{};
	if (GetClientRect(hwnd, &rc) == FALSE) {
		return;
	}
	const int w = rc.right - rc.left;
	const int h = rc.bottom - rc.top;
	if (w <= 0 || h <= 0) {
		return;
	}
	const int now_fps = static_cast<int>(static_cast<double>(g_fps_value) + 0.5);
	const int now_ms  = static_cast<int>(g_frame_ms * 10.0);
	const int now_low = fpsLowMs10();
	static int last_gen = -1;
	// [fps-reel] le rythme se lit sur les trames presentees (~0,6 s), pas sur une fenetre d'une
	// seconde : c'est exactement ce que le jeu affiche, et ca suit les variations.
	double base = static_cast<double>(g_fps_value);
	if (g_frame_fill >= 8) {
		const int n = g_frame_fill < 40 ? g_frame_fill : 40;
		long long sum = 0;
		for (int i = 1; i <= n; i++) {
			const int idx = (g_frame_pos - i + kFrameRing * 2) % kFrameRing;
			sum += g_frame_ms10[idx];
		}
		if (sum > 0) {
			base = 10000.0 * static_cast<double>(n) / static_cast<double>(sum);
		}
	}
	// The driver only counts generated presentations while interpolation runs.
	int game = 0, now_gen = 0;
	if (!g_fg || !fgRates(game, now_gen) || now_gen == 0 || game == 0) {
		game = static_cast<int>(base + 0.5);
		now_gen = 0;
	}
	static int last_game = -1, last_corner = -1;
	if (last_shaders == shaders && last_game == game && last_corner == g_fps_corner && now_gen == last_gen && now_fps == last_fps && now_ms == last_ms && now_low == last_low && g_level == last_lvl &&
	    g_fg == last_fg) {
		return;
	}
	last_gen = now_gen;
	last_game = game;
	last_shaders = shaders;
	last_corner = g_fps_corner;
	last_fps = now_fps;
	last_ms  = now_ms;
	last_low = now_low;
	last_lvl = g_level;
	last_fg  = g_fg;

	HDC dc = GetDC(hwnd);
	if (dc == nullptr) {
		return;
	}
	HDC     mem = CreateCompatibleDC(dc);
	BITMAPINFO info{};
	info.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
	info.bmiHeader.biWidth       = w;
	info.bmiHeader.biHeight      = -h;
	info.bmiHeader.biPlanes      = 1;
	info.bmiHeader.biBitCount    = 32;
	info.bmiHeader.biCompression = BI_RGB;
	void*   pixels = nullptr;
	HBITMAP bmp    = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
	if (mem == nullptr || bmp == nullptr) {
		if (bmp != nullptr) { DeleteObject(bmp); }
		if (mem != nullptr) { DeleteDC(mem); }
		ReleaseDC(hwnd, dc);
		return;
	}
	HGDIOBJ old_bmp = SelectObject(mem, bmp);

	RECT full{0, 0, w, h};
	HBRUSH noir = CreateSolidBrush(RGB(17, 15, 13));
	FillRect(mem, &full, noir);
	DeleteObject(noir);
	SetBkMode(mem, TRANSPARENT);

	const COLORREF ombre = RGB(1, 1, 1);
	const COLORREF doux  = RGB(150, 145, 135);
	const COLORREF blanc = RGB(200, 200, 200);
	const double   target = 1000.0 / 16.67;
	loadOverlayConfig();
	const double   shown = static_cast<double>(game + now_gen);   // [gen-images] images affichees, mesurees
	const COLORREF col = fpsColour(base);
	const COLORREF col_game = fpsColour(base);
	const COLORREF col_gen  = RGB(126, 176, 236);   // images calculees : toujours bleu, jamais confondues avec le jeu
	const bool     french   = V2French();

	wchar_t num[32] = {};
	std::swprintf(num, 32, L"%d", static_cast<int>(shown + 0.5));
	HGDIOBJ old_font = SelectObject(mem, f_big);
	SIZE sn{};
	GetTextExtentPoint32W(mem, num, static_cast<int>(wcslen(num)), &sn);
	SelectObject(mem, f_small);
	SIZE sf{};
	GetTextExtentPoint32W(mem, L"FPS", 3, &sf);

	const int top = 6;
	const int num_x = w - 14 - sf.cx - 5 - sn.cx;
	const int lab_x = w - 14 - sf.cx;
	const int lab_y = top + sn.cy - sf.cy - 2;

	if (g_level > 0) {
	SelectObject(mem, f_big);
	SetTextColor(mem, ombre);
	for (int dy = -1; dy <= 1; dy++) {
		for (int dx = -1; dx <= 1; dx++) {
			if (dx == 0 && dy == 0) { continue; }
			TextOutW(mem, num_x + dx, top + dy, num, static_cast<int>(wcslen(num)));
		}
	}
	SelectObject(mem, f_small);
	for (int dy = -1; dy <= 1; dy++) {
		for (int dx = -1; dx <= 1; dx++) {
			if (dx == 0 && dy == 0) { continue; }
			TextOutW(mem, lab_x + dx, lab_y + dy, L"FPS", 3);
		}
	}
	SelectObject(mem, f_big);
	SetTextColor(mem, col);
	TextOutW(mem, num_x, top, num, static_cast<int>(wcslen(num)));
	SelectObject(mem, f_small);
	SetTextColor(mem, col);
	TextOutW(mem, lab_x, lab_y, L"FPS", 3);
	}

	int y = g_level > 0 ? top + sn.cy + 2 : top;
	SelectObject(mem, f_lab);

	// sous le total : les images du jeu (couleur selon leur rythme) et les images calculees (bleu)
	const auto text_line = [&](int right, int top_y, const wchar_t* text, COLORREF color) {
		SIZE size{};
		GetTextExtentPoint32W(mem, text, static_cast<int>(wcslen(text)), &size);
		SetTextColor(mem, ombre);
		TextOutW(mem, right - size.cx + 1, top_y + 1, text, static_cast<int>(wcslen(text)));
		SetTextColor(mem, color);
		TextOutW(mem, right - size.cx, top_y, text, static_cast<int>(wcslen(text)));
		return right - static_cast<int>(size.cx);
	};
	if (g_level > 0 && now_gen > 0) {
		// [fps-longshot] format epure Longshot : "Base 54" en couleur FPS + ", DLSS FG" / ", FSR 3 FG" en gris clair #d2d2d2
		const wchar_t* maker = (g_fg == 1 || g_fg == 8) ? L"FSR 3 FG" : L"DLSS FG";
		wchar_t suffix[48] = {};
		std::swprintf(suffix, 48, L", %ls", maker);
		SelectObject(mem, f_small);
		const int left = text_line(w - 14, y, suffix, RGB(210, 210, 210));
		wchar_t prefix[32] = {};
		std::swprintf(prefix, 32, L"Base %d", game);
		text_line(left, y, prefix, col_game);
		SelectObject(mem, f_lab);
		y += 22;
	} else if (g_level > 0 && g_fg) {
		const wchar_t* maker = (g_fg == 1 || g_fg == 8) ? L"FSR 3 FG" : L"DLSS FG";
		wchar_t part[64] = {};
		// [adapt-2612] « en pause » faisait croire a une panne : en adaptatif, zero image ajoutee veut dire que le jeu suffit
		if (g_fg == 7 || g_fg == 8) { std::swprintf(part, 64, french ? L"%ls adaptatif : inutile ici" : L"Adaptive %ls: not needed", maker); }
		else { std::swprintf(part, 64, french ? L"%ls en attente" : L"%ls waiting", maker); }
		SelectObject(mem, f_small);
		text_line(w - 14, y, part, doux);
		SelectObject(mem, f_lab);
		y += 22;
	}

	if (g_level >= 2) {
		wchar_t ms[48] = {};
		std::swprintf(ms, 48, L"%.1f ms", base > 0.0 ? 1000.0 / base : 0.0);
		const int left = text_line(w - 14, y, ms, RGB(226, 220, 208));
		const int low  = fpsLowMs10();
		if (low > 0) {
			wchar_t lw[64] = {};
			std::swprintf(lw, 64, L"1%% low %.0f", 10000.0 / static_cast<double>(low));
			text_line(left - 14, y, lw, fpsColour(10000.0 / static_cast<double>(low)));
		}
		y += 20;
	}

	// graphique : 4 s, une colonne par tranche de trames (la plus lente), ligne jaune, remplissage
	// sombre, ligne pointillee a la cible
	if (g_level >= 3 && g_frame_fill >= 8) {
		const int gx0 = 14, gx1 = w - 14;
		const int gy0 = y + 8, gy1 = y + 8 + 58;
		const int cols = 64;
		double topms = 40.0;
		double vals[64] = {};
		const int span = g_frame_fill > cols ? g_frame_fill / cols : 1;
		for (int i = 0; i < cols; i++) {
			int m = 0;
			for (int k = 0; k < span; k++) {
				int idx = (g_frame_pos - 1 - (cols - 1 - i) * span - k + kFrameRing * 4) % kFrameRing;
				const int v = g_frame_ms10[idx];
				if (v > m) { m = v; }
			}
			vals[i] = static_cast<double>(m) / 10.0;
			if (vals[i] > topms) { topms = vals[i]; }
		}
		const double py = static_cast<double>(gy1 - gy0) / topms;
		const double cw = static_cast<double>(gx1 - gx0) / cols;

		// remplissage
		HPEN   pen_fill = CreatePen(PS_SOLID, 1, RGB(26, 22, 14));
		HBRUSH br_fill  = CreateSolidBrush(RGB(26, 22, 14));
		HGDIOBJ op = SelectObject(mem, pen_fill);
		HGDIOBJ ob = SelectObject(mem, br_fill);
		POINT fill[130];
		int nf = 0;
		fill[nf].x = gx0; fill[nf].y = gy1; nf++;
		for (int i = 0; i < cols; i++) {
			fill[nf].x = static_cast<LONG>(gx0 + i * cw); 
			fill[nf].y = static_cast<LONG>(gy1 - vals[i] * py);
			nf++;
		}
		fill[nf].x = gx1; fill[nf].y = gy1; nf++;
		Polygon(mem, fill, nf);
		SelectObject(mem, ob);
		SelectObject(mem, op);
		DeleteObject(br_fill);
		DeleteObject(pen_fill);

		// ligne pointillee a la cible (16.7 ms)
		HPEN pen_cap = CreatePen(PS_DOT, 1, RGB(90, 85, 75));
		op = SelectObject(mem, pen_cap);
		const int cy = static_cast<int>(gy1 - 16.67 * py);
		MoveToEx(mem, gx0, cy, nullptr);
		LineTo(mem, gx1, cy);
		SelectObject(mem, op);
		DeleteObject(pen_cap);

		// ligne
		HPEN pen = CreatePen(PS_SOLID, 2, col_game);
		op = SelectObject(mem, pen);
		for (int i = 0; i < cols; i++) {
			const int px = static_cast<int>(gx0 + i * cw);
			const int pyv = static_cast<int>(gy1 - vals[i] * py);
			if (i == 0) { MoveToEx(mem, px, pyv, nullptr); } else { LineTo(mem, px, pyv); }
		}
		SelectObject(mem, op);
		DeleteObject(pen);

		// points rouges sur les trames a plus du double de la cible
		HBRUSH br_red = CreateSolidBrush(RGB(240, 100, 85));
		ob = SelectObject(mem, br_red);
		op = SelectObject(mem, GetStockObject(NULL_PEN));
		for (int i = 0; i < cols; i++) {
			if (vals[i] > 33.3) {
				const int px = static_cast<int>(gx0 + i * cw);
				Ellipse(mem, px - 2, gy0 - 5, px + 3, gy0);
			}
		}
		SelectObject(mem, op);
		SelectObject(mem, ob);
		DeleteObject(br_red);

		// echelles
		SetTextColor(mem, RGB(200, 200, 200));
		wchar_t scl[16] = {};
		std::swprintf(scl, 16, L"%.0f", topms);
		TextOutW(mem, gx1 - 22, gy0 - 2, scl, static_cast<int>(wcslen(scl)));
		SetTextColor(mem, RGB(235, 235, 235));
		TextOutW(mem, gx1 - 26, cy - 14, L"16.7", 4);
		y = gy1;
	}

	// Detail : les chiffres qu'on mesure vraiment (pas de temps GPU, on n'en a pas)
	if (g_level >= 4) {
		int mn = 0, mx = 0;
		if (g_frame_fill > 0) {
			mn = g_frame_ms10[0];
			mx = g_frame_ms10[0];
			for (int i = 0; i < g_frame_fill; i++) {
				if (g_frame_ms10[i] < mn && g_frame_ms10[i] > 0) { mn = g_frame_ms10[i]; }
				if (g_frame_ms10[i] > mx) { mx = g_frame_ms10[i]; }
			}
		}
		wchar_t d[96] = {};
		std::swprintf(d, 96, L"min %.1f   max %.1f ms", static_cast<double>(mn) / 10.0, static_cast<double>(mx) / 10.0);
		text_line(w - 14, y + 6, d, doux);
		y += 26;
	}

	// [barre-jeu] dessin d'Astra (HUD-fin) : une ligne « Shaders 64 % » et un trait fin orange, puis tout disparait a la fin
	if (shaders >= 0) {
		wchar_t t[48] = {};
		std::swprintf(t, 48, L"%d %%", shaders);
		SelectObject(mem, f_lab);
		const int left = text_line(w - 14, y + 4, t, RGB(255, 180, 108));
		text_line(left - 8, y + 4, french ? L"Pr\u00e9paration des shaders" : L"Preparing shaders", RGB(226, 220, 208));
		RECT   fond {14, y + 24, w - 14, y + 27}, fait = fond;
		fait.right = fond.left + (fond.right - fond.left) * shaders / 100;
		HBRUSH b1 = CreateSolidBrush(RGB(96, 90, 80)), b2 = CreateSolidBrush(RGB(226, 146, 73));
		FillRect(mem, &fond, b1);
		FillRect(mem, &fait, b2);
		DeleteObject(b1);
		DeleteObject(b2);
		y += 28;
	}

	SelectObject(mem, old_font);
	GdiFlush();
	// transparence par pixel : le fond disparait, le texte reste lisse avec un contour sombre
	{
		const int    used   = y + 8 < h ? y + 8 : h;
		const double radius = 9.0;
		auto*        px     = static_cast<std::uint32_t*>(pixels);
		for (int row = 0; row < h; row++) {
			for (int colx = 0; colx < w; colx++) {
				auto&     v  = px[row * w + colx];
				const int cb = v & 255, cg = (v >> 8) & 255, cr = (v >> 16) & 255;
				if ((v & 0x00ffffffu) == 0x00110f0du) { v = 0; continue; }
				int       far_from = std::abs(cr - 17);
				if (std::abs(cg - 15) > far_from) { far_from = std::abs(cg - 15); }
				if (std::abs(cb - 13) > far_from) { far_from = std::abs(cb - 13); }
				double alpha = far_from * 12.0;   // aucun fond (Fate 16/12) : seuls le texte, son contour et la courbe se voient
				if (alpha > 255.0) { alpha = 255.0; }
				const double cx = colx < radius ? radius - colx - 0.5 : (colx >= w - radius ? colx + 0.5 - (w - radius) : 0.0);
				const double cy = row < radius ? radius - row - 0.5 : (row >= used - radius ? row + 0.5 - (used - radius) : 0.0);
				double       cover = row >= used ? 0.0 : 1.0;
				if (cover > 0.0 && cx > 0.0 && cy > 0.0) {
					cover = radius + 0.5 - std::sqrt(cx * cx + cy * cy);
					cover = cover < 0.0 ? 0.0 : (cover > 1.0 ? 1.0 : cover);
				}
				const int a = static_cast<int>(alpha * cover + 0.5);
				v = (static_cast<std::uint32_t>(a) << 24) | (static_cast<std::uint32_t>(cr * a / 255) << 16) |
				    (static_cast<std::uint32_t>(cg * a / 255) << 8) | static_cast<std::uint32_t>(cb * a / 255);
			}
		}
		SIZE          size{w, h};
		POINT         from{0, 0};
		BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
		if (archHudEnabled()) {
            RECT bounds{};
            GetWindowRect(hwnd,&bounds);
            POINT at{bounds.left,bounds.top};
            ScreenToClient(GetParent(hwnd),&at);
            ArchHud::Lock lock;
            if (lock.data && size_t(w)*h<=ArchHud::maxFps) {
                std::memcpy(lock.data->fps,pixels,size_t(w)*h*4);
                auto& plane=lock.data->frame.fps;
                plane={int(at.x),int(at.y),w,h,plane.revision+1};
            }
        } else UpdateLayeredWindow(hwnd, dc, nullptr, &size, mem, &from, 0, &blend, ULW_ALPHA);
	}
	SelectObject(mem, old_bmp);
	DeleteObject(bmp);
	DeleteDC(mem);
	ReleaseDC(hwnd, dc);
}
// [fps-ecran] Boite FPS : elle se repeint elle-meme (minuteur 200 ms), la boucle du jeu n'est
// jamais traversee. C'est le correctif du crash de 01:17 (bascule dans la boucle de presentation).
LRESULT CALLBACK fpsBoxProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
	switch (msg) {
	case WM_TIMER:
		paintFpsBox();
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps{};
		BeginPaint(hwnd, &ps);
		paintFpsBox();
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_ERASEBKGND:
		return 1;
	default:
		break;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

// [menu-imgui] prototypes : le menu est dessine plus bas dans ce meme namespace anonyme, mais le fil
// de repeinture (boite FPS) et le pompage manette les appellent avant leur definition.
void paintMenu();
void toggleMenu();

// [menu-imgui] Menu en jeu : meme disposition que Longshot (bandeau d'onglets, rangees label a
// gauche / valeur a droite, encart de description a droite, barre de touches en bas) mais dessine
// par ImGui sur une swapchain D3D11 posee sur la fenetre enfant du menu. Palette du launcher :
// fond #13110d, panneaux #17140f / #221d16, filet #2f281f, or #b8975a / #d4b678, texte #e8e1d3,
// gris #9a9184, barre laterale accentuable #8c1c13.
//
// [menu-imgui-thread] Tout le rendu ImGui se fait sur le fil de repeinture (celui de la boite FPS),
// jamais dans la boucle de presentation du jeu : une seule swapchain, un seul contexte ImGui, un
// seul fil. Le WndProc de la fenetre enfant ne fait que pousser les evenements souris dans io sous
// un verrou court, pour ne pas courir contre NewFrame.
static HWND g_menu       = nullptr;
static std::atomic<bool> g_menu_open{false};
static int  g_menu_row   = 0;
static int  g_menu_page  = 0;
static int  g_menu_hover = -1;

// [menu-v2-levier] APS5_MENU_V2 : 0 ou absent = ancien menu, a l'octet pres. 1 = menu v2.
// Le levier est lu une seule fois, au premier appel : impossible de changer d'interface
// en cours de partie, et donc impossible de melanger les deux modeles de rangees.
static bool menuV2() {
	// [menu-seul] L ancien menu est retire du code (copie : DisplayWindow.cpp.bak-ancien-menu).
	// La v2 est l unique interface : F3, Echap, F1, Inser et Start+Select ouvrent la meme chose.
	return true;
}
static ImFont* g_font_serif = nullptr;   // [menu-v2-trace] serif du bandeau, charge a l'ouverture
// [menu-conforme] polices embarquees (Inter, Cinzel) a l'echelle de la fenetre, et icone d'Archstone
static ImFont* g_v2_med15    = nullptr;
static ImFont* g_v2_bold15   = nullptr;
static ImFont* g_v2_semi15   = nullptr;
static ImFont* g_v2_cinzel16 = nullptr;
static ImFont* g_v2_bold17   = nullptr;
static ImFont* g_v2_med14    = nullptr;
static ImFont* g_v2_med13    = nullptr;
static ImFont* g_v2_bold11   = nullptr;
static float   g_v2_font_scale = 0.0f;
static ID3D11ShaderResourceView* g_v2_logo = nullptr;
static float menuV2ScaleOf(int h);
static void  menuV2LoadFonts(float s);
static void  menuV2ReleaseLogo();

struct V2Row;
static const V2Row* menuV2Page(int page, int* count);
static void menuV2Step(int delta);
static void menuV2Adjust(int delta);
static void menuTabStep(int dir);
static void menuV2TabStep(int dir);

;

static const wchar_t* const kFpsChoices[]  = { L"Desactive", L"FPS", L"Temps de trame", L"Graphique", L"Detail" };
static const wchar_t* const kFgChoices[]   = { L"Sans", L"FSR 3" };
static const wchar_t* const kQualChoices[] = { L"Basse", L"Moyenne", L"Haute", L"Ultra" };
static const wchar_t* const kResChoices[]  = { L"720p", L"1080p", L"1440p", L"2160p" };
static const wchar_t* const kUpChoices[]   = { L"Native", L"DLSS", L"FSR 3.1" };

;
static const int kPage0Rows = 5;

;
static const int kPage1Rows = 4;

static const wchar_t* const kMenuTabs[2]  = { L"AFFICHAGE", L"DIAGNOSTIC" };
// [menu-imgui-taille] fenetre enfant du menu : assez haute pour cinq rangees et l'encart.
static const int kMenuW = 900;
static const int kMenuH = 560;

// ---------------------------------------------------------------------------
// [menu-imgui-palette] Couleurs de la maquette du launcher, en IM_COL32.
// ---------------------------------------------------------------------------
static const ImU32 kColFond   = IM_COL32(0x13, 0x11, 0x0d, 255);
static const ImU32 kColPanel  = IM_COL32(0x17, 0x14, 0x0f, 255);
static const ImU32 kColPanel2 = IM_COL32(0x22, 0x1d, 0x16, 255);
static const ImU32 kColFilet  = IM_COL32(0x2f, 0x28, 0x1f, 255);
static const ImU32 kColOr     = IM_COL32(0xb8, 0x97, 0x5a, 255);
static const ImU32 kColOrHi   = IM_COL32(0xd4, 0xb6, 0x78, 255);
static const ImU32 kColTexte  = IM_COL32(0xe8, 0xe1, 0xd3, 255);
static const ImU32 kColGris   = IM_COL32(0x9a, 0x91, 0x84, 255);
static const ImU32 kColRouge  = IM_COL32(0x8c, 0x1c, 0x13, 255);
static const ImU32 kColFaible = IM_COL32(0x6e, 0x66, 0x5a, 255);

static ImVec4 menuColF(ImU32 c) {
	return ImGui::ColorConvertU32ToFloat4(c);
}

// wchar_t -> UTF-8 pour ImGui. Tampon circulaire : les appels se suivent toujours dans la meme
// trame et ImGui copie les caracteres immediatement.
static const char* menuU8(const wchar_t* text) {
	static char ring[8][320];
	static int slot = 0;
	slot = (slot + 1) & 7;
	char* out = ring[slot];
	out[0] = '\0';
	if (text == nullptr) { return out; }
	if (WideCharToMultiByte(CP_UTF8, 0, text, -1, out, 319, nullptr, nullptr) <= 0) { out[0] = '\0'; }
	return out;
}

// ---------------------------------------------------------------------------
// [menu-imgui-device] Etat D3D11 + ImGui. Cree par toggleMenu(), libere par toggleMenu().
// ---------------------------------------------------------------------------
static ID3D11Device*           g_menu_device = nullptr;
static ID3D11DeviceContext*    g_menu_ctx    = nullptr;
static IDXGISwapChain*         g_menu_swap   = nullptr;
static ID3D11RenderTargetView* g_menu_rtv    = nullptr;
static int                     g_menu_swap_w = 0;
static int                     g_menu_swap_h = 0;
static bool                    g_menu_imgui  = false;
static ImGuiContext*           g_menu_imguictx = nullptr;
static ImFont*                 g_font_body   = nullptr;
static ImFont*                 g_font_small  = nullptr;
static ImFont*                 g_font_title  = nullptr;

static CRITICAL_SECTION g_menu_lock;
static bool             g_menu_lock_ready = false;

static bool menuDeviceReady() {
	return g_menu_imgui && g_menu_device != nullptr && g_menu_swap != nullptr && g_menu_ctx != nullptr;
}

static ImFont* menuFont(const char* path, float size) {
	if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) { return nullptr; }
	return ImGui::GetIO().Fonts->AddFontFromFileTTF(path, size);
}

// [menu-imgui-police] La police par defaut est ajoutee d'abord, inconditionnellement : c'est elle
// qui garantit un atlas non vide si les TTF systeme manquent. Sans atlas, io.Fonts->TexID reste a
// zero et *tout* le dessin ImGui (texte, filets, fonds) disparait : la swapchain ne montre plus que
// sa couleur d'effacement, c'est-a-dire le bloc noir.
static void menuLoadFonts() {
	ImGuiIO& io = ImGui::GetIO();
	io.Fonts->AddFontDefault();
	g_font_body  = menuFont("C:\\Windows\\Fonts\\consola.ttf", 17.0f);
	g_font_small = menuFont("C:\\Windows\\Fonts\\consola.ttf", 14.0f);
	g_font_title = menuFont("C:\\Windows\\Fonts\\consolab.ttf", 30.0f);
	if (g_font_body == nullptr && io.Fonts->Fonts.Size > 0) { g_font_body = io.Fonts->Fonts[0]; }
	if (g_font_small == nullptr) { g_font_small = g_font_body; }
	if (g_font_title == nullptr) { g_font_title = g_font_body; }
	{
		// [menu-conforme] Inter et Cinzel embarquees, a l'echelle de la fenetre du jeu (base 720 px).
		float s = 1.0f;
		HWND  p = g_menu != nullptr ? GetParent(g_menu) : nullptr;
		RECT  r{};
		if (p != nullptr && GetClientRect(p, &r) == TRUE) { s = menuV2ScaleOf(static_cast<int>(r.bottom - r.top)); }
		menuV2LoadFonts(s);
	}
	// [menu-imgui-atlas] rasterisation explicite : on ne laisse pas le backend decider du moment.
	io.Fonts->Build();
	std::fprintf(stderr, "[menu-imgui] atlas %dx%d construit=%d polices=%d\n",
	             io.Fonts->TexWidth, io.Fonts->TexHeight, (int)io.Fonts->IsBuilt(), io.Fonts->Fonts.Size);
	std::fflush(stderr);
}

static void menuApplyStyle() {
	ImGuiStyle& s = ImGui::GetStyle();
	s.WindowPadding     = ImVec2(0, 0);
	s.FramePadding      = ImVec2(8, 4);
	s.ItemSpacing       = ImVec2(0, 0);
	s.ItemInnerSpacing  = ImVec2(6, 4);
	s.WindowRounding    = 0.0f;
	s.WindowBorderSize  = 0.0f;
	s.ChildRounding     = 0.0f;
	s.FrameRounding     = 2.0f;
	s.PopupRounding     = 0.0f;
	s.GrabRounding      = 2.0f;
	s.ScrollbarSize     = 8.0f;
	s.ScrollbarRounding = 0.0f;
	s.Colors[ImGuiCol_WindowBg]         = menuColF(kColFond);
	s.Colors[ImGuiCol_ChildBg]          = menuColF(kColPanel);
	s.Colors[ImGuiCol_PopupBg]          = menuColF(kColPanel);
	s.Colors[ImGuiCol_Border]           = menuColF(kColFilet);
	s.Colors[ImGuiCol_BorderShadow]     = ImVec4(0, 0, 0, 0);
	s.Colors[ImGuiCol_FrameBg]          = menuColF(kColPanel2);
	s.Colors[ImGuiCol_FrameBgHovered]   = menuColF(kColFilet);
	s.Colors[ImGuiCol_FrameBgActive]    = menuColF(kColPanel2);
	s.Colors[ImGuiCol_TitleBg]          = menuColF(kColPanel);
	s.Colors[ImGuiCol_TitleBgActive]    = menuColF(kColPanel);
	s.Colors[ImGuiCol_MenuBarBg]        = menuColF(kColPanel);
	s.Colors[ImGuiCol_Text]             = menuColF(kColTexte);
	s.Colors[ImGuiCol_TextDisabled]     = menuColF(kColFaible);
	s.Colors[ImGuiCol_TextSelectedBg]   = menuColF(kColRouge);
	s.Colors[ImGuiCol_Header]           = menuColF(kColPanel2);
	s.Colors[ImGuiCol_HeaderHovered]    = menuColF(IM_COL32(0x1b, 0x17, 0x10, 255));
	s.Colors[ImGuiCol_HeaderActive]     = menuColF(kColPanel2);
	s.Colors[ImGuiCol_Button]           = menuColF(kColPanel2);
	s.Colors[ImGuiCol_ButtonHovered]    = menuColF(kColFilet);
	s.Colors[ImGuiCol_ButtonActive]     = menuColF(kColRouge);
	s.Colors[ImGuiCol_Separator]        = menuColF(kColFilet);
	s.Colors[ImGuiCol_SeparatorHovered] = menuColF(kColOr);
	s.Colors[ImGuiCol_SeparatorActive]  = menuColF(kColOrHi);
	s.Colors[ImGuiCol_ScrollbarBg]      = menuColF(kColPanel);
	s.Colors[ImGuiCol_ScrollbarGrab]    = menuColF(kColFilet);
	s.Colors[ImGuiCol_CheckMark]        = menuColF(kColOrHi);
	s.Colors[ImGuiCol_SliderGrab]       = menuColF(kColOr);
	s.Colors[ImGuiCol_SliderGrabActive] = menuColF(kColOrHi);
	s.Colors[ImGuiCol_NavHighlight]     = menuColF(kColOr);
	s.Colors[ImGuiCol_NavWindowingHighlight] = menuColF(kColOrHi);
}

static void menuReleaseTargets() {
	if (g_menu_rtv != nullptr) {
		g_menu_rtv->Release();
		g_menu_rtv = nullptr;
	}
}

static ID3D11Texture2D* stagingMenu=nullptr;
// [menu-cache] empreinte de la derniere image du panneau publiee ; 0 = rien de valide.
// Invalidee a l'ouverture, a la fermeture, a l'arret du device, a chaque recreation des cibles
// ou de l'atlas. Le compteur fps (g_fps_box) est une fenetre separee : jamais concerne.
static unsigned long long g_menu_cache_key = 0;
static int g_menu_cache_w = 0, g_menu_cache_h = 0;
static ID3D11Device* g_menu_cache_dev = nullptr;
static void menuDeviceShutdown() {
	g_menu_cache_key = 0;
    if (stagingMenu) { stagingMenu->Release(); stagingMenu=nullptr; }
    if (archHudEnabled()) ArchHud::hide(true);
	if (g_menu_imgui) {
		g_menu_imgui    = false;   // plus aucun WndProc n'entre
		g_menu_imguictx = nullptr;
		if (g_menu_lock_ready) { EnterCriticalSection(&g_menu_lock); }
		ImGui_ImplDX11_Shutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
		if (g_menu_lock_ready) { LeaveCriticalSection(&g_menu_lock); }
	}
	menuReleaseTargets();
	if (g_menu_swap != nullptr) {
		g_menu_swap->SetFullscreenState(FALSE, nullptr);
		g_menu_swap->Release();
		g_menu_swap = nullptr;
	}
	if (g_menu_ctx != nullptr) {
		g_menu_ctx->Release();
		g_menu_ctx = nullptr;
	}
	if (g_menu_device != nullptr) {
		g_menu_device->Release();
		g_menu_device = nullptr;
	}
	g_menu_swap_w = 0;
	g_menu_swap_h = 0;
	g_font_body   = nullptr;
	g_font_small  = nullptr;
	g_font_title  = nullptr;
	menuV2ReleaseLogo();
	g_v2_font_scale = 0.0f;
	g_v2_med15 = g_v2_bold15 = g_v2_semi15 = g_v2_cinzel16 = nullptr;
	g_v2_bold17 = g_v2_med14 = g_v2_med13 = g_v2_bold11 = nullptr;
}

static bool menuCreateSwapChain(HWND hwnd, D3D_DRIVER_TYPE type) {
	DXGI_SWAP_CHAIN_DESC sd{};
	sd.BufferCount                        = 2;
	sd.BufferDesc.Width                   = 0;
	sd.BufferDesc.Height                  = 0;
	sd.BufferDesc.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.BufferDesc.RefreshRate.Numerator   = 60;
	sd.BufferDesc.RefreshRate.Denominator = 1;
	sd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.OutputWindow                       = hwnd;
	sd.SampleDesc.Count                   = 1;
	sd.SampleDesc.Quality                 = 0;
	sd.Windowed                           = TRUE;
	sd.SwapEffect                         = DXGI_SWAP_EFFECT_DISCARD;
	const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
	D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_10_0;
	const HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, levels,
	                                                 static_cast<UINT>(sizeof(levels) / sizeof(levels[0])),
	                                                 D3D11_SDK_VERSION, &sd, &g_menu_swap,
	                                                 &g_menu_device, &got, &g_menu_ctx);
	return SUCCEEDED(hr) && g_menu_swap != nullptr && g_menu_device != nullptr && g_menu_ctx != nullptr;
}

// [menu-imgui-device] Rend la fonction idempotente : toggleMenu() l'appelle a l'ouverture, paintMenu()
// la rappelle si la fenetre a ete recreee sous nos pieds.
static bool menuDeviceInit(HWND hwnd) {
	if (menuDeviceReady()) { return true; }
	menuDeviceShutdown();
	if (!menuCreateSwapChain(hwnd, D3D_DRIVER_TYPE_HARDWARE)) {
		if (!menuCreateSwapChain(hwnd, D3D_DRIVER_TYPE_WARP)) {
			std::fprintf(stderr, "[menu-imgui] D3D11 indisponible : menu non dessine\n");
			std::fflush(stderr);
			menuDeviceShutdown();
			return false;
		}
		std::fprintf(stderr, "[menu-imgui] pas de GPU pour D3D11 : repli WARP\n");
		std::fflush(stderr);
	}
	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	g_menu_imguictx = ImGui::GetCurrentContext();   // [menu-imgui-thread] le WndProc le pose le temps d'un message
	ImGuiIO& io    = ImGui::GetIO();
	io.IniFilename = nullptr;   // aucun imgui.ini a cote du jeu
	io.LogFilename = nullptr;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
	menuApplyStyle();
	menuLoadFonts();
	if (!ImGui_ImplWin32_Init(hwnd)) {
		std::fprintf(stderr, "[menu-imgui] ImGui_ImplWin32_Init a echoue\n");
		std::fflush(stderr);
		menuDeviceShutdown();
		return false;
	}
	if (!ImGui_ImplDX11_Init(g_menu_device, g_menu_ctx)) {
		std::fprintf(stderr, "[menu-imgui] ImGui_ImplDX11_Init a echoue\n");
		std::fflush(stderr);
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
		menuDeviceShutdown();
		return false;
	}
	// [menu-imgui-atlas] Ce backend ne cree NI les shaders NI la texture de police dans Init() : il
	// attend paresseusement le premier NewFrame, et si ce CreateDeviceObjects echoue une seule fois,
	// l'atlas reste a zero pour toute la session. On le force ici, on verifie le TexID, et on refuse
	// d'ouvrir un menu qui ne pourrait rien afficher.
	if (!ImGui_ImplDX11_CreateDeviceObjects()) {
		std::fprintf(stderr, "[menu-imgui] CreateDeviceObjects a echoue (shaders D3DCompile ?)\n");
		std::fflush(stderr);
		ImGui_ImplDX11_Shutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
		menuDeviceShutdown();
		return false;
	}
	if (io.Fonts->TexID == 0) {
		std::fprintf(stderr, "[menu-imgui] texture de police absente : menu non dessine (bloc noir sinon)\n");
		std::fflush(stderr);
		ImGui_ImplDX11_Shutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
		menuDeviceShutdown();
		return false;
	}
	std::fprintf(stderr, "[menu-imgui] texture de police armee (texid=%p, atlas %dx%d)\n",
	             (void*)io.Fonts->TexID, io.Fonts->TexWidth, io.Fonts->TexHeight);
	std::fflush(stderr);
	if (!g_menu_lock_ready) {
		InitializeCriticalSection(&g_menu_lock);
		g_menu_lock_ready = true;
	}
	g_menu_imgui = true;
	std::fprintf(stderr, "[menu-imgui] ImGui pret (D3D11, swapchain sur la fenetre enfant)\n");
	std::fflush(stderr);
	return true;
}

// [menu-imgui-cible] RTV recree quand la taille cliente change (le menu est repositionne avant).
static bool menuEnsureTargets(int w, int h) {
	if (w <= 0 || h <= 0) { return false; }
	if (g_menu_rtv != nullptr && g_menu_swap_w == w && g_menu_swap_h == h) { return true; }
	menuReleaseTargets();
	if (g_menu_swap_w != w || g_menu_swap_h != h) {
		if (SUCCEEDED(g_menu_swap->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h),
		                                        DXGI_FORMAT_UNKNOWN, 0))) {
			g_menu_swap_w = w;
			g_menu_swap_h = h;
		}
	}
	ID3D11Texture2D* back = nullptr;
	if (FAILED(g_menu_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) ||
	    back == nullptr) {
		return false;
	}
	const HRESULT hr = g_menu_device->CreateRenderTargetView(back, nullptr, &g_menu_rtv);
	back->Release();
	if (FAILED(hr)) {
		g_menu_rtv = nullptr;
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// [menu-imgui-manette] XInput charge a la demande : aucune entree ajoutee a la table d'imports
// du PRX, donc rien a changer au link. Croix = diriger, A = valider/regler, LB/RB = onglet.
// ---------------------------------------------------------------------------
typedef DWORD (WINAPI* MenuXInputGetState)(DWORD index, void* state);

struct MenuPadState {
	DWORD packet;
	struct {
		WORD  buttons;
		BYTE  left_trigger;
		BYTE  right_trigger;
		SHORT thumb_lx;
		SHORT thumb_ly;
		SHORT thumb_rx;
		SHORT thumb_ry;
	} gamepad;
};

static MenuXInputGetState g_pad_get_state = nullptr;
static bool               g_pad_tried     = false;
static bool               g_pad_present   = false;
static bool               g_pad_prev[8]   = {};
static bool               g_pad_cur[8]    = {};

// [f1-manette] etat donne par PadInput (fil principal), lu ici par le fil du menu. Boutons aux bits de XInput, axes au sens de SDL (bas = positif).
static std::atomic<std::uint32_t> g_pad_sdl_buttons{0};
static std::atomic<int> g_pad_sdl_lx{0}, g_pad_sdl_ly{0}, g_pad_sdl_lt{0}, g_pad_sdl_rt{0}, g_pad_kind{0};   // kind : 0 aucune, 1 PS5, 2 PS4, 3 autre
extern "C" void Aps5MenuPadPublish(std::uint32_t buttons, int lx, int ly, int lt, int rt, int kind) {
	g_pad_sdl_buttons.store(buttons); g_pad_sdl_lx.store(lx); g_pad_sdl_ly.store(ly); g_pad_sdl_lt.store(lt); g_pad_sdl_rt.store(rt); g_pad_kind.store(kind);
}

// [dernier-appareil] manette ou clavier/souris, donne par PadInput ; les noms de touches de F1 suivent
static std::atomic<bool> g_last_input_pad{true};
extern "C" void Aps5MenuLastInput(bool pad) { g_last_input_pad.store(pad, std::memory_order_relaxed); }
extern "C" bool Aps5MenuLastInputPad() { return g_pad_kind.load() != 0 && g_last_input_pad.load(std::memory_order_relaxed); }

// [f1-clic] souris recue par la fenetre du jeu (fil des evenements), rendue a ImGui par le fil du menu
struct MenuMouseEvent { int kind; float x, y; };
static std::mutex g_menu_mouse_lock;
static std::vector<MenuMouseEvent> g_menu_mouse_events;
extern "C" void Aps5MenuMouse(int kind, float x, float y) {
	const std::lock_guard<std::mutex> guard(g_menu_mouse_lock);
	if (kind == 0 && !g_menu_mouse_events.empty() && g_menu_mouse_events.back().kind == 0) { g_menu_mouse_events.back() = { kind, x, y }; return; }
	if (g_menu_mouse_events.size() < 256) { g_menu_mouse_events.push_back({ kind, x, y }); }
}

// ---------------------------------------------------------------------------
// [touches-f1] (Fate, 27/12) Changer les touches du clavier, de la souris et de la manette dans F1 : on choisit la case, on appuie.
// La touche voulue est prise dans les evenements SDL de la fenetre du jeu (fil principal, Aps5TouchesEvent), jamais par une lecture
// a 60 ms ; le fil du menu montre et demande. Tout l'etat est sous g_touches_lock.
// ---------------------------------------------------------------------------
static const char* V2L(const char* s);
static std::mutex        g_touches_lock;
static Touches::Etat     g_touches;
static bool              g_touches_lues = false;
static int               g_touches_app = 0;      // 0 clavier et souris, 1 manette
static int               g_touches_col = 0;      // case choisie, clavier et souris
static int               g_touches_ligne = -1;   // action qui attend une touche
static int               g_touches_place = 0;
static bool              g_touches_pad = false;  // elle attend un bouton de manette
static std::string       g_touches_prise;        // touche deja prise, a confirmer
static std::string       g_touches_mot;          // dernier message, deja traduit
static int               g_touches_mot_ligne = -1;
static bool              g_touches_gachette[2] = {};
static std::atomic<bool> g_touches_ecoute{false}, g_touches_recharger{false};
static std::atomic<long long> g_touches_debut{0}, g_touches_fin{-10000};
constexpr long long      kTouchesAttenteMs = 10000;

static long long touchesMs() { return static_cast<long long>(GetTickCount64()); }
// pendant l'attente, et le temps de relacher la touche : le menu n'y lit ni fleche ni validation
static bool touchesOccupe() { return g_touches_ecoute.load() || touchesMs() - g_touches_fin.load() < 350; }
static const wchar_t* touchesFichier() {
	const wchar_t* p = _wgetenv(L"ARCHSTONE_TOUCHES");
	return p != nullptr && *p != 0 ? p : nullptr;
}
static void touchesLire() {   // sous verrou
	if (g_touches_lues || touchesFichier() == nullptr) { return; }
	g_touches_lues = true;
	std::ifstream f(std::filesystem::path(touchesFichier()), std::ios::binary);
	g_touches = Touches::lire(std::string(std::istreambuf_iterator<char>(f), {}));
}
static bool touchesEcrire(const Touches::Etat& neuf) {   // sous verrou : fichier d'a cote puis remplace d'un coup, jamais une moitie
	const std::filesystem::path p(touchesFichier()), a = p.parent_path() / L"touches.ini.neuf";
	std::error_code e;
	std::filesystem::create_directories(p.parent_path(), e);
	{
		std::ofstream f(a, std::ios::binary | std::ios::trunc);
		f << Touches::ecrire(neuf);
		f.close();
		if (!f) { return false; }
	}
	if (!MoveFileExW(a.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING)) { return false; }
	{ std::ofstream f(p.parent_path() / L"clavier.txt", std::ios::binary | std::ios::trunc); f << "f1"; }   // le lanceur redessinera les icones de touches du jeu
	g_touches = neuf;
	g_touches_recharger.store(true);
	return true;
}
extern "C" bool Aps5TouchesRecharger() { return g_touches_recharger.exchange(false); }

static void touchesFinir(const std::string& mot) {   // sous verrou
	g_touches_mot = mot; g_touches_mot_ligne = g_touches_ligne;
	g_touches_ligne = -1; g_touches_prise.clear();
	g_touches_fin.store(touchesMs()); g_touches_ecoute.store(false);
}

static std::string touchesAvec(const char* modele, const std::string& t, const char* x) {
	std::string s = V2L(modele);
	if (const auto i = s.find("{t}"); i != std::string::npos) { s.replace(i, 3, t); }
	if (const auto i = s.find("{x}"); i != std::string::npos) { s.replace(i, 3, x); }
	return s;
}

static std::string touchesNom(const std::string& s) {   // "KEY:Left Ctrl" -> ce que le joueur lit sur sa touche
	if (s.empty()) { return "—"; }
	const std::string t = s.substr(0, s.find(':')), v = s.substr(s.find(':') + 1);
	if (t == "MOUSE") { return V2L(v == "LEFT" ? "Clic gauche" : v == "RIGHT" ? "Clic droit" : v == "MIDDLE" ? "Clic molette" : v == "X1" ? "Souris 4" : "Souris 5"); }
	if (t == "WHEEL") { return V2L(v == "UP" ? "Molette haut" : "Molette bas"); }
	static constexpr const char* noms[][2] = {{"Space", "Espace"}, {"Return", "Entrée"}, {"Escape", "Échap"}, {"Up", "Flèche haut"}, {"Down", "Flèche bas"},
		{"Left", "Flèche gauche"}, {"Right", "Flèche droite"}, {"Left Ctrl", "Ctrl"}, {"Right Ctrl", "Ctrl R"}, {"Left Shift", "Shift"}, {"Right Shift", "Shift R"},
		{"Left Alt", "Alt"}, {"Right Alt", "Alt R"}};
	for (const auto& n : noms) if (v == n[0]) { return V2L(n[1]); }
	if (v.size() == 1 && v[0] >= '0' && v[0] <= '9') { return v; }
	if (v.rfind("Keypad ", 0) == 0) { return "Num " + v.substr(7); }
	const SDL_Keycode k = SDL_GetKeyFromScancode(SDL_GetScancodeFromName(v.c_str()));   // la lettre de CE clavier : A sur un AZERTY la ou un QWERTY a Q
	if (k > 0x20 && k < 0x3000 && k != 0x7f) {
		const wchar_t w[2] = { static_cast<wchar_t>(std::towupper(static_cast<wint_t>(k))), 0 };
		char u[8] = {};
		if (WideCharToMultiByte(CP_UTF8, 0, w, 1, u, 7, nullptr, nullptr) > 0) { return u; }
	}
	return v;
}
static std::string touchesNomBouton(const std::string& b) {
	const int  kind = g_pad_kind.load();
	const bool xbox = kind == 3;
	static constexpr const char* noms[][3] = {{"a", "Croix", "A"}, {"b", "Rond", "B"}, {"x", "Carré", "X"}, {"y", "Triangle", "Y"}, {"leftshoulder", "L1", "LB"},
		{"rightshoulder", "R1", "RB"}, {"lefttrigger", "L2", "LT"}, {"righttrigger", "R2", "RT"}, {"leftstick", "L3", "LS"}, {"rightstick", "R3", "RS"},
		{"dpup", "Croix haut", "Croix haut"}, {"dpdown", "Croix bas", "Croix bas"}, {"dpleft", "Croix gauche", "Croix gauche"}, {"dpright", "Croix droite", "Croix droite"}};
	for (const auto& n : noms) if (b == n[0]) { return V2L(n[xbox ? 2 : 1]); }
	return "—";
}

static void touchesDemander(int action) {   // fil du menu
	const std::lock_guard<std::mutex> garde(g_touches_lock);
	touchesLire();
	if (touchesFichier() == nullptr) { return; }
	g_touches_ligne = action; g_touches_place = g_touches_col; g_touches_pad = g_touches_app == 1;
	g_touches_prise.clear(); g_touches_mot.clear();
	if (g_touches_pad && g_pad_kind.load() == 0) { touchesFinir(V2L("Branche une manette d’abord.")); return; }
	g_touches_debut.store(touchesMs());
	g_touches_ecoute.store(true);
}
static void touchesAnnuler() {
	const std::lock_guard<std::mutex> garde(g_touches_lock);
	if (g_touches_ecoute.load()) { touchesFinir(V2L("Rien n’a changé.")); }
}

static void touchesProposer(const std::string& neuf) {   // sous verrou, fil principal
	const int ligne = g_touches_ligne;
	Touches::Etat e = g_touches;
	const bool sur = g_touches_prise == neuf;   // deuxieme appui sur la meme : oui
	const Touches::Resultat r = g_touches_pad ? Touches::poserBouton(e, ligne, neuf, sur) : Touches::poserCle(e, ligne, g_touches_place, neuf, sur);
	const std::string nom = g_touches_pad ? touchesNomBouton(neuf) : touchesNom(neuf);
	const char* autre = r.autre >= 0 ? V2L(Touches::kActions[static_cast<std::size_t>(r.autre)].nom) : "";
	switch (r.issue) {
	case Touches::Issue::Pareil: touchesFinir(V2L("Rien n’a changé.")); return;
	case Touches::Issue::Prise:
		g_touches_prise = neuf;
		g_touches_mot = touchesAvec(r.echange ? "{t} sert déjà à : {x}. Appuie encore dessus pour échanger, ou choisis-en une autre."
		                                      : "{t} sert déjà à : {x}. Appuie encore dessus pour la lui prendre, ou choisis-en une autre.", nom, autre);
		g_touches_debut.store(touchesMs());
		return;
	case Touches::Issue::Refus: touchesFinir(touchesAvec("Cette touche sert déjà à : {x}. Change celle-là d’abord.", nom, autre)); return;
	case Touches::Issue::Pose: break;
	}
	const bool ok = touchesEcrire(e);
	std::fprintf(stderr, "[touches-f1] %s = %s : %s\n", Touches::kActions[static_cast<std::size_t>(ligne)].id, neuf.c_str(), ok ? "enregistre" : "NON ecrit");
	std::fflush(stderr);
	touchesFinir(V2L(ok ? "C’est enregistré." : "Pas enregistré : le fichier des touches ne s’écrit pas."));
}

// Rend vrai si l'evenement est pour la case qui attend : le menu et le jeu ne le voient pas.
extern "C" bool Aps5TouchesEvent(const SDL_Event* ev) {
	const SDL_Event& e = *ev;
	int gachette = -1;
	if (e.type == SDL_CONTROLLERAXISMOTION && (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
		const int k = e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT ? 1 : 0;   // un appui franc, pas une gachette deja tenue
		if (e.caxis.value > 16000) { if (!g_touches_gachette[k]) { gachette = k; } g_touches_gachette[k] = true; }
		else if (e.caxis.value < 8000) { g_touches_gachette[k] = false; }
	}
	if (!g_touches_ecoute.load()) { return false; }
	const std::lock_guard<std::mutex> garde(g_touches_lock);
	if (!g_touches_ecoute.load() || g_touches_ligne < 0) { return false; }
	const auto& a = Touches::kActions[static_cast<std::size_t>(g_touches_ligne)];
	const bool bouton = e.type == SDL_CONTROLLERBUTTONDOWN;
	// l'appui qui vient de choisir la case peut arriver ici juste apres : il ne compte pas
	if (g_touches_prise.empty() && touchesMs() - g_touches_debut.load() < 150 &&
	    (e.type == SDL_KEYDOWN || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEWHEEL || bouton || gachette >= 0)) { return gachette < 0; }
	if (e.type == SDL_KEYDOWN) {
		if (e.key.repeat != 0) { return true; }
		const SDL_Scancode k = e.key.keysym.scancode;
		if (k == SDL_SCANCODE_ESCAPE && (g_touches_pad || std::strcmp(a.id, "Options") != 0)) { touchesFinir(V2L("Rien n’a changé.")); return true; }
		if (g_touches_pad) { return true; }
		const bool f = (k >= SDL_SCANCODE_F1 && k <= SDL_SCANCODE_F12) || (k >= SDL_SCANCODE_F13 && k <= SDL_SCANCODE_F24);
		if (f && !(k == SDL_SCANCODE_F7 && std::strcmp(a.id, "ToggleMouse") == 0)) { g_touches_prise.clear(); g_touches_mot = V2L("Les touches F1 à F12 servent à Archstone."); return true; }
		const char* n = SDL_GetScancodeName(k);
		if (n == nullptr || *n == 0 || !Touches::ecrivable(n) || SDL_GetScancodeFromName(n) != k || k == SDL_SCANCODE_LGUI || k == SDL_SCANCODE_RGUI) { g_touches_prise.clear(); g_touches_mot = V2L("Cette touche ne peut pas être utilisée."); return true; }
		touchesProposer(std::string("KEY:") + n);
		return true;
	}
	if (e.type == SDL_MOUSEBUTTONDOWN) {
		if (g_touches_pad) { touchesFinir(V2L("Rien n’a changé.")); return true; }
		static constexpr const char* s[] = {nullptr, "MOUSE:LEFT", "MOUSE:MIDDLE", "MOUSE:RIGHT", "MOUSE:X1", "MOUSE:X2"};
		if (e.button.button >= 1 && e.button.button <= 5) { touchesProposer(s[e.button.button]); }
		return true;
	}
	if (e.type == SDL_MOUSEWHEEL) {
		if (g_touches_pad || e.wheel.y == 0) { return true; }
		if (!a.molette) { g_touches_prise.clear(); g_touches_mot = V2L("Cette touche ne peut pas être utilisée."); return true; }
		static Uint32 dernier = 0;   // un tour de molette envoie plusieurs crans : un seul compte, sinon il se confirmerait tout seul
		const bool meme = e.wheel.timestamp - dernier < 400;
		dernier = e.wheel.timestamp;
		if (!meme) { touchesProposer(e.wheel.y > 0 ? "WHEEL:UP" : "WHEEL:DOWN"); }
		return true;
	}
	if (bouton || gachette >= 0) {
		if (!g_touches_pad) { if (bouton) { touchesFinir(V2L("Rien n’a changé.")); } return bouton; }
		if (gachette >= 0) { touchesProposer(gachette ? "righttrigger" : "lefttrigger"); return false; }
		const char* n = SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(e.cbutton.button));
		if (n != nullptr && Touches::boutonConnu(n)) { touchesProposer(n); }
		else { touchesFinir(V2L("Rien n’a changé.")); }
	}
	return false;   // les autres (relachements, manette branchee) suivent leur chemin
}

static void menuLoadPad() {
	if (g_pad_tried) { return; }
	g_pad_tried = true;
	const wchar_t* names[3] = { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" };
	for (int i = 0; i < 3 && g_pad_get_state == nullptr; i++) {
		HMODULE mod = LoadLibraryW(names[i]);
		if (mod == nullptr) { continue; }
		g_pad_get_state = reinterpret_cast<MenuXInputGetState>(GetProcAddress(mod, "XInputGetState"));
	}
}

static void menuStepRow(int delta) {
	menuV2Step(delta);
}static void menuAdjust(int delta) {
	menuV2Adjust(delta);
}
static void menuValider();
static void menuPumpGamepad() {
	menuLoadPad();
	MenuPadState state{};
	bool connected = false;
	int gauche_x = 0, gauche_y = 0, lt_v = 0, rt_v = 0;
	if (g_pad_kind.load() != 0) {   // [f1-manette] la meme manette que le jeu, DualSense comprise
		connected = true;
		state.gamepad.buttons = static_cast<WORD>(g_pad_sdl_buttons.load());
		gauche_x = g_pad_sdl_lx.load(); gauche_y = g_pad_sdl_ly.load(); lt_v = g_pad_sdl_lt.load(); rt_v = g_pad_sdl_rt.load();
	} else if (g_pad_get_state != nullptr && g_pad_get_state(0, &state) == ERROR_SUCCESS) {
		connected = true;
		gauche_x = state.gamepad.thumb_lx; gauche_y = -static_cast<int>(state.gamepad.thumb_ly);   // XInput : haut = positif
		lt_v = state.gamepad.left_trigger; rt_v = state.gamepad.right_trigger;
	}
	const WORD b = connected ? state.gamepad.buttons : 0;
	const bool cur[8] = {
		(b & 0x0001) != 0,   // croix haut
		(b & 0x0002) != 0,   // croix bas
		(b & 0x0004) != 0,   // croix gauche
		(b & 0x0008) != 0,   // croix droite
		(b & 0x1000) != 0,   // A
		(b & 0x0100) != 0,   // LB : onglet precedent
		(b & 0x0200) != 0,   // RB : onglet suivant
		(b & 0x2000) != 0    // B : fermer
	};
	for (int i = 0; i < 8; i++) { g_pad_cur[i] = cur[i]; }
	g_pad_present = connected;
	// [menu-v2-manette] Start+Select (ou Guide) ouvrent et ferment la v2. La croix, A et B
	// restent aux rangees : ce sont les memes que l'ancien menu.
		static bool combo_down = false;
	static bool guide_down = false;
	const bool start  = (b & 0x0010) != 0;
	const bool select = (b & 0x0020) != 0;
	const bool guide  = (b & 0x0400) != 0;
	const bool combo  = start && select;
	if (combo && !combo_down) { toggleMenu(); }
	if (guide && !guide_down) { toggleMenu(); }
	combo_down = combo;
	guide_down = guide;
	static bool rt_down = false, lt_down = false;
	const bool rt = connected && rt_v > 128;
	const bool lt = connected && lt_v > 128;
	if (g_menu_open && !touchesOccupe()) {
		// [menu-manette-repetition] croix maintenue : 1er cran tout de suite, puis repetition (350 ms puis 130 ms).
		{
			static std::chrono::steady_clock::time_point suivant[4];
			const auto t = std::chrono::steady_clock::now();
			for (int d = 0; d < 4; d++) {
				bool tir = false;
				if (cur[d] && !g_pad_prev[d]) { tir = true; suivant[d] = t + std::chrono::milliseconds(350); }
				else if (cur[d] && t >= suivant[d]) { tir = true; suivant[d] = t + std::chrono::milliseconds(130); }
				if (!tir) { continue; }
				if (d == 0) { menuStepRow(-1); } else if (d == 1) { menuStepRow(1); }
				else if (d == 2) { menuAdjust(-1); } else { menuAdjust(1); }
			}
		}
		if (cur[4] && !g_pad_prev[4]) { menuValider(); }
		if (cur[5] && !g_pad_prev[5]) { menuTabStep(-1); }
		if (cur[6] && !g_pad_prev[6]) { menuTabStep(1); }
		if (cur[7] && !g_pad_prev[7]) { toggleMenu(); }
		// [menu-v2-manette] Stick gauche : vertical = rangees, horizontal = reglage, avec un
		// seuil franc et une repetition lente (180 ms) pour ne pas traverser la page d'un coup.
		const int thumb_gauche_x = gauche_x, thumb_gauche_y = gauche_y;   // bas = positif : pousser vers le bas descend
		static auto dernier_pas = std::chrono::steady_clock::now();
		const auto  maintenant  = std::chrono::steady_clock::now();
		const bool  repeter     = maintenant - dernier_pas > std::chrono::milliseconds(180);
		if (repeter) {
			if (thumb_gauche_y < -16000) { menuStepRow(-1); dernier_pas = maintenant; }
			else if (thumb_gauche_y > 16000) { menuStepRow(1); dernier_pas = maintenant; }
			else if (thumb_gauche_x < -16000) { menuAdjust(-1); dernier_pas = maintenant; }
			else if (thumb_gauche_x > 16000) { menuAdjust(1); dernier_pas = maintenant; }
		}
		// Gachettes : droite = suivant, gauche = precedent. Front montant seulement, donc un
		// appui franc par cran, comme la croix.
		if (rt && !rt_down) { menuAdjust(1); }
		if (lt && !lt_down) { menuAdjust(-1); }
	}
	rt_down = rt;
	lt_down = lt;
	for (int i = 0; i < 8; i++) { g_pad_prev[i] = cur[i]; }
}

// [menu-imgui-touches] Les appuis manette entrent dans io comme de vraies touches : ImGui suit
// ainsi l'etat des fleches et de Entree meme si le clavier de la fenetre enfant n'a jamais le focus.
static void menuInjectPadKeys() {
	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiKey_UpArrow,    g_pad_cur[0]);
	io.AddKeyEvent(ImGuiKey_DownArrow,  g_pad_cur[1]);
	io.AddKeyEvent(ImGuiKey_LeftArrow,  g_pad_cur[2]);
	io.AddKeyEvent(ImGuiKey_RightArrow, g_pad_cur[3]);
	io.AddKeyEvent(ImGuiKey_Enter,      g_pad_cur[4]);
}

// ---------------------------------------------------------------------------
// [menu-imgui-contenu] Une trame du menu : bandeau, onglets, rangees, encart, barre de touches.
// ---------------------------------------------------------------------------
// [menu-imgui-texte] ImDrawList::AddText ne coupe JAMAIS les lignes (contrairement aux fonctions
// ImGui::Text*) : sans mesure des mots, la description deborde de son encart. On replie donc a la
// main, mot par mot, avec la police courante, et on s'arrete avant la mention d'etat du bas.
static void menuTextWrapped(ImDrawList* dl, const ImVec2& pos, ImU32 col, const char* text,
                            float wrapW, float maxY) {
	const float spaceW = ImGui::CalcTextSize(" ").x;
	const float lineH  = ImGui::GetTextLineHeight();
	char  line[512] = {};
	int   n = 0;
	float x = 0.0f, y = 0.0f;
	for (const char* p = text; *p != '\0'; ) {
		const char* q = p;
		while (*q != '\0' && *q != ' ') { q++; }
		const int len = static_cast<int>(q - p);
		if (len > 0 && len < 250) {
			char word[256] = {};
			std::memcpy(word, p, static_cast<size_t>(len));
			const float w = ImGui::CalcTextSize(word).x;
			if (x > 0.0f && x + w > wrapW) {
				if (pos.y + y > maxY) { return; }
				dl->AddText(ImVec2(pos.x, pos.y + y), col, line);
				y += lineH;
				n = 0; x = 0.0f; line[0] = '\0';
			}
			if (n + len + 2 < static_cast<int>(sizeof(line))) {
				std::memcpy(line + n, word, static_cast<size_t>(len));
				n += len;
				line[n++] = ' ';
				line[n]   = '\0';
				x += w + spaceW;
			}
		}
		p = (*q == ' ') ? q + 1 : q;
	}
	if (n > 0 && pos.y + y <= maxY) { dl->AddText(ImVec2(pos.x, pos.y + y), col, line); }
}

// [menu-imgui-onglets] Q/E, LB/RB et les deux touches du bandeau passent par ici : un seul endroit
// qui borne la page et remet la selection en haut.
static void menuTabStep(int dir) {
	menuV2TabStep(dir);
}

// ---------------------------------------------------------------------------
// [menu-conforme] Menu en jeu au pixel pres de liaison\menu-maquette-validee.html (Claude, 05/12).
// Toutes les mesures sont celles de la maquette 1280x720, multipliees par hauteur/720.
// La fenetre du menu couvre toute la fenetre du jeu mais elle est decoupee par une region Windows
// (bandeau, colonne, carte d'aide, barre du bas) : partout ailleurs, c'est le jeu qu'on voit.
// Polices Inter / Cinzel et icone d'Archstone embarquees (MenuV2Assets.inc).
// Regle de Fate : seules les lignes qui agissent vraiment sont affichees, rien en "bientot".
// ---------------------------------------------------------------------------
#include "MenuV2Assets.inc"

static const ImU32 kV2Barre     = IM_COL32(0x09, 0x0a, 0x0b, 205);
static const ImU32 kV2Bord      = IM_COL32(255, 255, 255, 28);
static const ImU32 kV2Colonne   = IM_COL32(0x09, 0x0a, 0x0b, 200);
static const ImU32 kV2Or        = IM_COL32(0xd9, 0x82, 0x3b, 255);
static const ImU32 kV2OrClair   = IM_COL32(0xd9, 0x82, 0x3b, 255);
static const ImU32 kV2Section   = IM_COL32(0xf0, 0xa0, 0x5a, 255);
static const ImU32 kV2Filet     = IM_COL32(255, 255, 255, 36);
static const ImU32 kV2LigneFond = IM_COL32(255, 255, 255, 21);
static const ImU32 kV2LigneBord = IM_COL32(255, 255, 255, 30);
static const ImU32 kV2Sel       = IM_COL32(0xd9, 0x82, 0x3b, 58);
static const ImU32 kV2Boite     = IM_COL32(0, 0, 0, 118);
static const ImU32 kV2Texte     = IM_COL32(0xe9, 0xe4, 0xda, 255);
static const ImU32 kV2TexteSel  = IM_COL32(255, 255, 255, 255);
static const ImU32 kV2Sombre    = IM_COL32(0x16, 0x0d, 0x06, 255);
static const ImU32 kV2Fleche    = IM_COL32(0xe0, 0xda, 0xcf, 255);
static const ImU32 kV2Gris      = IM_COL32(0xb4, 0xb1, 0xa8, 255);
static const ImU32 kV2Pastille  = IM_COL32(0xa7, 0xa5, 0x9d, 255);
static const ImU32 kV2Aide      = IM_COL32(0xd9, 0x82, 0x3b, 38);
static const ImU32 kV2AideBord  = IM_COL32(0xd9, 0x82, 0x3b, 105);
static const ImU32 kV2AideTitre = IM_COL32(0xf5, 0xb2, 0x7a, 255);
static const ImU32 kV2Onglet    = IM_COL32(0xd9, 0x82, 0x3b, 48);

enum V2Kind { V2Choix = 0, V2Tune = 1, V2Mesure = 2, V2Section = 3, V2Action = 4, V2Touche = 5 };

struct V2Row {
	const char*        label;
	const char*        desc;
	int                kind;
	int*               value;     // V2Choix
	const char* const* choices;   // V2Choix ; V2Tune (nullptr = nombre + unite)
	int                count;
	int                info;      // V2Mesure : 1 fps, 2 ms, 3 1 % lent, 4 fenetre ; V2Action : 1 plein ecran
	int                slot;      // V2Tune : index dans Tune.cpp
	const char*        name;      // V2Tune : nom du levier dans tune.txt
	int                vmin, vstep, vmax;
	const char*        unit;
};


static std::wstring menuLanguageFile() {
	const wchar_t* base = _wgetenv(L"LOCALAPPDATA");
	if (!base || !*base) return {};
	return std::wstring(base) + L"\\Archstone\\menu-language.ini";
}
static std::atomic<int>& menuLanguage() {
	static std::atomic<int> lang{[] {
		const int initial = MenuI18n::ParseEnvLang(std::getenv("ARCHSTONE_LANG"));
		const auto file = menuLanguageFile();
		if (file.empty()) return initial;
		const int saved = static_cast<int>(GetPrivateProfileIntW(L"Menu", L"Lang", -1, file.c_str()));
		if (saved >= 0 && saved < MenuI18n::kLangCount) return saved;
		return GetPrivateProfileIntW(L"Menu", L"French", initial == 1 ? 1 : 0, file.c_str()) == 1 ? 1 : initial;
	}()};
	return lang;
}
static bool V2French() { return menuLanguage().load(std::memory_order_relaxed) == 1; }
static const char* const* const kMenuLanguage = MenuI18n::kLangNames;
static int g_menuLanguageChoice = 0;
static const char* V2L(const char* s) {
	const int lang = menuLanguage().load(std::memory_order_relaxed);
	if (s == nullptr || lang == 1) { return s; }
	if (const char* tr = MenuI18n::Lookup(s, lang); tr != nullptr) { return tr; }
	static const struct { const char* fr; const char* en; } kTr[] = {   // la premiere traduction trouvee gagne
	{ "Personnalisé", "Custom" }, { "DLAA (natif)", "DLAA (native)" }, { "FSR AA natif", "FSR Native AA" }, { "Désactivée", "Off" },
	{ "Mode DLSS", "DLSS mode" }, { "Mode FSR", "FSR mode" }, { "Technologie (F2)", "Technology (F2)" }, { "Multiplicateur", "Multiplier" },
	{ "Performance donne plus d’images par seconde. FSR AA natif est le plus net. Le jeu à droite montre le résultat.", "Performance gives more frames per second. FSR Native AA is the sharpest. The game on the right shows the result." },
	{ "Ajoute des images calculées entre celles du jeu. Plus fluide, un peu moins réactif. F2 l’allume ou la coupe en jeu.", "Adds computed frames between the game’s own. Smoother, slightly less responsive. F2 turns it on or off while playing." },
	{ "Adaptatif ajoute juste ce qu’il faut pour atteindre ta limite d’images, sans trop ralentir le jeu. x2 ajoute une image entre deux vraies, x4 en ajoute trois.", "Adaptive adds just enough frames to reach your frame limit without slowing the game too much. x2 adds one frame between two real ones, x4 adds three." }, { "Adaptatif", "Adaptive" },
	{ "FSR ajoute une seule image entre deux vraies : x2 est son maximum.", "FSR adds a single frame between two real ones: x2 is its maximum." },
	{ "Taille à laquelle le jeu calcule son image, par pas de 5 %. Un choix ici met le mode DLSS ou FSR sur Personnalisé.", "Size at which the game renders its picture, in 5% steps. A choice here sets the DLSS or FSR mode to Custom." },
	{ "Préréglage", "Preset" },
	{ "Règle d’un coup le relief et les ombres. Élevé = jeu d’origine, Ultra = PS5 Pro. Chaque ligne reste modifiable. Agit tout de suite.", "Sets relief and shadows in one go. High = original game, Ultra = PS5 Pro. Every line stays adjustable. Applies right away." },
	{ "Résolution et mise à l’échelle", "Resolution and scaling" },
	{ "Résolution de sortie", "Output resolution" },
	{ "Taille de l’image finale. Automatique suit ton écran. Plus petit aide les petites cartes graphiques. Appliqué tout de suite.", "Size of the final picture. Automatic follows your screen. Smaller helps small graphics cards. Applied right away." },
	{ "Mode d’affichage", "Display mode" },
	{ "Plein écran sans bordure ou fenêtre. Agit tout de suite. F11 fait la même chose.", "Borderless full screen or window. Immediate. F11 does the same." },
	{ "DLSS / FSR", "DLSS / FSR" },
	{ "Le choix demande le profil de reconstruction.", "Requires the reconstruction profile." },
	{ "Qualité", "Quality" },
	{ "Performance donne plus d’images par seconde. DLAA est le plus net. Le jeu à droite montre le résultat.", "Performance gives more frames per second. DLAA is the sharpest. The game on the right shows the result." },
	{ "Modèle DLSS", "DLSS model" },
	{ "Indisponible avec ce lancement.", "Unavailable in this session." },
	{ "Résolution 3D", "3D resolution" },
	{ "Taille à laquelle le jeu calcule son image. Agit tout de suite.", "Size at which the game renders its picture. Applies right away." },
	{ "Netteté FSR", "FSR sharpness" },
	{ "Renforce les contours avec FSR. Agit tout de suite.", "Sharpens edges with FSR. Immediate." },
	{ "Textures", "Textures" },
	{ "Finesse des textures", "Texture sharpness" },
	{ "Très nette", "Very sharp" },
	{ "Nette", "Sharp" },
	{ "Douce", "Soft" },
	{ "Très douce", "Very soft" },
	{ "Auto suit la résolution 3D. Très nette va jusqu’au maximum conseillé par NVIDIA et AMD.", "Auto follows the 3D resolution. Very sharp goes up to the maximum advised by NVIDIA and AMD." },
	{ "Qualité des textures", "Texture quality" },
	{ "Max est le détail d’origine. Haute et Moyenne adoucissent les surfaces proches, sans libérer de mémoire pour l’instant.", "Max is the original detail. High and Medium soften close surfaces, without freeing memory for now." },
	{ "Filtrage anisotrope", "Anisotropic filtering" },
	{ "Garde les sols et les murs nets au loin. Agit tout de suite.", "Keeps floors and walls sharp in the distance. Immediate." },
	{ "Lumière et relief", "Light and relief" },
	{ "Relief (tessellation)", "Relief (tessellation)" },
	{ "Le relief des sols et des murs. PS5 est le réglage d’origine. Agit tout de suite.", "Relief of floors and walls. PS5 is the original setting. Applies right away." },
	{ "Ombres des lumières", "Light shadows" },
	{ "Les ombres des lampes et des flammes. Moyen les calcule moins souvent et rend le jeu plus fluide. Agit tout de suite.", "Shadows cast by lamps and flames. Medium updates them less often and makes the game smoother. Applies right away." },
	{ "Ombres de contact", "Contact shadows" },
	{ "Les petites ombres sous les objets. Agit tout de suite.", "Small shadows under objects. Applies right away." },
	{ "Ombres du soleil", "Sun shadows" },
	{ "Moyen garde les ombres proches et retire celles qui sont loin et celles de l’herbe. Plus fluide dehors. Agit tout de suite.", "Medium keeps nearby shadows and removes distant and grass shadows. Smoother outdoors. Applies right away." },
	{ "Ombrage ambiant", "Ambient shading" },
	{ "Assombrit doucement les coins. Agit tout de suite.", "Gently darkens corners. Applies right away." },
	{ "Flou de mouvement", "Motion blur" },
	{ "Le flou quand la caméra bouge. Agit tout de suite.", "Blur when the camera moves. Applies right away." },
	{ "Fréquence", "Frame rate" },
	{ "Limite d’images", "Frame rate limit" },
	{ "Une limite rend le rythme plus régulier et fait moins chauffer le PC. Agit tout de suite.", "A limit makes the pace steadier and keeps the PC cooler. Immediate." },
	{ "Synchronisation verticale", "Vertical sync" },
	{ "Sans déchirure est conseillé : image complète et faible latence. Agit tout de suite.", "Mailbox is recommended: no tearing, low latency. Applies right away." },
	{ "Génération d’images (F2)", "Frame generation (F2)" },
	{ "Ajoute des images calculées entre celles du jeu. Plus fluide, un peu moins réactif. Agit tout de suite.", "Adds computed frames between the game’s own. Smoother, slightly less responsive. Immediate." },
	{ "Reconstruction", "Upscaler" },
	{ "DLSS, FSR et TAA natif changent en pleine partie. DLSS demande une carte RTX, FSR marche partout.", "DLSS, FSR and native TAA switch while playing. DLSS needs an RTX card, FSR works everywhere." },
	{ "Recommandé suit NVIDIA. K convient presque partout. L et M sont plus lourds. Agit tout de suite.", "Recommended follows NVIDIA. K suits almost everything. L and M are heavier. Immediate." },
	{ "Taille à laquelle le jeu calcule son image. Un choix ici remet la qualité DLSS sur Automatique.", "Size at which the game renders its picture. A choice here sets DLSS quality back to Automatic." },
	{ "Résolution et mise à l’échelle", "Resolution and scaling" },
	{ "Format d’image", "Aspect ratio" },
	{ "Format de la fenêtre du jeu.", "Game window aspect ratio." },
	{ "Modèle DLSS", "DLSS model" },
	{ "Le choix Transformer ou CNN est indisponible dans cette version.", "Model selection is unavailable." },
	{ "Génération d’images et latence", "Frame generation and latency" },
	{ "Génération d’images (F2)", "Frame generation (F2)" },
	{ "Générée par", "Generated by" },
	{ "FSR 3 permet la génération x2. DLSS Frame Generation est indisponible.", "FSR 3 supports double frame rate. DLSS Frame Generation is unavailable." },
	{ "Latence", "Latency" },
	{ "Reflex et Anti-Lag 2 sont indisponibles.", "Reflex and Anti-Lag 2 are unavailable." },
	{ "Fréquence", "Frame rate" },
	{ "Inser", "Insert" },
	{ "Petite", "Small" },
	{ "Moyenne", "Medium" },
	{ "Grande", "Large" },
	{ "Volume général", "Master volume" },
	{ "Règle uniquement le son du jeu, indépendamment de Windows.", "Adjust game volume independently of Windows." },
	{ "Musique", "Music" },
	{ "Agit sur la sortie musicale dédiée. Sans effet si le jeu mélange la musique dans la sortie principale.", "Adjust the separate music channel. Music mixed into the main output is unaffected." },
	{ "Voix", "Voice" },
	{ "Agit sur les voix envoyées séparément. Les dialogues déjà mixés restent dans le son principal.", "Adjust separate voice channels. Dialogue mixed into the main output is unaffected." },
	{ "Sortie", "Output" },
	{ "Périphérique de sortie", "Output device" },
	{ "Sortie audio sélectionnée au démarrage du jeu.", "Audio output selected at startup." },
	{ "Disposition des haut-parleurs", "Speaker layout" },
	{ "La sortie principale AudioOut2 est stéréo.", "The main AudioOut2 output is stereo." },
	{ "Haut-parleur de la manette", "Controller speaker" },
	{ "Active les sons du canal de la manette, y compris leur redirection vers la sortie principale.", "Enable controller audio, including sounds routed to the main output." },
	{ "Manette", "Controller" },
	{ "Vitesse caméra", "Camera speed" },
	{ "Sensibilité du stick droit. Ce réglage agit aussi dans les menus du jeu.", "Right stick sensitivity. Also affects game menus." },
	{ "Inverser l’axe vertical", "Invert vertical axis" },
	{ "Inverse l’axe vertical du stick droit.", "Invert the right stick’s vertical axis." },
	{ "Zone morte stick gauche", "Left stick dead zone" },
	{ "Ignore les faibles mouvements du stick gauche.", "Ignore small left stick movements." },
	{ "Zone morte stick droit", "Right stick dead zone" },
	{ "Ignore les faibles mouvements du stick droit.", "Ignore small right stick movements." },
	{ "Vibrations", "Vibration" },
	{ "Autorise les vibrations de la manette et les effets haptiques.", "Enable controller vibration and haptics." },
	{ "Gâchettes adaptatives", "Adaptive triggers" },
	{ "Autorise les effets envoyés aux gâchettes des manettes compatibles.", "Enable trigger effects on supported controllers." },
	{ "Clavier et souris", "Keyboard and mouse" },
	{ "Sensibilité souris", "Mouse sensitivity" },
	{ "Sensibilité du mouvement converti en stick par le profil clavier et souris.", "Adjust mouse movement mapped to the stick." },
	{ "Ouvrir ce menu", "Open menu" },
	{ "Choisissez la touche qui ouvre et ferme ce menu (Échap reste au menu du jeu).", "Choose the key that opens and closes this menu (Esc stays with the game menu)." },
	{ "Menu Archstone", "Archstone menu" },
	{ "Langue du menu", "Menu language" },
	{ "Change uniquement la langue du menu Archstone et du compteur.", "Change the language of the Archstone menu and FPS counter only." },
	{ "Taille du menu", "Menu size" },
	{ "Adapte les textes et les lignes à l’écran.", "Scale text and rows to the screen." },
	{ "Menu compact", "Compact menu" },
	{ "Réduit l’espacement des lignes pour afficher plus de réglages.", "Reduce row spacing to show more settings." },
	{ "Overlay détaillé", "Detailed overlay" },
	{ "Même niveau de détail que le compteur de l’onglet Jeu.", "Same detail level as the counter in the Game tab." },
	{ "Pages GPU 4 Kio", "4 KiB GPU pages" },
	{ "Prend effet au redémarrage de la copie de test.", "Takes effect after restarting the test build." },
	{ "Résolution réelle de la fenêtre.", "Actual window resolution." },
	{ "Reconstruction demandée", "Requested upscaler" },
	{ "FSR et DLSS peuvent changer en jeu. Le retour au TAA demande un redémarrage.", "Switch between FSR and DLSS during play. TAA requires a restart." },
	{ "Le choix sera lu au prochain démarrage. Le traitement utilisé dépend des fonctions disponibles.", "The choice is read at startup. The active method depends on available features." },
	{ "Disponible quand DLSS est prêt et sélectionné.", "Available when DLSS is ready and selected." },
	{ "Disponible pendant la reconstruction FSR.", "Available during FSR reconstruction." },
	{ "Le changement dépend du renouvellement des images. Le choix manuel remet le DLSS en automatique.", "Applies when images are recreated. Selecting a size resets DLSS to Auto." },
	{ "Par défaut du jeu", "Game default" },
	{ "Stéréo (AudioOut2)", "Stereo (AudioOut2)" },
	{ "Non confirmé", "Unconfirmed" },
	{ "Fenêtre", "Window" },
	{ "Natif (TAA)", "Native (TAA)" },
	{ "Graphismes", "Graphics" },
	{ "Profil du jeu", "Game profile" },
	{ "Le profil Performance peut utiliser le rendu Pro pour le DLSS ou le FSR.", "The Performance profile can use Pro rendering for DLSS or FSR." },
	{ "Performance (rendu Pro)", "Performance (Pro rendering)" },
	{ "Mise à l’échelle active", "Active upscaling" },
	{ "La résolution 3D peut être modifiée sans changer ce préréglage.", "3D resolution can be adjusted independently of this preset." },
	{ "Traitement utilisé pour afficher la scène. Le choix apparaît quand plusieurs méthodes sont disponibles.", "Current scene processing. A selector appears when multiple methods are available." },
	{ "Mode DLSS demandé", "Requested DLSS mode" },
	{ "Automatique", "Automatic" },
	{ "Qualité", "Quality" },
	{ "Ultra qualité", "Ultra quality" },
	{ "Ultra performance", "Ultra performance" },
	{ "FSR natif", "Native AA" },
	{ "Résolution choisie", "Chosen resolution" },
	{ "Recommandé", "Recommended" },
	{ "Mode FSR", "FSR mode" },
	{ "Natif (TAA), FSR et DLSS changent en pleine partie. Ferme le menu pour appliquer la nouvelle taille.",
	  "Native (TAA), FSR and DLSS switch in game. Close the menu to apply the new size." },
	{ "Taille de la scène 3D avant la reconstruction. Ultra qualité garde le plus de détails, Ultra performance soulage le plus la carte. Agit en jeu.",
	  "3D scene size before reconstruction. Ultra quality keeps the most detail, Ultra performance relieves the GPU the most. Applies in game." },
	{ "Recommandé suit NVIDIA : K pour DLAA, Qualité et Équilibré, M pour Performance, L pour Ultra performance. L et M coûtent plus cher sur RTX 20 et 30. Agit en jeu.",
	  "Recommended follows NVIDIA: K for DLAA, Quality and Balanced, M for Performance, L for Ultra performance. L and M cost more on RTX 20 and 30. Applies in game." },
	{ "Équilibré", "Balanced" },
	{ "Résolution 3D demandée", "Requested 3D resolution" },
	{ "Désactivé", "Off" },
	{ "Haute", "High" },
	{ "Basse", "Low" },
	{ "Max (PS5)", "Max (PS5)" },
	{ "Haute (8 Go)", "High (8 GB)" },
	{ "Moyenne (6 Go)", "Medium (6 GB)" },
	{ "Basse (4 Go)", "Low (4 GB)" },
	{ "Réduit vraiment la VRAM des textures (comme Resident Evil) : Moyenne économise ~3,8 Go, Basse ~4 Go. Prend effet au redémarrage.", "Genuinely reduces texture VRAM (like Resident Evil): Medium saves ~3.8 GB, Low ~4 GB. Takes effect on restart." },
	{ "FSR et DLSS en jeu. En sélectionnant TAA, le filtrage linéaire prend le relais jusqu’au redémarrage.", "FSR and DLSS in game. When TAA is selected, linear filtering takes over until restart." },
	{ "La taille change au prochain renouvellement des images par le jeu. Le choix manuel remet le DLSS en automatique.", "Size changes when the game recreates its images. Manual selection resets DLSS to automatic." },
	{ "Application directe si la taille convient. Sinon le mode actuel reste actif en attendant une taille compatible.", "Applies immediately at a compatible size. Otherwise the current mode stays active until the size is compatible." },
	{ "Netteté FSR", "FSR sharpness" },
	{ "Choix demandé pour cette partie. Le mode dépend de la résolution 3D.", "Requested for this session. The mode depends on 3D resolution." },
	{ "Ajuste la netteté de la reconstruction FSR pour cette partie.", "Adjust FSR upscaling sharpness for this session." },
	{ "Textures", "Textures" },
	{ "Finesse des textures", "Texture sharpness" },
	{ "Décalage du niveau de détail automatique. Une valeur négative accentue les détails et peut faire scintiller les textures.", "Adjust automatic mip bias. Negative values sharpen details and may cause shimmer." },
	{ "Qualité des textures", "Texture quality" },
	{ "Réduit le détail des textures de surface sans réduire la mémoire réservée.", "Lowers surface texture detail without reducing allocated memory." },
	{ "Filtrage anisotrope", "Anisotropic filtering" },
	{ "Netteté des textures vues de biais (sol, murs, chemins). Jeu garde le réglage d’origine. Agit tout de suite et reste mémorisé. Certains effets peuvent devenir un peu granuleux.",
	  "Sharpens textures seen at an angle (floors, walls, paths). Game keeps the original setting. Applies immediately and is saved. Some effects may look slightly grainy." },
	{ "Résolution 3D (redémarrage)", "3D resolution (restart)" },
	{ "Origine (1440p)", "Original (1440p)" },
	{ "Qualité (1080p)", "Quality (1080p)" },
	{ "Performance (900p)", "Performance (900p)" },
	{ "Ultra performance (720p)", "Ultra performance (720p)" },
	{ "Taille de la scène 3D au prochain lancement. Une résolution plus basse réduit la charge graphique. Ce réglage ne sélectionne ni FSR ni DLSS.", "3D scene size on the next launch. Lower resolutions reduce GPU load. This setting does not select FSR or DLSS." },
	{ "Génération d’images", "Frame generation" },
	{ "FSR 3 Frame Gen (x2)", "FSR 3 Frame Gen (x2)" },
	{ "À ne pas confondre avec l’upscaling. FSR 3 Frame Generation ajoute une image calculée entre deux images du jeu : mouvement plus fluide, mais le jeu ralentit un peu. Agit tout de suite et reste mémorisé. Touche F2 : même réglage.", "Not to be confused with upscaling. FSR 3 Frame Generation adds a generated frame between two game frames: smoother motion, but the game runs slightly slower. Takes effect immediately and is remembered. F2 key: same setting." },
	{ "Jeu", "Game" },
	{ "Commandes", "Controls" },
	{ "Affichage", "Display" },
	{ "Rendu", "Rendering" },
	{ "Mesures", "Measurements" },
	{ "Moteur", "Engine" },
	{ "Mode d’affichage", "Display mode" },
	{ "Fenêtré garde la fenêtre du jeu avec sa bordure. Plein écran sans bordure occupe tout l’écran et garde Alt+Tab rapide. Agit tout de suite.", "Windowed keeps the game window with its border. Borderless fullscreen fills the whole screen and keeps Alt+Tab fast. Applies immediately." },
	{ "Limite d’images", "Frame rate limit" },
	{ "Flou de mouvement", "Motion blur" },
	{ "Tessellation", "Tessellation" },
	{ "Coût élevé au Nexus. Désactivé : relief des sols et murs plus plat. Prend effet au prochain lancement.", "High cost in the Nexus. Off: flatter floor and wall relief. Takes effect on next launch." },
	{ "Ombres des lumières", "Light shadows" },
	{ "Ombres projetées par les lampes et les flammes. Prend effet au prochain lancement.", "Shadows cast by lamps and flames. Takes effect on next launch." },
	{ "Ombres de contact", "Contact shadows" },
	{ "Petites ombres de contact sous les objets. Prend effet au prochain lancement.", "Small contact shadows under objects. Takes effect on next launch." },
	{ "Ombrage ambiant", "Ambient shadowing" },
	{ "Assombrissement doux des coins et des recoins. Prend effet au prochain lancement.", "Soft darkening of corners and recesses. Takes effect on next launch." },
	{ "Flou ajouté par le jeu pendant les mouvements de caméra. Désactivé par défaut : sur PC il est bien plus fort que sur PS5. Prend effet au prochain lancement.", "Blur added by the game during camera movement. Off by default: on PC it is much stronger than on PS5. Takes effect on next launch." },
	{ "Nombre maximum d’images par seconde. Utile pour une image plus régulière (30 ou 60) ou pour laisser le jeu monter au-delà de 60. Agit tout de suite et reste mémorisé.", "Maximum frames per second. Useful for steadier pacing (30 or 60) or to let the game go above 60. Applies immediately and is remembered." },
	{ "Synchronisation verticale", "Vertical sync" },
	{ "Sans déchirure : pas de coupure dans l’image, faible latence (réglage conseillé). V-Sync : calé sur l’écran. Désactivé : latence minimale, déchirures possibles. Prend effet au prochain lancement.", "No tearing: no split in the image, low latency (recommended). V-Sync: locked to the display. Off: lowest latency, tearing possible. Takes effect on next launch." },
	{ "Fps seuls", "FPS only" },
	{ "Indisponible (TAA)", "Unavailable (TAA)" },
	{ "Indisponible", "Unavailable" },
	{ "Préréglage", "Preset" },
	{ "Bas", "Low" },
	{ "Moyen", "Medium" },
	{ "Élevé", "High" },
	{ "Personnalisé", "Custom" },
	{ "Règle d’un coup les réglages du moteur : relief, éclairage indirect et ombres. Élevé = jeu d’origine (mode Performance PS5), Ultra = qualité PS5 Pro, Moyen et Bas allègent les ombres pour les PC plus modestes. Aucune limite d’images imposée ; upscaling et résolution restent à votre choix. Chaque réglage reste modifiable ensuite (préréglage Personnalisé). Prend effet au prochain lancement.",
	  "Sets the engine settings in one go: relief, indirect lighting and shadows. High = original game (PS5 Performance mode), Ultra = PS5 Pro quality, Medium and Low lighten shadows for more modest PCs. No frame limit is imposed; upscaling and resolution stay your choice. Each setting stays adjustable afterwards (Custom preset). Takes effect on next launch." },
	{ "Relief (tessellation)", "Relief (tessellation)" },
	{ "Détail du relief des sols et des murs. PS5 = mode Performance, PS5 Pro, Cinématique = qualité des autres modes du jeu. Off : surfaces plus plates. Prend effet au prochain lancement.", "Floor and wall relief detail. PS5 = Performance mode, PS5 Pro and Cinematic = quality of the other game modes. Off: flatter surfaces. Takes effect on next launch." },
	{ "Éclairage indirect", "Indirect lighting" },
	{ "Résolution des reflets de l’éclairage (IBL). Demi = mode Performance PS5, Complet = PS5 Pro et Cinématique. Prend effet au prochain lancement.", "Resolution of lighting reflections (IBL). Half = PS5 Performance mode, Full = PS5 Pro and Cinematic. Takes effect on next launch." },
	{ "Demi", "Half" },
	{ "Cinématique", "Cinematic" },
	{ "Indisponible : voir la raison ci-dessus.", "Unavailable: see the reason above." },
	{ "Le profil Performance utilise le TAA. La sélection DLSS / FSR nécessite le profil de reconstruction et les deux moteurs prêts.", "Performance uses TAA. Switching requires the reconstruction preset and both engines ready." },
	{ "Reconstruction demandée pour cette partie.", "Reconstruction requested for this session." },
	{ "Résolution de sortie", "Output resolution" },
	{ "Taille de l’image de sortie du jeu (après sa reconstruction), avant mise à l’échelle vers la fenêtre. 4K : la plus nette. 1440p : allège les dernières passes. Au prochain renouvellement complet des images, sinon au redémarrage.", "Size of the game's output image (after its reconstruction), before scaling to the window. 4K: sharpest. 1440p lightens the final passes. Applies when all output buffers are replaced, otherwise on restart." },
	{ "Compteur fps", "FPS counter" },
	{ "Le compteur d’images par seconde affiché en jeu. Complet ajoute le pire 1 % et le détail du temps d’image. Agit tout de suite.", "The frames-per-second counter shown in game. Full adds the worst 1 % and the frame time breakdown. Applies immediately." },
	{ "Position du compteur", "Counter position" },
	{ "Coin de l’écran où se place le compteur. Agit tout de suite et reste mémorisé.", "Screen corner where the counter sits. Applies immediately and is remembered." },
	{ "Images par seconde", "Frames per second" },
	{ "Rythme réel des images montrées, mesuré sur les 40 dernières images.", "Actual rate of displayed frames, measured over the last 40 frames." },
	{ "Temps d’image", "Frame time" },
	{ "Temps de la dernière image montrée.", "Time of the last displayed frame." },
	{ "1 % le plus lent", "Slowest 1 %" },
	{ "Temps de l’image la plus lente du dernier pourcent : c’est ce qui se sent comme une saccade.", "Time of the slowest frame in the last percent: this is what feels like stutter." },
	{ "Taille de la fenêtre", "Window size" },
	{ "Taille de la surface où le jeu est affiché, en pixels.", "Size of the surface where the game is shown, in pixels." },
	{ "Journal de performances", "Performance log" },
	{ "Écrit les mesures du moteur, phase par phase, dans le journal du jeu. Coûte un peu de temps processeur : à laisser sur Off pour jouer.", "Writes engine measurements, phase by phase, to the game log. Costs a little CPU time: leave Off to play." },
	{ "Attente active des cœurs", "Core spin-wait" },
	{ "Durée pendant laquelle un cœur inactif attend activement avant de s’endormir. Plus long = réveil plus rapide, un peu plus de charge processeur.", "How long an idle core actively waits before sleeping. Longer = faster wake-up, slightly more CPU load." },
	{ "Caché", "Hidden" },
	{ "Fps + temps d’image", "Fps + frame time" },
	{ "Graphique", "Graph" },
	{ "Complet", "Full" },
	{ "En haut à gauche", "Top left" },
	{ "En haut à droite", "Top right" },
	{ "En bas à gauche", "Bottom left" },
	{ "En bas à droite", "Bottom right" },
	{ "Illimitée", "Unlimited" },
	{ "Sans déchirure (Mailbox)", "No tearing (Mailbox)" },
	{ "Désactivé (Immediate)", "Off (Immediate)" },
	{ "Plein écran sans bordure", "Borderless fullscreen" },
	{ "Fenêtré", "Windowed" },
	{ "Choisir", "Select" },
	{ "Changer", "Change" },
	{ "Onglets", "Tabs" },
	{ "Fermer", "Close" },
	{ "Session", "Session" },
	{ "Redémarrer le jeu", "Restart game" },
	{ "Ferme et relance le jeu immédiatement avec tes nouveaux réglages (utile après un changement de qualité des textures). Appuie 2 fois pour confirmer.", "Closes and immediately relaunches the game with your updated settings (useful after changing texture quality). Press twice to confirm." },
	{ "Fermer le jeu", "Quit game" },
	{ "Ferme Demon’s Souls proprement et revient au lanceur Archstone. Appuie 2 fois pour confirmer.", "Cleanly closes Demon’s Souls and returns to the Archstone launcher. Press twice to confirm." },
	{ "Redémarrer", "Restart" },
	{ "Quitter", "Quit" },
	{ "Confirmer ?", "Confirm?" },
	{ "Échap", "Esc" },
	};
	static const auto index = [] {
		std::unordered_map<std::string_view, const char*> result;
		result.reserve(std::size(kTr));
		for (const auto& e : kTr) result.emplace(e.fr, e.en);
		return result;
	}();
	if (const auto it = index.find(s); it != index.end()) return it->second;
	return s;
}
static const char* const kV2Fps[]   = { "Caché", "Fps seuls", "Fps + temps d’image", "Graphique", "Complet" };
[[maybe_unused]] static const char* const kV2Gen[]   = { "Désactivé", "FSR 3 x2", "DLSS x2", "DLSS x3", "DLSS x4", "DLSS x5", "DLSS x6" };
static const char* const kV2Coin[]  = { "En haut à gauche", "En haut à droite", "En bas à gauche", "En bas à droite" };
static const char* const kV2OffOn[] = { "Off", "On" };
static const char* const kV2Tabs[]  = { "Graphismes", "Audio", "Jeu", "Commandes", "Debug" };
static const int kV2TabCount = 5;

// [menu-b9] (Claude 14/12) reglages PC PROUVES par le code du moteur (liaison\RAPPORT-ARCHSTONE.md + lecture) :
//  - limite d'images : FramePacer du fil de flip (VideoOutDriver.cpp paceFlip), agit A CHAUD ;
//  - V-Sync : KYTY_PRESENT_MODE (Config.cpp ReadEnum, Fifo/Mailbox/Immediate), lu au lancement ;
//  - resolution interne : levier 36 native-res (NativeRes.cpp, 2560x1440|1920x1080|0), lu au lancement.
// Les choix « au prochain lancement » sont ecrits dans le dossier des leviers (APS5_LEVER_DIR), la ou le
// lanceur les relit deja (fps-limit.txt, present-mode.txt, native-res.txt).
// [vblank-2112] 21/12 : 144/165/240 (demande de Fate), 120 retire ; ordre 0..2 inchange (prereglages).
static const char* const kV2Limite[] = { "Illimitée", "30 fps", "60 fps", "144 fps", "165 fps", "240 fps" };
static const int         kV2LimiteFps[] = { 0, 30, 60, 144, 165, 240 };
constexpr int kV2LimiteCount = 6;
static const char* const kV2VSync[]  = { "Sans déchirure (Mailbox)", "V-Sync (Fifo)", "Désactivé (Immediate)" };
static const char* const kV2VSyncId[] = { "Mailbox", "Fifo", "Immediate" };
// [sortie] (Fate, 22/12 11h50) taille de l'image finale : « sortie.txt », lue au lancement. Automatique suit l'ecran.
static const char* const kV2Res[]    = { "Automatique", "480p (854 × 480)", "540p (960 × 540)", "720p (1280 × 720)", "768p (1366 × 768)", "900p (1600 × 900)", "1080p (1920 × 1080)", "1440p (2560 × 1440)", "1800p (3200 × 1800)", "4K (3840 × 2160)" };
static const char* const kV2ResId[]  = { "auto", "480", "540", "720", "768", "900", "1080", "1440", "1800", "2160" };
static constexpr int kV2ResCount = 10;
// [ecran] (Fate, 22/12 22h02) plus grande hauteur 16:9 qui tient dans l'ecran ou se trouve le jeu ; memes regles que Sortie.ps1
static int hauteurEcranMax() {
	MONITORINFOEXW ecran {};
	ecran.cbSize = sizeof(ecran);
	DEVMODEW mode {};
	mode.dmSize = sizeof(mode);
	const auto moniteur = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
	if (!GetMonitorInfoW(moniteur, &ecran) || !EnumDisplaySettingsW(ecran.szDevice, ENUM_CURRENT_SETTINGS, &mode) || mode.dmPelsHeight == 0) { return 2160; }
	return (std::min)(static_cast<int>(mode.dmPelsHeight), static_cast<int>(mode.dmPelsWidth) * 9 / 16 + 4);
}
static int g_v2_limite = 0;
static int g_v2_vsync  = 0;
static int g_v2_res    = 0;
// [rendu-3d] taille de la 3D (RenderSizeAtLoad.cpp) : render-height.txt, lu au chargement du jeu
// [reglages-2212] resolution libre : de 100 % a 35 % de la hauteur de sortie, par pas de 5 %, plus la taille exacte de chaque mode DLSS / FSR (retour de Fate, 22/12 11h28).
// [sortie] les tailles suivent l'image finale : 67 % donne 960p vers 1440p, 720p vers 1080p, 480p vers 720p.
static unsigned hauteurDuMode(int mode, bool fsr, unsigned s = ModesUpscaling::Sortie()) {
	if (mode <= 0 || mode >= ModesUpscaling::Nombre) return 0u;
	return !fsr && mode == ModesUpscaling::Equilibre ? (s * 58u + 50u) / 100u : ModesUpscaling::HauteurFsr(mode, s);
}
static constexpr int kV2RenduCount = 18;
static const char* kV2Rendu[kV2RenduCount];
static const char* kV2RenduId[kV2RenduCount];
static void taillesDuMenu() {   // [sortie-direct] refaites quand l'image finale change en jeu
	static char noms[kV2RenduCount][24], ids[kV2RenduCount][8];
	static constexpr unsigned parts[kV2RenduCount] = {33, 35, 40, 45, 50, 55, 58, 60, 65, 67, 70, 75, 77, 80, 85, 90, 95, 100};
	const unsigned s = ModesUpscaling::Sortie();
	for (int i = 0; i < kV2RenduCount; i++) {
		const unsigned p = parts[i];
		const int      m = p == 100 ? ModesUpscaling::Natif : p == 77 ? ModesUpscaling::UltraQualite : p == 67 ? ModesUpscaling::Qualite : p == 58 ? ModesUpscaling::Equilibre
		                   : p == 50 ? ModesUpscaling::Performance : p == 33 ? ModesUpscaling::UltraPerformance : 0;
		const unsigned h = m != 0 ? hauteurDuMode(m, false) : (s * p + 400u) / 800u * 8u;
		std::snprintf(noms[i], sizeof(noms[i]), "%u %% (%up)", p, h);
		std::snprintf(ids[i], sizeof(ids[i]), "%u", h);
		kV2Rendu[i] = noms[i];
		kV2RenduId[i] = ids[i];
	}
}
static const bool g_v2_rendu_pret = (taillesDuMenu(), true);
static int g_v2_rendu = [] {
	// Same priority as RenderSizeAtLoad: launcher override, then saved height.
	const char* override_height = std::getenv("KYTY_RENDER_HEIGHT");
	const char* dir = std::getenv("APS5_LEVER_DIR");
	int height = int(ModesUpscaling::Sortie());
	if (override_height && *override_height) {
		height = std::atoi(override_height);
	} else if (dir && *dir) {
		if (FILE* f = std::fopen((std::string(dir) + "\\render-height.txt").c_str(), "r"); f != nullptr) {
			if (std::fscanf(f, "%d", &height) != 1) { height = int(ModesUpscaling::Sortie()); }
			std::fclose(f);
		}
	}
	int proche = 0;
	for (int i = 1; i < kV2RenduCount; i++) { if (std::abs(std::atoi(kV2RenduId[i]) - height) < std::abs(std::atoi(kV2RenduId[proche]) - height)) { proche = i; } }
	return proche;
}();

static void menuV2PcInit() {
	static bool done = false;
	if (done) { return; }
	done = true;
	if (const char* v = std::getenv("ANYPS5_FPS_LIMIT"); v != nullptr) {
		const int fps = std::atoi(v);
		for (int i = 0; i < kV2LimiteCount; i++) { if (kV2LimiteFps[i] == fps) { g_v2_limite = i; } }
	}
	if (const char* v = std::getenv("KYTY_PRESENT_MODE"); v != nullptr) {
		for (int i = 0; i < 3; i++) { if (_stricmp(v, kV2VSyncId[i]) == 0) { g_v2_vsync = i; } }
	} else {
		g_v2_vsync = 0;   // defaut du lanceur : Mailbox
	}
	if (const char* dir = std::getenv("APS5_LEVER_DIR"); dir != nullptr) {
		if (FILE* f = std::fopen((std::string(dir) + "\\sortie.txt").c_str(), "r"); f != nullptr) {
			char v[8] {};
			if (std::fscanf(f, "%7s", v) == 1) { for (int i = 0; i < kV2ResCount; i++) { if (_stricmp(v, kV2ResId[i]) == 0) { g_v2_res = i; } } }
			std::fclose(f);
		}
	}
	std::fprintf(stderr, "[menu-b9] lu au lancement : limite=%s vsync=%s res=%s\n", kV2Limite[g_v2_limite],
	             kV2VSyncId[g_v2_vsync], kV2ResId[g_v2_res]);
	std::fflush(stderr);
}

static bool menuV2LeverWrite(const char* file, const char* value) {
	const char* dir = std::getenv("APS5_LEVER_DIR");
	char path[MAX_PATH] = {};
	std::snprintf(path, sizeof(path), "%s\\%s", dir != nullptr && dir[0] != '\0' ? dir : LeverDirDefault, file);
	const std::string temp = std::string(path) + ".new";
	std::FILE* f = std::fopen(temp.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fprintf(f, "%s\r\n", value) >= 0;
	if (std::fclose(f) != 0 || !ok) return false;
	return MoveFileExA(temp.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

// [options-jeu] (Claude, nuit du 21/12) options du moteur du jeu lues au lancement par libkernel (Open.cpp,
// GameOptionsConfig) dans options-jeu.txt du dossier des leviers : une ligne nom=valeur par option.
static int g_v2_flou = [] {
	const char* dir = std::getenv("APS5_LEVER_DIR");
	char path[MAX_PATH] = {};
	std::snprintf(path, sizeof(path), "%s\\options-jeu.txt", dir != nullptr && dir[0] != '\0' ? dir : LeverDirDefault);
	int v = 0;   // defaut : flou coupe (Fate 21/12 00h33)
	if (FILE* f = std::fopen(path, "r"); f != nullptr) {
		char line[256];
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			if (std::strncmp(line, "r_motionBlurEnable=", 19) == 0) { v = (_strnicmp(line + 19, "true", 4) == 0 || line[19] == '1') ? 1 : 0; }
		}
		std::fclose(f);
	}
	return v;
}();
// Lit une option booleenne de options-jeu.txt (defaut si absente).
static int gameOptionBool(const char* name, int def) {
	const char* dir = std::getenv("APS5_LEVER_DIR");
	char path[MAX_PATH] = {};
	std::snprintf(path, sizeof(path), "%s\\options-jeu.txt", dir != nullptr && dir[0] != '\0' ? dir : LeverDirDefault);
	int v = def;
	const std::string prefix = std::string(name) + "=";
	if (FILE* f = std::fopen(path, "r"); f != nullptr) {
		char line[256];
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			if (std::strncmp(line, prefix.c_str(), prefix.size()) == 0) {
				const char* x = line + prefix.size();
				v = (_strnicmp(x, "true", 4) == 0 || x[0] == '1') ? 1 : 0;
			}
		}
		std::fclose(f);
	}
	return v;
}
// [qualite-2112] reglages du moteur (prochain lancement) : E2 du 21/12, +5 fps en moyenne au Nexus pour les 4 coupes.
static int g_q_tess    = gameOptionBool("r_tessellationEnable", 1);
// [preset-2112] (Claude 21/12) niveaux tires des 3 renderconfig du jeu : 0 Off, 1 PS5 (perf : densite 8, fondu 12,
// arete 0,04), 2 PS5 Pro (trinity : 13 / 13 / 0,04), 3 Cinematique (high : 18 / 15 / 0,02). Remplace la ligne On/Off.
static std::string gameOptionText(const char* name) {
	const char* dir = std::getenv("APS5_LEVER_DIR");
	char path[MAX_PATH] = {};
	std::snprintf(path, sizeof(path), "%s\\options-jeu.txt", dir != nullptr && dir[0] != '\0' ? dir : LeverDirDefault);
	std::string v;
	const std::string prefix = std::string(name) + "=";
	if (FILE* f = std::fopen(path, "r"); f != nullptr) {
		char line[256];
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			if (std::strncmp(line, prefix.c_str(), prefix.size()) == 0) {
				v = line + prefix.size();
				while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) { v.pop_back(); }
			}
		}
		std::fclose(f);
	}
	return v;
}
static int g_q_relief = [] {
	if (!g_q_tess) { return 0; }
	const std::string d = gameOptionText("r_tessellationDensity");
	if (d.empty()) { return 1; }   // absent : valeur du profil lance (PS5 en TAA)
	const double v = std::atof(d.c_str());
	return v >= 17.0 ? 3 : (v >= 12.0 ? 2 : 1);
}();
static int g_q_ibl = [] { return _stricmp(gameOptionText("r_iblResolution").c_str(), "Full") == 0 ? 1 : 0; }();
// [ombres-moyen] 0 coupees, 1 Moyen (une lampe fixe est redessinee une image sur deux, OmbresLampes.inc), 2 Complet. Moyen est garde dans ombres-lampes.txt.
static int g_q_spot = 2;   // [sans-moyen] (Fate, 22/12 22h44 : noir qui vibre pres d'une lumiere) « Moyen » retire apres trois corrections : toujours Complet
static int g_q_contact = gameOptionBool("r_contactShadowsEnabled", 1);
static int g_q_ambient = gameOptionBool("r_enableAmbientShadowing", 1);
// [soleil] (Fate, 23/12 01h18) Ombres du soleil : 0 Moyen (80 m, herbe et feuillage sans ombre), 1 Complet (valeurs du jeu : 250 m, 2 cascades).
// Mesure au chateau de Boletaria (rapide2-2312/partie1) : environ +2 fps chacun. Aucune image sautee : rien ne peut clignoter comme « Moyen » des lampes.
static int g_q_soleil = [] {
	const std::string d = gameOptionText("sunShadowMaxDistance");
	return d.empty() || std::atof(d.c_str()) >= 200.0 ? 1 : 0;
}();
struct QualityOption { const int* value; const char* key; };
static const QualityOption kQualityOptions[] = {
	{ &g_q_tess, "r_tessellationEnable" },
	{ &g_q_contact, "r_contactShadowsEnabled" }, { &g_q_ambient, "r_enableAmbientShadowing" },
};
static bool gameOptionWrite(const char* name, const char* value);
static bool qualityApply(const int* value) {
	for (const auto& q : kQualityOptions) {
		if (q.value != value) { continue; }
		const bool ok = gameOptionWrite(q.key, *value ? "true" : "false");
		std::fprintf(stderr, "[qualite] %s=%s (en jeu et au prochain lancement) : options-jeu.txt %s\n", q.key, *value ? "true" : "false", ok ? "ecrit" : "NON ecrit");
		return true;
	}
	if (value == &g_q_spot) {   // [ombres-moyen]
		using Regler = void (*)(int);
		const auto mod = GetModuleHandleW(L"libSceAgcDriver.prx");
		if (const auto regler = mod ? reinterpret_cast<Regler>(GetProcAddress(mod, "Aps5OmbresLampes_nid_no_patch")) : nullptr) { regler(g_q_spot == 1 ? 102 : 1); }
		const bool ok = gameOptionWrite("r_enableSpotShadows", g_q_spot ? "true" : "false");
		const bool garde = g_q_spot == 0 || menuV2LeverWrite("ombres-lampes.txt", g_q_spot == 1 ? "1" : "2");
		std::fprintf(stderr, "[qualite] ombres des lampes %s : %s\n", g_q_spot == 0 ? "coupees" : g_q_spot == 1 ? "Moyen" : "Complet", ok && garde ? "ecrit" : "NON ecrit");
		return true;
	}
	if (value == &g_q_relief) {   // [preset-2112] memes valeurs que les renderconfig du jeu
		static const char* const kDensity[] = { "8.0", "8.0", "13.0", "18.0" };
		static const char* const kFade[]    = { "12.0", "12.0", "13", "15.0" };
		static const char* const kEdge[]    = { "0.04", "0.04", "0.04", "0.02" };
		const int r = std::clamp(g_q_relief, 0, 3);
		g_q_tess = r > 0 ? 1 : 0;
		bool ok = gameOptionWrite("r_tessellationEnable", r > 0 ? "true" : "false");
		ok = gameOptionWrite("r_tessellationDensity", kDensity[r]) && ok;
		ok = gameOptionWrite("r_tessellationFadeOutStart", kFade[r]) && ok;
		ok = gameOptionWrite("r_tessellationSmallestEdgeLength", kEdge[r]) && ok;
		std::fprintf(stderr, "[qualite] relief niveau %d (densite %s) (en jeu et au prochain lancement) : options-jeu.txt %s\n", r, kDensity[r], ok ? "ecrit" : "NON ecrit");
		return true;
	}
	if (value == &g_q_soleil) {   // [soleil]
		bool ok = gameOptionWrite("sunShadowMaxDistance", g_q_soleil ? "250.0" : "80.0");
		ok = gameOptionWrite("r_virtualGeometryNumShadowCascades", g_q_soleil ? "2" : "0") && ok;
		std::fprintf(stderr, "[qualite] ombres du soleil %s : options-jeu.txt %s\n", g_q_soleil ? "Complet" : "Moyen", ok ? "ecrit" : "NON ecrit");
		return true;
	}
	if (value == &g_q_ibl) {
		const bool ok = gameOptionWrite("r_iblResolution", g_q_ibl ? "Full" : "HalfResX");
		std::fprintf(stderr, "[qualite] r_iblResolution=%s (en jeu et au prochain lancement) : options-jeu.txt %s\n", g_q_ibl ? "Full" : "HalfResX", ok ? "ecrit" : "NON ecrit");
		return true;
	}
	return false;
}
// [direct-2212] (Claude, nuit du 22/12) Les reglages du moteur du jeu changent sans redemarrer : chacun est un objet du programme
// (nom a +0x20, longueur a +0x28, pointeur vers la variable a +0x60, preuve en jeu : partie cvar3c). Le nom est verifie avant
// d'ecrire : avec un autre executable rien n'est touche et le fichier options-jeu.txt sert au prochain lancement.
static bool gameVarLive(const char* name, const char* value) {
	struct Var { const char* name; std::uint32_t object; bool real; bool entier = false; };
	static constexpr Var kVars[] = {
		{ "r_tessellationEnable", 0x2f3ad28, false }, { "r_tessellationDensity", 0x2f3bb88, true },
		{ "r_tessellationFadeOutStart", 0x2f3be88, true }, { "r_tessellationSmallestEdgeLength", 0x2f3bd88, true },
		{ "r_enableSpotShadows", 0x2f2a190, false }, { "r_contactShadowsEnabled", 0x2f2c300, false },
		{ "r_enableAmbientShadowing", 0x2f2a470, false }, { "r_motionBlurEnable", 0x2f1cfe8, false },
		{ "sunShadowMaxDistance", 0x2f2d380, true }, { "r_virtualGeometryNumShadowCascades", 0x2f3dfb8, false, true },   // [soleil]
	};
	const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
	const auto* pe  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const std::uintptr_t end = base + pe->OptionalHeader.SizeOfImage;
	const auto inside = [&](std::uintptr_t p, std::size_t n) { return p >= base && p + n <= end; };
	for (const Var& v : kVars) {
		if (std::strcmp(v.name, name) != 0) { continue; }
		const std::uintptr_t object = base + v.object;
		if (!inside(object, 0x80)) { return false; }
		const auto text   = *reinterpret_cast<const std::uintptr_t*>(object + 0x20);
		const auto length = *reinterpret_cast<const std::uint64_t*>(object + 0x28);
		const auto target = *reinterpret_cast<const std::uintptr_t*>(object + 0x60);
		const std::size_t size = std::strlen(name);
		if (length != size || !inside(text, size) || std::memcmp(reinterpret_cast<const void*>(text), name, size) != 0 || !inside(target, 4)) { return false; }
		if (v.real) { *reinterpret_cast<volatile float*>(target) = static_cast<float>(std::atof(value)); }
		else if (v.entier) { *reinterpret_cast<volatile std::int32_t*>(target) = std::atoi(value); }
		else { *reinterpret_cast<volatile std::uint8_t*>(target) = std::strcmp(value, "true") == 0 ? 1 : 0; }
		std::fprintf(stderr, "[direct] %s = %s, en jeu\n", name, value);
		return true;
	}
	return false;
}
static bool gameOptionWrite(const char* name, const char* value) {
	(void)gameVarLive(name, value);
	const char* dir = std::getenv("APS5_LEVER_DIR");
	char path[MAX_PATH] = {};
	std::snprintf(path, sizeof(path), "%s\\options-jeu.txt", dir != nullptr && dir[0] != '\0' ? dir : LeverDirDefault);
	std::string out;
	const std::string prefix = std::string(name) + "=";
	if (FILE* f = std::fopen(path, "r"); f != nullptr) {
		char line[512];
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			if (std::strncmp(line, prefix.c_str(), prefix.size()) == 0) { continue; }
			out += line;
			if (!out.empty() && out.back() != '\n') { out += "\n"; }
		}
		std::fclose(f);
	}
	out += prefix + value + "\n";
	const std::string temp = std::string(path) + ".new";
	std::FILE* f = std::fopen(temp.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
	if (std::fclose(f) != 0 || !ok) return false;
	return MoveFileExA(temp.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

static void saveMenuNumber(const char* name, int value) {
	const auto text = std::to_string(value);
	if (!menuV2LeverWrite(name, text.c_str()))
		std::fprintf(stderr, "[menu] Could not save %s\n", name);
}
static int g_sl_mode = 0;
// [modes] indices de ModesUpscaling.hpp ; l'ordre affiche est ModesUpscaling::kOrdre, pas celui-ci.
static const char* const kSlMode[]  = {"Personnalisé", "DLAA", "Qualité", "Équilibré", "Performance", "Ultra performance", "Ultra qualité"};
static const char* const kFsrMode[] = {"Personnalisé", "FSR AA natif", "Qualité", "Équilibré", "Performance", "Ultra performance", "Ultra qualité"};
// [reglages-2212] (demande de Fate, 10h51) DLSS et FSR ont chacun leur ligne et leurs modes ; Personnalise vient de « Résolution 3D ».
static int modeSuivant(int mode, int pas, bool fsr) {
	int v = mode;
	for (int k = 0; k < ModesUpscaling::Nombre; k++) {
		v = ModesUpscaling::Suivant(v, pas < 0 ? -1 : 1);
		if (!(fsr && v == ModesUpscaling::UltraQualite)) return v;   // [unique] Personnalise se choisit ici et ouvre la ligne « Resolution 3D »
		//    // Ultra qualite n'existe pas chez AMD
	}
	return mode;
}
static_assert(std::size(kSlMode) == ModesUpscaling::Nombre && std::size(kFsrMode) == ModesUpscaling::Nombre);
static int g_fsr_mode = 0;
// [noms-2212] « 67 % » et « Qualité » sont la meme chose : le menu montre toujours les deux (tailles : hauteurDuMode, plus haut).
static int modeDeHauteur(unsigned hauteur, bool fsr) {
	for (int m = 1; m < ModesUpscaling::Nombre; m++) {
		if (fsr && m == ModesUpscaling::UltraQualite) continue;
		const int ecart = int(hauteurDuMode(m, fsr)) - int(hauteur);
		const int marge = std::max(3, int(ModesUpscaling::Sortie()) / 120);
		if (ecart >= -marge && ecart <= marge) return m;
	}
	return 0;
}
static int renduDeHauteur(unsigned hauteur) {
	int proche = 0;
	for (int i = 1; i < kV2RenduCount; i++) { if (std::abs(std::atoi(kV2RenduId[i]) - int(hauteur)) < std::abs(std::atoi(kV2RenduId[proche]) - int(hauteur))) proche = i; }
	return proche;
}
// [unique] (Fate, 22/12 12h28) « Mode » et « Resolution 3D » disaient la meme chose : la taille libre n'apparait qu'en Personnalise, sans les tailles des modes.
static bool tailleLibre(int i, bool fsr) { return modeDeHauteur(unsigned(std::atoi(kV2RenduId[i])), fsr) == 0 && modeDeHauteur(unsigned(std::atoi(kV2RenduId[i])), !fsr) == 0; }
static int libreProche(unsigned hauteur, bool fsr) {
	int proche = -1;
	for (int i = 0; i < kV2RenduCount; i++) {
		if (tailleLibre(i, fsr) && (proche < 0 || std::abs(std::atoi(kV2RenduId[i]) - int(hauteur)) < std::abs(std::atoi(kV2RenduId[proche]) - int(hauteur)))) proche = i;
	}
	return proche < 0 ? 0 : proche;
}
static int g_dlss_preset = 0;
static const char* const kDlssPreset[] = {"Recommandé", "K", "L", "M"};
static_assert(std::size(kDlssPreset) == ModesUpscaling::NombreModeles);
static int savedMenuNumber(const char* name, int count) {   // reglage garde d'une partie a l'autre
	const char* dir = std::getenv("APS5_LEVER_DIR");
	int value = 0;
	if (dir && *dir) {
		if (FILE* f = std::fopen((std::string(dir) + "\\" + name).c_str(), "r"); f != nullptr) {
			if (std::fscanf(f, "%d", &value) != 1) value = 0;
			std::fclose(f);
		}
	}
	return value >= 0 && value < count ? value : 0;
}
// Pose une seule fois, avant la premiere image, sauf si le lanceur a deja choisi.
[[maybe_unused]] static const bool g_modes_relus = [] {
	if (FsrLive::Read("APS5_FSR_MODE", -1) < 0) FsrLive::Write("APS5_FSR_MODE", savedMenuNumber("fsr-mode.txt", ModesUpscaling::Nombre));
	if (FsrLive::Read("APS5_DLSS_PRESET", -1) < 0) FsrLive::Write("APS5_DLSS_PRESET", savedMenuNumber("dlss-preset.txt", ModesUpscaling::NombreModeles));
	return true;
}();
using ApplyLiveSize = int (*)(uint32_t);
static ApplyLiveSize liveSizeFunction() {
	if (!FsrLive::Read("APS5_RES_READY", 0)) return nullptr;
	const auto mod = GetModuleHandleW(L"libSceAgcDriver.prx");
	return mod ? reinterpret_cast<ApplyLiveSize>(GetProcAddress(mod, "Aps5LiveBoundary_nid_no_patch")) : nullptr;
}
// [sortie-direct] (Fate, 22/12 22h06) image finale choisie dans F1, pas encore posee ; 0 = rien en attente.
static std::atomic<unsigned> sortieVoulue{0};
static unsigned sortieEnAttente() { const unsigned s = sortieVoulue.load(); return s != ModesUpscaling::Sortie() ? s : 0u; }
static unsigned sortieMaxDirecte() {   // pas FsrLive::Read : il refuse les nombres au-dessus de 100 (essai sortie1, 22h38)
	char v[16] {};
	const auto n = GetEnvironmentVariableA("ARCHSTONE_SORTIE_MAX", v, sizeof(v));
	return n == 0 || n >= sizeof(v) ? 0u : unsigned(std::strtoul(v, nullptr, 10));
}   // taille des images d'ecran creees au lancement
static unsigned sortieDuChoix(int i) {   // « Automatique » : la plus grande de la liste qui tient dans l'ecran
	if (i > 0 && i < kV2ResCount) return unsigned(std::atoi(kV2ResId[i]));
	unsigned h = 480;
	static std::atomic<ULONGLONG> lu{0};   // l'ecran est relu une fois par seconde, le menu passe ici a chaque image
	static std::atomic<unsigned>  ecran{0};
	if (const ULONGLONG t = GetTickCount64(); ecran.load() == 0 || t - lu.load() > 1000) { lu.store(t); ecran.store(unsigned(hauteurEcranMax())); }
	for (int k = 1; k < kV2ResCount; k++) if (unsigned(std::atoi(kV2ResId[k])) <= ecran) h = unsigned(std::atoi(kV2ResId[k]));
	return h;
}
static void demanderTaille(bool active) { SameMode::queue.select(SameMode::word(), active || sortieEnAttente() != 0); }
using ApplyLiveSortie = int (*)(uint32_t, uint32_t);
static ApplyLiveSortie liveSortieFunction() {
	const auto mod = liveSizeFunction() && sortieMaxDirecte() != 0 ? GetModuleHandleW(L"libSceAgcDriver.prx") : nullptr;
	return mod ? reinterpret_cast<ApplyLiveSortie>(GetProcAddress(mod, "Aps5LiveSortie_nid_no_patch")) : nullptr;
}
// A DLSS frame started before a manual selection may still publish its result.
static std::atomic<unsigned> manualLiveHeight{0};
// [taa] « Natif (TAA) » choisi en pleine partie : la 3D passe d'abord a la taille de sortie, puis le jeu reprend son TAA.
static bool taaLive() { return FsrLive::Read("APS5_TAA_LIVE", 0) == 1; }
static bool taaChosen() { return taaLive() && FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 2; }
static unsigned proOutputHeight() {
	return ModesUpscaling::Sortie();
}
static unsigned liveTableHeight();
static void taaPoll() {   // une fois par image presentee
	if (!taaLive()) return;
	static int active = 0;
	static unsigned ready = 0;
	const bool wanted = taaChosen() && liveTableHeight() == proOutputHeight();
	ready = wanted ? ready + 1 : 0;   // dix images : le moteur a le temps de liberer l'ancien DLSS / FSR
	const int next = ready >= 10 ? 1 : wanted ? active : 0;
	if (next == active) return;
	using Set = int (*)(int);
	const auto mod = GetModuleHandleW(L"libSceAgcDriver.prx");
	const auto set = mod ? reinterpret_cast<Set>(GetProcAddress(mod, "Aps5SeuilTaa_nid_no_patch")) : nullptr;
	if (!set || !set(next)) return;
	active = next;
	FsrLive::Write("APS5_TAA_ACTIVE", next);
	std::fprintf(stderr, "[taa] le jeu utilise %s\n", next ? "son TAA" : "la reconstruction DLSS / FSR");
}
// [menu-direct] F1 met le jeu en pause : sans images, aucun changement ne peut s'appliquer. Apres chaque choix
// graphique, le jeu tourne quelques secondes derriere le menu (apercu), puis se remet en pause.
static constexpr ULONGLONG kPreviewMs = 3500;
static std::atomic<ULONGLONG> menuPreviewUntil{0};
static bool menuPreviewRuns() {
	static const bool direct = [] { const char* v = std::getenv("ARCHSTONE_MENU_DIRECT"); return v == nullptr || v[0] != '0'; }();
	if (!direct) return false;
	static std::atomic<long long> vu{-1};
	const long long choix = (((((FsrLive::Read("APS5_UPSCALER_CHOICE", 0) * 16LL + FsrLive::Read("APS5_SL_MODE", 0)) * 16 +
	                           FsrLive::Read("APS5_FSR_MODE", 0)) * 16 + FsrLive::Read("APS5_DLSS_PRESET", 0)) * 4096) + manualLiveHeight.load()) * 4096 + sortieVoulue.load();
	const long long avant = vu.exchange(choix);
	const ULONGLONG t = GetTickCount64();
	if (avant != -1 && avant != choix) menuPreviewUntil.store(t + kPreviewMs);
	return t < menuPreviewUntil.load();
}
static bool pendingLiveSize(unsigned& height) {
	const unsigned sortie = sortieEnAttente();   // [sortie-direct] la 3D suit la nouvelle image finale
	if (taaChosen()) { height = sortie ? sortie : proOutputHeight(); return true; }
	const bool fsr = FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 1;   // [modes] FSR a ses propres modes
	const int selected = FsrLive::Read(fsr ? "APS5_FSR_MODE" : "APS5_SL_MODE", 0);
	if (sortie && selected) {
		height = (std::max)(hauteurDuMode(selected, fsr, sortie), unsigned(ModesUpscaling::kHauteurMin));
		return true;
	}
	if (!selected) {
		height = manualLiveHeight.load();
		return ModesUpscaling::HauteurPermise(height);
	}
	char pending[32]{};
	const auto len = GetEnvironmentVariableA(fsr ? "APS5_FSR_PENDING" : "APS5_SL_PENDING", pending, sizeof(pending));
	unsigned mode{};
	return len && len < sizeof(pending) && std::sscanf(pending, "%u/%u", &mode, &height) == 2 &&
	       mode < unsigned(ModesUpscaling::Nombre) && ModesUpscaling::HauteurPermise(height) &&
	       mode == unsigned(selected) && (fsr || !FsrLive::Read("APS5_UPSCALER_CHOICE", 0));
}
static unsigned liveTableHeight() {
	unsigned width{}, current{};
	char status[64]{};
	const auto n = GetEnvironmentVariableA("APS5_RENDER_STATUS", status, sizeof(status));
	if (!n || n >= sizeof(status) || std::sscanf(status, "%ux%u/", &width, &current) != 2) {
		char initial[16]{};
		const auto len = GetEnvironmentVariableA("APS5_RES_INITIAL", initial, sizeof(initial));
		if (!len || len >= sizeof(initial) || std::sscanf(initial,"%u",&current) != 1) return 0;
	}
	return current;
}
extern "C" void Aps5AfterMainPresent() {
	taaPoll();
	if (auto* slot = SameMode::word()) {
		static std::atomic<unsigned> sample{};
		if ((sample.fetch_add(1,std::memory_order_relaxed)%240)==0)
			std::fprintf(stderr,"[essai-mode] mode=%ld passages=%ld demande=%ld\n",slot[1],slot[2],slot[0]);
	}
	const unsigned ticket = SameMode::queue.waiting.load();
	if (!ticket || !liveSizeFunction()) return;
	if (g_menu_open.load()) {   // [menu-direct] F1 ouvert : applique des que le choix ne bouge plus depuis une demi-seconde
		static const bool direct = [] { const char* v = std::getenv("ARCHSTONE_MENU_DIRECT"); return v == nullptr || v[0] != '0'; }();
		static unsigned vu = 0;
		static ULONGLONG depuis = 0;
		const ULONGLONG maintenant = GetTickCount64();
		if (ticket != vu) { vu = ticket; depuis = maintenant; }
		if (!direct || maintenant - depuis < 500) return;
	}
	unsigned height{};
	if (!pendingLiveSize(height)) return;
	const auto current = liveTableHeight();
	const auto mode = SameMode::mode();
	if (current && SameMode::queue.arm(SameMode::word(),mode,height,current,ticket,sortieEnAttente() != 0))
		std::fprintf(stderr,"[rendu-3d] demande a mode constant %ld de %u vers %u, image finale %u\n",mode,current,height,sortieEnAttente() ? sortieEnAttente() : ModesUpscaling::Sortie());
}
extern "C" bool Aps5LiveSizeAccepted() {   // [vidage] negatif = demande prise par le moteur, il ferme l'ancienne sortie
	auto* slot = SameMode::word();
	return slot && InterlockedCompareExchange(slot, 0, 0) < 0;
}
extern "C" void Aps5ApplyPendingSize(bool drained) {
	if (!drained) {
		if (auto* slot = SameMode::word()) {
			const auto mode = SameMode::mode();
			if (SameMode::queue.cancel(slot,mode))
				std::fprintf(stderr,"[rendu-3d] renouvellement annule, presentation vide non confirmee\n");
		}
		return;
	}
	const auto apply = liveSizeFunction();
	if (!apply) return;
	unsigned height{};
	const bool pending = pendingLiveSize(height);
	if (auto* slot = SameMode::word()) {
		if (!SameMode::queue.consume(slot,SameMode::mode(),pending ? height : 0)) return;
		std::fprintf(stderr,"[rendu-3d] mode constant %ld confirme, presentation vide terminee pour %u\n",SameMode::mode(),height);
	}
	if (!pending) return;
	if (const unsigned sortie = sortieEnAttente(); sortie != 0) {   // [sortie-direct]
		const auto poser = liveSortieFunction();
		const int  ok    = poser ? poser(height, sortie) : 0;
		sortieVoulue.store(0);
		if (ok) {
			taillesDuMenu();
			SetEnvironmentVariableA("APS5_SL_PENDING", nullptr);   // calcules pour l'ancienne image finale
			SetEnvironmentVariableA("APS5_FSR_PENDING", nullptr);
			demanderTaille(true);   // si DLSS veut une taille un peu differente, elle suivra
		}
		std::fprintf(stderr, "[sortie-direct] demande %u avec 3D %u : %s\n", sortie, height, ok ? "posee" : "REFUSEE, prochain lancement");
		return;
	}
	char status[64]{};
	unsigned lastWidth{}, lastHeight{};
	const auto n = GetEnvironmentVariableA("APS5_RENDER_STATUS", status, sizeof(status));
	if (n && n < sizeof(status) && std::sscanf(status, "%ux%u/", &lastWidth, &lastHeight) == 2 &&
	    lastHeight == height) return;
	const int ok = apply(height);
	std::fprintf(stderr, "[rendu-3d] demande %u, table actualisee=%d, rendu a verifier\n", height, ok);
}
static void menuV2PcApply(const int* value) {
	if (value == &g_v2_limite) {
		::VideoOut::g_live_fps_limit.store(kV2LimiteFps[g_v2_limite], std::memory_order_relaxed);
		{   // [vblank-2112] le rafraichissement simule suit la limite pour ne plus brider a 60
			const int fps = kV2LimiteFps[g_v2_limite];
			// 21/12 01h20 : en mode images libres (APS5_UNPACED_FLIPS=1) l'horloge du jeu reste fixe (sinon le jeu accelere, constat Fate 01h13-01h18)
			if (!VideoOutVblank::ConfiguredUnpacedFlips()) ::VideoOut::g_live_vblank_hz.store(fps == 0 ? 360 : (fps < 60 ? 60 : fps), std::memory_order_relaxed);
		}
		char buf[16];
		std::snprintf(buf, sizeof(buf), "%d", kV2LimiteFps[g_v2_limite]);
		const bool ok = menuV2LeverWrite("fps-limit.txt", buf);
		std::fprintf(stderr, "[menu-b9] limite %s : a chaud + fps-limit.txt %s\n", buf, ok ? "ecrit" : "NON ecrit");
	} else if (qualityApply(value)) {
	} else if (value == &g_v2_flou) {
		const bool ok = gameOptionWrite("r_motionBlurEnable", g_v2_flou ? "true" : "false");
		std::fprintf(stderr, "[options-jeu] flou de mouvement %s (en jeu et au prochain lancement) : options-jeu.txt %s\n", g_v2_flou ? "active" : "coupe", ok ? "ecrit" : "NON ecrit");
	} else if (value == &g_v2_vsync) {
		const std::string mode = kV2VSyncId[g_v2_vsync];   // [direct-2212]
		SetEnvironmentVariableA("APS5_PRESENT_LIVE", _stricmp(mode.c_str(), "fifo") == 0 ? "1" : (_stricmp(mode.c_str(), "mailbox") == 0 ? "2" : "3"));
		const bool ok = menuV2LeverWrite("present-mode.txt", mode.c_str());
		std::fprintf(stderr, "[menu-b9] vsync %s au prochain lancement : present-mode.txt %s\n", kV2VSyncId[g_v2_vsync], ok ? "ecrit" : "NON ecrit");
	} else if (value == &g_v2_rendu) {
		if (liveSizeFunction() && FsrLive::Write("APS5_SL_MODE", 0)) {
			g_sl_mode = 0;
			saveMenuNumber("sl-mode.txt", 0);
			FsrLive::Write("APS5_FSR_MODE", 0);   // [modes] une resolution choisie a la main remplace aussi le mode FSR
			g_fsr_mode = 0;
			saveMenuNumber("fsr-mode.txt", 0);
			SetEnvironmentVariableA("APS5_FSR_PENDING", nullptr);
			manualLiveHeight.store(std::atoi(kV2RenduId[g_v2_rendu]));
			demanderTaille(true);
		}
		const bool ok = menuV2LeverWrite("render-height.txt", kV2RenduId[g_v2_rendu]);
		menuV2LeverWrite("render-base.txt", std::to_string(ModesUpscaling::Sortie()).c_str());   // [sortie] la part reste la meme si la sortie change
		
		if (ResolutionTrace::Enabled()) {
			std::fprintf(stderr, "[res-trace] t=%lld menu height=%s saved=%d\n",
			             ResolutionTrace::TimeMs(), kV2RenduId[g_v2_rendu], int(ok));
		}
		std::fprintf(stderr, "[rendu-3d] %s %s : render-height.txt %s\n", kV2RenduId[g_v2_rendu],
		             liveSizeFunction() ? "renouvellement demande" : "au prochain lancement", ok ? "ecrit" : "NON ecrit");
	} else if (value == &g_v2_res) {
		const bool ok = menuV2LeverWrite("sortie.txt", kV2ResId[g_v2_res]);
		const unsigned vise = sortieDuChoix(g_v2_res), avant = ModesUpscaling::Sortie(), rendu = liveTableHeight();
		const bool direct = liveSortieFunction() != nullptr && vise <= sortieMaxDirecte() && rendu != 0;
		if (direct) {   // [sortie-direct]
			sortieVoulue.store(vise);
			const bool fsr = FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 1;
			if (!taaChosen() && !FsrLive::Read(fsr ? "APS5_FSR_MODE" : "APS5_SL_MODE", 0)) {   // taille libre : la meme part de la nouvelle image
				static unsigned part = 0, partSortie = 0, partRendu = 0;
				if (partSortie != avant || partRendu != rendu) { partSortie = avant; partRendu = rendu; part = rendu * 1000u / avant; }
				const unsigned h = vise == avant ? rendu : std::clamp((vise * part + 4000u) / 8000u * 8u, unsigned(ModesUpscaling::kHauteurMin), vise);
				manualLiveHeight.store(h);
				menuV2LeverWrite("render-height.txt", std::to_string(h).c_str());
				menuV2LeverWrite("render-base.txt", std::to_string(vise).c_str());
			}
			demanderTaille(false);
		}
		std::fprintf(stderr, "[sortie] %s (%u) %s : sortie.txt %s\n", kV2ResId[g_v2_res], vise, direct ? "en direct" : "au prochain lancement", ok ? "ecrit" : "NON ecrit");
	} else {
		return;
	}
	std::fflush(stderr);
}

static int g_fsr_sharp = 30;
static int g_next_upscaler = 0;
// [preset-pc] Preregalage : Bas / Moyen / Eleve / Ultra / Personnalise. Il ne fait que rejouer, ligne par
// ligne, les reglages existants de cet onglet (voir menuV2PresetApply). Personnalise au lancement.
static int g_v2_preset = ArchSettings::read("ARCH_PRESET",4,4);
static bool g_v2_preset_busy = false;
static const char* const kV2Preset[] = { "Bas", "Moyen", "Élevé", "Ultra", "Personnalisé" };
static const char* const kNextUpscaler[] = {"Natif (TAA)", "AMD FSR 3.1", "NVIDIA DLSS"};
static int g_live_upscaler = 0;
static const char* const kLiveUpscaler[] = {"DLSS", "FSR"};
// [textures] Filtrage anisotrope (Claude 20/12, facon Longshot 4.2.0) : ARCH_ANISO 0 Jeu .. 4 16x, ecrit en variable de
// processus + ARCH_ANISO.txt (dossier des leviers). Lu par samplerCache.cpp une fois par image : agit en direct.
static const char* const kTEX_LOD[] = {"Auto", "Très nette", "Nette", "Nette", "Nette", "Douce", "Douce", "Douce", "Très douce", "Auto"};   // [finesse-2212] cinq crans ; les anciens numeros de fichier restent lisibles
static const char* const kTEX_QUALITY[] = {"Max (PS5)", "Haute (8 Go)", "Moyenne (6 Go)", "Basse (4 Go)"};
static const char* const kV2Aniso[] = {"Jeu", "2x", "4x", "8x", "16x"};
static const char* const kV2Relief[] = {"Off", "PS5", "PS5 Pro", "Cinématique"};   // [preset-2112]
static const char* const kV2Ibl[] = {"Demi", "Complet"};
static const char* const kV2Ombres[] = {"Off", "Moyen", "Complet"};   // [ombres-moyen]
static const char* const kV2Soleil[] = {"Moyen", "Complet"};   // [soleil]
static const V2Row kGraphicsRows[] = {
	{ "Préréglage", "Règle d’un coup le relief et les ombres. Élevé = jeu d’origine, Ultra = PS5 Pro. Chaque ligne reste modifiable. Agit tout de suite.",
	  V2Choix, &g_v2_preset, kV2Preset, 5, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Résolution et mise à l’échelle", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Résolution de sortie", "Taille de l’image finale. Automatique suit ton écran. Plus petit aide les petites cartes graphiques. Appliqué tout de suite.",
	  V2Choix, &g_v2_res, kV2Res, kV2ResCount, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Mode d’affichage", "Plein écran sans bordure ou fenêtre. Agit tout de suite. F11 fait la même chose.",
	  V2Action, nullptr, nullptr, 0, 1, 0, nullptr, 0, 0, 0, nullptr },
	{ "DLSS / FSR", "Le choix demande le profil de reconstruction.",
	  V2Mesure, nullptr, nullptr, 0, 6, 0, nullptr, 0, 0, 0, nullptr },
	{ "Mode DLSS", "Performance donne plus d’images par seconde. DLAA est le plus net. Le jeu à droite montre le résultat.",
	  V2Choix, &g_sl_mode, kSlMode, ModesUpscaling::Nombre, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Modèle DLSS", "Indisponible avec ce lancement.",
	  V2Mesure, nullptr, nullptr, 0, 8, 0, nullptr, 0, 0, 0, nullptr },
	{ "Résolution 3D", "Taille à laquelle le jeu calcule son image. Agit tout de suite.",
	  V2Choix, &g_v2_rendu, kV2Rendu, kV2RenduCount, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Netteté FSR", "Renforce les contours avec FSR. Agit tout de suite.",
	  V2Tune, &g_fsr_sharp, nullptr, 0, 0, -1, nullptr, 0, 5, 100, "%" },
	{ "Textures", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Finesse des textures", "Auto suit la résolution 3D. Très nette va jusqu’au maximum conseillé par NVIDIA et AMD.",
	  V2Tune, nullptr, kTEX_LOD, 10, 0, -2, "ARCH_TEX_LOD", 0, 1, 9, nullptr },
	{ "Qualité des textures", "Réduit vraiment la VRAM des textures (comme Resident Evil) : Moyenne économise ~3,8 Go, Basse ~4 Go. Prend effet au redémarrage.",
	  V2Tune, nullptr, kTEX_QUALITY, 4, 0, -2, "ARCH_TEX_QUALITY", 0, 1, 3, nullptr },
	{ "Filtrage anisotrope", "Garde les sols et les murs nets au loin. Agit tout de suite.",
	  V2Tune, nullptr, kV2Aniso, 5, 0, -2, "ARCH_ANISO", 0, 1, 4, nullptr },
	{ "Lumière et relief", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Relief (tessellation)", "Le relief des sols et des murs. PS5 est le réglage d’origine. Agit tout de suite.",
	  V2Choix, &g_q_relief, kV2Relief, 4, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Ombres des lumières", "Les ombres des lampes et des flammes. Moyen les calcule moins souvent et rend le jeu plus fluide. Agit tout de suite.",
	  V2Choix, &g_q_spot, kV2Ombres, 3, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Ombres du soleil", "Moyen garde les ombres proches et retire celles qui sont loin et celles de l’herbe. Plus fluide dehors. Agit tout de suite.",
	  V2Choix, &g_q_soleil, kV2Soleil, 2, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Ombres de contact", "Les petites ombres sous les objets. Agit tout de suite.",
	  V2Choix, &g_q_contact, kV2OffOn, 2, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Ombrage ambiant", "Assombrit doucement les coins. Agit tout de suite.",
	  V2Choix, &g_q_ambient, kV2OffOn, 2, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Flou de mouvement", "Le flou quand la caméra bouge. Agit tout de suite.",
	  V2Choix, &g_v2_flou, kV2OffOn, 2, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Fréquence", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Limite d’images", "Une limite rend le rythme plus régulier et fait moins chauffer le PC. Agit tout de suite.",
	  V2Choix, &g_v2_limite, kV2Limite, kV2LimiteCount, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Synchronisation verticale", "Sans déchirure est conseillé : image complète et faible latence. Agit tout de suite.",
	  V2Choix, &g_v2_vsync, kV2VSync, 3, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Génération d’images", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Technologie (F2)", "Ajoute des images calculées entre celles du jeu. Plus fluide, un peu moins réactif. F2 l’allume ou la coupe en jeu.",
	  V2Choix, &g_fg_type, kFgType, 3, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Multiplicateur", "Ajoute des images calculées entre celles du jeu. Plus fluide, un peu moins réactif. F2 l’allume ou la coupe en jeu.",
	  V2Choix, &g_fg_mult, kFgMult, 5, 0, 0, nullptr, 0, 0, 0, nullptr },
};
static const char* const kMenuKeys[]={"F1","F3","Inser"};
static const char* const kMenuSizes[]={"Petite","Moyenne","Grande"};
static int g_menuSize=1, g_compact=1, g_key=0, g_pages=1;
static V2Row pcLevel(const char* title,const char* desc,const char* key,int value=100,int min=0,int step=5,int max=100) {
	return {title,desc,V2Tune,nullptr,nullptr,0,value,-2,key,min,step,max,"%"};
}
static V2Row pcToggle(const char* title,const char* desc,const char* key,int value=1) {
	return {title,desc,V2Tune,nullptr,kV2OffOn,2,value,-2,key,0,1,1,nullptr};
}
static V2Row pcStatus(const char* label,const char* desc,int id=8) {
	return {label,desc,V2Mesure,nullptr,nullptr,0,id,0,nullptr,0,0,0,nullptr};
}
static V2Row pcSection(const char* title) {
	return {title,nullptr,V2Section,nullptr,nullptr,0,0,0,nullptr,0,0,0,nullptr};
}
static const V2Row g_v2_page1[] = {
	pcSection("Volume"),
	pcLevel("Volume général","Règle uniquement le son du jeu, indépendamment de Windows.","ARCH_MASTER"),
	pcLevel("Musique","Agit sur la sortie musicale dédiée. Sans effet si le jeu mélange la musique dans la sortie principale.","ARCH_MUSIC"),

	pcLevel("Voix","Agit sur les voix envoyées séparément. Les dialogues déjà mixés restent dans le son principal.","ARCH_VOICE"),
	pcSection("Sortie"),
	pcStatus("Périphérique de sortie","Sortie audio sélectionnée au démarrage du jeu.",11),
	pcStatus("Disposition des haut-parleurs","La sortie principale AudioOut2 est stéréo.",12),
	pcToggle("Haut-parleur de la manette","Active les sons du canal de la manette, y compris leur redirection vers la sortie principale.","ARCH_SPEAKER"),
};
static const V2Row g_v2_page3[] = {
	pcSection("Manette"),

	pcLevel("Vitesse caméra","Sensibilité du stick droit. Ce réglage agit aussi dans les menus du jeu.","ARCH_CAM",100,20,5,200),
	pcToggle("Inverser l’axe vertical","Inverse l’axe vertical du stick droit.","ARCH_INV",0),
	pcLevel("Zone morte stick gauche","Ignore les faibles mouvements du stick gauche.","ARCH_DZL",0,0,1,40),
	pcLevel("Zone morte stick droit","Ignore les faibles mouvements du stick droit.","ARCH_DZR",0,0,1,40),
	pcToggle("Vibrations","Autorise les vibrations de la manette et les effets haptiques.","ARCH_VIB"),
	pcToggle("Gâchettes adaptatives","Autorise les effets envoyés aux gâchettes des manettes compatibles.","ARCH_TRIG"),
	pcSection("Clavier et souris"),
	pcLevel("Sensibilité souris","Sensibilité du mouvement converti en stick par le profil clavier et souris.","ARCH_MOUSE",100,20,5,200),
	{"Ouvrir ce menu","Choisissez la touche qui ouvre et ferme ce menu (Échap reste au menu du jeu).",V2Choix,&g_key,kMenuKeys,3,0,-2,"ARCH_KEY",0,1,2,nullptr},
};
static const V2Row g_v2_page2[] = {
	pcSection("Menu Archstone"),
	{"Langue du menu","Change uniquement la langue du menu Archstone et du compteur.",V2Choix,&g_menuLanguageChoice,kMenuLanguage,MenuI18n::kLangCount,0,0,nullptr,0,0,0,nullptr},



	{"Taille du menu","Adapte les textes et les lignes à l’écran.",V2Choix,&g_menuSize,kMenuSizes,3,0,-2,"ARCH_SIZE",0,1,2,nullptr},
	{"Menu compact","Réduit l’espacement des lignes pour afficher plus de réglages.",V2Choix,&g_compact,kV2OffOn,2,0,-2,"ARCH_COMPACT",0,1,1,nullptr},
	{ "Interface", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Compteur fps",
	  "Le compteur d’images par seconde affiché en jeu. Complet ajoute le pire 1 % et le détail du temps d’image. Agit tout de suite.",
	  V2Choix, &g_level, kV2Fps, 5, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Position du compteur",
	  "Coin de l’écran où se place le compteur. Agit tout de suite et reste mémorisé.",
	  V2Choix, &g_fps_corner, kV2Coin, 4, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Session", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Redémarrer le jeu",
	  "Ferme et relance le jeu immédiatement avec tes nouveaux réglages (utile après un changement de qualité des textures). Appuie 2 fois pour confirmer.",
	  V2Action, nullptr, nullptr, 0, 2, 0, nullptr, 0, 0, 0, nullptr },
	{ "Fermer le jeu",
	  "Ferme Demon’s Souls proprement et revient au lanceur Archstone. Appuie 2 fois pour confirmer.",
	  V2Action, nullptr, nullptr, 0, 3, 0, nullptr, 0, 0, 0, nullptr },
};
static int       g_v2_confirm_action = 0;   // [session-f1] 2 = redemarrer, 3 = fermer (confirmation 2 appuis style Longshot)
static long long g_v2_confirm_ms     = 0;
static const V2Row g_v2_page4[] = {
	{"Overlay détaillé","Même niveau de détail que le compteur de l’onglet Jeu.",V2Choix,&g_level,kV2Fps,5,0,0,nullptr,0,0,0,nullptr},
	{ "Mesures", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Images par seconde", "Rythme réel des images montrées, mesuré sur les 40 dernières images.",
	  V2Mesure, nullptr, nullptr, 0, 1, 0, nullptr, 0, 0, 0, nullptr },
	{ "Temps d’image", "Temps de la dernière image montrée.",
	  V2Mesure, nullptr, nullptr, 0, 2, 0, nullptr, 0, 0, 0, nullptr },
	{ "1 % le plus lent", "Temps de l’image la plus lente du dernier pourcent : c’est ce qui se sent comme une saccade.",
	  V2Mesure, nullptr, nullptr, 0, 3, 0, nullptr, 0, 0, 0, nullptr },
	{ "Taille de la fenêtre", "Taille de la surface où le jeu est affiché, en pixels.",
	  V2Mesure, nullptr, nullptr, 0, 4, 0, nullptr, 0, 0, 0, nullptr },
	{ "Moteur", nullptr, V2Section, nullptr, nullptr, 0, 0, 0, nullptr, 0, 0, 0, nullptr },
	{ "Journal de performances",
	  "Écrit les mesures du moteur, phase par phase, dans le journal du jeu. Coûte un peu de temps processeur : à laisser sur Off pour jouer.",
	  V2Tune, nullptr, kV2OffOn, 2, 0, 31, "phase-prof", 0, 1, 1, nullptr },
	{ "Attente active des cœurs",
	  "Durée pendant laquelle un cœur inactif attend activement avant de s’endormir. Plus long = réveil plus rapide, un peu plus de charge processeur.",
	  V2Tune, nullptr, nullptr, 0, 0, 41, "spin-us", 250, 250, 8000, "µs" },
	{"Pages GPU 4 Kio","Prend effet au redémarrage de la copie de test.",V2Choix,&g_pages,kV2OffOn,2,0,-2,"ARCH_PAGES",0,1,1,nullptr},
	

};

static const char* menuV2TunePath();
static const V2Row* menuV2Page(int page, int* count) {
	menuV2PcInit();   // [menu-b9]
	switch (page) {
	case 0: {
		static V2Row g_v2_page0[sizeof(kGraphicsRows) / sizeof(V2Row)];
		*count = 0;
		g_fsr_sharp = FsrLive::MenuValue();
		const bool both = FsrLive::Read("APS5_UPSCALER_BOTH", 0) == 1;
		const int next = FsrLive::Read("ARCHSTONE_NEXT_UPSCALER", -1);
		const bool fsrChosen = FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 1;
		const bool fsrLive = fsrChosen && FsrLive::Read(FsrLive::ready, -1) >= 0;
		const bool dlssCard = FsrLive::Read("ARCHSTONE_GPU_DLSS", 1) == 1 && (both || GetModuleHandleW(L"sl.interposer.dll") != nullptr);   // [dlss-absent] fichiers NVIDIA pas installes : DLSS n'est pas propose   // [modes] ecrit par le moteur ; inconnu = comme avant
		const bool dlssFg = fgChoices() > 2;   // [reglages-2212]
		g_fg_type = g_fg == 0 ? 0 : (dlssFg ? (g_fg >= 2 && g_fg != 8 ? 1 : 2) : 1);
		g_fg_mult = g_fg >= 2 ? g_fg - 2 : 0;
		for (auto row : kGraphicsRows) {
			if (row.value == &g_fg_type && !dlssFg) { row.choices = kFgTypeF; row.count = 2; }
			if (row.value == &g_fg_mult) {
				if (g_fg == 0) continue;
				row.count = g_fg_type == 1 && dlssFg ? fgChoices() - 2 : 1;
				if (row.count < 2) continue;   // x2 seulement (FSR, RTX 40) : rien a choisir
			}
			if (row.value == &g_q_spot) continue;   // [sans-moyen]
			if (row.info == 6 && next >= 0 && next <= 2) {
				g_next_upscaler = next;
				row = V2Row{"Reconstruction", taaLive() ? "DLSS, FSR et TAA natif changent en pleine partie. DLSS demande une carte RTX, FSR marche partout." : both && FsrLive::Read("ARCHSTONE_HOT_SWITCH", 0)
				    ? (V2French() ? "FSR et DLSS en jeu. En sélectionnant TAA, le filtrage linéaire prend le relais jusqu’au redémarrage." : "Switch FSR and DLSS in game. Selecting TAA uses linear scaling until restart.")
				    : both
				    ? "FSR et DLSS peuvent changer en jeu. Le retour au TAA demande un redémarrage."
				    : "Le choix sera lu au prochain démarrage. Le traitement utilisé dépend des fonctions disponibles.",
				    V2Choix, &g_next_upscaler, kNextUpscaler, dlssCard ? 3 : 2, 0, 0, nullptr, 0, 0, 0, nullptr};
			} else if (row.info == 6 && both) {
				g_live_upscaler = FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 1;
				row = V2Row{"Upscaler (DLSS / FSR)", "Reconstruction demandée pour cette partie.",
				    V2Choix, &g_live_upscaler, kLiveUpscaler, 2, 0, 0, nullptr, 0, 0, 0, nullptr};
			} else if (std::strcmp(row.label, "Modèle DLSS") == 0) {   // [modes]
				if (dlssCard && !fsrChosen && FsrLive::Read("APS5_SL_READY", 0)) {
					g_dlss_preset = FsrLive::Read("APS5_DLSS_PRESET", 0);
					row = V2Row{row.label, "Recommandé suit NVIDIA. K convient presque partout. L et M sont plus lourds. Agit tout de suite.",
					    V2Choix, &g_dlss_preset, kDlssPreset, ModesUpscaling::NombreModeles, 0, 0, nullptr, 0, 0, 0, nullptr};
				}
			} else if (row.value == &g_sl_mode && fsrLive && liveSizeFunction()) {   // [modes] les memes choix pour FSR
				g_fsr_mode = FsrLive::Read("APS5_FSR_MODE", 0);
				row = V2Row{"Mode FSR", "Performance donne plus d’images par seconde. FSR AA natif est le plus net. Le jeu à droite montre le résultat.",
				    V2Choix, &g_fsr_mode, kFsrMode, ModesUpscaling::Nombre, 0, 0, nullptr, 0, 0, 0, nullptr};
			} else if (row.value == &g_sl_mode) {
				if (FsrLive::Read("APS5_SL_READY", 0) && !FsrLive::Read("APS5_UPSCALER_CHOICE", 0))
					g_sl_mode = FsrLive::Read("APS5_SL_MODE", 0);
				else row = V2Row{row.label, "Disponible quand DLSS est prêt et sélectionné.", V2Mesure, nullptr, nullptr, 0, 8, 0, nullptr, 0, 0, 0, nullptr};
			} else if (row.value == &g_fsr_sharp && g_fsr_sharp < 0) {
				row = V2Row{row.label, "Disponible pendant la reconstruction FSR.", V2Mesure, nullptr, nullptr, 0, 8, 0, nullptr, 0, 0, 0, nullptr};
			} else if (row.value == &g_v2_rendu) {
				if (taaChosen() || (fsrChosen ? FsrLive::Read("APS5_FSR_MODE", 0) : FsrLive::Read("APS5_SL_MODE", 0)) != 0) continue;   // [unique]
				row.desc = "Taille à laquelle le jeu calcule son image, avec le mode Personnalisé. Plus petit donne plus d’images par seconde. Agit tout de suite.";
			}
			if (row.kind == V2Mesure && row.info == 8) continue;
			g_v2_page0[(*count)++] = row;
		}
		return g_v2_page0;
	}
	case 1: *count = int(std::size(g_v2_page1)); return g_v2_page1;
	case 3: {   // [touches-f1] les touches d'abord, puis les reglages de toujours
		static V2Row r[64];
		static const char* const appareils[] = { "Clavier et souris", "Manette" };
		static const char* const combat[] = { "R1", "R2", "L1", "L2", "R3", "Triangle" };
		static const char* const actions[] = { "Cross", "Circle", "Square", "L3", "Up", "Down", "Left", "Right", "Options", "TouchLeft", "TouchRight" };
		static const char* const marche[] = { "LeftStickUp", "LeftStickDown", "LeftStickLeft", "LeftStickRight", "ToggleMouse" };
		int n = 0;
		if (touchesFichier() != nullptr) {
			const bool pad = g_touches_app == 1;
			const auto groupe = [&](const char* titre, const auto& ids) {
				r[n++] = pcSection(titre);
				for (const char* id : ids) {
					const int a = Touches::action(id);
					if (pad && Touches::kActions[static_cast<std::size_t>(a)].bouton == nullptr) { continue; }
					r[n++] = { Touches::kActions[static_cast<std::size_t>(a)].nom, nullptr, V2Touche, nullptr, nullptr, 0, a, 0, nullptr, 0, 0, 0, nullptr };
				}
			};
			r[n++] = pcSection("Touches à régler");
			r[n++] = { "Appareil", "Choisis ce que tu veux régler. La manette et le clavier restent utilisables en même temps.", V2Choix, &g_touches_app, appareils, 2, 0, 0, nullptr, 0, 0, 0, nullptr };
			groupe("Combat", combat);
			groupe("Actions", actions);
			if (!pad) { groupe("Déplacements", marche); }
			r[n++] = { "Touches d’origine", "Remet les touches d’origine de l’appareil choisi. Appuie 2 fois pour confirmer.", V2Action, nullptr, nullptr, 0, 4, 0, nullptr, 0, 0, 0, nullptr };
		}
		for (const auto& row : g_v2_page3) { r[n++] = row; }
		*count = n;
		return r;
	}
	case 2: g_menuLanguageChoice = menuLanguage().load(std::memory_order_relaxed); *count = static_cast<int>(sizeof(g_v2_page2) / sizeof(g_v2_page2[0])); return g_v2_page2;
	case 4: {
		static V2Row visible[sizeof(g_v2_page4) / sizeof(g_v2_page4[0])];
		const bool hasTune = menuV2TunePath()[0] != '\0';
		*count = 0;
		for (const auto& row : g_v2_page4) {
			if (!hasTune && row.kind == V2Tune && row.slot >= 0) continue;
			visible[(*count)++] = row;
		}
		return visible;
	}
	default: *count = 0; return nullptr;   // Audio, Commandes : rien n'est branche
	}
}

// ---------------------------------------------------------------------------
// [menu-conforme-polices] Echelle, polices embarquees, icone.
// ---------------------------------------------------------------------------
static float menuV2ScaleOf(int h) {
	float s = static_cast<float>(h) / 720.0f * (g_menuSize==0 ? 0.85f : g_menuSize==2 ? 1.0f : 0.95f);
	if (s < 0.6f) { s = 0.6f; }
	if (s > 4.0f) { s = 4.0f; }
	return s;
}

static void menuV2LoadFonts(float s) {
	ImGuiIO& io = ImGui::GetIO();
	static const ImWchar latin_ranges[] = { 0x0020, 0x017F, 0x2013, 0x2014, 0x2018, 0x2019,
	                                        0x201C, 0x201D, 0x2026, 0x2026, 0 };
	static ImVector<ImWchar> extra_ranges;
	if (extra_ranges.empty()) {
		ImFontGlyphRangesBuilder b;
		b.AddRanges(latin_ranges);
		MenuI18n::AddAllGlyphs(b);
		b.BuildRanges(&extra_ranges);
	}
	ImFontConfig cfg;
	cfg.FontDataOwnedByAtlas = false;   // tableaux statiques : l'atlas ne doit pas les liberer
	cfg.OversampleH          = s >= 2.0f ? 1 : 2;
	cfg.OversampleV          = 1;
	// ImGui dimensionne une police par ascent-descent, CSS par le cadratin : on convertit (hhea des TTF).
	const float kInterEm = 1.2099609f, kCinzelEm = 1.348f;
	auto mergeSys = [&](const char* path, float sz) {
		if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return;
		ImFontConfig mc;
		mc.MergeMode   = true;
		mc.OversampleH = 1;
		mc.OversampleV = 1;
		io.Fonts->AddFontFromFileTTF(path, sz, &mc, extra_ranges.Data);
	};
	auto add = [&](const unsigned char* data, int size, float px, float em, bool withI18n) {
		const float sz = std::floor(px * em * s + 0.5f);
		ImFont* f = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(data), size, sz, &cfg, latin_ranges);
		if (withI18n && f != nullptr) {
			mergeSys("C:\\Windows\\Fonts\\segoeui.ttf", sz);
			mergeSys("C:\\Windows\\Fonts\\msyh.ttc", sz);
			mergeSys("C:\\Windows\\Fonts\\YuGothM.ttc", sz);
			mergeSys("C:\\Windows\\Fonts\\malgun.ttf", sz);
		}
		return f;
	};
	g_v2_med15    = add(kV2InterMedium, static_cast<int>(sizeof(kV2InterMedium)), 15.0f, kInterEm, true);
	g_v2_bold15   = add(kV2InterBold, static_cast<int>(sizeof(kV2InterBold)), 15.0f, kInterEm, true);
	g_v2_semi15   = add(kV2InterSemiBold, static_cast<int>(sizeof(kV2InterSemiBold)), 15.0f, kInterEm, true);
	g_v2_cinzel16 = add(kV2CinzelBold, static_cast<int>(sizeof(kV2CinzelBold)), 16.0f, kCinzelEm, false);
	g_v2_bold17   = add(kV2InterBold, static_cast<int>(sizeof(kV2InterBold)), 17.0f, kInterEm, true);
	g_v2_med14    = add(kV2InterMedium, static_cast<int>(sizeof(kV2InterMedium)), 14.0f, kInterEm, true);
	g_v2_med13    = add(kV2InterMedium, static_cast<int>(sizeof(kV2InterMedium)), 13.0f, kInterEm, true);
	g_v2_bold11   = add(kV2InterBold, static_cast<int>(sizeof(kV2InterBold)), 11.0f, kInterEm, false);
	g_v2_font_scale = s;
}

static void menuV2ReleaseLogo() {
	if (g_v2_logo != nullptr) {
		g_v2_logo->Release();
		g_v2_logo = nullptr;
	}
}

static void menuV2CreateLogo() {
	if (g_v2_logo != nullptr || g_menu_device == nullptr) { return; }
	D3D11_TEXTURE2D_DESC td{};
	td.Width            = kV2LogoSize;
	td.Height           = kV2LogoSize;
	td.MipLevels        = 1;
	td.ArraySize        = 1;
	td.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage            = D3D11_USAGE_DEFAULT;
	td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init{};
	init.pSysMem     = kV2LogoRgba;
	init.SysMemPitch = kV2LogoSize * 4;
	ID3D11Texture2D* tex = nullptr;
	if (FAILED(g_menu_device->CreateTexture2D(&td, &init, &tex)) || tex == nullptr) { return; }
	D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format                    = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
	sd.Texture2D.MipLevels       = 1;
	sd.Texture2D.MostDetailedMip = 0;
	g_menu_device->CreateShaderResourceView(tex, &sd, &g_v2_logo);
	tex->Release();
}

// ---------------------------------------------------------------------------
// [menu-v2-leviers] Ecriture dans liaison\tune.txt : on relit le fichier, on
// remplace la ligne du levier (ou on l'ajoute), puis on remplace le fichier d'un
// bloc. Tune.cpp relit ce chemin toutes les 500 ms et journalise tout changement.
// ---------------------------------------------------------------------------
static const char* menuV2TunePath() {
	static char path[MAX_PATH] = {};
	static bool once = false;
	if (!once) {
		once = true;
		const char* env = std::getenv("APS5_TUNE_FILE");
		if (env != nullptr && env[0] != '\0') {
			std::snprintf(path, sizeof(path), "%s", env);
		}
	}
	return path;
}

static bool menuV2TuneWrite(const char* name, int value) {
	const char* path = menuV2TunePath();
	if (path[0] == '\0' || name == nullptr) { return false; }
	std::string out;
	bool replaced = false;
	{
		std::ifstream in(path);
		std::string line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') { line.pop_back(); }
			char n[64] = {};
			int  v     = 0;
			if (std::sscanf(line.c_str(), "%63s %d", n, &v) == 2 && std::strcmp(n, name) == 0) {
				char buf[128] = {};
				std::snprintf(buf, sizeof(buf), "%s %d", name, value);
				out += buf;
				replaced = true;
			} else {
				out += line;
			}
			out += "\r\n";
		}
	}
	if (!replaced) {
		char buf[128] = {};
		std::snprintf(buf, sizeof(buf), "%s %d\r\n", name, value);
		out += buf;
	}
	const std::string tmp = std::string(path) + ".tmp";
	{
		std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
		if (!file) { return false; }
		file.write(out.data(), static_cast<std::streamsize>(out.size()));
		if (!file) { return false; }
	}
	if (MoveFileExA(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING) == 0) {
		DeleteFileA(tmp.c_str());
		return false;
	}
	return true;
}

// [menu-v2] Les valeurs affichees viennent de liaison\tune.txt, relues ici au plus toutes les 500 ms.
// Ce PRX n'importe plus Aps5TuneGet : libSceAgcDriver ne l'exporte pas dans le PRX patche (le
// chargement de libSceVideoOut echouait en erreur 127). Noms et valeurs par defaut : ceux de Tune.cpp.
static const char* const kV2TuneNames[45] = {
	"rearm-backoff", "srt-noexc", "ahead-skip", "submit-why", "rearm-hash", "readback-trace",
	"ceil-noreadback", "ceil-norearm", "rb-fast", "fault-prof", "rb-lazy", "rb-lazy-us",
	"vp-merge-prof", "dirty-ring", "idle-backoff", "vp-kyty", "vp-diag", "rb-false-dep",
	"rr-local", "fb-local", "res-patch", "ev-count", "mtx-win", "mtx-destroy",
	"dirty-track", "gpuop-prof", "inv-coalesce", "hot-pages", "orphan-restore", "prot-origin",
	"no-prot-churn", "phase-prof", "prot-coalesce", "write-memo", "batch-draw", "serve-flip-waits",
	"spin-backoff", "pipe-fast", "restore-unwatched", "invalide-16k", "wait-native", "spin-us",
	"lock-srw", "wait-dump", "wait-site",
};
static const int kV2TuneDefaults[45] = {
	0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 2000,
	0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 1, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 2000, 0, 1, 0,
};

static int       g_v2_tune[45];
static bool      g_v2_tune_ready = false;
static ULONGLONG g_v2_tune_stamp = 0;

static void menuV2TuneRefresh(bool force) {
	if (!g_v2_tune_ready) {
		g_v2_tune_ready = true;
		for (int i = 0; i < 45; i++) { g_v2_tune[i] = kV2TuneDefaults[i]; }
	}
	const ULONGLONG now = GetTickCount64();
	if (!force && now - g_v2_tune_stamp < 500) { return; }
	g_v2_tune_stamp = now;
	const char* path = menuV2TunePath();
	if (path[0] == '\0') { return; }
	std::ifstream in(path);
	if (!in) { return; }
	std::string line;
	while (std::getline(in, line)) {
		char name[64] = {};
		int  value    = 0;
		if (std::sscanf(line.c_str(), "%63s %d", name, &value) != 2) { continue; }
		for (int i = 0; i < 45; i++) {
			if (std::strcmp(name, kV2TuneNames[i]) == 0) { g_v2_tune[i] = value; break; }
		}
	}
}

static int menuV2TuneValue(int slot) {
	menuV2TuneRefresh(false);
	if (slot < 0 || slot >= 45) { return 0; }
	return g_v2_tune[slot];
}

static bool menuV2Selectable(const V2Row& r) {
	return r.kind != V2Section;
}

// [menu-grise] ligne indisponible : mesure « Indisponible » (sa raison est dans la carte d'aide).
static bool menuV2Unavailable(const V2Row& r, const char* val) {
	if (r.kind != V2Mesure) { return false; }
	if (r.info == 8) { return true; }
	const char* u = V2L("Indisponible");
	return val != nullptr && u != nullptr && std::strncmp(val, u, std::strlen(u)) == 0;
}

static bool menuV2Adjustable(const V2Row& r) {
	return r.kind == V2Choix || r.kind == V2Tune || r.kind == V2Action;
}

static int menuV2FirstRow(const V2Row* rows, int count) {
	for (int i = 0; i < count; i++) {
		if (menuV2Selectable(rows[i])) { return i; }
	}
	return 0;
}

static void menuV2ValueText(const V2Row& it, char* out, int size) {
	out[0] = '\0';
	switch (it.kind) {
	case V2Choix: {
		int v = it.value != nullptr ? *it.value : 0;
		if (v < 0) { v = 0; }
		if (v >= it.count) { v = it.count - 1; }
		std::snprintf(out, static_cast<size_t>(size), "%s", V2L(it.choices[v]));
		const bool fsrChoisi = FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 1;
		if (it.value == &g_v2_res && v == 0) std::snprintf(out, static_cast<size_t>(size), "%s (%up)", V2L(it.choices[v]), sortieDuChoix(0));
		const unsigned s = sortieEnAttente() ? sortieEnAttente() : ModesUpscaling::Sortie();
		if (it.value == &g_v2_rendu) {
			unsigned height = liveSizeFunction() ? liveTableHeight() : 0u, wanted{};
			bool attend = false;
			if (height == 0) height = unsigned(std::atoi(kV2RenduId[v]));
			if (liveSizeFunction() && pendingLiveSize(wanted) && wanted != height) { attend = wanted != SameMode::queue.cancelledHeight.load(); if (attend) height = wanted; }
			const int   mode = taaChosen() ? 0 : modeDeHauteur(height, fsrChoisi);
			const char* nom  = mode == ModesUpscaling::Natif ? (fsrChoisi ? V2L("FSR AA natif") : "DLAA") : mode ? V2L(kSlMode[mode]) : "";
			std::snprintf(out, static_cast<size_t>(size), "%u %%%s (%up)%s%s%s", (height * 100u + s / 2u) / s, "", height, mode ? "  " : "", nom, attend ? " …" : "");
		}
		if (it.value == &g_v2_res) {   // [sortie] (Fate, 22/12 14h27 « ne change pas en jeu ») dire que le choix attend une relance
			// [sortie-direct] applique tout de suite ; relance seulement au-dela de l'ecran du demarrage
			if (sortieEnAttente()) { const auto n = std::strlen(out); std::snprintf(out + n, static_cast<size_t>(size) - n, " …"); }
			else if (sortieDuChoix(v) != ModesUpscaling::Sortie()) { const auto n = std::strlen(out); std::snprintf(out + n, static_cast<size_t>(size) - n, "%s", V2French() ? " (à la relance)" : " (after restart)"); }
		}
		if ((it.value == &g_sl_mode || it.value == &g_fsr_mode) && v)
			std::snprintf(out, static_cast<size_t>(size), "%s (%u %%)", V2L(it.choices[v]), (hauteurDuMode(v, it.value == &g_fsr_mode, s) * 100u + s / 2u) / s);
		if ((it.value == &g_sl_mode && v && FsrLive::Read("APS5_SL_ACTIVE", 0) != v) ||
		    (it.value == &g_fsr_mode && v && FsrLive::Read("APS5_FSR_ACTIVE", 0) != v) ||
		    (it.value == &g_dlss_preset && FsrLive::Read("APS5_DLSS_PRESET_ACTIVE", 0) != v)) {
			const bool cancelled = SameMode::queue.cancelledHeight.load() != 0;
			const auto  deja  = std::strlen(out);   // [noms-2212] le pourcentage reste affiche pendant l'application
			std::snprintf(out + deja, static_cast<size_t>(size) - deja, "%s", cancelled ? (V2French() ? " annulé" : " cancelled") : " …");
		}
		break;
	}
	case V2Tune: {
		const int v = it.slot == -2 ? ArchSettings::read(it.name,it.info,it.vmax) :
		    it.value == &g_fsr_sharp ? g_fsr_sharp : menuV2TuneValue(it.slot);
		if (it.choices != nullptr && it.count > 0) {
			const int k = v < 0 ? 0 : (v >= it.count ? it.count - 1 : v);
			std::snprintf(out, static_cast<size_t>(size), "%s", V2L(it.choices[k]));
		} else {
			std::snprintf(out, static_cast<size_t>(size), "%d %s", v, it.unit != nullptr ? it.unit : "");
		}
		break;
	}
	case V2Mesure:
		switch (it.info) {
		case 5: {
			const int active = SameMode::word() ? SameMode::word()[1] : 0;
			// Open.cpp redirects the Performance configuration to WantsTrinity.
			// The renderer word is not the player's menu selection.
			const bool redirected = FsrLive::Read("APS5_SUPER_RES_LOAD", 0) == 1;
			const char* profile = active == 5 && redirected ? V2L("Performance (rendu Pro)") :
			                      active == 3 ? "Performance" : "—";
			std::snprintf(out, size, "%s", profile);
			break;
		}
		case 7: {
			RECT r{};
			if (g_menu && GetClientRect(GetParent(g_menu), &r) && r.bottom > 0)
				std::snprintf(out, size, "%s", r.right * 9 == r.bottom * 16 ? "16:9" : V2L("Fenêtre"));
			else std::snprintf(out, size, "—");
			break;
		}
		case 8: std::snprintf(out, size, "%s", V2L("Indisponible")); break;
		case 9: std::snprintf(out, size, "AMD FSR 3"); break;
		case 11: std::snprintf(out,size,"%s",V2L("Par défaut du jeu")); break;
		case 12: std::snprintf(out,size,"%s",V2L("Stéréo (AudioOut2)")); break;
		case 6: {
			const int active = SameMode::word() ? SameMode::word()[1] : 0;
			// Neither a sharpness setting nor an earlier DLSS activation proves this frame's route.
			const char* tech = active == 3 ? "Indisponible (TAA)" : active != 5 ? "Indisponible" :
			    "Non confirmé";
			std::snprintf(out, size, "%s", V2L(tech));
			break;
		}
		case 1: std::snprintf(out, static_cast<size_t>(size), "%d fps", static_cast<int>(g_fps_value + 0.5f)); break;
		case 2: std::snprintf(out, static_cast<size_t>(size), "%.1f ms", static_cast<double>(g_frame_ms)); break;
		case 3: std::snprintf(out, static_cast<size_t>(size), "%.1f ms", static_cast<double>(fpsLowMs10()) / 10.0); break;
		case 10: // Output follows the actual game window.
		case 4: {
			HWND parent = g_menu != nullptr ? GetParent(g_menu) : nullptr;
			RECT cl{};
			if (parent != nullptr && GetClientRect(parent, &cl) == TRUE) {
				std::snprintf(out, static_cast<size_t>(size), "%d x %d", static_cast<int>(cl.right - cl.left), static_cast<int>(cl.bottom - cl.top));
			} else {
				std::snprintf(out, static_cast<size_t>(size), "-");
			}
			break;
		}
		default: break;
		}
		break;
	case V2Action:
		if (it.info == 2) {
			const bool armed = g_v2_confirm_action == 2 && (nowMs() - g_v2_confirm_ms) < 3500;
			std::snprintf(out, static_cast<size_t>(size), "%s", V2L(armed ? "Confirmer ?" : "Redémarrer"));
		} else if (it.info == 3) {
			const bool armed = g_v2_confirm_action == 3 && (nowMs() - g_v2_confirm_ms) < 3500;
			std::snprintf(out, static_cast<size_t>(size), "%s", V2L(armed ? "Confirmer ?" : "Quitter"));
		} else if (it.info == 4) {
			const bool armed = g_v2_confirm_action == 4 && (nowMs() - g_v2_confirm_ms) < 3500;
			std::snprintf(out, static_cast<size_t>(size), "%s", V2L(armed ? "Confirmer ?" : "Rétablir"));
		} else {
			std::snprintf(out, static_cast<size_t>(size), "%s", V2L(g_v2_fullscreen ? "Plein écran sans bordure" : "Fenêtré"));
		}
		break;
	default:
		break;
	}
}

static void menuV2Step(int delta) {
	g_v2_confirm_action = 0;
	int count = 0;
	const V2Row* rows = menuV2Page(g_menu_page, &count);
	if (rows == nullptr || count <= 0) { return; }
	if (g_menu_row < 0 || g_menu_row >= count) { g_menu_row = menuV2FirstRow(rows, count); }
	int r = g_menu_row;
	for (int n = 0; n < count; n++) {
		r = (r + delta + count) % count;
		if (menuV2Selectable(rows[r])) { break; }
	}
	g_menu_row = r;
}

static void menuV2AdjustImpl(int delta) {
	int count = 0;
	const V2Row* page = menuV2Page(g_menu_page, &count);
	if (page == nullptr || count <= 0) { return; }
	if (g_menu_row < 0 || g_menu_row >= count || !menuV2Selectable(page[g_menu_row])) {
		g_menu_row = menuV2FirstRow(page, count);
		return;
	}
	const V2Row& row = page[g_menu_row];
	if (row.kind == V2Touche) { if (g_touches_app == 0) { g_touches_col ^= 1; } return; }   // [touches-f1] gauche et droite : d'une case a l'autre, jamais un changement
	if (row.value == &g_touches_app) { g_touches_app ^= 1; g_touches_col = 0; g_v2_confirm_action = 0; return; }
	if (row.slot == -2 && row.name) {
		int v = row.value ? *row.value : ArchSettings::read(row.name,row.info,row.vmax);
		const int sens = std::strcmp(row.name, "ARCH_TEX_QUALITY") == 0 ? -1 : 1;   // [sens] 0 = Max dans le fichier : vers la droite, toujours plus de detail
		if (std::strcmp(row.name, "ARCH_TEX_LOD") == 0) {   // [finesse-2212] vers la droite = plus net ; 0 Auto, 1 Tres nette, 3 Nette, 6 Douce, 8 Tres douce
			static constexpr int ordre[5] = {8, 6, 0, 3, 1};
			const int cran = v == 1 ? 1 : v >= 2 && v <= 4 ? 3 : v >= 5 && v <= 7 ? 6 : v == 8 ? 8 : 0;
			int i = 0;
			for (int k = 0; k < 5; k++) if (ordre[k] == cran) i = k;
			v = ordre[(i + delta % 5 + 5) % 5];
		} else v = row.count ? (v + sens * delta + row.count) % row.count : std::clamp(v + delta * row.vstep,row.vmin,row.vmax);
		char text[12]{};
		std::snprintf(text,sizeof(text),"%d",v);
		if (SetEnvironmentVariableA(row.name,text)) {
			if (row.value) *row.value=v;
			const auto file=std::string(row.name)+".txt";
			const bool saved=menuV2LeverWrite(file.c_str(),text);
			std::fprintf(stderr,"[menu-pc] %s=%d saved=%d\n",row.name,v,int(saved));
		}
		return;
	}
	if (row.kind == V2Choix && row.value != nullptr && row.count > 0) {
		int v = *row.value + delta;
		const int choix = row.value == &g_fg ? fgChoices() : row.count;   // [dlss-g]
		while (v < 0) { v += choix; }
		v %= choix;
		if (row.value == &g_sl_mode || row.value == &g_fsr_mode) v = modeSuivant(*row.value, delta, row.value == &g_fsr_mode);   // [modes] du plus rapide au plus net
		if (row.value == &g_v2_res) { while (v != 0 && std::atoi(kV2ResId[v]) > hauteurEcranMax()) { v = (v + (delta < 0 ? choix - 1 : 1)) % choix; } }   // [ecran] jamais plus grand que l'ecran
		if (row.value == &g_q_spot && v == 0) { v = delta < 0 ? 2 : 1; }   // [sans-off] plus de choix Desactive (Fate, 22/12 21h42 : image trop abimee)
		if (v == *row.value) { return; }
		if (row.value == &g_menuLanguageChoice) {
			menuLanguage().store(v, std::memory_order_relaxed);
			g_menuLanguageChoice = v;
			const auto file = menuLanguageFile();
			if (!file.empty()) {
				CreateDirectoryW(file.substr(0, file.find_last_of(L'\\')).c_str(), nullptr);
				wchar_t lbuf[16] = {};
				std::swprintf(lbuf, 16, L"%d", v);
				WritePrivateProfileStringW(L"Menu", L"Lang", lbuf, file.c_str());
				if (!WritePrivateProfileStringW(L"Menu", L"French", v == 1 ? L"1" : L"0", file.c_str()))
					std::fprintf(stderr, "[menu] Language preference not saved\n");
			}
			g_fps_force = true;
			return;
		}
		if (row.value == &g_v2_rendu) {   // [unique] seulement les tailles qui ne sont pas deja un mode
			const bool fsr = FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 1;
			g_v2_rendu = libreProche(liveSizeFunction() && manualLiveHeight.load() ? manualLiveHeight.load() : unsigned(std::atoi(kV2RenduId[g_v2_rendu])), fsr);
			v = g_v2_rendu + delta;
			while (v >= 0 && v < kV2RenduCount && !tailleLibre(v, fsr)) v += delta < 0 ? -1 : 1;
			if (v < 0 || v >= kV2RenduCount) return;
		}
		if ((row.value == &g_sl_mode || row.value == &g_fsr_mode) && v == ModesUpscaling::Auto) {   // [unique] Personnalise : la taille libre la plus proche
			g_v2_rendu = libreProche(liveTableHeight() ? liveTableHeight() : ModesUpscaling::Sortie(), row.value == &g_fsr_mode);
			menuV2PcApply(&g_v2_rendu);
			return;
		}
		if (row.value == &g_dlss_preset) {   // [modes] le moteur recree le DLSS a l'image suivante
			if (FsrLive::Write("APS5_DLSS_PRESET", v)) { g_dlss_preset = v; saveMenuNumber("dlss-preset.txt", v); }
			return;
		}
		if (row.value == &g_fsr_mode) {
			if (FsrLive::Write("APS5_FSR_MODE", v)) {
				g_fsr_mode = v;
				saveMenuNumber("fsr-mode.txt", v);
				manualLiveHeight.store(0);
				SetEnvironmentVariableA("APS5_FSR_PENDING", nullptr);   // la demande precedente ne vaut plus
				demanderTaille(v != 0);
			}
			return;
		}
		if (row.value == &g_sl_mode) {
			if (FsrLive::Write("APS5_SL_MODE", v)) {
				g_sl_mode = v;
				saveMenuNumber("sl-mode.txt", v);
				manualLiveHeight.store(0);
				demanderTaille(v != 0);
				if (!v) SetEnvironmentVariableA("APS5_SL_PENDING", nullptr);
			}
			return;
		}
		if (row.value == &g_next_upscaler) {
			if (menuV2LeverWrite("reconstruction.txt", v == 0 ? "0" : v == 1 ? "1" : "2"))
			{
				if (!FsrLive::Write("ARCHSTONE_NEXT_UPSCALER", v)) return;
				g_next_upscaler = v;
				const bool hot = FsrLive::Read("ARCHSTONE_HOT_SWITCH",0) == 1;
				if ((v || hot) && FsrLive::Read("APS5_UPSCALER_BOTH", 0)) {
					// Renderer values differ from the menu. 2 is a linear fallback, never TAA.
					FsrLive::Write("APS5_UPSCALER_CHOICE", v == 0 ? 2 : int(v == 1));
					if ((v == 2 && g_sl_mode) || (v == 1 && FsrLive::Read("APS5_FSR_MODE", 0))) demanderTaille(true);   // [modes]
					else demanderTaille(v == 0 && taaLive());
				}
			}
			return;
		}
		if (row.value == &g_live_upscaler) {
			if (FsrLive::Write("APS5_UPSCALER_CHOICE", v)) {
				g_live_upscaler = v;
				saveMenuNumber("reconstruction.txt", v ? 1 : 2);
				if (v == 0 ? g_sl_mode : FsrLive::Read("APS5_FSR_MODE", 0)) demanderTaille(true);   // [modes] chacun retrouve sa taille
			}
			return;
		}
		*row.value = v;
		if (row.value == &g_fg_type || row.value == &g_fg_mult) {   // [reglages-2212]
			static int dlssVoulu = 2;
			const bool dlssFg = fgChoices() > 2;
			if (row.value == &g_fg_mult) {
				if (g_fg_type == 1 && dlssFg) { g_fg = dlssVoulu = 2 + v; }
				else { g_fg = 1; }
			} else { g_fg = v == 0 ? 0 : (v == 1 && dlssFg ? std::min(dlssVoulu, fgChoices() - 1) : 1); }
			fgPublish();
		}
		if (row.value == &g_level || row.value == &g_fps_corner) { resizeFpsBox(); }
		if (row.value == &g_fg) { fgPublish(); }   // [gen-images]
		saveOverlayConfig();
		menuV2PcApply(row.value);   // [menu-b9]
		if (row.value == &g_v2_limite) { fgPublish(); }   // [gen-adapt] la cible suit la limite
		std::fprintf(stderr, "[menu-v2] %s -> %d\n", row.label, *row.value);
		std::fflush(stderr);
		return;
	}
	if (row.kind == V2Tune) {
		if (row.value == &g_fsr_sharp) {
			const int v = std::clamp(g_fsr_sharp + delta * row.vstep, 0, 100);
			if (FsrLive::Write(FsrLive::percent, v)) { g_fsr_sharp = v; saveMenuNumber("fsr-sharp.txt", v); }
			return;
		}
		int v = menuV2TuneValue(row.slot) + delta * row.vstep;
		if (v > row.vmax) { v = row.vmin; }
		if (v < row.vmin) { v = row.vmax; }
		const bool ok = menuV2TuneWrite(row.name, v);
		if (ok) { g_v2_tune[row.slot] = v; }
		std::fprintf(stderr, "[menu-v2] levier %s -> %d (%s)\n", row.name, v,
		             ok ? "ecrit dans tune.txt" : "sans effet : APS5_TUNE_FILE absent");
		std::fflush(stderr);
		return;
	}
	if (row.kind == V2Action && row.info == 1) {
		if (g_v2_window != nullptr) {
			g_v2_window->ToggleFullscreen();
			g_v2_fullscreen = !g_v2_fullscreen;
			saveMenuNumber("fullscreen.txt", int(g_v2_fullscreen));
			std::fprintf(stderr, "[menu-v2] plein ecran -> %s\n", g_v2_fullscreen ? "actif" : "fenetre");
		} else {
			std::fprintf(stderr, "[menu-v2] plein ecran impossible : fenetre absente\n");
		}
		std::fflush(stderr);
	} else if (row.kind == V2Action && (row.info >= 2 && row.info <= 4)) {
		const long long t = nowMs();
		if (g_v2_confirm_action == row.info && (t - g_v2_confirm_ms) < 3500) {
			g_v2_confirm_action = 0;
			if (row.info == 4) {   // [touches-f1]
				const std::lock_guard<std::mutex> garde(g_touches_lock);
				touchesLire();
				Touches::Etat e = g_touches;
				if (g_touches_app == 1) { Touches::boutonsOrigine(e); } else { Touches::clesOrigine(e); }
				const bool ok = touchesEcrire(e);
				g_touches_mot = V2L(ok ? "C’est enregistré." : "Pas enregistré : le fichier des touches ne s’écrit pas."); g_touches_mot_ligne = -2;
				g_touches_fin.store(touchesMs());
				std::fprintf(stderr, "[touches-f1] touches d'origine, %s : %s\n", g_touches_app == 1 ? "manette" : "clavier et souris", ok ? "enregistre" : "NON ecrit");
				std::fflush(stderr);
				return;
			}
			if (row.info == 2) {
				saveMenuNumber("redemarrer.txt", 1);
				// [f1-devant-0116] Le nouveau jeu demande a passer devant (Reveal) ; Windows le refuse si l ancien, encore devant, ne l a pas permis.
				const BOOL permis = AllowSetForegroundWindow(ASFW_ANY);
				std::fprintf(stderr, "[menu-v2] redemarrage confirme, premier plan %s -> ExitProcess(0)\n", permis ? "permis" : "refuse");
			} else {
				std::fprintf(stderr, "[menu-v2] fermeture confirmee -> ExitProcess(0)\n");
			}
			std::fflush(stderr);
			ExitProcess(0);
		} else {
			g_v2_confirm_action = row.info;
			g_v2_confirm_ms = t;
		}
	}
}

// [preset-pc] Applique un preregalage en rejouant menuV2AdjustImpl sur les lignes de l'onglet Graphismes :
// memes effets, memes journaux, memes ecritures de leviers que si le joueur avait tout regle a la main.
// Une ligne absente ou grisee (DLSS non pret, sortie fixee...) est simplement ignoree.
static bool menuV2PresetSet(const int* ptr, int target) {
	int count = 0;
	const V2Row* rows = menuV2Page(0, &count);
	if (rows == nullptr) { return false; }
	for (int i = 0; i < count; i++) {
		const V2Row& r = rows[i];
		if (r.value != ptr || (r.kind != V2Choix && r.kind != V2Tune)) { continue; }
		int delta = 0;
		if (r.kind == V2Choix) { delta = target - *r.value; }
		else if (r.vstep > 0) { delta = (target - *r.value) / r.vstep; }
		if (delta == 0) { return true; }
		const int savedRow = g_menu_row;
		g_menu_row = i;
		menuV2AdjustImpl(delta);
		g_menu_row = savedRow;
		return true;
	}
	return false;
}

static int texturePourProfil(int choix) {   // [vram-profils] un profil ne depasse pas ce que la carte et la RAM tiennent
	char valeur[4] {};
	const auto n = GetEnvironmentVariableA("ARCHSTONE_TEX_PROFILE_MIN", valeur, sizeof(valeur));
	if (n != 1 || (valeur[0] != '2' && valeur[0] != '3')) { return choix; }
	return (std::max)(choix, valeur[0] - '0');
}
static void menuV2PresetApply(int p) {
	if (p < 0 || p > 3) { return; }
	// [preset-2112] (Claude 21/12, demande Fate 11h16) : preregalages construits sur les vrais reglages du moteur
	// (options-jeu.txt, lus au lancement). Aucune limite d'images imposee, upscaler et resolution laisses au joueur
	// (lancement TAA par defaut : DLSS / FSR et la taille 3D ne s'y appliquent pas, decision Fate 21/12 11h29).
	// Eleve = jeu d'origine en mode Performance PS5 ; Ultra = qualite PS5 Pro ; Cinematique reste reglable a la main.
	//                           Bas  Moyen Eleve Ultra
	static const int kRelief[]  = { 0, 1, 1, 2 };   // Off, PS5, PS5, PS5 Pro
	static const int kIbl[]     = { 1, 1, 1, 1 };   // toujours Complet : Demi met les bords du personnage en peigne (22/12), sans gain de fps vu
	static const int kSpot[]    = { 2, 2, 2, 2 };   // [ombres-moyen] jamais coupees par un prereglage : sans elles la lumiere traverse les murs, et Moyen gagne presque autant (22/12)
	//                                           ombres des lumieres (levier principal, essais E5 / S1-S2)
	static const int kContact[] = { 0, 0, 1, 1 };
	static const int kAmbient[] = { 0, 0, 1, 1 };
	static const int kSoleil[]  = { 0, 1, 1, 1 };   // [soleil] allege seulement en Bas
	static const int kTexQ[]    = { 2, 1, 0, 0 };   // [preset-vram] Moyenne (6 Go, -3.8 Go) en Bas, Haute (8 Go) en Moyen, Max (PS5) en Eleve/Ultra
	g_v2_preset_busy = true;
	menuV2PresetSet(&g_q_relief, kRelief[p]);
	menuV2PresetSet(&g_q_ibl, kIbl[p]);
	menuV2PresetSet(&g_q_spot, kSpot[p]);
	menuV2PresetSet(&g_q_contact, kContact[p]);
	menuV2PresetSet(&g_q_ambient, kAmbient[p]);
	menuV2PresetSet(&g_q_soleil, kSoleil[p]);
	{
		char tq[8]{};
		std::snprintf(tq, sizeof(tq), "%d", texturePourProfil(kTexQ[p]));
		SetEnvironmentVariableA("ARCH_TEX_QUALITY", tq);
		menuV2LeverWrite("ARCH_TEX_QUALITY.txt", tq);
	}
	g_v2_preset_busy = false;
	std::fprintf(stderr, "[preset-pc] %s applique (relief %s, eclairage %s, ombres %d/%d/%d, au prochain lancement)\n", kV2Preset[p],
	             kV2Relief[g_q_relief], kV2Ibl[g_q_ibl], g_q_spot, g_q_contact, g_q_ambient);
	std::fflush(stderr);
}

static void menuV2Adjust(int delta) {
	if (g_menu_page == 0) { menuPreviewUntil.store(GetTickCount64() + kPreviewMs); }   // [menu-direct] page Graphismes
	int count = 0;
	const V2Row* page = menuV2Page(g_menu_page, &count);
	const int* touched = nullptr;
	if (g_menu_page == 0 && page != nullptr && g_menu_row >= 0 && g_menu_row < count && menuV2Selectable(page[g_menu_row])) {
		touched = page[g_menu_row].value;
	}
	const int before[] = { g_q_relief, g_q_ibl, g_q_spot, g_q_contact, g_q_ambient, g_q_soleil };   // [preset-2112]
	const int presetBefore = g_v2_preset;
	menuV2AdjustImpl(delta);
	if (touched == &g_v2_preset) {
		if (g_v2_preset != presetBefore) { menuV2PresetApply(g_v2_preset); }
	} else if (touched != nullptr && !g_v2_preset_busy) {
		const int after[] = { g_q_relief, g_q_ibl, g_q_spot, g_q_contact, g_q_ambient, g_q_soleil };
		if (std::memcmp(before, after, sizeof(before)) != 0) { g_v2_preset = 4; }   // un reglage touche : Personnalise
	}
	if (g_v2_preset != presetBefore) saveMenuNumber("preset.txt", g_v2_preset);
}

// [touches-f1] Entree, Croix ou A : sur une touche, on la change ; ailleurs, comme avant
static void menuValider() {
	int count = 0;
	const V2Row* page = menuV2Page(g_menu_page, &count);
	if (page != nullptr && g_menu_row >= 0 && g_menu_row < count && page[g_menu_row].kind == V2Touche) { touchesDemander(page[g_menu_row].info); return; }
	menuAdjust(1);
}

static float g_v2_scroll = 0.0f;

// [coherence 14/12] un onglet sans aucun reglage (Audio, Commandes) n'est pas montre : pas d'onglet vide.
static bool menuV2TabHas(int i) {
	int c = 0;
	return menuV2Page(i, &c) != nullptr && c > 0;
}

static void menuV2TabStep(int dir) {
	g_v2_confirm_action = 0;
	const int step = dir < 0 ? -1 : 1;
	int n = dir < 0 ? -dir : dir;
	int p = g_menu_page;
	for (int guard = 0; n > 0 && guard < kV2TabCount * 4; guard++) {
		p = (p + kV2TabCount + step) % kV2TabCount;
		if (menuV2TabHas(p)) { n--; }
	}
	g_menu_page = p;
	int count = 0;
	const V2Row* rows = menuV2Page(g_menu_page, &count);
	g_menu_row  = rows != nullptr ? menuV2FirstRow(rows, count) : 0;
	g_v2_scroll = 0.0f;
}

// ---------------------------------------------------------------------------
// [menu-conforme-dessin] Petits outils de trace. Toutes les tailles passent par V() (echelle).
// ---------------------------------------------------------------------------
static float g_v2_s = 1.0f;
static inline float V(float px) { return px * g_v2_s; }

static ImFont* v2F(ImFont* f) { return f != nullptr ? f : ImGui::GetFont(); }

static float v2W(ImFont* f, const char* t) {
	f = v2F(f);
	return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0.0f, t).x;
}

// texte centre verticalement sur cy
static void v2Text(ImDrawList* dl, ImFont* f, float x, float cy, ImU32 c, const char* t) {
	f = v2F(f);
	dl->AddText(f, f->FontSize, ImVec2(std::floor(x + 0.5f), std::floor(cy - f->FontSize * 0.5f + 0.5f)), c, t);
}

// texte avec interlettrage (ARCHSTONE en Cinzel, letter-spacing 3 px)
static void v2Tracked(ImDrawList* dl, ImFont* f, float x, float cy, ImU32 c, const char* t, float extra) {
	f = v2F(f);
	char g[2] = { 0, 0 };
	for (const char* p = t; *p != '\0'; p++) {
		g[0] = *p;
		v2Text(dl, f, x, cy, c, g);
		x += v2W(f, g) + extra;
	}
}

// paragraphe coupe aux mots ; dl == nullptr : mesure seulement. Rend la hauteur.
static float v2Wrapped(ImDrawList* dl, ImFont* f, float x, float y, ImU32 c, const char* text, float wrapW, float lineH) {
	f = v2F(f);
	const char* s   = text;
	const char* end = text + std::strlen(text);
	float h = 0.0f;
	while (s < end) {
		const char* e = f->CalcWordWrapPositionA(1.0f, s, end, wrapW);
		if (e <= s) { e = s + 1; }
		if (dl != nullptr) {
			dl->AddText(f, f->FontSize, ImVec2(std::floor(x + 0.5f), std::floor(y + h + (lineH - f->FontSize) * 0.5f + 0.5f)), c, s, e);
		}
		h += lineH;
		s = e;
		while (s < end && (*s == ' ' || *s == '\n')) { s++; }
	}
	return h;
}

// triangle plein ; dir 0 gauche, 1 droite, 2 haut, 3 bas
static void v2Tri(ImDrawList* dl, float cx, float cy, float w, float h, int dir, ImU32 col) {
	const float hw = w * 0.5f, hh = h * 0.5f;
	switch (dir) {
	case 0: dl->AddTriangleFilled(ImVec2(cx - hw, cy), ImVec2(cx + hw, cy - hh), ImVec2(cx + hw, cy + hh), col); break;
	case 1: dl->AddTriangleFilled(ImVec2(cx + hw, cy), ImVec2(cx - hw, cy + hh), ImVec2(cx - hw, cy - hh), col); break;
	case 2: dl->AddTriangleFilled(ImVec2(cx, cy - hh), ImVec2(cx + hw, cy + hh), ImVec2(cx - hw, cy + hh), col); break;
	default: dl->AddTriangleFilled(ImVec2(cx, cy + hh), ImVec2(cx - hw, cy - hh), ImVec2(cx + hw, cy - hh), col); break;
	}
}

// touche claire de la barre du bas ; text == nullptr : fleche (arrow 0..3). Rend la largeur.
static float v2Key(ImDrawList* dl, float x, float cy, const char* text, int arrow) {
	// [icones-f1] 10=PS Rond, 11=PS Croix, 12=Xbox B, 13=Xbox A
	if (arrow >= 10 && arrow <= 13) {
		const float d = V(18.0f);
		const float r = d * 0.5f;
		const ImVec2 c(x + r, cy);
		if (dl != nullptr) {
			dl->AddCircleFilled(c, r, IM_COL32(28, 30, 36, 245), 24);
			const ImU32 col = arrow == 10 ? IM_COL32(238, 102, 96, 255)
			                : arrow == 11 ? IM_COL32(110, 168, 245, 255)
			                : arrow == 12 ? IM_COL32(232, 76, 76, 255)
			                              : IM_COL32(82, 200, 96, 255);
			dl->AddCircle(c, r - V(0.5f), IM_COL32(115, 110, 100, 180), 24, V(1.1f));
			if (arrow == 10) {
				dl->AddCircle(c, r * 0.52f, col, 24, V(1.8f));
			} else if (arrow == 11) {
				const float e = r * 0.44f;
				dl->AddLine(ImVec2(c.x - e, c.y - e), ImVec2(c.x + e, c.y + e), col, V(1.8f));
				dl->AddLine(ImVec2(c.x - e, c.y + e), ImVec2(c.x + e, c.y - e), col, V(1.8f));
			} else {
				const char* ch = arrow == 12 ? "B" : "A";
				v2Text(dl, g_v2_bold11, c.x - v2W(g_v2_bold11, ch) * 0.5f, cy, col, ch);
			}
		}
		return d;
	}
	const float h = V(15.0f);
	const float w = text != nullptr ? v2W(g_v2_bold11, text) + V(12.0f) : V(19.0f);
	if (dl != nullptr) {
		dl->AddRectFilled(ImVec2(x, cy - h * 0.5f), ImVec2(x + w, cy + h * 0.5f), kV2Fleche, V(3.0f));
		if (text != nullptr) {
			v2Text(dl, g_v2_bold11, x + V(6.0f), cy, kV2Sombre, text);
		} else {
			v2Tri(dl, x + w * 0.5f, cy, V(7.0f), V(7.0f), arrow, kV2Sombre);
		}
	}
	return w;
}

// [menu-conforme-region] rectangles visibles du menu, en pixels de la fenetre du menu
static int  g_v2_rgn[4][4] = {};
static bool g_menu_cover_native = false;   // [menu-natif] fond opaque a droite quand ouvert depuis le menu du jeu
static int  g_v2_rgn_n     = 0;
static int  g_v2_rgn_round = 0;
static int  g_v2_rgn_last[4][4] = {};
static int  g_v2_rgn_last_n     = -1;
static HWND g_v2_rgn_hwnd       = nullptr;

static void menuV2SetRgn(int i, float x0, float y0, float x1, float y1) {
	g_v2_rgn[i][0] = static_cast<int>(std::floor(x0));
	g_v2_rgn[i][1] = static_cast<int>(std::floor(y0));
	g_v2_rgn[i][2] = static_cast<int>(std::ceil(x1));
	g_v2_rgn[i][3] = static_cast<int>(std::ceil(y1));
}

static void menuV2ApplyRegion(HWND w) {
	if (w == nullptr || g_v2_rgn_n <= 0) { return; }
	if (w == g_v2_rgn_hwnd && g_v2_rgn_n == g_v2_rgn_last_n &&
	    std::memcmp(g_v2_rgn, g_v2_rgn_last, sizeof(g_v2_rgn)) == 0) {
		return;
	}
	HRGN all = CreateRectRgn(0, 0, 0, 0);
	if (all == nullptr) { return; }
	for (int i = 0; i < g_v2_rgn_n; i++) {
		const int* r = g_v2_rgn[i];
		HRGN part = (i == 2 && g_v2_rgn_round > 0)
		                ? CreateRoundRectRgn(r[0], r[1], r[2] + 1, r[3] + 1, g_v2_rgn_round, g_v2_rgn_round)
		                : CreateRectRgn(r[0], r[1], r[2], r[3]);
		if (part != nullptr) {
			CombineRgn(all, all, part, RGN_OR);
			DeleteObject(part);
		}
	}
	if (SetWindowRgn(w, all, TRUE) == 0) {
		DeleteObject(all);   // en cas de succes, Windows possede la region
		return;
	}
	std::memcpy(g_v2_rgn_last, g_v2_rgn, sizeof(g_v2_rgn));
	g_v2_rgn_last_n = g_v2_rgn_n;
	g_v2_rgn_hwnd   = w;
}

// ---------------------------------------------------------------------------
// [menu-conforme-trame] Une image du menu, d'apres la maquette validee.
// ---------------------------------------------------------------------------
static void menuDrawFrameV2(int W, int H) {
	const ImVec2 o  = ImGui::GetWindowPos();
	ImDrawList*  dl = ImGui::GetWindowDrawList();
	ImGuiIO&     io = ImGui::GetIO();
	g_v2_s = g_v2_font_scale > 0.0f ? g_v2_font_scale : menuV2ScaleOf(H);
	const float fw  = static_cast<float>(W);
	const float fh  = static_cast<float>(H);
	const float px1 = std::max(1.0f, std::floor(g_v2_s + 0.5f));   // filets de 1 px CSS
	const bool  moved = io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f;
	if (g_v2_logo == nullptr) { menuV2CreateLogo(); }
	// [touches-f1] copie de l'etat pour cette image ; sans reponse au bout de 10 s, la case n'attend plus
	if (g_touches_ecoute.load() && touchesMs() - g_touches_debut.load() > kTouchesAttenteMs) { touchesAnnuler(); }
	Touches::Etat touches;
	std::string touchesMot, touchesPrise;
	int touchesLigne = -1, touchesPlace = 0, touchesMotLigne = -1;
	const bool touchesPad = g_touches_app == 1;
	if (g_menu_page == 3) {
		const std::lock_guard<std::mutex> garde(g_touches_lock);
		touchesLire();
		touches = g_touches; touchesMot = g_touches_mot; touchesPrise = g_touches_prise; touchesMotLigne = g_touches_mot_ligne;
		if (g_touches_ecoute.load()) { touchesLigne = g_touches_ligne; touchesPlace = g_touches_place; }
	}
	auto P = [&](float x, float y) { return ImVec2(o.x + x, o.y + y); };

	int count = 0;
	const V2Row* rows = menuV2Page(g_menu_page, &count);
	if (rows != nullptr && count > 0 &&
	    (g_menu_row < 0 || g_menu_row >= count || !menuV2Selectable(rows[g_menu_row]))) {
		g_menu_row = menuV2FirstRow(rows, count);
	}
	g_menu_hover = -1;

	// ------------------------------------------------------------ bandeau (60 px)
	const bool  fullOpaque = g_menu_cover_native;
	const ImU32 colBarre   = fullOpaque ? IM_COL32(0x09, 0x0a, 0x0b, 255) : kV2Barre;
	const ImU32 colFond    = fullOpaque ? IM_COL32(0x09, 0x0a, 0x0b, 255) : kV2Colonne;
	if (fullOpaque) {
		// Fond 100 % opaque sur tout l'ecran en premier : zero fente de 1 px entre bandeau, corps et pied.
		dl->AddRectFilled(P(0, 0), P(fw, fh), IM_COL32(0x09, 0x0a, 0x0b, 255));
	}
	const float headH = V(60.0f);
	dl->AddRectFilled(P(0, 0), P(fw, headH - px1), colBarre);
	dl->AddRectFilled(P(0, headH - px1), P(fw, headH), kV2Bord);
	const float midY = (headH - px1) * 0.5f;
	if (g_v2_logo != nullptr) {
		dl->AddImage(reinterpret_cast<ImTextureID>(g_v2_logo), P(V(20.0f), midY - V(20.0f)), P(V(60.0f), midY + V(20.0f)));
	}
	v2Tracked(dl, g_v2_cinzel16, o.x + V(72.0f), o.y + midY, kV2Texte, "ARCHSTONE", V(3.0f));
	{
		const char* ver = "v0.1";
		v2Text(dl, g_v2_med13, o.x + fw - V(24.0f) - v2W(g_v2_med13, ver), o.y + midY, kV2Gris, ver);
	}
	// onglets centres entre les pastilles Q et E, poses sur le bas du bandeau
	{
		float tabW[kV2TabCount] = {};
		float navW = 0.0f;
		for (int i = 0; i < kV2TabCount; i++) {
			if (!menuV2TabHas(i)) { continue; }   // [coherence 14/12]
			tabW[i] = v2W(g_v2_semi15, V2L(kV2Tabs[i])) + V(24.0f);
			navW += tabW[i] + (i > 0 ? V(4.0f) : 0.0f);
		}
		const bool padTabs = Aps5MenuLastInputPad(), sonyTabs = g_pad_kind.load() == 1 || g_pad_kind.load() == 2;   // [dernier-appareil]
		const char* qName = padTabs ? (sonyTabs ? "L1" : "LB") : "Q";
		const char* eName = padTabs ? (sonyTabs ? "R1" : "RB") : "E";
		const float qW = v2W(g_v2_bold11, qName) + V(12.0f);
		const float eW = v2W(g_v2_bold11, eName) + V(12.0f);
		const float pillH = V(17.0f);
		float x = (fw - (qW + V(10.0f) + navW + V(10.0f) + eW)) * 0.5f;
		for (int k = 0; k < 2; k++) {
			const float pw = k == 0 ? qW : eW;
			const float px = k == 0 ? x : x + qW + V(10.0f) + navW + V(10.0f);
			dl->AddRectFilled(P(px, midY - pillH * 0.5f), P(px + pw, midY + pillH * 0.5f), kV2Pastille, V(4.0f));
			v2Text(dl, g_v2_bold11, o.x + px + V(6.0f), o.y + midY, kV2Sombre, k == 0 ? qName : eName);
			ImGui::SetCursorScreenPos(P(px, midY - pillH * 0.5f));
			ImGui::PushID(500 + k);
			ImGui::InvisibleButton("pastille", ImVec2(pw, pillH));
			if (ImGui::IsItemClicked()) { menuV2TabStep(k == 0 ? -1 : 1); }
			ImGui::PopID();
		}
		x += qW + V(10.0f);
		const float tabBot = headH - px1;
		const float tabTop = tabBot - V(45.0f);
		for (int i = 0; i < kV2TabCount; i++) {
			if (!menuV2TabHas(i)) { continue; }   // [coherence 14/12]
			const bool on = (i == g_menu_page);
			if (on) {
				dl->AddRectFilled(P(x, tabTop), P(x + tabW[i], tabBot), kV2Onglet, V(6.0f), ImDrawFlags_RoundCornersTop);
				dl->AddRectFilled(P(x, tabBot - V(3.0f)), P(x + tabW[i], tabBot), kV2Or);
			}
			v2Text(dl, g_v2_semi15, o.x + x + V(12.0f), o.y + tabTop + V(21.0f), on ? kV2TexteSel : kV2Fleche, V2L(kV2Tabs[i]));
			ImGui::SetCursorScreenPos(P(x, tabTop));
			ImGui::PushID(400 + i);
			ImGui::InvisibleButton("onglet", ImVec2(tabW[i], tabBot - tabTop));
			if (ImGui::IsItemClicked() && !on) {
				g_menu_page = i;
				int cnt = 0;
				const V2Row* rows = menuV2Page(i, &cnt);
				g_menu_row  = rows != nullptr ? menuV2FirstRow(rows, cnt) : 0;
				g_v2_scroll = 0.0f;
			}
			ImGui::PopID();
			x += tabW[i] + V(4.0f);
		}
	}

	// ------------------------------------------------------------ colonne a gauche (fond plein ecran opaque au menu du jeu, transparent en gameplay)
	const float footH  = V(44.0f);
	const float colTop = headH;
	const float colBot = fh - footH;
	const float colR   = V(700.0f);
	if (!fullOpaque) {
		dl->AddRectFilled(P(0, colTop), P(colR, colBot), colFond);
	}
	const float x0     = V(62.0f);
	const float x1     = colR - V(28.0f);
	const float aideH = V(76.0f), aideY = colBot - V(12.0f) - aideH;   // [f1-orange] conseil en bas de la colonne : le jeu reste degage
	// [vram-f1] (24/12) jauge VRAM style Resident Evil dans l'onglet Graphismes (page 0), juste au-dessus du conseil
	auto readEnvMib = [](const char* k) -> int {
		char b[32] {};
		const auto n = GetEnvironmentVariableA(k, b, sizeof(b));
		return (n > 0 && n < sizeof(b)) ? std::atoi(b) : 0;
	};
	const int vramUsedMib = readEnvMib("ARCHSTONE_VRAM_USED_MIB");
	const int vramBudgetMib = readEnvMib("ARCHSTONE_VRAM_BUDGET_MIB");
	const bool showVramBar = (g_menu_page == 0 && vramBudgetMib > 0);
	const float vramH = showVramBar ? V(38.0f) : 0.0f;
	const float vramY = aideY - (showVramBar ? V(8.0f) + vramH : 0.0f);
	const float y0 = colTop + V(10.0f), yMax = (showVramBar ? vramY : aideY) - V(8.0f);
	float contentH = 0.0f;
	float pos[64] = {}, hgt[64] = {};
	// Fit the complete graphics page at the reference 720p design height.
	const bool compact = g_compact != 0;
	const float rowHeight = V(compact ? 32.0f : 38.0f);
	const int n = count < 64 ? count : 64;
	for (int i = 0; i < n; i++) {
		if (i > 0) { contentH += V(compact ? 2.0f : 6.0f); }
		pos[i] = contentH;
		hgt[i] = rows[i].kind == V2Section ? V(compact ? 28.0f : 38.0f) + px1 : rowHeight;
		contentH += hgt[i];
	}
	const float visH = yMax - y0;
	if (n > 0 && g_menu_row < n) {
		const float top = (g_menu_row > 0 && rows[g_menu_row - 1].kind == V2Section) ? pos[g_menu_row - 1] : pos[g_menu_row];
		if (top - g_v2_scroll < 0.0f) { g_v2_scroll = top; }
		if (pos[g_menu_row] + hgt[g_menu_row] - g_v2_scroll > visH) { g_v2_scroll = pos[g_menu_row] + hgt[g_menu_row] - visH; }
	}
	if (g_v2_scroll > contentH - visH) { g_v2_scroll = contentH - visH; }
	if (g_v2_scroll < 0.0f) { g_v2_scroll = 0.0f; }
	// trait clair de la maquette (46 px du bord) : sert d'indicateur de defilement
	{
		const float trackTop = y0;
		const float trackH   = yMax - trackTop;
		float barH = V(160.0f), barY = trackTop;
		if (contentH > visH && contentH > 0.0f) {
			barH = std::max(V(24.0f), trackH * visH / contentH);
			barY = trackTop + (trackH - barH) * (g_v2_scroll / (contentH - visH));
		}
		dl->AddRectFilled(P(V(38.0f), trackTop), P(V(42.0f), trackTop + trackH), kV2LigneFond, V(2.0f));
		dl->AddRectFilled(P(V(38.0f), barY), P(V(42.0f), barY + barH), kV2Or, V(2.0f));
	}
	if (n == 0) {
		v2Text(dl, g_v2_med15, o.x + x0, o.y + y0 + V(21.0f), kV2Gris, V2French() ? "Rien encore dans cet onglet." : "No settings available.");
	}
	dl->PushClipRect(P(0, y0 - V(2.0f)), P(colR, yMax), true);
	for (int i = 0; i < n; i++) {
		const V2Row& it = rows[i];
		const float  y  = y0 + pos[i] - g_v2_scroll;
		if (y + hgt[i] < y0 || y > yMax) { continue; }
		if (it.kind == V2Section) {
			v2Text(dl, g_v2_bold15, o.x + x0, o.y + y + V(compact ? 14.0f : 21.0f), kV2Section, V2L(it.label));
			dl->AddRectFilled(P(x0, y + V(compact ? 26.0f : 36.0f)), P(x1, y + V(compact ? 26.0f : 36.0f) + px1), kV2Filet);
			continue;
		}
		const bool  sel = (i == g_menu_row);
		const float rh  = rowHeight;
		const float cy  = y + rh * 0.5f;
		dl->AddRectFilled(P(x0, y), P(x0 + V(4.0f), y + rh), sel ? kV2Or : kV2LigneBord, V(2.0f), ImDrawFlags_RoundCornersLeft);
		dl->AddRectFilled(P(x0 + V(4.0f), y), P(x1, y + rh), sel ? kV2Sel : kV2LigneFond, V(3.0f), ImDrawFlags_RoundCornersRight);
		if (sel) { dl->AddRect(P(x0, y), P(x1, y + rh), kV2Or, V(3.0f), 0, px1); }
		ImFont* f = sel ? g_v2_bold15 : g_v2_med15;
		v2Text(dl, f, o.x + x0 + V(18.0f), o.y + cy, sel ? kV2TexteSel : (menuV2Unavailable(it, nullptr) ? kV2Pastille : kV2Texte), V2L(it.label));
		const float bx0 = x1 - V(304.0f);   // flex 0 0 330px + padding-left 14px
		const float bx1 = x1 - V(4.0f);
		const float by0 = cy - V(compact ? 13.0f : 15.0f), by1 = cy + V(compact ? 13.0f : 15.0f);
		if (it.kind == V2Touche) {   // [touches-f1] deux cases au clavier, une a la manette
			const int  cases = touchesPad ? 1 : 2;
			const float lc = (bx1 - bx0 - V(4.0f) * (cases - 1)) / cases;
			for (int k = 0; k < cases; k++) {
				const float cx0 = bx0 + k * (lc + V(4.0f)), cx1 = cx0 + lc;
				const bool  attend = touchesLigne == it.info && (touchesPad || touchesPlace == k);
				const bool  choisie = sel && (touchesPad || g_touches_col == k);
				const std::size_t a = static_cast<std::size_t>(it.info);
				const std::string t = attend ? std::string(V2L(touchesPrise.empty() ? "Appuie…" : "Confirmer ?")) : touchesPad ? touchesNomBouton(touches.boutons[a]) : touchesNom(touches.cles[a][static_cast<std::size_t>(k)]);
				dl->AddRectFilled(P(cx0, by0), P(cx1, by1), attend ? (touchesPrise.empty() ? kV2Sombre : IM_COL32(204, 82, 54, 240)) : (choisie ? kV2OrClair : kV2Boite), V(3.0f));
				if (attend) { dl->AddRect(P(cx0, by0), P(cx1, by1), kV2AideTitre, V(3.0f), 0, px1); }
				ImFont* tf = choisie || attend ? g_v2_bold15 : g_v2_med15;
				dl->PushClipRect(P(cx0, by0), P(cx1, by1), true);
				v2Text(dl, tf, o.x + std::max(cx0 + V(4.0f), (cx0 + cx1 - v2W(tf, t.c_str())) * 0.5f), o.y + cy, attend ? (touchesPrise.empty() ? kV2AideTitre : kV2TexteSel) : (choisie ? kV2Sombre : kV2Texte), t.c_str());
				dl->PopClipRect();
			}
			if (y >= y0 - 1.0f && y + rh <= yMax + 1.0f) {
				ImGui::SetCursorScreenPos(P(x0, y));
				ImGui::PushID(600 + i);
				ImGui::InvisibleButton("ligne", ImVec2(x1 - x0, rh));
				const bool hov = ImGui::IsItemHovered(), clk = ImGui::IsItemClicked();
				ImGui::PopID();
				const float mx = io.MousePos.x - o.x;
				const int   k  = !touchesPad && mx >= bx0 + lc + V(2.0f) ? 1 : 0;
				if (hov && !touchesOccupe()) {
					g_menu_hover = i;
					if (moved) { g_menu_row = i; if (mx >= bx0) { g_touches_col = k; } }
					if (clk && mx >= bx0) { g_menu_row = i; g_touches_col = k; touchesDemander(it.info); }
				}
			}
			continue;
		}
		const bool isBtn = it.kind == V2Action && it.info >= 2;
		const bool armed = isBtn && g_v2_confirm_action == it.info && (nowMs() - g_v2_confirm_ms) < 3500;
		dl->AddRectFilled(P(bx0, by0), P(bx1, by1), armed ? IM_COL32(204, 82, 54, 240) : (sel ? kV2OrClair : kV2Boite), V(3.0f));
		char val[96] = {};
		menuV2ValueText(it, val, 96);
		const bool adj = menuV2Adjustable(it);
		const bool grise = menuV2Unavailable(it, val);
		const float tw = v2W(f, val);
		v2Text(dl, f, o.x + (bx0 + bx1) * 0.5f - tw * 0.5f, o.y + cy, armed ? kV2TexteSel : (sel ? kV2Sombre : (grise ? kV2Pastille : kV2Texte)), val);
		if (adj && !isBtn) {
			const ImU32 ac = sel ? kV2Sombre : kV2Fleche;
			v2Tri(dl, o.x + bx0 + V(16.0f), o.y + cy, V(7.0f), V(8.0f), 0, ac);
			v2Tri(dl, o.x + bx1 - V(16.0f), o.y + cy, V(7.0f), V(8.0f), 1, ac);
		}
		if (y >= y0 - 1.0f && y + rh <= yMax + 1.0f) {
			ImGui::SetCursorScreenPos(P(x0, y));
			ImGui::PushID(600 + i);
			ImGui::InvisibleButton("ligne", ImVec2(x1 - x0, rh));
			const bool hov = ImGui::IsItemHovered();
			const bool clk = ImGui::IsItemClicked();
			ImGui::PopID();
			if (hov) {
				g_menu_hover = i;
				if (moved && !touchesOccupe()) { g_menu_row = i; }   // comme la maquette : survoler choisit la ligne
			}
			if (clk) {
				g_menu_row = i;
				const float mx = io.MousePos.x - o.x;
				if (isBtn) { menuV2Adjust(1); }
				else if (adj && mx >= bx0) { menuV2Adjust(mx < bx0 + V(32.0f) ? -1 : 1); }
			}
		}
	}
	dl->PopClipRect();

	if (!fullOpaque) {
		dl->AddRectFilled(P(colR, colTop), P(colR + px1, colBot), kV2Bord);
	}

	// ------------------------------------------------------------ jauge VRAM sobre (style Resident Evil / maquette Archstone, onglet Graphismes)
	if (showVramBar) {
		static int s_launch_tex_q = -1;
		const int curTexQ = std::clamp(readEnvMib("ARCH_TEX_QUALITY"), 0, 3);
		if (s_launch_tex_q < 0) s_launch_tex_q = curTexQ;
		// Deltas reels mesures a Boletaria (nvidia-smi) : Max=0, Haute=-1500 Mio, Moyenne=-3860 Mio, Basse=-4080 Mio
		static constexpr int kDeltaMib[4] = {0, -1500, -3860, -4080};
		const bool texChanged = (curTexQ != s_launch_tex_q);
		int dispMib = vramUsedMib;
		if (texChanged) {
			dispMib = std::max(1536, vramUsedMib + (kDeltaMib[curTexQ] - kDeltaMib[s_launch_tex_q]));
		}
		const float pct = std::min(1.0f, static_cast<float>(dispMib) / static_cast<float>(vramBudgetMib));
		const int pctInt = static_cast<int>(static_cast<float>(dispMib) * 100.0f / static_cast<float>(vramBudgetMib) + 0.5f);
		const ImU32 barCol = pctInt >= 92 ? IM_COL32(204, 76, 66, 255) : kV2Or;
		const float vx0 = x0, vx1 = x1;
		v2Text(dl, g_v2_med13, o.x + vx0, o.y + vramY + V(11.0f), kV2Gris, "VRAM");
		char vtxt[96] = {};
		const char* u = V2L("Go");
		if (texChanged) {
			std::snprintf(vtxt, sizeof(vtxt), "%.1f / %.1f %s (%d %%) · %s",
			              dispMib / 1024.0f, vramBudgetMib / 1024.0f, u, pctInt,
			              V2L("redémarrage"));
		} else {
			std::snprintf(vtxt, sizeof(vtxt), "%.1f / %.1f %s (%d %%)",
			              dispMib / 1024.0f, vramBudgetMib / 1024.0f, u, pctInt);
		}
		v2Text(dl, g_v2_med13, o.x + vx1 - v2W(g_v2_med13, vtxt), o.y + vramY + V(11.0f), pctInt >= 92 ? barCol : kV2Texte, vtxt);
		const float by0 = vramY + V(24.0f), by1 = vramY + V(28.0f);
		dl->AddRectFilled(P(vx0, by0), P(vx1, by1), kV2LigneFond, V(2.0f));
		if (pct > 0.005f) {
			dl->AddRectFilled(P(vx0, by0), P(vx0 + (vx1 - vx0) * pct, by1), barCol, V(2.0f));
		}
		dl->AddRectFilled(P(vx0, vramY + vramH - px1), P(vx1, vramY + vramH), kV2Filet);
	}

	// ------------------------------------------------------------ conseil de la ligne choisie
	int rgn = 0;
	if (fullOpaque) {
		menuV2SetRgn(rgn++, 0, 0, fw, fh);
	} else {
		menuV2SetRgn(rgn++, 0, 0, fw, headH);
		menuV2SetRgn(rgn++, 0, colTop, colR + px1, colBot);
	}
	g_v2_rgn_round = 0;
	if (n > 0 && g_menu_row < n && menuV2Selectable(rows[g_menu_row])) {
		const V2Row& it = rows[g_menu_row];
		dl->AddRectFilled(P(x0, aideY), P(x1, aideY + aideH), kV2Aide, V(4.0f));
		dl->AddRect(P(x0, aideY), P(x1, aideY + aideH), kV2AideBord, V(4.0f), 0, px1);
		dl->AddRectFilled(P(x0, aideY), P(x0 + V(4.0f), aideY + aideH), kV2Or, V(3.0f), ImDrawFlags_RoundCornersLeft);
		const float tx = x0 + V(18.0f);
		v2Text(dl, g_v2_bold15, o.x + tx, o.y + aideY + V(18.0f), kV2AideTitre, V2L(it.label));
		const char* conseil = it.desc != nullptr ? V2L(it.desc) : "";
		if (it.kind == V2Touche) {   // [touches-f1] le dernier message de cette ligne, sinon quoi faire
			conseil = touchesMotLigne == it.info && !touchesMot.empty() && touchesLigne < 0 ? touchesMot.c_str()
			        : touchesLigne == it.info ? (!touchesMot.empty() ? touchesMot.c_str() : V2L(touchesPad ? "Appuie sur un bouton de ta manette. Options (Menu) ou Échap annule." : "Appuie sur une touche, un bouton de souris ou la molette. Échap annule."))
			        : V2L(touchesPad ? "Valide ou clique, puis appuie sur le bouton de ta manette. Agit tout de suite." : "Valide ou clique, puis appuie sur la touche, le bouton de souris ou tourne la molette. Agit tout de suite.");
		} else if (it.kind == V2Action && it.info == 4 && touchesMotLigne == -2 && !touchesMot.empty()) { conseil = touchesMot.c_str(); }
		dl->PushClipRect(P(x0, aideY), P(x1, aideY + aideH), true);
		v2Wrapped(dl, g_v2_med14, o.x + tx, o.y + aideY + V(30.0f), kV2Texte, conseil, x1 - V(12.0f) - tx, V(20.0f));
		dl->PopClipRect();
	}

	// ------------------------------------------------------------ barre du bas (44 px)
	{
		const float fy0 = fh - footH;
		dl->AddRectFilled(P(0, fy0 + px1), P(fw, fh), colBarre);
		dl->AddRectFilled(P(0, fy0), P(fw, fy0 + px1), kV2Bord);
		struct Item { const char* label; const char* k1; int a1; const char* k2; int a2; };
		const bool sony = g_pad_kind.load() == 1 || g_pad_kind.load() == 2;   // [f1-manette] les noms de la manette branchee
		const bool padNames = Aps5MenuLastInputPad();   // [dernier-appareil]
		const Item items[4] = {
			{ V2L("Choisir"), nullptr, 2, nullptr, 3 },
			{ V2L("Changer"), nullptr, 0, padNames ? nullptr : V2L("Entrée"), padNames ? (sony ? 11 : 13) : -1 },
			{ V2L("Onglets"), padNames ? (sony ? "L1" : "LB") : "Q", -1, padNames ? (sony ? "R1" : "RB") : "E", -1 },
			{ V2L("Fermer"), padNames ? nullptr : kMenuKeys[g_key], padNames ? (sony ? 10 : 12) : -1, !padNames ? V2L("Échap") : g_pad_kind.load() == 1 ? "Options + Create" : g_pad_kind.load() == 2 ? "Options + Share" : "Menu + View", -1 },
		};
		const float cy  = fy0 + (footH + px1) * 0.5f;
		const float gap = V(4.0f);
		float widths[4] = {};
		float total = 0.0f;
		for (int i = 0; i < 4; i++) {
			widths[i] = v2W(g_v2_med14, items[i].label) + gap + v2Key(nullptr, 0, 0, items[i].k1, items[i].a1) + gap +
			            v2Key(nullptr, 0, 0, items[i].k2, items[i].a2);
			total += widths[i] + (i > 0 ? V(26.0f) : 0.0f);
		}
		float x = fw - V(24.0f) - total;
		for (int i = 0; i < 4; i++) {
			v2Text(dl, g_v2_med14, o.x + x, o.y + cy, kV2Texte, items[i].label);
			float kx = x + v2W(g_v2_med14, items[i].label) + gap;
			kx += v2Key(dl, o.x + kx, o.y + cy, items[i].k1, items[i].a1) + gap;
			v2Key(dl, o.x + kx, o.y + cy, items[i].k2, items[i].a2);
			x += widths[i] + V(26.0f);
		}
		if (!fullOpaque) { menuV2SetRgn(rgn++, 0, fy0, fw, fh); }
	}
	g_v2_rgn_n = rgn;
}

// ---------------------------------------------------------------------------
// [menu-v2-pause] Le jeu se met en pause tant que le menu est ouvert.
//
// Le fil qui soumet les images (sceVideoOutSubmitFlip, c'est-a-dire le fil principal du
// jeu) attend ici, par tranches de 100 ms, jusqu'a la fermeture du menu. Il ne tient
// aucun verrou du menu et le menu ne lui demande rien : la seule chose partagee est le
// booleen ci-dessous, protege par le meme mutex. Un plafond de cinq minutes evite qu'un
// menu tue par Windows laisse le jeu fige pour toujours.
//
// La vraie suspension des fils invites (LibKernel::GuestPause) n'est pas appelable
// depuis ce PRX : l'implementation du shim est un bouchon qui termine le processus.
// ---------------------------------------------------------------------------
static std::mutex& menuPauseMutex() {
	static std::mutex mutex;
	return mutex;
}

static std::condition_variable& menuPauseCv() {
	static std::condition_variable cv;
	return cv;
}

extern "C" void Aps5MenuFlipGate() {
	if (!menuV2()) { return; }
	std::unique_lock<std::mutex> lock(menuPauseMutex());
	if (!g_menu_open) { return; }
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
	while (g_menu_open && !menuPreviewRuns() && std::chrono::steady_clock::now() < deadline) {
		menuPauseCv().wait_for(lock, std::chrono::milliseconds(100));
	}
}

// ---------------------------------------------------------------------------
// [menu-imgui-fenetre] WndProc de la fenetre enfant : la souris passe par le backend Win32 d'ImGui,
// le fond n'est jamais efface (la swapchain couvre tout), et la fenetre ne prend jamais le focus.
// ---------------------------------------------------------------------------
static LRESULT CALLBACK menuWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
	// [menu-imgui-thread] le contexte ImGui vit sur le fil de repeinture : ce fil-ci doit le poser
	// le temps du message, sinon le backend ne voit aucun contexte et la souris se perd.
	if (g_menu_imgui) {
		bool handled = false;
		if (g_menu_lock_ready) { EnterCriticalSection(&g_menu_lock); }
		if (g_menu_imgui && g_menu_imguictx != nullptr) {
			ImGuiContext* previous = ImGui::GetCurrentContext();
			ImGui::SetCurrentContext(g_menu_imguictx);
			handled = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp) != 0;
			ImGui::SetCurrentContext(previous);
		}
		if (g_menu_lock_ready) { LeaveCriticalSection(&g_menu_lock); }
		if (handled) { return 1; }
	}
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT ps{};
		BeginPaint(hwnd, &ps);
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;   // [menu-imgui-focus] jamais le focus clavier au menu
	case WM_NCHITTEST:
		return HTCLIENT;
	default:
		break;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

#include "../../../../ArchHud/MenuCopy.inc"
void paintMenu() {
	HWND w = g_menu;
	if (w == nullptr || IsWindow(w) == FALSE || !g_menu_open) {
		return;
	}
	HWND parent = GetParent(w);
	if (parent != nullptr) {
		RECT cl{};
		if (GetClientRect(parent, &cl) == TRUE) {
			int tw = kMenuW;
			int th = kMenuH;
			int tx = 0;
			int ty = 0;
			if (menuV2()) {
				// [menu-v2-fenetre] panneau colle a gauche, toute la hauteur : la tranche droite de la
				// fenetre reste au jeu, sans aucun compositing. 78 % de la largeur, jamais moins de 820 px.
				const int cw = cl.right - cl.left;
				const int ch = cl.bottom - cl.top;
				// [menu-conforme] toute la fenetre ; la region Windows (menuV2ApplyRegion) laisse voir le jeu
				tw = cw;
				th = ch;
				tx = 0;
				ty = 0;
			} else {
				tx = ((cl.right - cl.left) - kMenuW) / 2;
				ty = ((cl.bottom - cl.top) - kMenuH) / 2;
			}
			RECT cur{};
			POINT at{ 0, 0 };
			if (GetWindowRect(w, &cur) == TRUE) {
				at.x = cur.left;
				at.y = cur.top;
				ScreenToClient(parent, &at);
			}
			if (at.x != tx || at.y != ty ||
			    (cur.right - cur.left) != tw || (cur.bottom - cur.top) != th) {
				SetWindowPos(w, nullptr, tx, ty, tw, th,
				             SWP_NOACTIVATE | SWP_NOZORDER | (archHudEnabled() ? 0 : SWP_SHOWWINDOW));
			}
		}
	}
	RECT rc{};
	if (GetClientRect(w, &rc) == FALSE) {
		return;
	}
	const int W = rc.right - rc.left;
	const int H = rc.bottom - rc.top;
	if (W <= 0 || H <= 0) {
		return;
	}
	if (!menuDeviceInit(w)) {
		return;
	}
	if (!menuEnsureTargets(W, H)) {
		return;
	}

	// [menu-conforme-echelle] la fenetre a change de hauteur (plein ecran, redimensionnement) :
	// on reconstruit l'atlas a la nouvelle echelle, entre deux trames, sous le verrou du menu.
	if (std::fabs(menuV2ScaleOf(H) - g_v2_font_scale) > 0.02f) {
		if (g_menu_lock_ready) { EnterCriticalSection(&g_menu_lock); }
		g_menu_cache_key = 0;   // [menu-cache] atlas reconstruit
		ImGui::GetIO().Fonts->Clear();
		menuLoadFonts();
		ImGui_ImplDX11_InvalidateDeviceObjects();
		ImGui_ImplDX11_CreateDeviceObjects();
		if (g_menu_lock_ready) { LeaveCriticalSection(&g_menu_lock); }
	}

	// [menu-imgui-atlas] garde : si la texture de police a disparu (perte de device, Invalidate), on
	// la recree AVANT la trame. Sans elle, chaque primitive du menu est invisible.
	if (ImGui::GetIO().Fonts->TexID == 0) {
		ImGui_ImplDX11_CreateDeviceObjects();
		if (ImGui::GetIO().Fonts->TexID == 0) {
			std::fprintf(stderr, "[menu-imgui] pas d'atlas : trame sautee\n");
			std::fflush(stderr);
			return;
		}
	}

	if (g_menu_lock_ready) { EnterCriticalSection(&g_menu_lock); }
	// [menu-imgui-ordre] le backend plateforme passe avant le backend de rendu : il alimente
	// io.MousePos / io.DeltaTime / io.DisplaySize dont la trame a besoin.
	ImGui_ImplWin32_NewFrame();
	ImGui_ImplDX11_NewFrame();
	menuInjectPadKeys();
	{
		std::vector<MenuMouseEvent> events;
		{ const std::lock_guard<std::mutex> guard(g_menu_mouse_lock); events.swap(g_menu_mouse_events); }
		ImGuiIO& mouseIo = ImGui::GetIO();
		for (const MenuMouseEvent& e : events) {
			if (e.kind == 0) { mouseIo.AddMousePosEvent(e.x, e.y); }
			else if (e.kind == 3) { if (touchesOccupe()) { continue; } for (int k = 0; k < 4 && k < std::abs(static_cast<int>(e.y)); k++) { menuV2Step(e.y > 0.0f ? -1 : 1); } }
			else { mouseIo.AddMouseButtonEvent(0, e.kind == 1); }
		}
	}
	ImGui::NewFrame();
	ImGui::SetNextWindowPos(ImVec2(0, 0));
	ImGui::SetNextWindowSize(ImVec2(static_cast<float>(W), static_cast<float>(H)));
	const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
	                               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
	                               ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
	                               ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground;
	ImGui::Begin("##archstone", nullptr, flags);
	menuDrawFrameV2(W, H);
	ImGui::End();
	ImGui::Render();
	if (g_menu_lock_ready) { LeaveCriticalSection(&g_menu_lock); }
	menuV2ApplyRegion(w);   // [menu-conforme-region] bandeau, colonne, carte, barre du bas : le reste montre le jeu

	// [menu-cache] ARCHSTONE_MENU_CACHE (defaut 1 ; 0 = ancien comportement, copie a chaque trame).
	// L'empreinte couvre ce qui est reellement dessine (sommets, indices, rectangles, textures,
	// donc survol, animation, texte, langue) + taille, device et forme de la region. Une image
	// n'est reutilisee que si le tampon partage contient bien notre derniere publication.
	static const bool cacheOn = [] { const char* e = std::getenv("ARCHSTONE_MENU_CACHE"); return e == nullptr || e[0] != '0'; }();
	unsigned long long key = 0;
	if (cacheOn && archHudEnabled()) {
		unsigned long long h = 1469598103934665603ULL;
		auto mix = [&h](const void* d, size_t n) {
			const unsigned char* q = static_cast<const unsigned char*>(d);
			for (size_t i = 0; i < n; ++i) { h ^= q[i]; h *= 1099511628211ULL; }
		};
		const ImDrawData* dd = ImGui::GetDrawData();
		if (dd != nullptr) {
			mix(&dd->TotalVtxCount, sizeof(int)); mix(&dd->TotalIdxCount, sizeof(int));
			for (int n = 0; n < dd->CmdListsCount; ++n) {
				const ImDrawList* dl = dd->CmdLists[n];
				mix(dl->VtxBuffer.Data, size_t(dl->VtxBuffer.Size) * sizeof(ImDrawVert));
				mix(dl->IdxBuffer.Data, size_t(dl->IdxBuffer.Size) * sizeof(ImDrawIdx));
				for (int k = 0; k < dl->CmdBuffer.Size; ++k) {
					const ImDrawCmd& c2 = dl->CmdBuffer[k];
					mix(&c2.ClipRect, sizeof(c2.ClipRect)); mix(&c2.TextureId, sizeof(c2.TextureId));
					mix(&c2.VtxOffset, sizeof(c2.VtxOffset)); mix(&c2.IdxOffset, sizeof(c2.IdxOffset));
					mix(&c2.ElemCount, sizeof(c2.ElemCount));
					const void* cb = reinterpret_cast<const void*>(c2.UserCallback); mix(&cb, sizeof(cb));
				}
			}
			mix(&W, sizeof(W)); mix(&H, sizeof(H)); mix(&g_menu_device, sizeof(g_menu_device));
			RECT box{}; const int rt = GetWindowRgnBox(w, &box); mix(&rt, sizeof(rt)); mix(&box, sizeof(box));
			const int menuOpenState = g_menu_open ? 1 : 0; mix(&menuOpenState, sizeof(menuOpenState));
			key = h | 1ULL;
		}
		if (key != 0 && key == g_menu_cache_key && g_menu_cache_w == W && g_menu_cache_h == H &&
		    g_menu_cache_dev == g_menu_device) {
			const auto fr = ArchHud::read();
			if (fr.menu.width == W && fr.menu.height == H) return;   // image deja publiee, a jour
		}
	}
	const unsigned int revBefore = archHudEnabled() ? ArchHud::read().menu.revision : 0u;

	const float clear[4] = { 0x13 / 255.0f, 0x11 / 255.0f, 0x0d / 255.0f, 1.0f };
	const float clear_v2[4] = { 0.0f, 0.0f, 0.0f, 0.0f };   // [f1-orange] le jeu reste visible derriere (melange premultiplie dans PanelRenderer.inc)
	g_menu_ctx->OMSetRenderTargets(1, &g_menu_rtv, nullptr);
	g_menu_ctx->ClearRenderTargetView(g_menu_rtv, menuV2() ? clear_v2 : clear);
	ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
	if (archHudEnabled()) copyOriginalMenu(w,W,H); else g_menu_swap->Present(0, 0);   // pas de vsync : la cadence est celle du fil (60 ms)
	// [menu-cache] on ne memorise l'empreinte que si la copie a vraiment publie (revision avancee).
	if (cacheOn && archHudEnabled()) {
		const auto fr2 = ArchHud::read();
		if (key != 0 && fr2.menu.revision != revBefore && fr2.menu.width == W) {
			g_menu_cache_key = key; g_menu_cache_w = W; g_menu_cache_h = H; g_menu_cache_dev = g_menu_device;
		} else g_menu_cache_key = 0;
	}
}

static void writeMenuPause(bool open) {
	// [pause-menu] Signal pour le pilote : le menu ouvert peut demander la pause du jeu
	// (levier APS5_PAUSE_LEVER cote AgcDriver, 0 par defaut : ce fichier est alors ignore).
	{
		wchar_t p[512] = {};
		const wchar_t* lad = _wgetenv(L"LOCALAPPDATA");
		if (lad != nullptr && lad[0] != L'\0') {
			std::swprintf(p, 512, L"%ls\\Archstone\\pause.txt", lad);
			if (FILE* f = _wfopen(p, L"w")) {
				std::fprintf(f, "%d\n", open ? 1 : 0);
				std::fclose(f);
			}
		}
	}
}

void toggleMenu() {
	static bool registered = false;
	if (g_menu_open) {
		touchesAnnuler();   // [touches-f1]
		{
			// [menu-v2-pause] le fil du jeu attend dans Aps5MenuFlipGate : on le reveille ici,
			// sous le meme mutex que la lecture.
			std::lock_guard<std::mutex> guard(menuPauseMutex());
			g_menu_open = false;
		}
		writeMenuPause(false);
		menuPauseCv().notify_all();
		g_menu_cache_key = 0;   // [menu-cache] fermeture
		if (g_menu != nullptr) { ShowWindow(g_menu, SW_HIDE); }
		if (archHudEnabled()) ArchHud::hide(true); else menuDeviceShutdown();   // [f1-vif] (Fate, 23/12 17h22) tout le menu etait refabrique a chaque ouverture : garde pret, seulement cache
		std::fprintf(stderr, "[menu-imgui] ferme\n");
		std::fflush(stderr);
		return;
	}
	HWND parent = g_fps_box != nullptr ? GetParent(g_fps_box) : nullptr;
	if (parent == nullptr || IsWindow(parent) == FALSE) {
		return;
	}
	if (g_menu != nullptr && IsWindow(g_menu) != FALSE && GetParent(g_menu) != parent) {
		menuDeviceShutdown();
		DestroyWindow(g_menu);
		g_menu = nullptr;
	}
	if (!registered) {
		WNDCLASSEXW wc{};
		wc.cbSize        = sizeof(wc);
		wc.style         = CS_HREDRAW | CS_VREDRAW;
		wc.lpfnWndProc   = menuWndProc;
		wc.hInstance     = GetModuleHandleW(nullptr);
		wc.hCursor       = LoadCursorA(nullptr, IDC_ARROW);
		wc.hbrBackground = CreateSolidBrush(RGB(0x13, 0x11, 0x0d));
		wc.lpszClassName = L"ArchstoneMenuClass";
		RegisterClassExW(&wc);
		registered = true;
	}
	if (g_menu == nullptr || IsWindow(g_menu) == FALSE) {
		g_menu = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"ArchstoneMenuClass", L"",
		                         WS_CHILD | WS_CLIPSIBLINGS, 0, 0, kMenuW, kMenuH, parent, nullptr,
		                         GetModuleHandleW(nullptr), nullptr);
	}
	if (g_menu == nullptr) {
		return;
	}
	static bool firstOpen = true;
	if (firstOpen) {
		g_menu_page = 0;
		int count = 0;
		const auto* rows = menuV2Page(0, &count);
		g_menu_row = menuV2FirstRow(rows, count);
		firstOpen = false;
	}
	g_menu_cache_key = 0;   // [menu-cache] premiere ouverture / reouverture
	g_menu_open = true;
	if (!archHudEnabled()) ShowWindow(g_menu, SW_SHOW);
	if (!menuDeviceInit(g_menu)) {
		g_menu_open = false;
		ShowWindow(g_menu, SW_HIDE);
		return;
	}
	if (g_menu_imguictx != nullptr) { ImGui::SetCurrentContext(g_menu_imguictx); ImGui::GetIO().ClearInputKeys(); ImGui::GetIO().ClearEventsQueue(); }   // [f1-vif]
	paintMenu();
	std::fprintf(stderr, "[menu-imgui] ouvert (page %d)\n", g_menu_page);
	std::fflush(stderr);
	writeMenuPause(true);
}

// [fps-ecran] 150x62 collee au coin haut droit de la fenetre du jeu.
HWND ensureFpsBox(HWND parent) {
	if (parent == nullptr || IsWindow(parent) == FALSE) {
		return nullptr;   // [boite-fenetre] sans parent, Windows en fait une vraie fenetre decoree
	}
	if (g_fps_box != nullptr && IsWindow(g_fps_box) != FALSE) {
		if (GetParent(g_fps_box) == parent) {
			return g_fps_box;
		}
		DestroyWindow(g_fps_box);   // [boite-fenetre] le jeu a recree sa fenetre : on repart propre
		g_fps_box = nullptr;
	}
	RECT client{};
	if (GetClientRect(parent, &client) == FALSE) {
		return nullptr;
	}
	const int w = 250;
	const int h = 86;
	const int x = (client.right - client.left) - w - 16;
	const int y = 14;
	static const wchar_t* kClass = L"ArchstoneFpsBoxClass";
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW wc{};
		wc.cbSize        = sizeof(wc);
		wc.style         = CS_HREDRAW | CS_VREDRAW;
		wc.lpfnWndProc   = DefWindowProcW;
		wc.hInstance     = GetModuleHandleW(nullptr);
		wc.hCursor       = LoadCursorA(nullptr, IDC_ARROW);
		wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 0));   // [boite-fenetre] le noir est la cle
		wc.lpszClassName = kClass;
		RegisterClassExW(&wc);
		registered = true;
	}
	g_fps_box = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClass, L"", WS_CHILD | (archHudEnabled()?0:WS_VISIBLE) | WS_CLIPSIBLINGS, x, y, w, h,
	                            parent, nullptr, GetModuleHandleW(nullptr), nullptr);
	// [fps-longshot] pas de plaque : le noir pur devient transparent sur ce qui est dessous
	SetWindowLongW(g_fps_box, GWL_EXSTYLE,
	               GetWindowLongW(g_fps_box, GWL_EXSTYLE) | WS_EX_LAYERED | WS_EX_TRANSPARENT);
	g_fps_force = true;   // plaque translucide : UpdateLayeredWindow dans paintFpsBox
	paintFpsBox();
	// [fps-thread] la boucle SDL ne dispatche pas WM_TIMER pour cette fenetre : un fil dedie
	// repeint la boite toutes les 200 ms. Il s'arrete des que la fenetre disparait.
	static std::thread painter;
	if (!painter.joinable()) {
		painter = std::thread([] {
			bool f1_down = false, f2_down = false;
			for (;;) {
				// [menu-pompe] Ce fil cree la fenetre du menu (toggleMenu) : il en est le proprietaire et doit
				// traiter ses messages. Sans pompe, un message synchrone de Windows vers le menu (focus,
				// alt-tab, redimensionnement, DXGI) bloquait le fil de presentation pour toujours : plus de
				// flip, tampon jamais libere, le jeu gelait (gel du 05/12, fil 12144 dans win32u).
				{
					const ULONGLONG until = GetTickCount64() + 60;   // [latence] 60 ms par tour, comme avant
					for (;;) {
						MSG m{};
						while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE) != FALSE) {
							TranslateMessage(&m);
							DispatchMessageW(&m);
						}
						const ULONGLONG now = GetTickCount64();
						if (now >= until) { break; }
						MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(until - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
					}
				}
				HWND h = g_fps_box;
				if (h == nullptr || IsWindow(h) == FALSE) {
					break;
				}
				// [fps-presets] F1 (ou Inser) fait defiler les presets, F2 bascule la generation
				static const bool loadedPc=[]{
					g_key=ArchSettings::read("ARCH_KEY",0,2);
					g_menuSize=ArchSettings::read("ARCH_SIZE",1,2);
					g_compact=ArchSettings::read("ARCH_COMPACT",1,1);
					g_pages=ArchSettings::read("ARCH_PAGES",1,1);
					return true;
				}();
				(void)loadedPc;
				loadOverlayConfig();   // [gen-images] reglage du joueur publie des le depart, compteur affiche ou non
				// [relecture-0114] GetAsyncKeyState lit le clavier de tout Windows : F2 dans l'explorateur changeait la generation
				// d'images. Les touches n'agissent que si une fenetre du jeu (ou de son menu) est devant.
				DWORD      proprio = 0;
				const HWND dessus  = GetForegroundWindow();
				if (dessus != nullptr) { GetWindowThreadProcessId(dessus, &proprio); }
				const bool devant = proprio == GetCurrentProcessId();
				const bool now1 = devant && (GetAsyncKeyState(VK_F1) & 0x8000) != 0;
				const bool now2 = devant && (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
				if (now1 && !f1_down && !menuV2()) {   // [menu-v2] F1 ouvre le menu v2
					g_level = (g_level + 1) % 5;
					resizeFpsBox();
					saveOverlayConfig();
					std::fprintf(stderr, "[fps-presets] preset %d\n", g_level);
					std::fflush(stderr);
				}
				if (now2 && !f2_down) {
					static int fg_last = 0;   // F2 : coupe, puis remet le dernier choix (DLSS x2 si la carte le permet, sinon FSR 3)
					if (g_fg) { fg_last = g_fg; g_fg = 0; }
					else { g_fg = fg_last ? fg_last : (fgChoices() > 2 ? 2 : 1); if (g_fg < 7 && g_fg >= fgChoices()) { g_fg = 1; } }
					fgPublish();
					saveOverlayConfig();
					std::fprintf(stderr, "[fps-presets] generation d'images : mode %d\n", g_fg);
					std::fflush(stderr);
				}
				f1_down = now1;
				f2_down = now2;
				// [menu-jeu] F3 ouvre le menu ; les fleches y circulent et reglent la ligne choisie
				static bool f3_down = false;
				const bool now3 = devant && (GetAsyncKeyState(VK_F3) & 0x8000) != 0;
				if (now3 && !f3_down && (g_key==1 || !menuV2())) {
					toggleMenu();
				}
				f3_down = now3;

				// [menu-v2-touches] Echap / F1 / Inser ouvrent la v2 (manette : Start+Select ou Guide,
				// pompee par menuPumpGamepad). Au levier 0, ce bloc ne fait rien du tout.
								static bool esc_down = false, ins_down = false, f1_down_v2 = false;
				const bool esc = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
				const bool ins = devant && (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
				const bool f1  = devant && (GetAsyncKeyState(VK_F1) & 0x8000) != 0;
				// (Claude 21/12 00h36, Fate) Echap retire : il ouvre aussi le menu du jeu. F1 / Inser / Start+Select restent.
				if ((ins && !ins_down && g_key==2) || (f1 && !f1_down_v2 && g_key==0)) { toggleMenu(); }
				esc_down = esc; ins_down = ins; f1_down_v2 = f1;
			
				// [menu-test] meme bascule par fichier : outil de mise au point a distance
				{
					wchar_t flag[MAX_PATH] = {};
					if (GetEnvironmentVariableW(L"LOCALAPPDATA", flag, MAX_PATH) > 0) {
						std::swprintf(flag + wcslen(flag), MAX_PATH - wcslen(flag), L"\\Archstone\\menu.txt");
						if (GetFileAttributesW(flag) != INVALID_FILE_ATTRIBUTES) {
							DeleteFileW(flag);
							toggleMenu();
						}
					}
				}
				menuPumpGamepad();
				// [menu-test-upscaler] (Claude 20/12) : preuve en partie de la bascule DLSS <-> FSR et du filtrage
				// anisotrope SANS clavier. ARCHSTONE_TEST_UPSCALER=1 ; 0/absent = inerte. Fichiers lus puis effaces :
				// %LOCALAPPDATA%\Archstone\upscaler.txt (0 = DLSS, 1 = FSR) et aniso.txt (0 = Jeu .. 4 = 16x).
				// Meme effet que les lignes du menu (APS5_UPSCALER_CHOICE / ARCH_ANISO), avec une ligne de journal.
				{
					static const bool testUp = [] { char v[4] {}; return GetEnvironmentVariableA("ARCHSTONE_TEST_UPSCALER", v, sizeof(v)) == 1 && v[0] == '1'; }();
					static int testTick = 0;
					if (testUp && (++testTick % 30) == 0) {
						wchar_t base[MAX_PATH] = {};
						const auto len = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
						if (len > 0 && len < MAX_PATH - 40) {
							const auto readDigit = [&](const wchar_t* name) -> int {
								const std::wstring path = std::wstring(base) + L"\\Archstone\\" + name;
								FILE* f = _wfopen(path.c_str(), L"rb");
								if (f == nullptr) return -1;
								char c[4] {};
								const size_t n = std::fread(c, 1, 1, f);
								std::fclose(f);
								DeleteFileW(path.c_str());
								return (n == 1 && c[0] >= '0' && c[0] <= '9') ? c[0] - '0' : -1;
							};
							const int up = readDigit(L"upscaler.txt");
							if (up >= 0 && up <= 2) {   // 2 = Natif (TAA)
								if (FsrLive::Write("APS5_UPSCALER_CHOICE", up)) {
									if (up < 2) g_live_upscaler = up;
									if (up == 0 ? FsrLive::Read("APS5_SL_MODE", 0) : up == 1 ? FsrLive::Read("APS5_FSR_MODE", 0) : int(taaLive())) demanderTaille(true);   // [modes]
								}
								std::fprintf(stderr, "[menu-test] reconstruction demandee = %s (both=%d hot=%d)\n", up == 2 ? "TAA" : up ? "FSR" : "DLSS",
								             FsrLive::Read("APS5_UPSCALER_BOTH", 0), FsrLive::Read("ARCHSTONE_HOT_SWITCH", 0));
								std::fflush(stderr);
							}
							const int mode = readDigit(L"mode.txt");   // [modes] mode du traitement en cours, numeros de ModesUpscaling.hpp
							if (mode >= 0 && mode < ModesUpscaling::Nombre) {
								const bool fsr = FsrLive::Read("APS5_UPSCALER_CHOICE", 0) == 1;
								FsrLive::Write(fsr ? "APS5_FSR_MODE" : "APS5_SL_MODE", mode);
								SetEnvironmentVariableA(fsr ? "APS5_FSR_PENDING" : "APS5_SL_PENDING", nullptr);
								manualLiveHeight.store(0);
								demanderTaille(mode != 0);
								std::fprintf(stderr, "[menu-test] mode %s = %d\n", fsr ? "FSR" : "DLSS", mode);
								std::fflush(stderr);
							}
							const int sortieEssai = readDigit(L"sortie-direct.txt");   // [sortie-direct] numero dans kV2ResId
							if (sortieEssai >= 0 && sortieEssai < kV2ResCount) {
								g_v2_res = sortieEssai;
								menuV2PcApply(&g_v2_res);
							}
							const int modele = readDigit(L"modele.txt");
							if (modele >= 0 && modele < ModesUpscaling::NombreModeles) {
								FsrLive::Write("APS5_DLSS_PRESET", modele);
								std::fprintf(stderr, "[menu-test] modele DLSS = %d\n", modele);
								std::fflush(stderr);
							}
							const int js = readDigit(L"jitter.txt");
							if (js >= 0 && js <= 3) {
								FsrLive::Write("ARCHSTONE_JITTER_SIGN", js);
								std::fprintf(stderr, "[menu-test] signe du jitter = %d (0 PSSR, 1 X inverse, 2 Y inverse, 3 les deux)\n", js);
								std::fflush(stderr);
							}
							const int ms = readDigit(L"mv.txt");
							if (ms >= 0 && ms <= 3) {
								FsrLive::Write("ARCHSTONE_MV_SIGN", ms);
								std::fprintf(stderr, "[menu-test] signe des vecteurs de mouvement = %d (0 PSSR, 1 X inverse, 2 Y inverse, 3 les deux)\n", ms);
								std::fflush(stderr);
							}
							// (Claude 20/12) leviers de reconstruction : vecteurs avec jitter, ampleur du jitter, exposition DLSS
							const struct { const wchar_t* file; const char* env; int max; const char* what; } levers[] = {
								{L"mvjit.txt", "ARCHSTONE_MV_JITTERED", 1, "vecteurs avec jitter (0 non, 1 oui)"},
								{L"jscale.txt", "ARCHSTONE_JITTER_SCALE", 4, "ampleur du jitter (0 x1, 1 x0,5, 2 x2, 3 x2/3, 4 x1,5)"},
								{L"mvscale.txt", "ARCHSTONE_MV_SCALE", 2, "echelle des vecteurs de mouvement (0 x1, 1 x2/3, 2 x1,5)"},
								{L"dlssreset.txt", "ARCHSTONE_DLSS_RESET", 9, "remise a zero de l'historique DLSS (jeton)"},
								{L"expo.txt", "ARCHSTONE_DLSS_EXPOSURE", 2, "exposition DLSS (0 jeu, 1 auto, 2 LDR)"}};
							for (const auto& lv : levers) {
								const int v = readDigit(lv.file);
								if (v >= 0 && v <= lv.max) {
									FsrLive::Write(lv.env, v);
									std::fprintf(stderr, "[menu-test] %s = %d\n", lv.what, v);
									std::fflush(stderr);
								}
							}
							const int af = readDigit(L"aniso.txt");
							if (af >= 0 && af <= 4) {
								FsrLive::Write("ARCH_ANISO", af);
								std::fprintf(stderr, "[menu-test] filtrage anisotrope = %d (0 Jeu, 1 2x, 2 4x, 3 8x, 4 16x)\n", af);
								std::fflush(stderr);
							}
						}
					}
				}
				// Isolated same-mode test. Use the normal menu controls, never system input.
				static const bool probeMenu = FsrLive::Read("APS5_SAME_MODE_TEST",0)==1 && SameMode::word();
				if (probeMenu) {
					static int pass=0, ticks=0;
					if (ticks && --ticks==0) {
						if (g_menu_open) toggleMenu();
						++pass;
					} else if (!ticks && pass<2 && !g_menu_open) {
						wchar_t root[MAX_PATH]{};
						const auto len=GetEnvironmentVariableW(L"LOCALAPPDATA",root,MAX_PATH);
						if (len && len<MAX_PATH) {
							const bool high=FsrLive::Read("APS5_TEST_HIGH",0)==1;
							const auto path=std::wstring(root)+(pass ? L"\\test-1080.txt" : high ? L"\\test-1440.txt" : L"\\test-900.txt");
							if (GetFileAttributesW(path.c_str())!=INVALID_FILE_ATTRIBUTES) {
								toggleMenu();
								int count=0;
								const auto* rows=menuV2Page(g_menu_page,&count);
								if (g_menu_open && g_menu_page==0 && rows && liveSizeFunction() &&
								    g_v2_rendu==(pass ? (high ? 17 : 11) : 12)) {
									for(int n=0;n<count && g_menu_row>=0 && g_menu_row<count &&
									    rows[g_menu_row].value!=&g_v2_rendu;++n) menuStepRow(1);
									if(g_menu_row>=0 && g_menu_row<count && rows[g_menu_row].value==&g_v2_rendu)
										menuAdjust((pass ? -1 : 1)*(high ? -1 : 1));
								}
								std::fprintf(stderr,"[essai-menu] ouvert=%d page=%d ligne=%d choix=%d demande=%u\n",
								    int(g_menu_open.load()),g_menu_page,g_menu_row,g_v2_rendu,manualLiveHeight.load());
								std::fflush(stderr);
								ticks=high ? 60 : 12;
							}
						}
					}
				}
				// [icones-jeu] + [menu-natif] pont processus (immunise contre le patcher NID)
				{
					static int s_last_pm = -1;
					const int k = g_pad_kind.load(std::memory_order_relaxed);
					const int pm = !Aps5MenuLastInputPad() ? 2 : ((k == 1 || k == 2) ? 0 : 1);
					if (pm != s_last_pm) {
						s_last_pm = pm;
						SetEnvironmentVariableA("ARCHSTONE_PROMPT_MODE", pm == 0 ? "0" : pm == 1 ? "1" : "2");
					}
					char gm[8] {};
					g_menu_cover_native = (GetEnvironmentVariableA("ARCHSTONE_GAME_MENU", gm, sizeof(gm)) > 0 && gm[0] == '1');
				}
				if (g_menu_open) {
					static bool k_up = false, k_dn = false, k_lf = false, k_rt = false, k_q = false, k_e = false, k_ok = false;
					const bool u = (GetAsyncKeyState(VK_UP) & 0x8000) != 0;
					const bool d = (GetAsyncKeyState(VK_DOWN) & 0x8000) != 0;
					const bool l = (GetAsyncKeyState(VK_LEFT) & 0x8000) != 0;
					const bool r = (GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0;
					const bool q = (GetAsyncKeyState(0x51) & 0x8000) != 0;   // Q
					const bool e = (GetAsyncKeyState(0x45) & 0x8000) != 0;   // E
					const bool ok = ((GetAsyncKeyState(VK_RETURN) | GetAsyncKeyState(VK_SPACE)) & 0x8000) != 0;
					// [menu-v2-touches] memes touches pour les deux interfaces : menuStepRow / menuAdjust /
					// menuTabStep savent laquelle est active. Rien ne change quand le levier est a 0.
					if (!touchesOccupe()) {   // [touches-f1]
					if (q && !k_q) { menuTabStep(-1); }
					if (e && !k_e) { menuTabStep(1); }
					if (u && !k_up) { menuStepRow(-1); }
					if (d && !k_dn) { menuStepRow(1); }
					if (l && !k_lf) { menuAdjust(-1); }
					if (r && !k_rt) { menuAdjust(1); }
					if (ok && !k_ok) { menuValider(); }
					}
					k_up = u; k_dn = d; k_lf = l; k_rt = r; k_q = q; k_e = e; k_ok = ok;
				}
				// [menu-imgui] le menu se peint a chaque tick du fil (60 ms), jamais dans la boucle du jeu
				if (g_menu_open) { paintMenu(); }
				if (g_fps_under_menu != g_menu_open) { g_fps_under_menu = g_menu_open; g_fps_force = true; }
				paintFpsBox();
			}
		});
		painter.detach();
	}
	std::fprintf(stderr, "[fps-ecran] boite FPS posee (%dx%d a %d,%d)\n", w, h, x, y);
	std::fflush(stderr);
	return g_fps_box;
}



void copyWide(wchar_t* out, int count, const wchar_t* text) {
	if (out == nullptr || count <= 0) {
		return;
	}
	int at = 0;
	if (text != nullptr) {
		for (; at < count - 1 && text[at] != L'\0'; at++) {
			out[at] = text[at];
		}
	}
	out[at] = L'\0';
}

void widenTo(wchar_t* out, int count, const char* utf8) {
	if (out == nullptr || count <= 0) {
		return;
	}
	out[0] = L'\0';
	if (utf8 == nullptr || utf8[0] == '\0') {
		return;
	}
	const int size = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
	if (size <= 1) {
		return;
	}
	const int room = size < count ? size : count;
	MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, room);
	out[room - 1] = L'\0';
}

void narrowTo(char* out, int count, const wchar_t* text) {
	if (out == nullptr || count <= 0) {
		return;
	}
	out[0] = '\0';
	if (text == nullptr || text[0] == L'\0') {
		return;
	}
	const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
	if (size <= 1) {
		return;
	}
	const int room = size < count ? size : count;
	WideCharToMultiByte(CP_UTF8, 0, text, -1, out, room, nullptr, nullptr);
	out[room - 1] = '\0';
}

// Levier : AUTOMATIQUE. Sans aucun reglage, ni variable ni fichier, le panneau s'affiche des que la
// precompilation publie un avancement et s'efface au premier flip. APS5_SHADER_SCREEN=0 (ou la ligne
// "shader-screen 0" d'APS5_TUNE_FILE) le coupe : c'est la seule facon de l'eteindre, le defaut est ON.
bool leverOn() {
	if (const char* value = std::getenv("APS5_SHADER_SCREEN"); value != nullptr) {
		return std::atoi(value) != 0;
	}
	const char* path = std::getenv("APS5_TUNE_FILE");
	if (path == nullptr || path[0] == '\0') {
		return true;
	}
	std::FILE* file = std::fopen(path, "rb");
	if (file == nullptr) {
		return true;
	}
	bool found = false;
	bool on    = true;
	char line[512];
	while (std::fgets(line, sizeof(line), file) != nullptr) {
		char name[64] = {};
		int  value    = 0;
		if (std::sscanf(line, "%63s %d", name, &value) != 2) {
			continue;
		}
		if (std::strcmp(name, "shader-screen") == 0) {
			found = true;
			on    = value != 0;
			break;
		}
	}
	std::fclose(file);
	return found ? on : true;
}

void defaultTexts(Texts& texts) {
	copyWide(texts.title, TextCount, L"Preparing");
	copyWide(texts.counter, TextCount, L"{done} / {total}  ({percent} %)");
	copyWide(texts.detail, TextCount, L"{seconds} s  -  {pipelines} pipelines, {shaders} shaders left");
}

// Ouvre archstone-progress.txt au premier emplacement qui existe : APS5_SHADER_PROGRESS_TEXT, puis le
// dossier de l'executable, puis le dossier des leviers (APS5_LEVER_DIR ou liaison). Le lanceur peut
// donc ecrire le fichier a cote du jeu ou dans liaison sans que le moteur ait a le savoir.
std::FILE* openTexts(char* path, std::size_t size) {
	if (const char* configured = std::getenv("APS5_SHADER_PROGRESS_TEXT");
	    configured != nullptr && configured[0] != '\0') {
		std::snprintf(path, size, "%s", configured);
		if (std::FILE* file = std::fopen(path, "rb"); file != nullptr) { return file; }
	}
	if (const char* base = SDL_GetBasePath(); base != nullptr) {
		std::snprintf(path, size, "%sarchstone-progress.txt", base);
		if (std::FILE* file = std::fopen(path, "rb"); file != nullptr) { return file; }
	}
	const char* dir = std::getenv("APS5_LEVER_DIR");
	std::snprintf(path, size, "%s\\archstone-progress.txt", dir != nullptr && dir[0] != '\0' ? dir : LeverDirDefault);
	return std::fopen(path, "rb");
}

// Trois lignes UTF-8 : titre, compteur, detail. Fichier absent ou ligne vide : defaut.
void loadTexts() {
	auto& s = state();
	defaultTexts(s.texts);
	char path[512] = {};
	std::FILE* file = openTexts(path, sizeof(path));
	if (file == nullptr) {
		return;
	}
	char lines[3][512] = {};
	int  count         = 0;
	while (count < 3 && std::fgets(lines[count], sizeof(lines[0]), file) != nullptr) {
		char* end = lines[count];
		while (*end != '\0' && *end != '\r' && *end != '\n') {
			end++;
		}
		*end = '\0';
		if (lines[count][0] != '\0') {
			count++;
		}
	}
	std::fclose(file);
	if (count > 0) {
		widenTo(s.texts.title, TextCount, lines[0]);
	}
	if (count > 1) {
		widenTo(s.texts.counter, TextCount, lines[1]);
	}
	if (count > 2) {
		widenTo(s.texts.detail, TextCount, lines[2]);
	}
}

// Remplace {done} {total} {percent} {seconds} {pipelines} {shaders} sans allocation.
void renderInto(const wchar_t* pattern, const SharedBlock& block, std::uint32_t percent, wchar_t* out, int count) {
	if (out == nullptr || count <= 0) {
		return;
	}
	int written = 0;
	const auto put = [&](const wchar_t* text) {
		for (int at = 0; text[at] != L'\0' && written < count - 1; at++) {
			out[written++] = text[at];
		}
	};
	for (const wchar_t* cursor = pattern; cursor != nullptr && *cursor != L'\0';) {
		if (*cursor != L'{') {
			wchar_t one[2] = {*cursor++, L'\0'};
			put(one);
			continue;
		}
		const wchar_t* close = cursor + 1;
		while (*close != L'\0' && *close != L'}') {
			close++;
		}
		if (*close != L'}') {
			put(cursor);
			break;
		}
		const int   nameLength = static_cast<int>(close - cursor - 1);
		wchar_t     name[24]   = {};
		const int   copy       = nameLength < 23 ? nameLength : 23;
		for (int at = 0; at < copy; at++) {
			name[at] = cursor[1 + at];
		}
		wchar_t number[32] = {};
		if (std::wcscmp(name, L"done") == 0) {
			std::swprintf(number, 32, L"%u", block.done);
		} else if (std::wcscmp(name, L"total") == 0) {
			std::swprintf(number, 32, L"%u", block.total);
		} else if (std::wcscmp(name, L"percent") == 0) {
			std::swprintf(number, 32, L"%u", percent);
		} else if (std::wcscmp(name, L"seconds") == 0) {
			std::swprintf(number, 32, L"%u", block.elapsed_ms / 1000);
		} else if (std::wcscmp(name, L"pipelines") == 0) {
			std::swprintf(number, 32, L"%u", block.pipelines_left);
		} else if (std::wcscmp(name, L"shaders") == 0) {
			std::swprintf(number, 32, L"%u", block.shaders_left);
		} else {
			put(cursor);
			cursor = close + 1;
			continue;
		}
		put(number);
		cursor = close + 1;
	}
	out[written] = L'\0';
}

bool readBlock(SharedBlock& out) {
	auto& s = state();
	if (s.view == nullptr) {
		if (s.mapping == nullptr) {
			s.mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, SharedName);
			if (s.mapping == nullptr) {
				return false;
			}
		}
		s.view = static_cast<const SharedBlock*>(MapViewOfFile(s.mapping, FILE_MAP_READ, 0, 0, sizeof(SharedBlock)));
		if (s.view == nullptr) {
			return false;
		}
	}
	const SharedBlock* shared = s.view;
	for (int attempt = 0; attempt < 8; attempt++) {
		const std::uint32_t before = shared->seq;
		std::atomic_thread_fence(std::memory_order_acquire);
		if ((before & 1u) != 0) {
			continue;
		}
		std::memcpy(&out, shared, sizeof(SharedBlock));
		std::atomic_thread_fence(std::memory_order_acquire);
		if (shared->seq != before) {
			continue;
		}
		return out.magic == SharedMagic && out.version == SharedVersion;
	}
	return false;
}

void drawText(HDC dc, HFONT font, const wchar_t* text, const RECT& area, COLORREF color) {
	if (text == nullptr || text[0] == L'\0') {
		return;
	}
	const HGDIOBJ previous = SelectObject(dc, font);
	SetTextColor(dc, color);
	RECT target = area;
	DrawTextW(dc, text, -1, &target, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
	SelectObject(dc, previous);
}


// [archstone-screen] Reprise FIDELE de liaison/archstone-maquette/Loading.html dans la fenetre du
// jeu : meme fond (degrade radial + brouillard + vignettage), meme embleme (SVG de la maquette
// rasterise en 264x264 et embarque ici), meme titre Cinzel interlettre, meme barre de 4 px avec
// son halo, memes libelles, meme phrase et meme citation du bas. Le dessin se fait dans un DIB
// 32 bits : ce que GDI ne sait pas faire (degrade, brouillard, vignettage, halo) est ecrit pixel
// par pixel, le texte reste en GDI.
#include "LoadingScreen.h"

namespace {

constexpr int kDesignW = 1280;
constexpr int kDesignH = 800;

inline unsigned char clamp8(double v) {
	return static_cast<unsigned char>(v < 0.0 ? 0.0 : (v > 255.0 ? 255.0 : v));
}

inline unsigned char* pixelAt(unsigned char* base, int pitch, int x, int y) {
	return base + static_cast<std::ptrdiff_t>(y) * pitch + static_cast<std::ptrdiff_t>(x) * 4;
}

inline void blend(unsigned char* dst, double r, double g, double b, double a) {
	if (a <= 0.0) {
		return;
	}
	dst[0] = clamp8(dst[0] * (1.0 - a) + b * a);
	dst[1] = clamp8(dst[1] * (1.0 - a) + g * a);
	dst[2] = clamp8(dst[2] * (1.0 - a) + r * a);
	dst[3] = 255u;
}

inline double hash01(int x, int y) {
	unsigned int h = static_cast<unsigned int>(x) * 374761393u + static_cast<unsigned int>(y) * 668265263u;
	h = (h ^ (h >> 13)) * 1274126177u;
	h ^= h >> 16;
	return static_cast<double>(h & 0xFFFFFFu) / 16777215.0;
}

// brouillard : valeur lissee sur une grille grossiere, comme la turbulence feTurbulence de la maquette
double fogAt(double x, double y) {
	const double gx = x * 0.035;
	const double gy = y * 0.09;
	const int    ix = static_cast<int>(std::floor(gx));
	const int    iy = static_cast<int>(std::floor(gy));
	const double fx = gx - ix;
	const double fy = gy - iy;
	const double sx = fx * fx * (3.0 - 2.0 * fx);
	const double sy = fy * fy * (3.0 - 2.0 * fy);
	const double a = hash01(ix, iy);
	const double b = hash01(ix + 1, iy);
	const double c = hash01(ix, iy + 1);
	const double d = hash01(ix + 1, iy + 1);
	const double top    = a + (b - a) * sx;
	const double bottom = c + (d - c) * sx;
	return top + (bottom - top) * sy;
}

// dessine la colonne de la maquette dans un DIB ; renvoie la hauteur totale de la colonne
struct Layout {
	double scale;
	double originX;
	double originY;
	double columnTop;
};

// [archstone-screen] La maquette n'est pas un canevas fixe 1280x800 : sa colonne fait 620 px de
// large et se centre dans la fenetre. Mise a l'echelle sur la SEULE largeur (donc la barre occupe
// toujours ~48 % de la fenetre comme dans Loading.html) et colonne centree sur la hauteur reelle.
// Avant, l'echelle prenait le minimum largeur/hauteur : sur une fenetre large, tout retrecissait et
// flottait au milieu (embleme et barre 11 % plus petits que la maquette).
constexpr double kColumnH = 307.0;   // embleme 132 + ecart 44 + titre 31 + ecart 22 + barre+libelles 36 + ecart 22 + phrase 20

Layout computeLayout(int width, int height) {
	Layout l{};
	l.scale     = std::clamp(static_cast<double>(width) / kDesignW, 1.0, 2.0);
	l.originX   = (width - kDesignW * l.scale) / 2.0;
	l.originY   = (height - kDesignH * l.scale) / 2.0;
	l.columnTop = (height - kColumnH * l.scale) / 2.0;
	return l;
}

// Attente de la premiere image du jeu : le compte est complet mais rien n'est encore presente.
// La barre passe alors en balayage (jamais figee a 100 %).
int           g_complete_ticks = 0;
// [panneau-premiere-image] vrai des le premier flip du guest (pose par la boucle VideoOut).
std::atomic<bool> g_first_flip{false};
// [panneau-sortie] (Claude 14/12) moment du premier flip du guest (ms, horloge nowMs) : si le jeu
// presente deja des images, le panneau ne doit pas rester des minutes a 99 % pour des shaders que
// la scene n'utilise pas encore (vu le 14/12 : 1750/1829, son du Nexus, panneau fige).
std::atomic<std::uint64_t> g_first_flip_ms{0};
// [prepare-dabord] (Fate, 22/12 22h19 : on entend le jeu avant la fin du chargement) Le jeu tournait 10 a 14 s derriere l'ecran de
// chargement. Il attend maintenant a sa toute premiere image, comme en pause F1, que la preparation soit finie. Une seule fois ; il est
// libere si la preparation n'avance plus pendant 4 s, et au bout de 60 s dans tous les cas. ARCHSTONE_PREPARE_DABORD=0 : comme avant.
std::atomic<bool>          g_prep_finie{false};
std::atomic<std::uint64_t> g_sortie_noir{0};   // [fondu-2312] (video de Fate, 23/12 16h06) l'ecran de chargement redescend au noir avant l'image du jeu, au lieu d'etre coupe
std::atomic<std::uint64_t> g_prep_compte{0}, g_prep_change{0};   // travail fait, et instant du dernier progres
std::atomic<int>           g_porte{0};                           // 0 jamais atteinte, 1 le jeu attend, 2 passe
bool prepareDabord() {
	static const bool on = [] { const char* v = std::getenv("ARCHSTONE_PREPARE_DABORD"); return v == nullptr || v[0] != '0'; }();
	return on;
}
// [panneau-memoire] Dernier bloc publie valide : le publieur ecrit par rafales, et entre deux
// rafales le bloc partage est vide. Sans memoire, le panneau se repeignait sans compteurs.
SharedBlock   g_last_block{};
bool          g_waiting = false;
std::uint32_t g_sweep   = 0;

}   // namespace

// [panneau-enfant] Peindre avec GetDC/BitBlt sur le HWND du jeu touchait la surface de la
// swapchain : le jeu n'arrivait jamais a sa premiere image (frames=0 pendant 120 s). On peint
// desormais dans une fenetre ENFANT couvrant la zone cliente : elle possede son propre DC, le
// HWND du jeu n'est jamais peint, la swapchain n'est donc plus bloquee. L'ecran de chargement
// s'affiche ainsi DANS la fenetre du jeu, puis la fenetre enfant est detruite a la premiere image.
HWND g_overlay = nullptr;

HWND ensureOverlay(HWND parent) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = fpsBoxProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.hCursor       = LoadCursorA(nullptr, IDC_ARROW);
        wc.hbrBackground = CreateSolidBrush(RGB(8, 7, 6));
        wc.lpszClassName = L"ArchstoneShaderOverlayWnd";
        if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            std::fprintf(stderr, "[panneau-enfant] RegisterClassEx KO (%lu)\n",
                         static_cast<unsigned long>(GetLastError()));
            return nullptr;
        }
        registered = true;
    }
    RECT client{};
    if (GetClientRect(parent, &client) == FALSE) {
        return nullptr;
    }
    const int w = client.right - client.left;
    const int h = client.bottom - client.top;
    if (g_overlay != nullptr && IsWindow(g_overlay)) {
        SetWindowPos(g_overlay, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return g_overlay;
    }
    g_overlay = CreateWindowExW(0, L"ArchstoneShaderOverlayWnd", L"", WS_CHILD | WS_VISIBLE, 0, 0, w, h,
                                parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (g_overlay == nullptr) {
        std::fprintf(stderr, "[panneau-enfant] CreateWindowEx KO (%lu)\n",
                     static_cast<unsigned long>(GetLastError()));
        return nullptr;
    }
    std::fprintf(stderr, "[panneau-enfant] fenetre de preparation posee sur le jeu (%dx%d)\n", w, h);
    std::fflush(stderr);
    return g_overlay;
}

void destroyOverlay() {
    if (g_overlay != nullptr && IsWindow(g_overlay)) {
        DestroyWindow(g_overlay);
        std::fprintf(stderr, "[panneau-enfant] fenetre de preparation detruite\n");
        std::fflush(stderr);
    }
    g_overlay = nullptr;
}
// [passage-2212] Le lanceur cree deux signaux : « le jeu est pret » et « le lanceur est parti ». Sans lanceur, rien n'est attendu.
void attendreLanceur() {
	static bool fait = false;
	if (fait) { return; }
	fait              = true;
	const HANDLE pret  = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\ArchstoneJeuPret");
	const HANDLE parti = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\ArchstoneLanceurParti");
	if (pret != nullptr && parti != nullptr) {
		std::fprintf(stderr, "[passage] ecran pret, le lanceur s'efface\n");
		SetEvent(pret);
		(void)WaitForSingleObject(parti, 1200);
	}
	if (pret != nullptr) { CloseHandle(pret); }
	if (parti != nullptr) { CloseHandle(parti); }
}
// [chargement-2212] decor en memoire, seule la barre est redessinee (voir LoadingScreen.h). L'ancien ecran est dans .bak-chargement.
void paintProgress(HWND hwnd, const SharedBlock& block, std::uint32_t percent) {
	RECT client{};
	if (GetClientRect(hwnd, &client) == FALSE) { return; }
	HDC dc = GetDC(hwnd);
	if (dc == nullptr) { return; }
	static LoadingScreen::Painter painter;
	painter.Fonts({kV2CinzelBold, sizeof(kV2CinzelBold)}, {kV2InterMedium, sizeof(kV2InterMedium)}, {kV2InterBold, sizeof(kV2InterBold)});
	const std::uint64_t now = nowMs();
	LoadingScreen::State state;
	state.percent         = g_shown_percent >= 0.0 && std::abs(g_shown_percent - percent) <= 1.0 ? g_shown_percent : static_cast<double>(percent);
	state.waiting         = g_waiting;
	state.french          = V2French();
	state.shaders_done    = block.shaders_done;
	state.shaders_total   = block.shaders_total;
	state.pipelines_done  = block.pipelines_done;
	state.pipelines_total = block.pipelines_total;
	state.time            = static_cast<double>(now % 3600000u) / 1000.0;
	// Temps restant : cadence reelle des 12 dernieres secondes, rien d'ecrit tant qu'elle n'est pas connue.
	static std::array<std::pair<std::uint64_t, double>, 12> samples{};
	static std::size_t taken = 0;
	if (taken == 0 || now - samples[(taken - 1) % samples.size()].first >= 1000) { samples[taken % samples.size()] = {now, state.percent}; ++taken; }
	if (taken >= 5) {
		const auto&  old     = samples[taken >= samples.size() ? taken % samples.size() : 0];
		const double seconds = static_cast<double>(now - old.first) / 1000.0, gained = state.percent - old.second;
		if (seconds >= 4.0 && gained > 0.8) { state.seconds_left = static_cast<int>(std::min(3600.0, (100.0 - state.percent) * seconds / gained)); }
	}
	static std::uint64_t whole_at = 0;   // tout l'ecran deux fois par seconde (fenetre recouverte puis decouverte), sinon la barre seule
	static HWND          painted  = nullptr;
	// [passage-2212] l'ecran arrive en fondu, 0,7 s. [fondu-2312] (Fate, 23/12 15h49 : plus de fondu avec le nouveau moteur) l'horloge avance d'au
	// plus 34 ms par image peinte : un demarrage charge ralentit le fondu, il ne le saute plus.
	static std::uint64_t peint = 0;
	static double        age   = 0.0;
	if (peint != 0 && age < 2.0) {
		if (now - peint > 60 && age < 1.0) { std::fprintf(stderr, "[fondu] fil de la fenetre retenu %llu ms (fondu a %.0f %%)\n", static_cast<unsigned long long>(now - peint), age * 100.0); }
		age += static_cast<double>(std::min<std::uint64_t>(now - peint, 34)) / 700.0;
	}
	peint = now;
	const std::uint64_t noir = g_sortie_noir.load(std::memory_order_acquire);
	state.fondu      = age >= 1.0 ? 1.0 : 1.0 - (1.0 - age) * (1.0 - age);
	if (noir != 0) { const double r = std::min(1.0, static_cast<double>(now - std::min(noir, now)) / 320.0); state.fondu *= 1.0 - r * r * (3.0 - 2.0 * r); }
	const bool whole = painted != hwnd || age < 1.05 || noir != 0 || now - whole_at >= 500;
	if (whole) { whole_at = now; painted = hwnd; }
	(void)painter.Paint(dc, client.right - client.left, client.bottom - client.top, state, whole);
	ReleaseDC(hwnd, dc);
}

void clearPanel(void* sdlWindow) {
	SDL_Window* window = static_cast<SDL_Window*>(sdlWindow);
	if (window == nullptr) {
		return;
	}
	SDL_SysWMinfo info;
	SDL_VERSION(&info.version);
	if (SDL_GetWindowWMInfo(window, &info) != SDL_TRUE || info.subsystem != SDL_SYSWM_WINDOWS) {
		return;
	}
	const HWND hwnd = static_cast<HWND>(info.info.win.window);
	// [archstone-screen] Ne JAMAIS peindre du noir ici : l'effacement tombait avant la premiere
	// image du jeu et laissait un ecran noir. On invalide seulement : la premiere image presentee
	// recouvre le panneau, et s'il n'y en a pas encore, le panneau reste lisible.
	InvalidateRect(hwnd, nullptr, TRUE);
}

} // namespace

bool Enabled() {
	// [panneau-defaut] Panneau AUTOMATIQUE : affiche tant que la precompilation publie un
	// avancement, efface a la premiere image du jeu. Rien a regler. APS5_NO_PANEL=1 (ou
	// APS5_SHADER_SCREEN=0, ou "shader-screen 0" dans APS5_TUNE_FILE) le coupe.
	// [panneau-enfant] Il est peint dans une fenetre ENFANT : la swapchain n'est jamais touchee,
	// ce qui etait la cause du blocage (frames=0 pendant 120 s) mesuree le 26/11.
	if (const char* off = std::getenv("APS5_NO_PANEL")) {
		if (off[0] == '1') {
			return false;
		}
	}
	static const bool on = leverOn();
	return on;
}
// [panneau-jusquau-bout] Etat reel du publieur, lu dans le bloc partage.
bool Complete() {
	SharedBlock block{};
	if (!readBlock(block)) {
		return true;   // pas de bloc : rien a attendre, on ne bloque pas le jeu
	}
	const bool counted = block.shaders_total != 0 && block.pipelines_total != 0;
	const bool done    = counted && block.shaders_done >= block.shaders_total &&
	                  block.pipelines_done >= block.pipelines_total;
	return done;
}

bool Finished() {
	return state().finished;
}

void SetFps(float fps, float frame_ms) {
	g_fps_value = fps;
	g_frame_ms  = frame_ms;
}

void PushFrame() {
	// en DIXIEMES de ms, a l'horloge fine : GetTickCount64 donnait des ms entieres lues ensuite comme des dixiemes
	static const std::uint64_t freq = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return static_cast<std::uint64_t>(f.QuadPart); }();
	LARGE_INTEGER tick{};
	QueryPerformanceCounter(&tick);
	const std::uint64_t now = static_cast<std::uint64_t>(tick.QuadPart) * 10000ull / freq;
	if (g_frame_last != 0) {
		std::uint64_t d = now - g_frame_last;
		if (d > 10000) { d = 10000; }
		g_frame_ms10[g_frame_pos] = static_cast<int>(d);
		g_frame_pos = (g_frame_pos + 1) % kFrameRing;
		if (g_frame_fill < kFrameRing) { ++g_frame_fill; }
	}
	g_frame_last = now;
}

Tick Update(void* sdlWindow) {
	auto& s = state();
	if (!s.started) {
		s.started = true;
		s.on      = Enabled();
		if (!s.on) {
			return Tick::Disabled;
		}
		loadTexts();
		if (SDL_Window* window = static_cast<SDL_Window*>(sdlWindow); window != nullptr) {
			const char* title = SDL_GetWindowTitle(window);
			std::snprintf(s.saved_title, sizeof(s.saved_title), "%s", title != nullptr ? title : "");
		}
		std::fprintf(stderr, "[shader-screen] actif (automatique) : avancement de la precompilation peint dans la fenetre\n");
		std::fflush(stderr);
	}
	if (!s.on) {
		return Tick::Disabled;
	}
	if (s.finished) {
		return Tick::Finished;
	}
	SDL_Window* window = static_cast<SDL_Window*>(sdlWindow);
	if (window == nullptr) {
		return Tick::Waiting;
	}
	const std::uint64_t now = nowMs();

	// [panneau-sortie] Le jeu presente des images : 3 s apres la premiere si l'avancement depasse
	// 90 %, 20 s apres dans tous les cas, le panneau rend la place ; la compilation restante
	// continue en tache de fond. APS5_PANNEAU_SORTIE=0 = comportement d'avant.
	{
		static const bool sortie_on = [] {
			const char* v = std::getenv("APS5_PANNEAU_SORTIE");
			return v == nullptr || v[0] != '0';
		}();
		const std::uint64_t ff = g_first_flip_ms.load(std::memory_order_acquire);
		if (ff != 0 && now >= ff + 100 && prepareDabord() && g_porte.load() == 2) {   // [prepare-dabord] le jeu vient d'etre libere : on lui rend l'ecran
			std::fprintf(stderr, "[prepare-dabord] premiere image du jeu, ecran de chargement retire (%u %%)\n", static_cast<unsigned>(s.peak_percent));
			Stop(sdlWindow);
			return Tick::Finished;
		}
		if (sortie_on && ff != 0 && now >= ff &&
		    ((now - ff >= 3000 && s.peak_percent >= 90) || now - ff >= 20000)) {
			std::fprintf(stderr, "[panneau-sortie] le jeu presente des images depuis %llu ms (avancement %u %%) : panneau efface, compilation restante en tache de fond\n",
			             static_cast<unsigned long long>(now - ff), static_cast<unsigned>(s.peak_percent));
			std::fflush(stderr);
			Stop(sdlWindow);
			return Tick::Finished;
		}
	}

	if (s.painted && now - s.last_paint < RepaintMs) {
		return Tick::Painted;
	}
	// Bloc pas encore ouvert : un essai toutes les AttachRetryMs seulement, et abandon definitif
	// (plus aucun appel systeme) si rien n'a jamais ete publie. C'est le "cout nul sans rien a afficher".
	if (s.view == nullptr && s.mapping == nullptr) {
		if (s.first_try == 0) {
			s.first_try = now;
		}
		if (!s.painted && now - s.first_try > GiveUpMs) {
			s.finished = true;
			std::fprintf(stderr, "[shader-screen] aucun avancement publie apres %llu s : panneau abandonne, cout nul\n",
			             static_cast<unsigned long long>((now - s.first_try) / 1000));
			std::fflush(stderr);
			return Tick::Finished;
		}
		if (s.last_try != 0 && now - s.last_try < AttachRetryMs) {
			return Tick::Waiting;
		}
		s.last_try = now;
	} else if (!s.painted && s.last_read != 0 && now - s.last_read < ReadRetryMs) {
		return Tick::Waiting;
	}
	s.last_read = now;
	SharedBlock block{};
	if (!readBlock(block)) {
		return Tick::Waiting;
	}
	const bool fresh = block.stamp_ms != 0 && now >= block.stamp_ms && now - block.stamp_ms <= StaleMs;
	if (const std::uint64_t fait = std::uint64_t{block.shaders_done} + block.pipelines_done; fait != g_prep_compte.exchange(fait)) { g_prep_change.store(now); }
	if ((Complete() && g_shown_percent >= 99.5) || (s.painted && block.visible == 0 && block.shaders_total != 0)) { g_prep_finie.store(true); }   // [prepare-dabord]
	// [panneau-stable] Les totaux publies grandissent en cours de route : "complet" devient vrai
	// par intermittence des les premieres centaines de pipelines. On exige 4 mesures consecutives
	// a 100 % (soit ~1 s) avant de considerer la precompilation terminee.
	if (Complete() && s.peak_percent >= 100) {
		++g_complete_ticks;
	} else {
		g_complete_ticks = 0;
	}
	// [panneau-immediat] Des que la fenetre existe, on peint le panneau vide (titre + barre a 0)
	// et on montre la fenetre. Sans ca, l'ecran restait noir jusqu'a la premiere publication,
	// c'est-a-dire apres le chargement du cache Vulkan (~10 s).
	if (!s.painted) {
		SDL_SysWMinfo early;
		SDL_VERSION(&early.version);
		if (SDL_GetWindowWMInfo(window, &early) == SDL_TRUE && early.subsystem == SDL_SYSWM_WINDOWS) {
			const HWND early_game = static_cast<HWND>(early.info.win.window);
			const HWND early_over = ensureOverlay(early_game);
			if (early_over != nullptr) {
				attendreLanceur();
				SharedBlock rien{};
				paintProgress(early_over, rien, 0);
				if ((SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) != 0) {
					SDL_ShowWindow(window);
					SetForegroundWindow(early_game);
				}
				s.painted    = true;
				s.last_paint = now;
				return Tick::Painted;
			}
		}
	}
	if (block.visible == 0 || !fresh) {
		// Rien a peindre. Sans premier panneau peint on ne conclut pas : le publieur peut
		// simplement ne pas avoir encore d'avancement.
		if (!s.painted) {
			return Tick::Waiting;
		}
		// [archstone-window] Le panneau ne s'efface plus au premier silence du publieur.
		// Avant : visible=0 -> Stop() -> clearPanel -> fenetre noire. A l'ecran la fenetre
		// "disparaissait" alors que le jeu tournait encore (le log montrait "termine" a 3 %).
		// On garde donc le dernier panneau lisible pendant WaitHoldMs, le temps que la
		// premiere image arrive et le recouvre ; passe ce delai on rend la fenetre.
		// Exception mesuree : a 100 % le panneau doit lacher TOUT DE SUITE. Le garder 45 s
		// bloquait la premiere image (log : frames=0 pendant 120 s, drain-api sans-boite 100 %).
		// [panneau-plain] Publieur muet juste apres 100 % : on ne rend pas la place, on garde
		// l'ecran PLEIN (barre complete, phase de chargement) le temps de la transition.
		// [panneau-premiere-image] Publieur muet (precompilation finie) mais AUCUNE image du jeu :
		// avant, Stop() partait ici et la fenetre gardait le dernier panneau peint, fige
		// ("premiere image en attente", barre immobile) jusqu'a la premiere image. On continue
		// donc a peindre le dernier etat connu, barre en balayage, jusqu'au premier flip.
		if (!g_first_flip.load(std::memory_order_acquire)) {
			g_waiting = true;
			g_sweep   = (g_sweep + 4) % 140;
			SDL_SysWMinfo held;
			SDL_VERSION(&held.version);
			if (SDL_GetWindowWMInfo(window, &held) == SDL_TRUE && held.subsystem == SDL_SYSWM_WINDOWS) {
				const HWND held_over = ensureOverlay(static_cast<HWND>(held.info.win.window));
				if (held_over != nullptr) {
					paintProgress(held_over, g_last_block, s.peak_percent);
				}
			}
			s.last_paint = now;
			return Tick::Painted;
		}
		// Le jeu presente des images : le panneau rend la place tout de suite.
		Stop(sdlWindow);
		return Tick::Finished;
	}
	s.stale_since = 0;

	// Le lanceur peut ecrire les 23 langues dans archstone-progress.txt apres le demarrage : on relit
	// le fichier tant que le panneau est peint (un petit fichier toutes les 2 s, jamais au repos).
	if (!s.texts_loaded || now - s.last_texts >= TextsReloadMs) {
		loadTexts();
		s.texts_loaded = true;
		s.last_texts   = now;
	}
	SDL_SysWMinfo info;
	SDL_VERSION(&info.version);
	if (SDL_GetWindowWMInfo(window, &info) != SDL_TRUE || info.subsystem != SDL_SYSWM_WINDOWS) {
		return Tick::Waiting;
	}
	// [archstone-screen] a/b publie tel quel (done/total du manifeste de pipelines), mais la
	// barre garde son maximum : un total qui grandit en cours de route ne fait plus reculer la barre.
	// [compteurs-exacts] Le pourcentage se calcule sur les DEUX compteurs reels publies par le
	// precompilateur (shaders + pipelines), plus sur un total melange qui n'a jamais voulu dire
	// grand-chose : c'est ce melange qui affichait 97/1090 juste avant que le jeu demarre.
	const std::uint64_t sepDone  = static_cast<std::uint64_t>(block.shaders_done) + block.pipelines_done;
	const std::uint64_t sepTotal = static_cast<std::uint64_t>(block.shaders_total) + block.pipelines_total;
	const std::uint32_t raw_percent =
	    sepTotal != 0
	        ? static_cast<std::uint32_t>(std::min<std::uint64_t>(100, sepDone * 100 / sepTotal))
	        : (block.total != 0 ? static_cast<std::uint32_t>(std::min<std::uint64_t>(
	                                  100, static_cast<std::uint64_t>(block.done) * 100 / block.total))
	                            : 0u);
		std::uint32_t shown_percent = raw_percent;
	if (block.shaders_total != 0) {   // [progres-2212] retour de Fate : la barre commencait a 95 %
		const bool tous = block.shaders_done >= block.shaders_total;
		shown_percent = static_cast<std::uint32_t>(std::min<std::uint64_t>(97, static_cast<std::uint64_t>(block.shaders_done) * 97 / block.shaders_total));
		if (tous && block.pipelines_total != 0)
			shown_percent = 97 + static_cast<std::uint32_t>(std::min<std::uint64_t>(3, static_cast<std::uint64_t>(block.pipelines_done) * 3 / block.pipelines_total));
	} else {
		shown_percent = 0;
	}
	if (block.visible != 0 && fresh) {
		g_last_block = block;
	}
	if (shown_percent > s.peak_percent) {
		s.peak_percent = shown_percent;
	}
	const std::uint32_t percent = s.peak_percent;
	// [barre-lisse] la barre rattrape la valeur reelle en ~160 ms au lieu de sauter d'un coup
	if (g_shown_percent < 0.0) {
		g_shown_percent = static_cast<double>(percent);
	} else if (static_cast<double>(percent) > g_shown_percent) {
		const double dt = s.last_paint == 0 ? 0.033 : std::min(0.2, static_cast<double>(now - s.last_paint) / 1000.0);
		const double k  = 1.0 - std::exp(-dt / 0.35);
		g_shown_percent += (static_cast<double>(percent) - g_shown_percent) * k;
		if (static_cast<double>(percent) - g_shown_percent < 0.02) {
			g_shown_percent = static_cast<double>(percent);
		}
	}
	const std::uint32_t smooth_percent = static_cast<std::uint32_t>(g_shown_percent + 0.5);
	// [archstone-screen] compte complet sans image du jeu : balayage, jamais 100 % fige.
	// [barre-pleine] Balayage seulement a 100 % : Complete() devient vrai des que les pipelines
	// sont finis, alors que les shaders continuent, ce qui vidait la barre a 98 %.
	bool waiting = percent >= 100;
	g_waiting = waiting;
	if (waiting) {
		g_sweep = (g_sweep + 4) % 140;
	}
	// [panneau-enfant] on peint dans la fenetre enfant, jamais dans le HWND du jeu.
	const HWND gameHwnd = static_cast<HWND>(info.info.win.window);
	const HWND overlay  = ensureOverlay(gameHwnd);
	const SharedBlock& paint_block = (block.visible != 0 && fresh) ? block : g_last_block;
	if (overlay != nullptr) {
		paintProgress(overlay, paint_block, smooth_percent);
		// [panneau-plain] La fenetre du jeu n'apparait qu'une fois le panneau peint : plus d'ecran
		// noir entre le demarrage du processus et l'affichage de la preparation.
		if ((SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) != 0) {
			SDL_ShowWindow(window);
		}
	}
	// Une ligne par changement de compte : c'est la preuve a/b de chaque capture.
	if (block.done != s.last_done || block.total != s.last_total) {
		s.last_done  = block.done;
		s.last_total = block.total;
		std::fprintf(stderr, "[archstone-screen] a/b %u/%u (%u %%) t=%llu s\n",
		             static_cast<unsigned>(block.done), static_cast<unsigned>(block.total),
		             static_cast<unsigned>(raw_percent),
		             static_cast<unsigned long long>(block.elapsed_ms / 1000));
		std::fflush(stderr);
	}
	// [panneau-plain] Le panneau se termine de lui-meme : 100 % stabilise, puis maintien court.
	// [panneau-jusquau-bout] Precompilation complete : on garde l'ecran 2,5 s en phase
	// CHARGEMENT (barre en balayage, jamais figee a 100 %) puis on rend la place au jeu.
	if (g_complete_ticks >= 4) {
		if (s.full_since == 0) {
			s.full_since = now;
		}
		// [panneau-premiere-image] jamais avant la premiere image du jeu : sinon pixels figes.
		if (now - s.full_since >= 1200 && g_first_flip.load(std::memory_order_acquire)) {
			Stop(sdlWindow);
			return Tick::Finished;
		}
	}
	wchar_t counter[512] = {};
	renderInto(s.texts.counter, paint_block, percent, counter, 512);
	wchar_t caption[512] = {};
	std::swprintf(caption, 512, L"%ls  %ls", s.texts.title, counter);
	char utf8[1024] = {};
	narrowTo(utf8, sizeof(utf8), caption);
	if (utf8[0] != '\0') {
		SDL_SetWindowTitle(window, utf8);
	}
	s.painted    = true;
	s.last_paint = now;
	return Tick::Painted;
}

// Fil du jeu, avant sa premiere image.
extern "C" void Aps5PreparationGate(bool (*quitter)(void*), void* donnee) {
	if (g_porte.load(std::memory_order_acquire) == 2) { return; }
	auto& s = state();
	if (!prepareDabord() || !s.on || s.finished) { g_porte.store(2); return; }
	int attendu = 0;
	if (!g_porte.compare_exchange_strong(attendu, 1)) { return; }   // un seul fil attend
	const std::uint64_t debut = nowMs();
	const char*         fin   = "preparation finie";
	while (!g_prep_finie.load() && !s.finished) {
		const std::uint64_t t = nowMs(), change = g_prep_change.load();
		if (t - debut > 95000) { fin = "95 s"; break; }   // [liste-2612] le moteur s'arrete a 90 s et finit pendant la partie
		if (t - debut > 4000 && t > change && t - change > 20000) {   // [barre-0110] 4 s : disque ou antivirus lent, le jeu partait a 12 % et traduisait pendant la partie (partie21)
			 fin = "preparation immobile"; break; }
		if (quitter(donnee)) { fin = "fermeture"; break; }
		Sleep(5);
	}
	if (s.painted && !s.finished && !quitter(donnee)) { g_sortie_noir.store(nowMs(), std::memory_order_release); Sleep(360); }
	std::fprintf(stderr, "[prepare-dabord] le jeu a attendu %llu ms : %s\n", static_cast<unsigned long long>(nowMs() - debut), fin);
	g_porte.store(2, std::memory_order_release);
}

void NoteFlip() {
	g_first_flip.store(true, std::memory_order_release);
	std::uint64_t expected = 0;
	(void)g_first_flip_ms.compare_exchange_strong(expected, nowMs(), std::memory_order_acq_rel);   // [panneau-sortie]
}

void Stop(void* sdlWindow) {
	auto& s = state();
	if (!s.on || s.finished) {
		return;
	}
	s.finished         = true;
	SDL_Window* window = static_cast<SDL_Window*>(sdlWindow);
	if (window != nullptr) {
		SDL_SetWindowTitle(window, s.saved_title[0] != '\0' ? s.saved_title : WindowCaption);
			destroyOverlay();
		clearPanel(sdlWindow);
		// [archstone-window] Le jeu demarrait DERRIERE : le panneau disparaissait bien, mais
		// personne ne ramenait la fenetre au premier plan (la console du lanceur, elle, y
		// etait). Au premier flip on restaure et on passe devant, une seule fois.
		SDL_ShowWindow(window);
		SDL_RaiseWindow(window);
		SDL_SysWMinfo wm{};
		SDL_VERSION(&wm.version);
		if (SDL_GetWindowWMInfo(window, &wm) == SDL_TRUE && wm.subsystem == SDL_SYSWM_WINDOWS) {
			HWND hwnd = wm.info.win.window;
			if (hwnd != nullptr) {
				ShowWindow(hwnd, SW_RESTORE);
				BringWindowToTop(hwnd);
				SetForegroundWindow(hwnd);
				// [fps-ecran] la preparation est finie : la boite FPS prend le relais
				ensureFpsBox(hwnd);
				CarteLente::Demarrer(hwnd);
			}
		}
	}
	if (s.view != nullptr) {
		UnmapViewOfFile(s.view);
		s.view = nullptr;
	}
	std::fprintf(stderr, "[shader-screen] termine : panneau efface, titre rendu a la fenetre\n");
	std::fflush(stderr);
}

// [menu-capture] menu Archstone ouvert : PadInput donne au jeu une manette neutre (comme une boite de dialogue systeme).
extern "C" bool Aps5MenuCapturesInput() {
	return g_menu_open;
}

} // namespace VideoOut::ShaderScreen

#else

extern "C" void Aps5ApplyPendingSize(bool) {}
extern "C" void Aps5PreparationGate(bool (*)(void*), void*) {}
extern "C" bool Aps5LiveSizeAccepted() { return false; }

extern "C" bool Aps5MenuCapturesInput() {
	return false;
}
extern "C" bool Aps5MenuLastInputPad() { return false; }
extern "C" void Aps5MenuLastInput(bool) {}
extern "C" void Aps5MenuMouse(int, float, float) {}
extern "C" bool Aps5TouchesRecharger() { return false; }

// Hors Windows la fenetre hote n'est pas peinte en GDI : l'ecran reste inerte.
namespace VideoOut::ShaderScreen {

bool Enabled() {
	return false;
}

Tick Update(void*) {
	return Tick::Disabled;
}

void Stop(void*) {}

}

#endif
