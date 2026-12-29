#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../../../../ArchHud/ArchHud.hpp"
#include <bit>
#include "../../../../ResolutionTrace.hpp"
#include <charconv>
#include "TempsFenetre.hpp"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <exception>
#include <thread>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>

#include "SDL.h"
#include "SDL_vulkan.h"
#include "prx/libc/include/HostThread.hpp"
#include "prx/libSceVideoOut/include/MainThread.hpp"
#include "prx/libSceVideoOut/include/PadInput.hpp"
#include "prx/libSceVideoOut/include/MouseInput.hpp"
#include "prx/libSceAgcDriver/Execution/include/AspectFit.hpp"
#include "prx/libSceAgcDriver/Execution/include/FrameLimit.hpp"
#include "prx/libSceVideoOut/include/KeyboardInput.hpp"
#include "prx/libSceVideoOut/include/ImeTextInput.hpp"
#include "prx/libSceVideoOut/include/DialogInput.hpp"
#include "prx/libScePad/include/PadState.hpp"
#include "prx/libkernel/Equeue/Equeue.hpp"
#include "prx/libkernel/include/Api.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/Time/include/SleepWake.hpp"
#include "prx/libSceVideoOut/include/VideoOutDriver.hpp"
#include "prx/libSceVideoOut/include/VblankSchedule.hpp"
#include "prx/libSceVideoOut/include/ShaderScreen.hpp"
#include "prx/libSceVideoOut/include/Telemetry.hpp"
#if APS5_ENABLE_TIMING_LOG
#include "prx/libSceVideoOut/include/FrameTimingLog.hpp"
#endif
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostHdr.hpp"
#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"
#include "prx/libSceIme/include/ImeKeyboardView.hpp"
#include "prx/libSceIme/include/ModalDialog.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceTimer.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libc/include/PreciseWait.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libc/include/RunReport.hpp"
#include "prx/libc/include/RunReportComponent.hpp"

APS5_RUN_REPORT_COMPONENT("libSceVideoOut")

// [menu-b9] limite d'images choisie dans le menu en jeu (Claude 14/12) : -1 = pas de choix (limite de
// ARCHPC_FPS_LIMIT au demarrage, comportement d'origine), 0 = illimitee, n > 0 = n images/s. Agit a chaud.
#ifdef _WIN32
extern "C" void Aps5AfterMainPresent();
extern "C" bool Aps5MenuCapturesInput();
extern "C" bool Aps5MenuLastInputPad();
extern "C" void Aps5MenuMouse(int kind, float x, float y);
extern "C" bool Aps5TouchesEvent(const SDL_Event* event);   // [touches-f1]

namespace {
// [f1-clic] La fenetre du menu F1 est cachee (son image est posee sur celle du jeu) : elle ne recoit aucun message de souris.
// On lui donne ceux de la fenetre du jeu. kind : 0 position, 1/2 gauche appuye/relache, 3 molette.
void feedMenuMouse(const SDL_Event& event, DisplayWindow& window) {
    if (!Aps5MenuCapturesInput() || window.Handle() == nullptr) return;
    const auto id = SDL_GetWindowID(window.Handle());
    if (event.type == SDL_MOUSEMOTION && event.motion.windowID == id) {
        Aps5MenuMouse(0, static_cast<float>(event.motion.x), static_cast<float>(event.motion.y));
    } else if ((event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) && event.button.windowID == id && event.button.button == SDL_BUTTON_LEFT) {
        Aps5MenuMouse(0, static_cast<float>(event.button.x), static_cast<float>(event.button.y));
        Aps5MenuMouse(event.type == SDL_MOUSEBUTTONDOWN ? 1 : 2, 0.0f, 0.0f);
    } else if (event.type == SDL_MOUSEWHEEL && event.wheel.windowID == id) {
        Aps5MenuMouse(3, 0.0f, static_cast<float>(event.wheel.y));
    }
}
}
#endif
namespace VideoOut {
std::atomic<int> g_live_fps_limit {-1};
std::atomic<bool> g_generation_adaptative {false};   // [gen-adapt] pose par le menu
// [vblank-2112] (Claude 21/12) frequence du rafraichissement simule choisie par le menu : 0 = pas de choix. Agit a chaud.
std::atomic<int> g_live_vblank_hz {0};
}

namespace {

constexpr std::uint64_t FLIP_ROOM_WAIT_MICROS = 60000000;
constexpr std::uint64_t PRESENT_POLL_MICROS = 10000;
constexpr std::int64_t FRAME_LIMIT_SLICE_NANOS = 20000000;

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(std::string("VideoOut: ") + reason);
}

std::optional<AgcDriver::FramePacer>& framePacer() {
    static std::optional<AgcDriver::FramePacer> pacer = []() -> std::optional<AgcDriver::FramePacer> {
        const auto& limit = AgcDriver::ConfiguredFrameLimit();
        if (!limit) return std::nullopt;
        return AgcDriver::FramePacer(limit->milliFramesPerSecond);
    }();
    return pacer;
}

bool paceFlip(FlipRequest& req) {
    // [menu-b9] un choix du menu remplace la limite du demarrage (fil de flip seul : statiques sans verrou).
    static int live_current = -1;
    static std::optional<AgcDriver::FramePacer> live_pacer;
    int live = VideoOut::g_live_fps_limit.load(std::memory_order_relaxed);
    // [gen-adapt] generation adaptative : la limite choisie vaut pour les images AFFICHEES, le jeu suit donc une part de cette limite.
    static int plafond = 0, tour = 0;
    if (++tour % 8 == 0) {
        char texte[16]{};
        const auto n = GetEnvironmentVariableA("APS5_FG_PLAFOND", texte, sizeof(texte));
        plafond = VideoOut::g_generation_adaptative.load(std::memory_order_relaxed) && n > 0 && n < sizeof(texte) ? std::atoi(texte) : 0;
    }
    if (plafond > 0) live = plafond;
    else if (live < 0 && live_current >= 0) live = AgcDriver::ConfiguredFrameLimit() ? static_cast<int>(AgcDriver::ConfiguredFrameLimit()->milliFramesPerSecond / 1000u) : 0;
    if (live >= 0 && live != live_current) {
        live_current = live;
        live_pacer.reset();
        if (live > 0) live_pacer.emplace(static_cast<std::uint64_t>(live) * 1000u);
        if (plafond == 0) {
            std::fprintf(stderr, "[menu-b9] limite d'images -> %d (0 = illimitee)\n", live);
            std::fflush(stderr);
        }
    }
    auto& pacer = live >= 0 ? live_pacer : framePacer();
    if (!pacer) return true;
    const auto clock = [] { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    const auto sleep = [&](std::int64_t nanos) {
        PreciseSleepUs(static_cast<unsigned long long>((nanos + 999) / 1000));
        std::lock_guard lock(req.cfg->mutex);
        return !req.cfg->Closed() && !req.cfg->failure;
    };
    if (!VideoOut::g_generation_adaptative.load(std::memory_order_relaxed)) return pacer->Pace(clock, sleep, FRAME_LIMIT_SLICE_NANOS);
    static std::int64_t dormi = 0, depuis = clock();
    const auto avant = clock();
    const bool suite = pacer->Pace(clock, sleep, FRAME_LIMIT_SLICE_NANOS);
    const auto apres = clock();
    dormi += apres - avant;
    if (apres - depuis > 500000000) {
        char texte[16];
        std::snprintf(texte, sizeof(texte), "%d", static_cast<int>(100 * dormi / (apres - depuis)));
        SetEnvironmentVariableA("APS5_FG_DORT", texte);
        dormi = 0;
        depuis = apres;
    }
    return suite;
}

std::uint32_t resolutionIndex(std::uint32_t width, std::uint32_t height) {
    return (width >= 3840 || height >= 2160) ? VIDEO_OUT_RESOLUTION_2160P : VIDEO_OUT_RESOLUTION_1080P;
}

std::optional<std::uint32_t> configuredResolution() {
    const char* value = std::getenv("APS5_OUTPUT_RESOLUTION");
    if (value == nullptr || *value == '\0') return std::nullopt;
    const std::string text(value);
    const char* end = text.data() + text.size();
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    const auto widthResult = std::from_chars(text.data(), end, width);
    const bool separated = widthResult.ec == std::errc{} && widthResult.ptr != end && (*widthResult.ptr == 'x' || *widthResult.ptr == 'X');
    const auto heightResult = separated ? std::from_chars(widthResult.ptr + 1, end, height) : std::from_chars_result{end, std::errc::invalid_argument};
    if (!separated || heightResult.ec != std::errc{} || heightResult.ptr != end || width == 0 || height == 0) {
        throw std::runtime_error("VideoOut: APS5_OUTPUT_RESOLUTION must be <width>x<height> with positive integers, got \"" + text + "\"");
    }
    return resolutionIndex(width, height);
}

bool readHostClipboard(std::string& text) {
    if (SDL_HasClipboardText() != SDL_TRUE) return false;
    char* raw = SDL_GetClipboardText();
    if (raw == nullptr) return false;
    text.assign(raw);
    SDL_free(raw);
    return true;
}

std::vector<const char*> windowExtensions(SDL_Window* window) {
    return OnMainThread([&] {
        unsigned extensionCount = 0;
        if (!SDL_Vulkan_GetInstanceExtensions(window, &extensionCount, nullptr)) throw std::runtime_error(std::string("SDL_Vulkan_GetInstanceExtensions failed: ") + SDL_GetError());
        std::vector<const char*> extensions(extensionCount);
        if (!SDL_Vulkan_GetInstanceExtensions(window, &extensionCount, extensions.data())) throw std::runtime_error(std::string("SDL_Vulkan_GetInstanceExtensions failed: ") + SDL_GetError());
        extensions.resize(extensionCount);
        return extensions;
    });
}

VkSurfaceKHR createWindowSurface(void* context, VkInstance instance) {
    return OnMainThread([&] {
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        if (!SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(context), instance, &surface)) throw std::runtime_error(std::string("SDL_Vulkan_CreateSurface failed: ") + SDL_GetError());
        return surface;
    });
}

void windowDrawableSize(void* context, std::uint32_t* width, std::uint32_t* height) {
    OnMainThread([&] {
        if ((SDL_GetWindowFlags(static_cast<SDL_Window*>(context)) & SDL_WINDOW_MINIMIZED) != 0) {
            *width = 0;
            *height = 0;
            return;
        }
        int drawableWidth = 0;
        int drawableHeight = 0;
        SDL_Vulkan_GetDrawableSize(static_cast<SDL_Window*>(context), &drawableWidth, &drawableHeight);
        *width = drawableWidth > 0 ? static_cast<std::uint32_t>(drawableWidth) : 0;
        *height = drawableHeight > 0 ? static_cast<std::uint32_t>(drawableHeight) : 0;
    });
}

void checkConfig(const VideoOutConfig& cfg) {
    cfg.Check();
}

void resolveFlipBuffer(FlipRequest& request, const VideoOutConfig& cfg) {
    if (request.index < 0) {
        request.width = cfg.width;
        request.height = cfg.height;
        return;
    }
    request.buffer = cfg.buffers[request.index];
    if (!request.buffer.Occupied()) {
        static std::array<std::atomic<bool>, VIDEO_OUT_BUFFER_NUM_MAX> reported{};
        if (!reported[request.index].exchange(true)) std::fprintf(stderr, "[videoout] GPU flip of unregistered buffer %d on handle %u presents black\n", request.index, request.outputHandle);
        request.unregistered = true;
        request.width = cfg.width;
        request.height = cfg.height;
        return;
    }
    require(request.buffer.groupIndex < VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX, "invalid buffer group");
    if (!request.groupCaptured) request.group = cfg.groups[request.buffer.groupIndex];
    require(request.group.occupied, "buffer group is not registered");
    require(request.buffer.dataAddress != 0, "null registered buffer address");
    static_cast<void>(DescribeVideoOutBuffer(request.buffer, request.group));
    request.width = request.group.attribute.width;
    request.height = request.group.attribute.height;
}

class RenderingWait final : public AgcDriver::IRenderingWait {
    std::shared_ptr<VideoOutConfig> _config;
    std::uint32_t _index;
    std::uint64_t _ticket;
public:
    RenderingWait(std::shared_ptr<VideoOutConfig> config, std::uint32_t index, std::uint64_t ticket)
        : _config(std::move(config)), _index(index), _ticket(ticket) {}
    void Wait() override {
        std::unique_lock lock(_config->mutex);
        _config->vblankCond.wait(lock, _config->shutdownToken, [&] {
            return _config->failure || _config->Closed() ||
                _config->bufferReuse[_index].IsComplete(_ticket);
        });
        _config->CheckAlive();
    }
};

class VideoOutput final : public AgcDriver::IVideoOutput {
public:
    VideoOutput(std::shared_ptr<VideoOutConfig> config, std::shared_ptr<FlipQueue> requests) : cfg(std::move(config)), queue(std::move(requests)) {}

    std::shared_ptr<AgcDriver::IRenderingWait> CaptureRenderingWait(std::uint32_t index) override {
        std::lock_guard lock(cfg->mutex);
        checkConfig(*cfg);
        require(index < VIDEO_OUT_BUFFER_NUM_MAX && cfg->buffers[index].Occupied(), "wait buffer is not registered");
        return std::make_shared<RenderingWait>(cfg, index, cfg->bufferReuse[index].Capture());
    }

    void WaitForFlipRoom() override {
        std::unique_lock queueLock(queue->mutex);
        const bool room = queue->changed.WaitUntil(queueLock, TimedWait::DeadlineNanos(FLIP_ROOM_WAIT_MICROS), [&] {
            return queue->failure || queue->stopping || cfg->shutdownToken.stop_requested() || queue->reservations.load() < VIDEO_OUT_FLIP_QUEUE_CAPACITY;
        });
        if (queue->failure) std::rethrow_exception(queue->failure);
        if (queue->stopping || cfg->shutdownToken.stop_requested()) throw ProcessShutdown{};
        require(room, "flip queue stayed full for 60 s: the presenter is not completing flips");
    }

    void AnticiperFlip(const AgcDriver::FlipInfo& info) override { VideoOutDriver::Get().AnticiperFlip(*cfg, info.index, info.argument); }
    std::shared_ptr<AgcDriver::IFlipRequest> Reserve(const AgcDriver::FlipInfo& info) override { return Reserve(info, false); }
    std::shared_ptr<AgcDriver::IFlipRequest> TryReserve(const AgcDriver::FlipInfo& info) override { return Reserve(info, true); }

    std::shared_ptr<AgcDriver::IFlipRequest> Reserve(const AgcDriver::FlipInfo& info, bool limited) {
        // All flip modes are presented at the next vsync.
        require(info.mode >= VIDEO_OUT_FLIP_MODE_VSYNC && info.mode <= 6, "unsupported flip mode");
        require(info.index >= VIDEO_OUT_BUFFER_INDEX_BLACK && info.index < VIDEO_OUT_BUFFER_NUM_MAX, "invalid flip index");
        auto request = std::make_shared<FlipRequest>();
        request->cfg = cfg;
        request->queue = queue;
        request->index = info.index;
        request->outputHandle = info.handle;
        request->flipMode = static_cast<int>(info.mode);
        request->flipArg = info.argument;
        std::lock_guard queueLock(queue->mutex);
        if (queue->failure) std::rethrow_exception(queue->failure);
        if (queue->stopping || cfg->shutdownToken.stop_requested()) throw ProcessShutdown{};
        if (limited && queue->reservations.load() >= VIDEO_OUT_FLIP_QUEUE_CAPACITY) return {};
        std::lock_guard lock(cfg->mutex);
        checkConfig(*cfg);
        request->generation = cfg->generation;
        request->flipRate = cfg->flipRate;
        if (info.index >= 0) {
            if (limited) require(cfg->buffers[info.index].Occupied(), "EOP flip buffer is not registered");
            request->reuseTicket = cfg->bufferReuse[info.index].Reserve();
        }
        ++queue->reservations;
        if (limited && ++cfg->reservees > cfg->annonces + 1) cfg->annonces = cfg->reservees - 1;   // [vidage] image jamais annoncee
        if (limited && cfg->anticipes > 0) {   // [flip-tot]
            --cfg->anticipes;
            request->anticipe = true;
        } else {
            ++cfg->flipStatus.flipPendingNum;
        }
        if (info.index >= 0) ++cfg->bufferPending[info.index];
        if (info.index >= 0 && cfg->buffers[info.index].Occupied() && cfg->buffers[info.index].groupIndex < VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX && cfg->groups[cfg->buffers[info.index].groupIndex].occupied) {
            request->group = cfg->groups[cfg->buffers[info.index].groupIndex];
            request->groupCaptured = true;
        }
        request->reserved = true;
        return request;
    }

    void Fail(std::exception_ptr error) noexcept override {
        if (!error) std::terminate();
        {
            std::lock_guard lock(queue->mutex);
            if (!queue->failure) queue->failure = error;
        }
        {
            std::lock_guard lock(cfg->mutex);
            if (!cfg->failure) cfg->failure = error;
            cfg->vblankCond.notify_all();
        }
        queue->changed.NotifyAll();
    }

private:
    std::shared_ptr<VideoOutConfig> cfg;
    std::shared_ptr<FlipQueue> queue;
};

}

FlipRequest::~FlipRequest() {
    if (!reserved) return;
    std::lock_guard lock(cfg->mutex);
    ReleaseLocked();
}

void FlipRequest::ReleaseLocked() noexcept {
    if (!reserved || terminal) return;
    if (!anticipe) --cfg->flipStatus.flipPendingNum;
    --queue->reservations;
    if (index >= 0) {
        --cfg->bufferPending[index];
        cfg->bufferReuse[index].Complete(reuseTicket);
    }
    terminal = true;
    cfg->vblankCond.notify_all();
}

void FlipRequest::Cancel() noexcept {
    {
        std::lock_guard lock(cfg->mutex);
        ReleaseLocked();
    }
    queue->changed.NotifyAll();
}

void FlipRequest::GpuReady(const std::shared_ptr<AgcDriver::FrameTiming>& frameTiming) {
    require(frameTiming != nullptr, "missing frame timing");
    timing = frameTiming;
    {
        AgcDriver::PerformanceContext timingContext(timing.get());
        AgcDriver::PerformanceTimer readiness("VideoOut.Readiness");
        std::lock_guard queueLock(queue->mutex);
        if (queue->failure) std::rethrow_exception(queue->failure);
        if (queue->stopping || cfg->shutdownToken.stop_requested()) throw ProcessShutdown{};
        std::lock_guard lock(cfg->mutex);
        cfg->CheckAlive();
        if (cfg->Closed()) {
            ReleaseLocked();
            return;
        }
        require(reserved && !ready && !terminal && cfg->generation == generation, "invalid flip readiness transition");
        resolveFlipBuffer(*this, *cfg);
        readiness.Mark("locks_validate");
        queuedAt = AgcDriver::FrameTiming::Clock::now();
        queue->requests.push_back(shared_from_this());
        ready = true;
    }
    queue->changed.NotifyAll();
    // The worker is done once the request is queued: hardware does not stall the command processor
    // on a flip, and the title observes completion through flipPendingNum, which processFlip drops
    // once the frame's GPU work and its presentation have completed (see Driver::Present). A
    // presentation failure reaches the worker through ReportFailure at its next packet. Debug aid:
    // APS5_SYNC_FLIP=1 parks the worker until the presenter is done, as before.
    static const bool syncFlip = std::getenv("APS5_SYNC_FLIP") != nullptr;
    if (!syncFlip) return;
    std::unique_lock lock(cfg->mutex);
    cfg->vblankCond.wait(lock, cfg->shutdownToken, [&] { return gpuComplete || cfg->failure || cfg->closing; });
    checkConfig(*cfg);
    require(gpuComplete, "flip preparation did not complete on GPU");
}

void FlipRequest::Fail(std::exception_ptr error) noexcept {
    if (!error) std::terminate();
    std::lock_guard lock(cfg->mutex);
    if (!cfg->failure) cfg->failure = error;
    ReleaseLocked();
    queue->changed.NotifyAll();
}

#if defined(ARCHPC_ARCH)
std::optional<AgcDriver::DisplayBuffer> FlipRequest::Source() {
    std::lock_guard lock(cfg->mutex);
    if (cfg->failure || cfg->Closed() || terminal || ready || cfg->generation != generation || index < 0) return std::nullopt;
    const auto& registered = cfg->buffers[index];
    if (!registered.Occupied() || registered.groupIndex >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX || registered.dataAddress == 0) return std::nullopt;
    const auto& source = groupCaptured ? group : cfg->groups[registered.groupIndex];
    if (!source.occupied) return std::nullopt;
    return DescribeVideoOutBuffer(registered, source);
}
#endif

VideoOutDriver& VideoOutDriver::Get() {
    static VideoOutDriver instance;
    return instance;
}

VideoOutDriver::VideoOutDriver() {
#if defined(ARCHPC_ARCH)
    AgcDriverPrestartGpu_nid_postfix();
#endif
    OnMainThread([] {
        SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
#ifdef _WIN32
        SDL_SetHintWithPriority(SDL_HINT_DIRECTINPUT_ENABLED, "0", SDL_HINT_DEFAULT);
        if (std::getenv("APS5_NO_WGI") != nullptr) SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_WGI, "0", SDL_HINT_DEFAULT);
#endif
#ifdef __linux__
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland,x11");
#endif
        // [manette-a-chaud] (Fate, 22/12 15h37) les manettes s'ouvrent dans PadInput, sur le fil qui lit les evenements : Windows n'annonce
        // une manette allumee en cours de partie qu'au fil qui a cree la fenetre d'ecoute de SDL. Ouvertes ici, elles n'etaient jamais vues.
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) < 0) {
            throw std::runtime_error(std::string("SDL_InitSubSystem(VIDEO) failed: ") + SDL_GetError());
        }
    });
    try {
        auto vblankHz = VideoOutVblank::ConfiguredVblankHz();
        // [vblank-2112] sans frequence imposee, la limite d'images decide du rafraichissement simule
        // (avant : 59,94 Hz fixes = plafond cache a 60 fps). 0 = illimitee -> 360 Hz ; n -> max(n, 60).
        if (!vblankHz && !VideoOutVblank::ConfiguredUnpacedFlips()) {   // images libres : horloge du jeu fixe 59,94 Hz
            if (const char* limit = std::getenv("ARCHPC_FPS_LIMIT"); limit != nullptr && *limit != '\0') {
                const int fps = std::atoi(limit);
                if (fps >= 0) vblankHz = static_cast<std::uint32_t>(fps == 0 ? static_cast<int>(VideoOutVblank::MAX_VBLANK_HZ) : std::clamp(fps, 60, static_cast<int>(VideoOutVblank::MAX_VBLANK_HZ)));
            }
        }
        if (vblankHz) std::fprintf(stderr, "[videoout] vblank at %u Hz, %u Hz on 119.88 Hz outputs\n", *vblankHz, VideoOutVblank::HighVblankHz(*vblankHz));
        AgcDriverWaitIdle_nid_postfix();
        std::promise<void> started;
        auto attached = started.get_future();
        presentThread = Libc::StartHostJThread([this, &started](std::stop_token token) {
            try {
                AgcDriverRaiseWorkerThreadPriority_nid_postfix("presenter");
            } catch (...) {
                started.set_exception(std::current_exception());
                return;
            }
            presentLoop(token, started);
        });
        attached.get();
        vblankThread = Libc::StartHostJThread([this, vblankHz](std::stop_token token) { vblankLoop(token, vblankHz); });
        LibcRegisterShutdown_nid_postfix([] { VideoOutDriver::Get().Shutdown(); });
    } catch (...) {
        if (vblankThread.joinable()) {
            vblankThread.request_stop();
            flipQueue->changed.NotifyAll();
            vblankThread.join();
        }
        if (presentThread.joinable()) {
            presentThread.request_stop();
            flipQueue->changed.NotifyAll();
            presentThread.join();
        }
        OnMainThread([] { SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER); });
        throw;
    }
}

VideoOutDriver::~VideoOutDriver() {
    if (!stopped) Shutdown();
}

void VideoOutDriver::Shutdown() {
    require(std::this_thread::get_id() != presentThread.get_id(), "presentation thread cannot stop itself");
    std::lock_guard shutdownLock(shutdownMutex);
    if (stopped) return;
    LibcRequestShutdown_nid_postfix();
    {
        std::lock_guard queueLock(flipQueue->mutex);
        flipQueue->stopping = true;
    }
    presentThread.request_stop();
    vblankThread.request_stop();
    flipQueue->changed.NotifyAll();
    presentThread.join();
    vblankThread.join();
    {
        std::lock_guard lock(mutex);
        for (int handle = 1; handle < VIDEO_OUT_NUM_MAX; ++handle) {
            if (outputs[handle]) close(handle);
        }
    }
    OnMainThread([] { SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER); });
    stopped = true;
    std::lock_guard lock(flipQueue->mutex);
    if (flipQueue->failure) std::rethrow_exception(flipQueue->failure);
}

int VideoOutDriver::Open(int busType) {
    std::unique_lock lock(mutex);
    const int handle = busType + 1;
    std::shared_ptr<VideoOutConfig> previous;
    for (std::shared_ptr<VideoOutConfig> settled;; settled = previous) {
        {
            std::lock_guard queueLock(flipQueue->mutex);
            if (flipQueue->failure) std::rethrow_exception(flipQueue->failure);
            if (flipQueue->stopping || LibcShutdownToken_nid_postfix().stop_requested()) throw ProcessShutdown{};
        }
        require(handle > 0 && handle < VIDEO_OUT_NUM_MAX, "invalid output bus");
        previous = contexts[handle];
        if (!previous) break;
        {
            std::lock_guard cfgLock(previous->mutex);
            if (previous->opened) return -1;
        }
        if (previous == settled) break;
        lock.unlock();
        AgcDriverWaitIdle_nid_postfix();
        lock.lock();
    }
    uint64_t generation = 1;
    if (previous) {
        std::lock_guard cfgLock(previous->mutex);
        require(previous->generation != std::numeric_limits<uint64_t>::max(), "port generation overflow");
        generation = previous->generation + 1;
    }
    auto cfg = std::make_shared<VideoOutConfig>();
    cfg->generation = generation;
    cfg->busType = busType;
    cfg->opened = true;
    cfg->flipStatus.flipArg = -1;
    cfg->flipStatus.currentBuffer = -1;
    auto output = std::make_shared<VideoOutput>(cfg, flipQueue);
    AgcDriverRegisterVideoOutput_nid_postfix(static_cast<uint32_t>(handle), output);
    contexts[handle] = std::move(cfg);
    outputs[handle] = std::move(output);
    return handle;
}

bool VideoOutDriver::Close(int handle) {
    std::lock_guard lock(mutex);
    if (LibcShutdownToken_nid_postfix().stop_requested()) throw ProcessShutdown{};
    return close(handle);
}

bool VideoOutDriver::close(int handle) {
    require(handle > 0 && handle < VIDEO_OUT_NUM_MAX && outputs[handle] != nullptr, "invalid close handle");
    AgcDriverUnregisterVideoOutput_nid_postfix(static_cast<uint32_t>(handle), outputs[handle]);
    outputs[handle].reset();
    auto cfg = contexts[handle];
    std::lock_guard cfgLock(cfg->mutex);
    cfg->opened = false;
    cfg->closing = true;
    if (cfg->traceBlank) {
        std::fprintf(stderr, "[res-trace] t=%lld close-after-blank drained=%d\n",
                     ResolutionTrace::TimeMs(), int(cfg->traceDrained));
        cfg->traceBlank = cfg->traceDrained = false;
    }
    const auto removeEvents = [](const auto& events, int kind) {
        for (const auto& event : events) {
            const auto result = EqueueDeleteEvent_nid_postfix(event.eq, static_cast<uintptr_t>(kind), EVFILT_VIDEO_OUT);
            require(result == EQUEUE_OK || result == SCE_KERNEL_ERROR_EBADF || result == SCE_KERNEL_ERROR_ENOENT, "event removal during close failed");
        }
    };
    removeEvents(cfg->flipEvents, VIDEO_OUT_EVENT_FLIP);
    removeEvents(cfg->vblankEvents, VIDEO_OUT_EVENT_VBLANK);
    removeEvents(cfg->preVblankEvents, VIDEO_OUT_EVENT_PRE_VBLANK_START);
    removeEvents(cfg->outputModeEvents, VIDEO_OUT_EVENT_SET_MODE);
    removeEvents(cfg->vrrStatusEvents, VIDEO_OUT_EVENT_VRR_STATUS);
    cfg->flipEvents.clear();
    cfg->vblankEvents.clear();
    cfg->preVblankEvents.clear();
    cfg->outputModeEvents.clear();
    cfg->vrrStatusEvents.clear();
    cfg->vblankCond.notify_all();
    flipQueue->changed.NotifyAll();
    return true;
}

std::shared_ptr<VideoOutConfig> VideoOutDriver::GetConfig(int handle) {
    {
        std::lock_guard lock(flipQueue->mutex);
        if (flipQueue->failure) std::rethrow_exception(flipQueue->failure);
        if (flipQueue->stopping || LibcShutdownToken_nid_postfix().stop_requested()) throw ProcessShutdown{};
    }
    std::lock_guard lock(mutex);
    require(handle > 0 && handle < VIDEO_OUT_NUM_MAX && contexts[handle] != nullptr, "invalid output handle");
    auto cfg = contexts[handle];
    std::lock_guard cfgLock(cfg->mutex);
    checkConfig(*cfg);
    return cfg;
}

bool VideoOutDriver::IsOpen(int handle) {
    return GetConfig(handle) != nullptr;
}

bool VideoOutDriver::HasConfig(int handle) {
    std::shared_ptr<VideoOutConfig> cfg;
    {
        std::lock_guard lock(mutex);
        if (handle <= 0 || handle >= VIDEO_OUT_NUM_MAX || contexts[handle] == nullptr) return false;
        cfg = contexts[handle];
    }
    std::lock_guard cfgLock(cfg->mutex);
    return cfg->opened && !cfg->closing;
}

int VideoOutDriver::GetBusType(int handle) {
    std::shared_ptr<VideoOutConfig> cfg;
    {
        std::lock_guard lock(mutex);
        if (handle <= 0 || handle >= VIDEO_OUT_NUM_MAX || contexts[handle] == nullptr) return -1;
        cfg = contexts[handle];
    }
    std::lock_guard cfgLock(cfg->mutex);
    return cfg->opened && !cfg->closing ? cfg->busType : -1;
}

int VideoOutDriver::SubmitFlip(int handle, int index, int flipMode, int64_t flipArg) {
    if (LibcShutdownToken_nid_postfix().stop_requested()) throw ProcessShutdown{};
    if (flipQueue->reservations.load() >= VIDEO_OUT_FLIP_QUEUE_CAPACITY) {
        std::unique_lock lock(flipQueue->mutex);
        const bool room = flipQueue->changed.WaitUntil(lock, TimedWait::DeadlineNanos(FLIP_ROOM_WAIT_MICROS), [&] {
            return flipQueue->failure || flipQueue->stopping || LibcShutdownToken_nid_postfix().stop_requested() || flipQueue->reservations.load() < VIDEO_OUT_FLIP_QUEUE_CAPACITY;
        });
        if (flipQueue->failure) std::rethrow_exception(flipQueue->failure);
        if (flipQueue->stopping || LibcShutdownToken_nid_postfix().stop_requested()) throw ProcessShutdown{};
        if (!room) return VIDEO_OUT_ERROR_FLIP_QUEUE_FULL;
    }
    AgcDriverSubmitFlip_nid_postfix(AgcDriver::FlipInfo{static_cast<std::uint32_t>(handle), index, static_cast<std::uint32_t>(flipMode), flipArg});
    return 0;
}

int VideoOutDriver::SubmitEopFlip(int handle, int index, int flipMode, int64_t flipArg, std::uint32_t* token) {
    std::lock_guard lock(mutex);
    if (handle <= 0 || handle >= VIDEO_OUT_NUM_MAX || !outputs[handle]) return VIDEO_OUT_ERROR_INVALID_HANDLE;
    if (flipMode < VIDEO_OUT_FLIP_MODE_VSYNC || flipMode > 6) return VIDEO_OUT_ERROR_INVALID_VALUE;
    if (index < VIDEO_OUT_BUFFER_INDEX_BLACK || index >= VIDEO_OUT_BUFFER_NUM_MAX) return VIDEO_OUT_ERROR_INVALID_INDEX;
    const auto cfg = contexts[handle];
    {
        std::lock_guard cfgLock(cfg->mutex);
        checkConfig(*cfg);
        if (index >= 0 && !cfg->buffers[index].Occupied()) return VIDEO_OUT_ERROR_INVALID_INDEX;
    }
    const AgcDriver::FlipInfo info{static_cast<std::uint32_t>(handle), index, static_cast<std::uint32_t>(flipMode), flipArg};
    const auto reserved = AgcDriverReserveEopFlip_nid_postfix(info);
    if (reserved == 0) return VIDEO_OUT_ERROR_FLIP_QUEUE_FULL;
    std::memcpy(token, &reserved, sizeof(reserved));
    return 0;
}

void VideoOutDriver::triggerEvents(VideoOutConfig& cfg, int eventKind, void* triggerData) {
    std::vector<EventRegistration>* events = nullptr;
    if (eventKind == VIDEO_OUT_EVENT_FLIP) events = &cfg.flipEvents;
    else if (eventKind == VIDEO_OUT_EVENT_VBLANK) events = &cfg.vblankEvents;
    else if (eventKind == VIDEO_OUT_EVENT_PRE_VBLANK_START) events = &cfg.preVblankEvents;
    else if (eventKind == VIDEO_OUT_EVENT_SET_MODE) events = &cfg.outputModeEvents;
    else throw std::runtime_error("VideoOut: unknown event kind");
    for (auto it = events->begin(); it != events->end();) {
        require(it->generation == cfg.generation, "stale event registration");
        const auto result = EqueueTriggerEvent_nid_postfix(it->eq, static_cast<uintptr_t>(eventKind), EVFILT_VIDEO_OUT, triggerData);
        if (result == SCE_KERNEL_ERROR_EBADF || result == SCE_KERNEL_ERROR_ENOENT) it = events->erase(it);
        else {
            require(result == EQUEUE_OK, "event delivery failed");
            ++it;
        }
    }
}

bool VideoOutDriver::SupportsHighFrameRate() {
    return GetDisplayRefreshRate() >= 120;
}

int VideoOutDriver::GetDisplayRefreshRate() {
    return displayRefreshRate.load();
}

std::uint32_t VideoOutDriver::GetDisplayResolution() {
    if (const auto configured = configuredResolution()) return *configured;
    return displayResolution.load();
}

void VideoOutDriver::updateDisplayRefreshRate() {
    const int display = SDL_GetWindowDisplayIndex(window.Handle());
    if (display < 0) throw std::runtime_error(std::string("SDL_GetWindowDisplayIndex failed: ") + SDL_GetError());
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(display, &mode) != 0) throw std::runtime_error(std::string("SDL_GetCurrentDisplayMode failed: ") + SDL_GetError());
    displayRefreshRate.store(mode.refresh_rate);
    displayResolution.store(resolutionIndex(mode.w, mode.h));
}

void VideoOutDriver::pollHostHdr() {
    hdrProbe.Poll(window.Handle());
    const auto generation = AgcDriver::CurrentHostHdr().generation;
    if (generation == hdrGeneration) return;
    hdrGeneration = generation;
    std::lock_guard lock(mutex);
    for (const auto& cfg : contexts) {
        if (!cfg) continue;
        std::lock_guard cfgLock(cfg->mutex);
        if (!cfg->opened || cfg->closing || cfg->failure) continue;
        triggerEvents(*cfg, VIDEO_OUT_EVENT_SET_MODE, reinterpret_cast<void*>(cfg->outputMode));
    }
}

void VideoOutDriver::vblankEnd(bool standard, bool high) {
    std::lock_guard lock(mutex);
    for (const auto& cfg : contexts) {
        if (!cfg) continue;
        std::lock_guard cfgLock(cfg->mutex);
        if (!cfg->opened || cfg->failure) continue;
        if (!(cfg->outputMode == VIDEO_OUT_OUTPUT_MODE_119_88HZ ? high : standard)) continue;
        require(cfg->vblankStatus.count != std::numeric_limits<uint64_t>::max(), "vblank counter overflow");
        ++cfg->preVblankStatus.count;
        cfg->preVblankStatus.processTime = sceKernelGetProcessTime();
        cfg->preVblankStatus.processTimeCounter = sceKernelGetProcessTimeCounter();
        triggerEvents(*cfg, VIDEO_OUT_EVENT_PRE_VBLANK_START, reinterpret_cast<void*>(cfg->preVblankStatus.count));
        ++cfg->vblankStatus.count;
        cfg->vblankStatus.processTime = sceKernelGetProcessTime();
        cfg->vblankStatus.processTimeCounter = sceKernelGetProcessTimeCounter();
        cfg->vblankStatus.reserved = sceKernelReadTsc();
        triggerEvents(*cfg, VIDEO_OUT_EVENT_VBLANK, reinterpret_cast<void*>(cfg->vblankStatus.count));
        cfg->vblankCond.notify_all();
    }
}

void VideoOutDriver::processFlip(FlipRequest& req) {
    AgcDriver::PerformanceContext timingContext(req.timing.get());
    AgcDriver::PerformanceTimer timing("VideoOut.Flip");
    {
        std::unique_lock lock(req.cfg->mutex);
        timing.Mark("config_mutex_wait");
        req.cfg->CheckAlive();
        if (req.cfg->Closed()) {
            req.ReleaseLocked();
            return;
        }
        if (req.cfg->outputMode == VIDEO_OUT_OUTPUT_MODE_119_88HZ && !SupportsHighFrameRate()) {
            req.cfg->outputMode = VIDEO_OUT_OUTPUT_MODE_DEFAULT;
            triggerEvents(*req.cfg, VIDEO_OUT_EVENT_SET_MODE, reinterpret_cast<void*>(req.cfg->outputMode));
            std::fprintf(stderr, "[videoout] display no longer supports 119.88 Hz; fell back to 59.94 Hz\n");
        }
        require(req.ready && !req.terminal && req.generation == req.cfg->generation, "stale or incomplete flip request");
        const auto interval = static_cast<uint64_t>(req.flipRate + 1);
        require(req.cfg->lastFlipVblank <= std::numeric_limits<uint64_t>::max() - interval, "flip interval overflow");
        const auto target = req.cfg->lastFlipVblank + interval;
        timing.Mark("validate");
        const auto avantV = TempsFenetre::maintenant();
        if (!VideoOutVblank::ConfiguredUnpacedFlips()) req.cfg->vblankCond.wait(lock, req.cfg->shutdownToken, [&] { return req.cfg->vblankStatus.count >= target || req.cfg->failure || req.cfg->closing; });
        TempsFenetre::vblank.ajouter(TempsFenetre::maintenant() - avantV);
        timing.Mark("vblank_wait");
        req.cfg->CheckAlive();
        if (req.cfg->Closed()) {
            req.ReleaseLocked();
            return;
        }
        req.cfg->lastFlipVblank = req.cfg->vblankStatus.count;
    }
    require(req.width != 0 && req.height != 0 && req.width <= static_cast<uint32_t>(std::numeric_limits<int>::max()) && req.height <= static_cast<uint32_t>(std::numeric_limits<int>::max()), "invalid window dimensions");
    if (req.cfg->busType == VIDEO_OUT_BUS_TYPE_OVERLAY) {
        std::lock_guard lock(req.cfg->mutex);
        req.cfg->CheckAlive();
        if (!req.cfg->Closed()) {
            require(!req.terminal && !req.gpuComplete, "invalid GPU completion transition");
            req.gpuComplete = true;
        }
    } else {
        const auto avantLimite = TempsFenetre::maintenant();
        if (!paceFlip(req)) {
            std::lock_guard lock(req.cfg->mutex);
            req.cfg->CheckAlive();
            if (req.cfg->Closed()) {
                req.ReleaseLocked();
                return;
            }
        }
        TempsFenetre::limite.ajouter(TempsFenetre::maintenant() - avantLimite);
        timing.Mark("frame_limit");
        OnMainThread([&] { window.Ensure(req.width, req.height); });
        const auto extensions = windowExtensions(window.Handle());
        const AgcDriver::PresentationWindow target{window.Handle(), extensions, &createWindowSurface, &windowDrawableSize, req.width, req.height, req.timing};
        const auto avantPont = TempsFenetre::maintenant();
        timing.Mark("window_prepare");
        const auto gpuReady = [](void* context) {
            auto& request = *static_cast<FlipRequest*>(context);
            std::lock_guard lock(request.cfg->mutex);
            request.cfg->CheckAlive();
            if (request.cfg->Closed()) return;
            require(!request.terminal && !request.gpuComplete, "invalid GPU completion transition");
            request.gpuComplete = true;
            request.cfg->vblankCond.notify_all();
        };
        const auto plane = overlayPlane();
        if (req.index >= 0 && !req.unregistered) {
            const auto display = DescribeVideoOutBuffer(req.buffer, req.group);
            AgcDriverPresentBuffer_nid_postfix(target, display, plane ? &*plane : nullptr, gpuReady, &req);
        } else {
            AgcDriverPresentClear_nid_postfix(target, req.unregistered || req.index == VIDEO_OUT_BUFFER_INDEX_BLACK, plane ? &*plane : nullptr, gpuReady, &req);
        }
        TempsFenetre::pont.ajouter(TempsFenetre::maintenant() - avantPont);
        timing.Mark("present");
        // Premiere image REELLE : seulement maintenant la fenetre du jeu apparait
        // (ARCHPC_WINDOW_WHEN_READY=1, voir DisplayWindow::Reveal). Un simple
        // effacement ci-dessus (PresentClear) ne revele rien : ce serait exactement
        // la fenetre noire que cette option supprime.
        if (req.index >= 0 && !req.unregistered) OnMainThread([&] { window.Reveal(); });
        OnMainThread([&] { window.UpdateTitle(); });
        timing.Mark("window_title");
    }
    std::unique_lock lock(req.cfg->mutex);
    timing.Mark("completion_mutex_wait");
    req.cfg->CheckAlive();
    if (req.cfg->Closed()) {
        req.ReleaseLocked();
        return;
    }
    require(!req.terminal && req.cfg->generation == req.generation, "flip cancelled during presentation");
    require(req.gpuComplete, "flip submitted before GPU completion");
    require(req.cfg->flipStatus.count != std::numeric_limits<uint64_t>::max(), "flip counter overflow");
    if (!req.anticipe) {   // [flip-tot]
        triggerEvents(*req.cfg, VIDEO_OUT_EVENT_FLIP, reinterpret_cast<void*>(req.flipArg));
        ++req.cfg->flipStatus.count;
    }
    const auto sequence = req.cfg->flipStatus.count;
    const auto processTimeUs = sceKernelGetProcessTime();
    if (!req.anticipe) {
        req.cfg->flipStatus.processTime = processTimeUs;
        req.cfg->flipStatus.processTimeCounter = sceKernelGetProcessTimeCounter();
    }
    // [fps-ecran] rythme des presents, pousse une fois par seconde vers la boite FPS
    {
        static std::uint64_t g_present_total = 0;
        static std::uint64_t t_last = 0;
        static std::uint64_t n_last = 0;
        ++g_present_total;
        const std::uint64_t now_ms = static_cast<std::uint64_t>(GetTickCount64());
        if (t_last == 0) {
            t_last = now_ms;
            n_last = g_present_total;
        } else if (now_ms - t_last >= 1000) {
            const double fps = static_cast<double>(g_present_total - n_last) * 1000.0 /
                               static_cast<double>(now_ms - t_last);
            VideoOut::ShaderScreen::SetFps(static_cast<float>(fps),
                                           fps > 0.0 ? static_cast<float>(1000.0 / fps) : 0.0f);
            t_last = now_ms;
            n_last = g_present_total;
        }
    }
    // [fps-longshot] un temps de trame par present, comme fps_presented
    VideoOut::ShaderScreen::PushFrame();
    if (!req.anticipe) {   // [flip-tot]
        req.cfg->flipStatus.flipArg = req.flipArg;
        const auto previous = req.cfg->flipStatus.currentBuffer;
        if (previous >= 0) {
            auto& label = req.cfg->bufferLabels[previous];
            AgcDriverStoreGuestLabel_nid_postfix(&label, 0);
        }
        req.cfg->flipStatus.currentBuffer = req.index;
    }
    req.cfg->width = req.width;
    req.cfg->height = req.height;
    if (!req.anticipe) --req.cfg->flipStatus.flipPendingNum;
    --req.queue->reservations;
    ++req.cfg->completedPresents;
    req.cfg->completedArgument = req.flipArg;
    req.cfg->completedBlank = req.index == VIDEO_OUT_BUFFER_INDEX_BLANK;
    if (req.cfg->busType == VIDEO_OUT_BUS_TYPE_MAIN && !req.cfg->closing) {
        if (req.index == VIDEO_OUT_BUFFER_INDEX_BLANK && ResolutionTrace::Enabled()) {
            req.cfg->traceBlank = true;
            req.cfg->traceDrained = false;
            std::fprintf(stderr, "[res-trace] t=%lld blank pending=%d\n", ResolutionTrace::TimeMs(),
                         int(req.cfg->flipStatus.flipPendingNum));
        } else if (req.index >= 0 && req.cfg->traceBlank) {
            std::fprintf(stderr, "[res-trace] t=%lld resume-after-blank drained=%d size=%ux%u\n",
                         ResolutionTrace::TimeMs(), int(req.cfg->traceDrained), req.width, req.height);
            req.cfg->traceBlank = req.cfg->traceDrained = false;
        }
    }
    if (req.index >= 0) {
        --req.cfg->bufferPending[req.index];
        req.cfg->bufferReuse[req.index].Complete(req.reuseTicket);
    }
    req.terminal = true;
    req.cfg->vblankCond.notify_all();
    KernelWakeSleepers_nid_no_patch();
    timing.Mark("notify_game");
    const bool mainOutput = req.cfg->busType == VIDEO_OUT_BUS_TYPE_MAIN;
#ifdef _WIN32
    // This is actual completion even if the guest received an early flip event.
    // Only enqueue here. The blank drain still requires zero anticipations.
    const bool liveFrame = mainOutput && !req.cfg->closing && req.index >= 0;
#endif
    lock.unlock();
#ifdef _WIN32
    if (liveFrame) Aps5AfterMainPresent();
#endif
    if (mainOutput) {
        if (auto* telemetry = VideoOutTelemetry::Instance()) {
            telemetry->EmitCompletedFlip(req.generation, sequence, processTimeUs);
        }
    }
}

// [flip-tot] (Claude 15/12) appele par le fil du CP des que la fin de l'image est lue : memes effets visibles du jeu que
// processFlip, sans attendre l'execution ni l'affichage. L'appelant garantit que l'image precedente est finie sur la carte.
void VideoOutDriver::AnticiperFlip(VideoOutConfig& cfg, int index, int64_t flipArg) {
    {
        std::lock_guard lock(cfg.mutex);
        cfg.CheckAlive();
        if (cfg.Closed()) return;
        ++cfg.anticipes;
        ++cfg.annonces;   // [vidage]
        triggerEvents(cfg, VIDEO_OUT_EVENT_FLIP, reinterpret_cast<void*>(flipArg));
        ++cfg.flipStatus.count;
        cfg.flipStatus.processTime = sceKernelGetProcessTime();
        cfg.flipStatus.processTimeCounter = sceKernelGetProcessTimeCounter();
        cfg.flipStatus.flipArg = flipArg;
        const auto previous = cfg.flipStatus.currentBuffer;
        if (previous >= 0) AgcDriverStoreGuestLabel_nid_postfix(&cfg.bufferLabels[previous], 0);
        cfg.flipStatus.currentBuffer = index;
        cfg.vblankCond.notify_all();
    }
    KernelWakeSleepers_nid_no_patch();
}

std::optional<AgcDriver::DisplayBuffer> VideoOutDriver::overlayPlane() {
    std::shared_ptr<VideoOutConfig> overlay;
    {
        std::lock_guard lock(mutex);
        overlay = contexts[VIDEO_OUT_BUS_TYPE_OVERLAY + 1];
    }
    if (!overlay) return std::nullopt;
    std::lock_guard lock(overlay->mutex);
    const auto index = overlay->flipStatus.currentBuffer;
    if (overlay->Closed() || index < 0 || index >= VIDEO_OUT_BUFFER_NUM_MAX || !overlay->buffers[index].Occupied()) return std::nullopt;
    const auto& buffer = overlay->buffers[index];
    return DescribeVideoOutBuffer(buffer, overlay->groups[buffer.groupIndex]);
}

void VideoOutDriver::presentLoop(std::stop_token token, std::promise<void>& started) {
    try {
        OnMainThread([&] {
            window.Ensure(VIDEO_OUT_DEFAULT_WIDTH, VIDEO_OUT_DEFAULT_HEIGHT);
            updateDisplayRefreshRate();
        });
        hdrProbe.Poll(window.Handle());
        const auto extensions = windowExtensions(window.Handle());
        AgcDriverAttachWindow_nid_postfix({window.Handle(), extensions, &createWindowSurface, &windowDrawableSize, VIDEO_OUT_DEFAULT_WIDTH, VIDEO_OUT_DEFAULT_HEIGHT, nullptr});
        hdrGeneration = AgcDriver::CurrentHostHdr().generation;
    } catch (...) {
        hdrProbe.Release();
        OnMainThread([&] { window.Destroy(); });
        started.set_exception(std::current_exception());
        return;
    }
    started.set_value();
    struct DialogPresenter {
        ~DialogPresenter() { ModalDialogSetPresenter_nid_postfix(false); }
    } dialogPresenter;
    std::shared_ptr<FlipRequest> current;
    // Ecran de progression de la compilation des shaders (levier shader-screen, defaut 0).
    // Enabled() est relu une fois : levier 0 -> aucun mapping, aucune lecture, rien n'est appele.
    const bool videoOutShaderScreen     = VideoOut::ShaderScreen::Enabled();
    bool       videoOutShaderScreenDone = false;
    std::optional<PadInput> padInput;
    std::optional<MouseInput> mouseInput;
    std::optional<KeyboardInput> keyboardInput;
    std::optional<ImeTextInput> imeTextInput;
    std::optional<DialogInput> dialogInput;
#if APS5_ENABLE_TIMING_LOG
    std::unique_ptr<FrameTimingLog> timingLog;
#endif
    try {
#if APS5_ENABLE_TIMING_LOG
        timingLog = std::make_unique<FrameTimingLog>();
#endif
        OnMainThread([&] {
            padInput.emplace();
            mouseInput.emplace();
            keyboardInput.emplace();
            imeTextInput.emplace();
            dialogInput.emplace();
            imeTextInput->SetClipboardProvider(&readHostClipboard);
        });
        bool windowCloseSeen = false;
        bool panneauAbandonne = false;
        AgcDriver::FrameTiming::Clock::time_point panneauPremiereAttente{};
        ArchHud::Frame previousHud{};
        bool hasPresented = false;

        while (!token.stop_requested()) {
            {
                std::unique_lock lock(flipQueue->mutex);
                const auto avantFile = TempsFenetre::maintenant();
                flipQueue->changed.WaitUntil(lock, TimedWait::DeadlineNanos(PRESENT_POLL_MICROS), [&] { return token.stop_requested() || flipQueue->failure || !flipQueue->requests.empty(); });
                if (flipQueue->failure) std::rethrow_exception(flipQueue->failure);
                if (token.stop_requested()) break;
                TempsFenetre::vide.ajouter(TempsFenetre::maintenant() - avantFile);
                if (!flipQueue->requests.empty()) {
                    current = std::move(flipQueue->requests.front());
                    flipQueue->requests.pop_front();
                }
            }

            const auto dequeued = AgcDriver::FrameTiming::Clock::now();
            const bool quit = OnMainThread([&] {
                SDL_Event event;
                // count actual focus events, no action on the window
                while (SDL_PollEvent(&event)) {
                    if (TempsFenetre::actif && event.type == SDL_WINDOWEVENT) {
                        if (event.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) ++TempsFenetre::entrees;
                        if (event.window.event == SDL_WINDOWEVENT_FOCUS_LOST) ++TempsFenetre::sorties;
                    }
                    if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE) windowCloseSeen = true;
                    if (event.type == SDL_QUIT) return true;
                    const bool padOwnedMouse = padInput->MouseModeEnabled();
#ifdef _WIN32
                    if (Aps5TouchesEvent(&event)) continue;   // [touches-f1] la touche attendue par F1 ne va ni au menu ni au jeu
#endif
                    feedMenuMouse(event, window);
                    padInput->HandleEvent(event, window);
                    if (window.Handle() != nullptr) {
                        mouseInput->SetPadOwnsMouse(padOwnedMouse || padInput->MouseModeEnabled());
                        mouseInput->HandleEvent(event, SDL_GetWindowID(window.Handle()));
                        mouseInput->SetPadOwnsMouse(padInput->MouseModeEnabled());
                        keyboardInput->HandleEvent(event, SDL_GetWindowID(window.Handle()));
                        imeTextInput->HandleEvent(event, SDL_GetWindowID(window.Handle()));
                        dialogInput->HandleEvent(event, SDL_GetWindowID(window.Handle()));
                    }
                }
                padInput->Update(window);
                updateDisplayRefreshRate();
                return false;
            });
            if (TempsFenetre::actif) {
                TempsFenetre::boucle.ajouter(TempsFenetre::Clock::now() - dequeued);
                ++TempsFenetre::tours;
                if (current) TempsFenetre::file.ajouter(dequeued - current->queuedAt);
            }
            if (quit) {
                LibcRunReportQuitRequested_nid_no_patch(windowCloseSeen);
                LibcRequestExit_nid_postfix(0);
                throw ProcessShutdown{};
            }
            // Tant qu'aucun flip n'est demande, la fenetre n'a aucune image a montrer : VideoOut
            // y peint l'avancement publie par libSceAgcDriver (bloc de memoire partagee nomme,
            // aucun symbole croise). Le premier flip efface le panneau et rend le titre.
            // [panneau-sans-blocage] Retenir les demandes de flip pour garder le panneau
            // visible jusqu'a 100 % a gele le jeu : le guest attend la presentation de son
            // image pour liberer ses fences, et sans elle tout le moteur se bloque
            // (frames=0, journal arrete net). On ne retient donc PLUS aucune image :
            // le panneau s'efface a la premiere image du guest, comportement sain.
            if (videoOutShaderScreen && !videoOutShaderScreenDone) {
                if (current) {
                    VideoOut::ShaderScreen::NoteFlip();   // [panneau-premiere-image]
                    // [panneau-stable] Le panneau vit dans une fenetre enfant : il peut rester
                    // affiche pendant que le guest presente. Il ne s'arrete que lorsqu'il a
                    // lui-meme termine (100 % stabilise + phase de chargement), sinon on
                    // continue simplement de le peindre.
                    if (VideoOut::ShaderScreen::Finished()) {
                        videoOutShaderScreenDone = true;
                        OnMainThread([&] { VideoOut::ShaderScreen::Stop(window.Handle()); });
                    } else {
                        OnMainThread([&] {
                            if (window.Handle() != nullptr) {
                                VideoOut::ShaderScreen::Update(window.Handle());
                            }
                        });
                    }
                } else {
                    OnMainThread([&] {
                        if (window.Handle() != nullptr) {
                            VideoOut::ShaderScreen::Update(window.Handle());
                        }
                    });
                }
            }
            ModalDialogSetPresenter_nid_postfix(window.Handle() != nullptr);
            pollHostHdr();
            if (!current && hasPresented && window.Handle() && archHudEnabled()) {
                // The game blocks at SubmitFlip. Keep input processing on this thread.
                const auto hud = ArchHud::read();
                if ((hud.menu.width || previousHud.menu.width) && std::memcmp(&hud, &previousHud, sizeof(hud))) {
                    const AgcDriver::PresentationWindow refresh{
                        window.Handle(), {}, nullptr, &windowDrawableSize, 0, 0, nullptr};
                    AgcDriverPresentClear_nid_postfix(refresh, false, nullptr, nullptr, nullptr);
                    previousHud = hud;
                }
            }
            OnMainThread([&] {
                // [f1-souris] (Fate, 22/12 14h27) menu F1 ouvert : la souris est rendue au joueur (visible et libre), puis reprise a la fermeture.
                // Ici et pas dans UpdateTitle : le jeu ne presente plus rien pendant la pause du menu.
                static bool menuWas = false;
                const bool menu = Aps5MenuCapturesInput();
                if (menu) {
                    if (SDL_GetRelativeMouseMode() == SDL_TRUE) SDL_SetRelativeMouseMode(SDL_FALSE);
                } else {
                    if (menuWas && padInput->MouseModeEnabled()) SDL_SetRelativeMouseMode(SDL_TRUE);
                    mouseInput->UpdateCapture(!padInput->MouseModeEnabled());
                }
                static bool padWas = false;
                const bool pad = Aps5MenuLastInputPad();   // [dernier-appareil] manette en main : pas de curseur dans F1
                if (menu != menuWas || (menu && pad != padWas)) window.RefreshCursor();
                menuWas = menu;
                padWas = pad;
            });
            if (current) {
                require(current->timing != nullptr, "missing presentation timing");
                current->timing->Add(current->timing->Get("VideoOut", "queue"), dequeued - current->queuedAt);
                ImeKeyboardView keyboardView;
                const bool keyboardShown = ImeReadKeyboardView_nid_postfix(keyboardView);
                AgcDriverSetSystemOverlay_nid_postfix(keyboardShown ? &keyboardView : nullptr);
                ModalDialogView dialogView;
                const bool dialogShown = !keyboardShown && ModalDialogReadView_nid_postfix(dialogView);
                AgcDriverSetSystemDialog_nid_postfix(dialogShown ? &dialogView : nullptr);
                if (TempsFenetre::actif) ++TempsFenetre::images;
                processFlip(*current);
                int windowWidth = 0;
                int windowHeight = 0;
                if (window.Handle() != nullptr) OnMainThread([&] { SDL_GetWindowSize(window.Handle(), &windowWidth, &windowHeight); });
                if (windowWidth > 0 && windowHeight > 0) {
                    const auto presented = AgcDriver::ComputeContainSize_nid_postfix(current->width, current->height, static_cast<std::uint32_t>(windowWidth), static_cast<std::uint32_t>(windowHeight), true);
                    mouseInput->SetPresentation(current->width, current->height, presented.width, presented.height);
                }
                const auto finished = AgcDriver::FrameTiming::Clock::now();
                AgcDriver::FrameTiming::Clock::duration interval{};
                {
                    std::lock_guard lock(current->cfg->mutex);
                    const auto previous = current->cfg->lastTimingFlip;
                    if (previous != AgcDriver::FrameTiming::Clock::time_point{}) interval = finished - previous;
                    current->cfg->lastTimingFlip = finished;
                }
#if APS5_ENABLE_TIMING_LOG
                timingLog->Enqueue(current->timing->Capture(current->outputHandle, current->index, current->flipArg, finished, interval));
#endif
            }
            if (current) {
                hasPresented = true;
                previousHud = {};
                current.reset();
                flipQueue->changed.NotifyAll();
            }
        }
    } catch (const ProcessShutdown&) {
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[videoout] presentation failed: %s\n", error.what());
        std::fflush(stderr);
        std::terminate();
    } catch (...) {
        std::fprintf(stderr, "[videoout] presentation failed with a non-standard exception\n");
        std::fflush(stderr);
        std::terminate();
    }
#if APS5_ENABLE_TIMING_LOG
    try {
        timingLog->Finish();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[videoout] frame timing log failed: %s\n", error.what());
        std::fflush(stderr);
        std::terminate();
    }
#endif
    current.reset();
    {
        std::list<std::shared_ptr<FlipRequest>> cancelled;
        {
            std::lock_guard lock(flipQueue->mutex);
            cancelled.swap(flipQueue->requests);
        }
    }
    try {
        AgcDriverShutdown_nid_postfix();
    } catch (...) {
        std::lock_guard lock(flipQueue->mutex);
        if (!flipQueue->failure) flipQueue->failure = std::current_exception();
    }
    hdrProbe.Release();
    OnMainThread([&] {
        padInput.reset();
        mouseInput.reset();
        keyboardInput.reset();
        imeTextInput.reset();
        window.Destroy();
    });
}

void VideoOutDriver::vblankLoop(std::stop_token token, std::optional<std::uint32_t> hertz) {
    VideoOutVblank::VblankSchedule schedule(hertz);
    auto start = std::chrono::steady_clock::now();
    int currentHz = hertz ? static_cast<int>(*hertz) : 0;
    std::fprintf(stderr, "[vblank-2112] rafraichissement simule au demarrage : %s Hz\n", hertz ? std::to_string(*hertz).c_str() : "59.94");
    std::fflush(stderr);
    try {
        while (!token.stop_requested()) {
            // [vblank-2112] changement a chaud depuis le menu : nouveau rythme a partir de maintenant
            if (const int live = VideoOut::g_live_vblank_hz.load(std::memory_order_relaxed); live > 0 && live != currentHz) {
                currentHz = std::clamp(live, static_cast<int>(VideoOutVblank::MIN_VBLANK_HZ), static_cast<int>(VideoOutVblank::MAX_VBLANK_HZ));
                schedule = VideoOutVblank::VblankSchedule(static_cast<std::uint32_t>(currentHz));
                start = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[vblank-2112] rafraichissement simule -> %d Hz (a chaud)\n", currentHz);
                std::fflush(stderr);
            }
            const auto next = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(schedule.NextNanos()));
            const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(next - std::chrono::steady_clock::now()).count();
            if (remaining > 0) PreciseSleepUs(static_cast<unsigned long long>(remaining));
            {
                std::lock_guard lock(flipQueue->mutex);
                if (token.stop_requested() || flipQueue->failure) return;
            }
            const auto due = schedule.Advance();
            vblankEnd(due.standard, due.high);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[videoout] vblank failed: %s\n", error.what());
        std::fflush(stderr);
        std::terminate();
    } catch (...) {
        std::fprintf(stderr, "[videoout] vblank failed with a non-standard exception\n");
        std::fflush(stderr);
        std::terminate();
    }
}
