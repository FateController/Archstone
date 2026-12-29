#include "../../../../Archstone-Sources/core/ArchHud/ArchHud.hpp"
#include <unordered_map>
#include "../../moteur/contrat/ReglagesVif.hpp"
#include "ShaderScreenPublish.hpp"
#include "prx/libSceAgcDriver/Execution/include/KeyboardOverlay.hpp"
#include <optional>
#include "../../moteur/contrat/GenAdaptative.h"
#include <thread>
#include <stop_token>
// [greffe2] ecran : notre fenetre et nos demandes d'image, leur presenteur (fil a part).
#include "kernel/memory.h"
#include "local/live-counters.h"
#include <string>
#include "common/assert.h"
#include "common/threads.h"
#include "frame-gen.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/presentation/window/startupProgress.h"
#include "graphics/presentation/window/windowInternal.h"
#include "libs/errno.h"

#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceTimer.hpp"
#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/ArchstoneBridge/src/SpinYield.hpp"
#include "prx/libc/include/Shutdown.hpp"

#include <windows.h>
#include <vulkan/vulkan_win32.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
extern "C" int ArchstoneIntroCoupee();   // [intro-0113] SceneGuardAtLoad.cpp

namespace KytyShim::Entry {

Libs::Graphics::RenderContext& Renderer();
void JoinPrestart(bool rethrow);
std::shared_ptr<AgcDriver::IVideoOutput> VideoOutput(std::uint32_t handle);

}

namespace KytyShim::Present {


namespace {

struct PendingFlip {
    std::shared_ptr<AgcDriver::IFlipRequest> request;
    std::uint32_t handle = 0;
    int index = 0;
    std::optional<AgcDriver::DisplayBuffer> source;
    Libs::Graphics::Presenter::Frame* frame = nullptr;
    bool dropped = false;
};

struct ReadyFlip {
    std::weak_ptr<AgcDriver::IFlipRequest> request;
    const void* owner = nullptr;
    std::uint32_t handle = 0;
    int index = 0;
    std::optional<AgcDriver::DisplayBuffer> source;
    Libs::Graphics::Presenter::Frame* frame = nullptr;
};

struct PresentationState {
    verrous::mutex mutex;
    std::unique_ptr<Libs::Graphics::WindowContext> window;
    std::unique_ptr<Libs::VideoOut::VideoOutDriver> driver;
    std::map<std::uint64_t, PendingFlip> flips;
    std::vector<ReadyFlip> ready;
    std::uint64_t nextFlip = 1;
    std::uint32_t dernier = 0;
    void* windowHandle = nullptr;
    HWND attente = nullptr;   // fenetre cachee, jusqu'a ce que la notre existe
    bool attaching = false;
    VkSurfaceKHR (*createSurface)(void* context, VkInstance instance) = nullptr;
};

PresentationState& State() {
    static auto* state = new PresentationState;
    return *state;
}

[[noreturn]] void Stop(const char* where, std::exception_ptr error) noexcept {
    try {
        std::rethrow_exception(error);
    } catch (const ProcessShutdown&) {
        try {
            LibcAwaitExit_nid_postfix();
        } catch (...) {
        }
        std::fprintf(stderr, "[kyty-videoout] %s: process shutdown outside an exit\n", where);
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "[kyty-videoout] %s: %s\n", where, failure.what());
    } catch (...) {
        std::fprintf(stderr, "[kyty-videoout] %s: unknown failure\n", where);
    }
    std::fflush(stderr);
    LibcTerminate_nid_no_patch(1);
}

class BlockingWaiter {
public:
    BlockingWaiter() {
        std::thread([this] { run(); }).detach();
    }

    std::future<void> Start(std::function<void()> blocking) {
        std::packaged_task<void()> task(std::move(blocking));
        auto done = task.get_future();
        {
            std::lock_guard lock(mutex);
            tasks.push_back(std::move(task));
        }
        ready.notify_one();
        return done;
    }

private:
    void run() {
        for (;;) {
            std::packaged_task<void()> task;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock, [this] { return !tasks.empty(); });
                task = std::move(tasks.front());
                tasks.pop_front();
            }
            task();
        }
    }

    verrous::mutex mutex;
    verrous::condition_variable ready;
    std::deque<std::packaged_task<void()>> tasks;
};

struct LoaderLock {
    LoaderLock() { AgcDriverLockVulkanLoader_nid_postfix(); }
    ~LoaderLock() { AgcDriverUnlockVulkanLoader_nid_postfix(); }
    LoaderLock(const LoaderLock&) = delete;
    LoaderLock& operator=(const LoaderLock&) = delete;
};

PFN_vkGetInstanceProcAddr LoaderGetInstanceProcAddr() {
    static const PFN_vkGetInstanceProcAddr proc = [] {
        const LoaderLock lock;
#ifdef _WIN32
        const HMODULE library = LoadLibraryW(L"vulkan-1.dll");
        if (library == nullptr) EXIT("kyty presentation: cannot load vulkan-1.dll: error %lu\n", static_cast<unsigned long>(GetLastError()));
        const auto found = reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(library, "vkGetInstanceProcAddr")));
        if (found == nullptr) EXIT("kyty presentation: vulkan-1.dll has no vkGetInstanceProcAddr\n");
#else
        void* const library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (library == nullptr) EXIT("kyty presentation: cannot load libvulkan.so.1: %s\n", dlerror());
        const auto found = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
        if (found == nullptr) EXIT("kyty presentation: libvulkan.so.1 has no vkGetInstanceProcAddr\n");
#endif
        return found;
    }();
    return proc;
}

template <typename Function>
Function LoaderGlobal(const char* name) {
    const auto function = reinterpret_cast<Function>(LoaderGetInstanceProcAddr()(VK_NULL_HANDLE, name));
    if (function == nullptr) EXIT("kyty presentation: the Vulkan loader has no %s\n", name);
    return function;
}

VKAPI_ATTR VkResult VKAPI_CALL LockedCreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* instance) {
    const LoaderLock lock;
    return LoaderGlobal<PFN_vkCreateInstance>("vkCreateInstance")(info, allocator, instance);
}

VKAPI_ATTR VkResult VKAPI_CALL LockedEnumerateInstanceExtensionProperties(const char* layer, std::uint32_t* count, VkExtensionProperties* properties) {
    const LoaderLock lock;
    return LoaderGlobal<PFN_vkEnumerateInstanceExtensionProperties>("vkEnumerateInstanceExtensionProperties")(layer, count, properties);
}

VKAPI_ATTR VkResult VKAPI_CALL LockedEnumerateInstanceLayerProperties(std::uint32_t* count, VkLayerProperties* properties) {
    const LoaderLock lock;
    return LoaderGlobal<PFN_vkEnumerateInstanceLayerProperties>("vkEnumerateInstanceLayerProperties")(count, properties);
}

VKAPI_ATTR VkResult VKAPI_CALL LockedEnumerateInstanceVersion(std::uint32_t* version) {
    const LoaderLock lock;
    return LoaderGlobal<PFN_vkEnumerateInstanceVersion>("vkEnumerateInstanceVersion")(version);
}

VKAPI_ATTR VkResult VKAPI_CALL LockedEnumeratePhysicalDevices(VkInstance instance, std::uint32_t* count, VkPhysicalDevice* devices) {
    const LoaderLock lock;
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(LoaderGetInstanceProcAddr()(instance, "vkEnumeratePhysicalDevices"));
    if (enumerate == nullptr) EXIT("kyty presentation: the Vulkan loader has no vkEnumeratePhysicalDevices\n");
    return enumerate(instance, count, devices);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL LockedGetInstanceProcAddr(VkInstance instance, const char* name) {
    const auto loader = LoaderGetInstanceProcAddr();
    if (name != nullptr && std::strcmp(name, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&LockedGetInstanceProcAddr);
    if (name != nullptr && instance != VK_NULL_HANDLE && std::strcmp(name, "vkEnumeratePhysicalDevices") == 0) {
        return loader(instance, name) == nullptr ? nullptr : reinterpret_cast<PFN_vkVoidFunction>(&LockedEnumeratePhysicalDevices);
    }
    if (instance == VK_NULL_HANDLE && name != nullptr) {
        if (std::strcmp(name, "vkCreateInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&LockedCreateInstance);
        if (std::strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&LockedEnumerateInstanceExtensionProperties);
        if (std::strcmp(name, "vkEnumerateInstanceLayerProperties") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&LockedEnumerateInstanceLayerProperties);
        if (std::strcmp(name, "vkEnumerateInstanceVersion") == 0) {
            return loader(VK_NULL_HANDLE, name) == nullptr ? nullptr : reinterpret_cast<PFN_vkVoidFunction>(&LockedEnumerateInstanceVersion);
        }
    }
    return loader(instance, name);
}

PFN_vkGetInstanceProcAddr LoadVulkanLoader() {
    LoaderGetInstanceProcAddr();
    return &LockedGetInstanceProcAddr;
}

std::vector<const char*> SurfaceInstanceExtensions(PFN_vkGetInstanceProcAddr proc) {
    const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(proc(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    if (enumerate == nullptr) EXIT("kyty presentation: the Vulkan loader has no vkEnumerateInstanceExtensionProperties\n");
    std::uint32_t count = 0;
    if (enumerate(nullptr, &count, nullptr) != VK_SUCCESS) EXIT("kyty presentation: cannot list the Vulkan instance extensions\n");
    std::vector<VkExtensionProperties> available(count);
    if (enumerate(nullptr, &count, available.data()) != VK_SUCCESS) EXIT("kyty presentation: cannot list the Vulkan instance extensions\n");
    available.resize(count);
#ifdef _WIN32
    static constexpr const char* Candidates[] = {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_win32_surface"};
#else
    static constexpr const char* Candidates[] = {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_xlib_surface", "VK_KHR_xcb_surface", "VK_KHR_wayland_surface"};
#endif
    std::vector<const char*> enabled;
    for (const char* name : Candidates) {
        for (const auto& extension : available) {
            if (std::strcmp(extension.extensionName, name) == 0) {
                enabled.push_back(name);
                break;
            }
        }
    }
    if (enabled.empty() || enabled.front() != Candidates[0] || enabled.size() == 1) EXIT("kyty presentation: the Vulkan loader offers no window surface extension (win32 on Windows; xlib, xcb or wayland on Linux)\n");
    return enabled;
}

HWND FenetreCachee() {   // possedee par un fil a elle, qui lit ses messages
    static HWND cachee = [] {
        std::promise<HWND> prete;
        auto               valeur = prete.get_future();
        std::thread([&prete] {
            WNDCLASSW c{};
            c.lpfnWndProc   = DefWindowProcW;
            c.hInstance     = GetModuleHandleW(nullptr);
            c.lpszClassName = L"ArchstoneGreffe2";
            RegisterClassW(&c);
            prete.set_value(CreateWindowExW(0, c.lpszClassName, L"", WS_POPUP, 0, 0, 1920, 1080, nullptr, nullptr, c.hInstance, nullptr));
            MSG m;
            while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
        }).detach();
        return valeur.get();
    }();
    return cachee;
}

VkSurfaceKHR CreateHostSurface(void* context, VkInstance instance) {
    try {
        auto& state = State();
        if (context != nullptr && state.createSurface != nullptr) return state.createSurface(context, instance);
        const auto creer = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(LoaderGetInstanceProcAddr()(instance, "vkCreateWin32SurfaceKHR"));
        VkWin32SurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        info.hinstance = GetModuleHandleW(nullptr);
        info.hwnd      = FenetreCachee();
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        if (creer != nullptr && info.hwnd != nullptr && creer(instance, &info, nullptr, &surface) == VK_SUCCESS) return surface;
        std::fprintf(stderr, "[greffe2] surface d'attente refusee\n");
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "[greffe2] surface : %s\n", failure.what());
    }
    return VK_NULL_HANDLE;
}

HWND NotreFenetre() {   // la plus grande fenetre visible du jeu : sert a lire l'ecran (Hz, HDR), pas a dessiner
    HWND trouvee = nullptr;
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || GetConsoleWindow() == h) return TRUE;
        auto* m = reinterpret_cast<HWND*>(p);
        RECT  a{}, b{};
        GetClientRect(h, &a);
        if (*m != nullptr) GetClientRect(*m, &b);
        if (static_cast<long long>(a.right) * a.bottom > static_cast<long long>(b.right) * b.bottom) *m = h;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&trouvee));
    return trouvee;
}

Libs::Graphics::WindowContext& AttachedWindow(const AgcDriver::PresentationWindow& window) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    if (state.window == nullptr || state.windowHandle == nullptr || state.windowHandle != window.context) throw std::runtime_error("kyty presentation: the presentation window is not attached");
    return *state.window;
}

void UpdateDrawableSize(Libs::Graphics::WindowContext& host, const AgcDriver::PresentationWindow& window) {
    if (window.getDrawableSize == nullptr) throw std::runtime_error("kyty presentation: missing window drawable size query");
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    window.getDrawableSize(window.context, &width, &height);
    if (width == 0 || height == 0) return;
    Common::LockGuard lock(host.mutex);
    host.graphic_ctx.screen_width = width;
    host.graphic_ctx.screen_height = height;
}

Libs::Graphics::ImageInfo DisplayImageInfo(const AgcDriver::DisplayBuffer& buffer) {
    const auto compression = Libs::Graphics::ClassifyVideoOutCompression(buffer.dccAddress != 0, buffer.dccAddress, buffer.dccControl, buffer.dccClearColor);
    if (compression == Libs::Graphics::VideoOutCompression::Unsupported) throw std::runtime_error("kyty presentation: unsupported DCC display buffer, metadata " + std::to_string(buffer.dccAddress) + ", control " + std::to_string(buffer.dccControl) + ", clear color " + std::to_string(buffer.dccClearColor));
    if (buffer.tilingMode != 0 || buffer.pitchInPixel != 0) throw std::runtime_error("kyty presentation: only render-target tiled display buffers are supported, tiling " + std::to_string(buffer.tilingMode) + ", pitch " + std::to_string(buffer.pitchInPixel));
    if (buffer.width == 0 || buffer.height == 0 || buffer.width > 16384 || buffer.height > 16384) throw std::runtime_error("kyty presentation: invalid display buffer extent");
    if (buffer.address == 0 || (buffer.address & 65535u) != 0) throw std::runtime_error("kyty presentation: display buffer address is not 64 KiB aligned");
    Libs::Graphics::VideoOutPixelFormatInfo format{};
    if (!Libs::Graphics::DecodeVideoOutPixelFormat(buffer.pixelFormat, format)) throw std::runtime_error("kyty presentation: unsupported display pixel format " + std::to_string(buffer.pixelFormat));
    Libs::Graphics::ImageInfo info{};
    info.data = {buffer.address, 0};
    info.pixel_format = format.format;
    info.guest_format = format.guest_format;
    info.type = Libs::Graphics::Prospero::ImageType::kColor2D;
    info.extent = vk::Extent3D{buffer.width, buffer.height, 1};
    info.resources = {1, 1};
    info.bytes_per_block = format.bytes_per_element;
    info.samples = 1;
    info.tile_mode = Libs::Graphics::Prospero::TileMode::kRenderTarget;
    info.bgra16 = format.bgra16;
    info.pitch = Libs::Graphics::TileGetTexturePitch(format.guest_format, buffer.width, info.tile_mode);
    Libs::Graphics::TileSizeAlign total{};
    if (!Libs::Graphics::TileGetTextureTotalSize(format.guest_format, buffer.width, buffer.height, 1, 1, info.tile_mode, false, total) || total.size == 0 || total.align != 65536) throw std::runtime_error("kyty presentation: invalid display buffer footprint");
    info.data.size     = total.size;
    info.mip_layout[0] = {0, total.size, info.pitch, buffer.height};
    if (compression != Libs::Graphics::VideoOutCompression::Uncompressed) {
        info.metadata.range = {buffer.dccAddress, 0};
        info.metadata.kind = Libs::Graphics::ImageMetadataKind::Dcc;
        info.metadata.control = buffer.dccControl;
        info.metadata.compression = compression;
    }
    Libs::Graphics::ImageOps::Validate(info);
    if (!Libs::Graphics::IsSupportedVideoOutFormat(info)) throw std::runtime_error("kyty presentation: unsupported normalized display format");
    return info;
}

void PrepareSource(PendingFlip& flip, Libs::Graphics::Presenter& presenter, Libs::Graphics::CommandBuffer& buffer) {
    flip.source = flip.request->Source();
    if (!flip.source.has_value()) return;
    const auto info = DisplayImageInfo(*flip.source);
    flip.frame = &presenter.PrepareFrame(buffer, info, Libs::Graphics::IsHdrVideoOutPixelFormat(flip.source->pixelFormat));
}

std::uint64_t DropFlip(std::uint32_t handle, int index) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    const auto id = state.nextFlip++;
    state.flips.emplace(id, PendingFlip{nullptr, handle, index, std::nullopt, nullptr, true});
    return id;
}

std::optional<ReadyFlip> TakeReadyFlip(const void* context, Libs::Graphics::Presenter& presenter) {
    std::optional<ReadyFlip> taken;
    std::vector<Libs::Graphics::Presenter::Frame*> abandoned;
    {
        auto& state = State();
        std::lock_guard lock(state.mutex);
        for (auto flip = state.ready.begin(); flip != state.ready.end();) {
            if (flip->request.expired()) {
                if (flip->frame != nullptr) abandoned.push_back(flip->frame);
                flip = state.ready.erase(flip);
            } else if (!taken.has_value() && flip->owner == context) {
                taken = std::move(*flip);
                flip = state.ready.erase(flip);
            } else {
                ++flip;
            }
        }
    }
    for (auto* frame : abandoned) presenter.Discard(*frame);
    if (!taken.has_value()) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) {
            std::fprintf(stderr, "[kyty-videoout] a presentation matches no flip request of the Kyty GPU: the frame is prepared now, out of the flip's command buffer\n");
            std::fflush(stderr);
        }
    }
    return taken;
}

}

void SubmitCpuFlip(Libs::Graphics::GuestGpu& gpu, const AgcDriver::FlipInfo& info) {
    const auto output = Entry::VideoOutput(info.handle);
    if (output == nullptr) throw std::runtime_error("kyty presentation: CPU flip on unregistered output " + std::to_string(info.handle));
    {
        output->WaitForFlipRoom();
    }
    PendingFlip pending{output->Reserve(info), info.handle, info.index, std::nullopt, nullptr};
    if (pending.request == nullptr) throw std::runtime_error("kyty presentation: the video output refused a CPU flip reservation");
    std::uint64_t id = 0;
    {
        auto& state = State();
        std::lock_guard lock(state.mutex);
        id = state.nextFlip++;
        state.flips.emplace(id, std::move(pending));
    }
    gpu.SubmitFlipPreparation(id);
}

verrous::mutex              g_reveil_m;
verrous::condition_variable g_reveil;

// Attend sur un fil a part ; pendant ce temps le fil de la carte sert les commandes du jeu qui arrivent.
void AttendreEnServant(std::function<void()> blocking, bool (*pending)(), void (*serve)()) {
    static auto* const attente = new BlockingWaiter;
    auto fini = std::make_shared<std::atomic<bool>>(false);
    auto resultat = attente->Start([blocking = std::move(blocking), fini] {
        struct Fin { std::shared_ptr<std::atomic<bool>> f; ~Fin() { { std::lock_guard l(g_reveil_m); f->store(true); } g_reveil.notify_all(); } } fin{fini};
        blocking();
    });
    while (!fini->load()) {
        if (pending != nullptr && serve != nullptr && pending()) { serve(); continue; }
        std::unique_lock l(g_reveil_m);
        g_reveil.wait_for(l, std::chrono::microseconds(500), [&] { return fini->load() || (pending != nullptr && pending()); });
    }
    resultat.get();
}

Libs::Graphics::ImageInfo DisplayBufferImage(const AgcDriver::DisplayBuffer& buffer) {
    return DisplayImageInfo(buffer);
}

}

namespace Libs::VideoOut {

struct VideoOutDriver::Impl {
    explicit Impl(Graphics::Presenter& owner) : presenter(owner) {}
    Graphics::Presenter& presenter;
};

VideoOutDriver::VideoOutDriver(uint32_t, uint32_t, Graphics::Presenter& presenter) : m_impl(std::make_unique<Impl>(presenter)) {}

VideoOutDriver::~VideoOutDriver() = default;

VideoOutDriver::Impl& VideoOutDriver::State() noexcept {
    return *m_impl;
}

int VideoOutDriver::SubmitFlipFromGpu(Graphics::CommandBuffer& buffer, int handle, int index, int flip_mode, int64_t flip_arg, uint64_t& request_id) {
    try {
        const auto output = KytyShim::Entry::VideoOutput(static_cast<std::uint32_t>(handle));
        if (output == nullptr) return VIDEO_OUT_ERROR_INVALID_HANDLE;
        {
            auto& etat = KytyShim::Present::State();
            std::lock_guard verrou(etat.mutex);
            etat.dernier = static_cast<std::uint32_t>(handle);
        }
        auto request = output->TryReserve(AgcDriver::FlipInfo{static_cast<std::uint32_t>(handle), index, static_cast<std::uint32_t>(flip_mode), flip_arg});
        if (request == nullptr) return VIDEO_OUT_ERROR_FLIP_QUEUE_FULL;
        KytyShim::Present::PendingFlip pending{std::move(request), static_cast<std::uint32_t>(handle), index, std::nullopt, nullptr};
        KytyShim::Present::PrepareSource(pending, State().presenter, buffer);
        auto& state = KytyShim::Present::State();
        std::lock_guard lock(state.mutex);
        request_id = state.nextFlip++;
        state.flips.emplace(request_id, std::move(pending));
        return OK;
    } catch (const ProcessShutdown&) {
        request_id = KytyShim::Present::DropFlip(static_cast<std::uint32_t>(handle), index);
        return OK;
    } catch (...) {
        KytyShim::Present::Stop("GPU flip submission", std::current_exception());
    }
}

void VideoOutDriver::PrepareFlip(uint64_t request_id, Graphics::CommandBuffer& buffer) {
    try {
        KytyShim::Present::PendingFlip pending;
        auto& state = KytyShim::Present::State();
        {
            std::lock_guard lock(state.mutex);
            const auto found = state.flips.find(request_id);
            if (found == state.flips.end()) throw std::runtime_error("flip preparation for an unknown request " + std::to_string(request_id));
            if (found->second.frame != nullptr || found->second.source.has_value()) throw std::runtime_error("flip request " + std::to_string(request_id) + " prepared twice");
            pending.request = found->second.request;
        }
        KytyShim::Present::PrepareSource(pending, State().presenter, buffer);
        std::lock_guard lock(state.mutex);
        auto& flip = state.flips.at(request_id);
        flip.source = std::move(pending.source);
        flip.frame = pending.frame;
    } catch (...) {
        KytyShim::Present::Stop("CPU flip preparation", std::current_exception());
    }
}

void VideoOutDriver::CompleteFlip(uint64_t request_id) {
    ::KytyShim::SpinYield::OnFlip();
    try {
        std::shared_ptr<AgcDriver::IFlipRequest> request;
        {
            auto& state = KytyShim::Present::State();
            std::lock_guard lock(state.mutex);
            const auto found = state.flips.find(request_id);
            if (found == state.flips.end()) throw std::runtime_error("flip completion for an unknown request " + std::to_string(request_id));
            auto& pending = found->second;
            if (pending.dropped) {
                state.flips.erase(found);
                return;
            }
            request = std::move(pending.request);
            state.ready.push_back({request, dynamic_cast<const void*>(request.get()), pending.handle, pending.index, std::move(pending.source), pending.frame});
            state.flips.erase(found);
        }
        request->GpuReady(std::make_shared<AgcDriver::FrameTiming>(request_id));
    } catch (const ProcessShutdown&) {
    } catch (...) {
        KytyShim::Present::Stop("GPU flip completion", std::current_exception());
    }
}

void VideoOutDriver::WaitForSubmitSlot() {
    try {
        std::uint32_t handle = 0;
        {
            auto& state = KytyShim::Present::State();
            std::lock_guard lock(state.mutex);
            handle = state.dernier;
        }
        const auto output = KytyShim::Entry::VideoOutput(handle);
        if (output == nullptr) throw std::runtime_error("flip slot wait on unregistered output " + std::to_string(handle));
        KytyShim::Present::AttendreEnServant([output] { output->WaitForFlipRoom(); }, &Graphics::GuestGpu::CommandsPending, &Graphics::GuestGpu::ServePendingCommands);
    } catch (const ProcessShutdown&) {
    } catch (...) {
        KytyShim::Present::Stop("flip slot wait", std::current_exception());
    }
}

void VideoOutDriver::WaitFlipDone(int handle, int index, bool (*pending)(), void (*serve)()) {
    try {
        const auto output = KytyShim::Entry::VideoOutput(static_cast<std::uint32_t>(handle));
        if (output == nullptr) throw std::runtime_error("rendering wait on unregistered output " + std::to_string(handle));
        const auto wait = output->CaptureRenderingWait(static_cast<std::uint32_t>(index));
        KytyShim::Present::AttendreEnServant([wait] { wait->Wait(); }, pending, serve);
    } catch (const ProcessShutdown&) {
    } catch (...) {
        KytyShim::Present::Stop("rendering wait", std::current_exception());
    }
}

void VideoOutDriver::InterruptFlipWait() { KytyShim::Present::g_reveil.notify_all(); }
void VideoOutDriver::SubmitFlipPreparation(uint64_t request_id) { KytyShim::Entry::Renderer().GetGpu().SubmitFlipPreparation(request_id); }

VideoOutDriver& VideoOutInit(uint32_t width, uint32_t height, Graphics::Presenter& presenter) {
    auto& state = KytyShim::Present::State();
    std::lock_guard lock(state.mutex);
    EXIT_IF(state.driver != nullptr);
    state.driver = std::make_unique<VideoOutDriver>(width, height, presenter);
    return *state.driver;
}

void VideoOutShutdown() {
    std::unique_ptr<VideoOutDriver> driver;
    {
        auto& state = KytyShim::Present::State();
        std::lock_guard lock(state.mutex);
        driver = std::move(state.driver);
        state.flips.clear();
        state.ready.clear();
    }
}

}

namespace Libs::Graphics {

static std::jthread g_avancement;
// [barre-0110] La liste des programmes a deja ete traduite par ce moteur : la barre ne lui garde plus de place (elle restait vers 35 %
// puis sautait a 100). L'empreinte est la taille et la date du moteur : un autre moteur retraduit, la place revient.
static std::string EmpreinteMoteur() {
    HMODULE module = nullptr;
    wchar_t chemin[1024] = {};
    WIN32_FILE_ATTRIBUTE_DATA a {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&EmpreinteMoteur), &module) ||
        GetModuleFileNameW(module, chemin, 1024) == 0 || !GetFileAttributesExW(chemin, GetFileExInfoStandard, &a)) return {};
    char t[64];
    std::snprintf(t, sizeof(t), "%08lx%08lx-%lu", a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime, a.nFileSizeLow);
    return t;
}
static constexpr const char* ListeFaite = "_PipelineCache/liste-faite.txt";
static bool ListeDejaTraduite(const std::string& moteur) {
    char lu[64] = {};
    if (std::FILE* f = std::fopen(ListeFaite, "rb")) { std::fread(lu, 1, sizeof(lu) - 1, f); std::fclose(f); }
    return !moteur.empty() && moteur == lu;
}
void ReleaseStartupTranslation();   // [liste-2612] pipelineCache.cpp
bool StartupTranslationPending();
Presenter& WindowInit(uint32_t width, uint32_t height) {
    auto& state = KytyShim::Present::State();
    {
        std::lock_guard lock(state.mutex);
        EXIT_IF(state.window != nullptr);
    }
    FrameGen::Initialize();   // [greffe2] KYTY_UPSCALER=dlss : NGX avant l'instance Vulkan, comme leur fenetre
    auto host = std::make_unique<WindowContext>();
    host->graphic_ctx.screen_width = width;
    host->graphic_ctx.screen_height = height;
    host->host_get_instance_proc_addr = KytyShim::Present::LoadVulkanLoader();
    host->host_extensions = KytyShim::Present::SurfaceInstanceExtensions(host->host_get_instance_proc_addr);
    host->host_create_surface = &KytyShim::Present::CreateHostSurface;
    host->CreateVulkan();   // sur la fenetre cachee
    auto& presenter = *host->presenter;
    // [ecran-chargement] (Fate, 23/12 13h50 : plus d'ecran de chargement) la preparation tourne a cote du jeu ; libSceVideoOut peint son avancement
    // et retient la premiere image jusqu'a la fin (prepare-dabord).
    g_avancement = std::jthread([&presenter](std::stop_token fin) {
        using Horloge = std::chrono::steady_clock;
        const auto debut = Horloge::now();
        auto visible = debut;              // la fenetre est a l'ecran
        bool fenetre = false, fini = false;
        const std::string moteur = EmpreinteMoteur();   // [barre-0110]
        const bool dejaFaite = ListeDejaTraduite(moteur);
        double montre = 0;
        double total = 0, reel = 0, base = -1;   // [liste-2612] base : ou en etait la barre quand la traduction de la liste commence
        // (Fate, 23/12 15h49 : la barre commence a 95 %) la relecture prend moins d'une seconde, avant meme que la fenetre arrive : la barre part de
        // zero quand la fenetre est la, suit le vrai travail et ne va jamais plus vite que deux secondes pour tout l'ecran.
        while (!fin.stop_requested() && Horloge::now() - debut < std::chrono::minutes(5)) {
            const auto t = Horloge::now();
            const auto p = presenter.Renderer().GetPipelineCache().GetPrefetchProgress();
            // The startup worker publishes its phase before CreateVulkan returns.
            // A null label means only optional background prefetch (or no work)
            // remains. Do not wait for a timeout on the first launch.
            if (!fini && p.label == nullptr) {
                fini = true;
                reel = 1.0;
                std::fprintf(stderr, "[startup] ready, recorded=%d, background=%zu/%zu\n",
                             total > 0 ? 1 : 0, p.done, p.total);
                if (!dejaFaite && !moteur.empty() && total > 0) {   // [barre-0110]
                    if (std::FILE* f = std::fopen(ListeFaite, "wb")) { std::fwrite(moteur.data(), 1, moteur.size(), f); std::fclose(f); }
                }
            } else if (!fini && p.total != 0) {
                const bool pipelines = std::strstr(p.label, "pipelines") != nullptr, liste = std::strcmp(p.label, "Translating shaders") == 0;
                total = std::max(total, static_cast<double>(p.total));
                const double f = static_cast<double>(p.done) / static_cast<double>(p.total);
                if (liste && base < 0) base = std::min(reel, 0.5);
                // (26/12 22h37 : la barre montait a 96 % avant la liste, puis plus rien ne bougeait et le jeu partait a 14 s) la liste a venir garde sa place
                const double part = StartupTranslationPending() && !dejaFaite ? 0.35 : 1.0;
                reel = std::max(reel, std::min(0.99, liste ? base + f * (1.0 - base) : part * (pipelines ? 0.5 + f * 0.5 : f * 0.5)));
            } else if (!fini && base < 0 && StartupTranslationPending()) {
                reel = std::max(reel, std::min(0.45, reel + 0.0005));   // la liste se lit : pas de total, la barre avance d'un peu plus de 1 % par seconde
            }
            if (!fenetre) {
                auto& etat = KytyShim::Present::State();
                std::lock_guard verrou(etat.mutex);
                if (etat.windowHandle != nullptr) {   // et, lance par Archstone, quand son rideau est tombe
                    static const HANDLE parti = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\ArchstoneLanceurParti");
                    static const auto   vue   = t;
                    if (parti == nullptr || WaitForSingleObject(parti, 0) == WAIT_OBJECT_0 || t - vue > std::chrono::seconds(4)) { fenetre = true; visible = t + std::chrono::milliseconds(800); }
                }
            }
            if (fenetre && t >= visible) {
                montre = std::min({reel, std::chrono::duration<double>(t - visible).count() / 2.0, montre + 0.05});   // [barre-0110] jamais un saut : 5 % par pas de 40 ms
                const double f = montre;
                const auto n = static_cast<std::uint32_t>(std::max(total, 100.0)), a = static_cast<std::uint32_t>(f * n);
                KytyShim::ShaderScreen::Manifest(true, a + (f >= 1.0), n + 1, f >= 1.0 ? 0 : 1, n - a, a, n, f >= 1.0, 1);
                if (fini && f >= 1.0) break;
                // [liste-2612] PC lent : le jeu demarre, la suite se traduit a cote, doucement
                if (base >= 0 && t - visible > std::chrono::seconds(90)) { std::fprintf(stderr, "[liste] %zu/%zu, la suite pendant la partie\n", p.done, p.total); break; }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
        ReleaseStartupTranslation();
        const bool skipIntro = std::getenv("ARCHSTONE_SKIP_INTRO") != nullptr && std::getenv("ARCHSTONE_SKIP_INTRO")[0] == '1';
        const int holdTicks = skipIntro ? 22 : 14;   // [skip-intro] garde le rideau noir le temps de passer les ecrans sautes sans flash
        for (int i = 0; i < holdTicks && !fin.stop_requested(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));   // la barre se remplit
        const auto n = static_cast<std::uint32_t>(std::max(total, 100.0));
        if (skipIntro && ArchstoneIntroCoupee() != 0) ReglagesVif::g_noir_jusqua_ms.store(ReglagesVif::HorlogeMs() + 10000, std::memory_order_release);   // [intro-0113] noir jusqu'au logo
        ReglagesVif::DeclencherFondu(320, 40); // [fondu-menu] fondu noir doux apres la fermeture du rideau shaders
        const bool reste = base >= 0 && !fini;
        KytyShim::ShaderScreen::Manifest(false, n + 1, n + 1, 0, 0, n, n, 1, 1);   // totaux gardes : le jeu repart tout de suite, sans ses 4 s d'attente
        // [barre-jeu] (Fate, 26/12 21h54) ce qui reste se voit pendant la partie, dans le coin du compteur (libSceVideoOut)
        for (int avant = -1; reste && !fin.stop_requested();) {
            const auto p = presenter.Renderer().GetPipelineCache().GetPrefetchProgress();
            if (p.total == 0 || p.done >= p.total) break;
            if (const int v = static_cast<int>(p.done * 100 / p.total); v != avant) { avant = v; ReglagesVif::Ecrire("ARCHSTONE_SHADERS_EN_JEU", std::to_string(v).c_str()); }
            for (int i = 0; i < 10 && !fin.stop_requested(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (reste) ReglagesVif::Ecrire("ARCHSTONE_SHADERS_EN_JEU", "");
    });
    std::lock_guard lock(state.mutex);
    state.window = std::move(host);
    return presenter;
}

void WindowShutdown() {
    if (g_avancement.joinable()) { g_avancement.request_stop(); g_avancement.join(); }
    std::unique_ptr<WindowContext> window;
    {
        auto& state = KytyShim::Present::State();
        std::lock_guard lock(state.mutex);
        window = std::move(state.window);
        state.windowHandle = nullptr;
    }
}

void WindowRun() {}
void WindowHoldForShaderPrefetch() {}
void WindowOutputSize(uint32_t* width, uint32_t* height) {
    auto& state = KytyShim::Present::State();
    std::lock_guard lock(state.mutex);
    *width  = state.window != nullptr ? state.window->graphic_ctx.screen_width : 0;
    *height = state.window != nullptr ? state.window->graphic_ctx.screen_height : 0;
}
void StartupProgressShow(SDL_Window*) {}
void StartupProgressHide() {}
uint32_t WindowContext::InitialWindowFlags(bool) noexcept { return 0; }
void WindowContext::UpdateTitle(uint32_t, const char*) {}
void WindowContext::UpdateIcon() {}
void WindowContext::RunOnMainThread(std::function<void()> tache) { tache(); }
void WindowContext::PostToMainThread(std::function<void()> tache) { tache(); }

// Notre menu F1 et notre compteur : libSceVideoOut les peint dans une memoire partagee, notre afficheur (ArchHud) les pose sur l'image finie.
#include "../../../../Archstone-Sources/core/ArchHud/PanelRenderer.inc"
struct SystemOverlay::Impl {
    GraphicContext&                graphics;
    std::unique_ptr<PanelRenderer> panneaux;
    vk::Extent2D                   taille;
    vk::Format                     format = vk::Format::eUndefined;
    std::optional<AgcDriver::OverlayLayout> message; // fenetre de message ou clavier de la console
};
SystemOverlay::SystemOverlay(GraphicContext& g): m_impl(new Impl {g, nullptr, {}, vk::Format::eUndefined, {}}) {}
SystemOverlay::~SystemOverlay() = default;
bool SystemOverlay::PrepareFrame(vk::Extent2D taille, vk::Format format, uint32_t, SystemOverlayHud*) {
    m_impl->taille  = taille;
    m_impl->message = AgcDriver::SystemOverlayLayout(VkExtent2D {taille.width, taille.height});
    if (m_impl->message) return true;
    const uint8_t fondu = ReglagesVif::AlphaFondu();
    if (!archHudEnabled() && fondu == 0) return false;
    if (!m_impl->panneaux || m_impl->format != format) {
        auto p = std::make_unique<PanelRenderer>(m_impl->graphics);
        if (!p->init(format)) return false;
        m_impl->panneaux = std::move(p);
        m_impl->format   = format;
    }
    m_impl->taille = taille;
    return true;
}
void SystemOverlay::Record(vk::CommandBuffer commande, vk::ImageView cible) {
    if (!m_impl->panneaux && !m_impl->message) return;
    vk::RenderingAttachmentInfo a {};
    a.imageView = cible; a.imageLayout = vk::ImageLayout::eColorAttachmentOptimal; a.loadOp = vk::AttachmentLoadOp::eLoad; a.storeOp = vk::AttachmentStoreOp::eStore;
    vk::RenderingInfo r {};
    r.renderArea.extent = m_impl->taille; r.layerCount = 1; r.colorAttachmentCount = 1; r.pColorAttachments = &a;
    commande.beginRendering(&r);
    if (m_impl->message) {   // memes rectangles et memes couleurs que l'ancien moteur
        static constexpr std::array<std::array<float, 4>, AgcDriver::OverlayColorCount> teintes {{{0.0f, 0.0f, 0.0f, 0.6f}, {1.0f, 1.0f, 1.0f, 1.0f}, {0.35f, 0.8f, 0.35f, 1.0f}, {0.06f, 0.07f, 0.09f, 0.94f}, {0.22f, 0.24f, 0.29f, 1.0f}, {1.0f, 0.78f, 0.2f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f}}};
        std::vector<vk::ClearRect> suite;
        std::size_t                teinte = 0;
        const auto vider = [&] {
            if (suite.empty()) return;
            const auto& c = teintes[teinte];
            vk::ClearAttachment e {};
            e.aspectMask       = vk::ImageAspectFlagBits::eColor;
            e.clearValue.color = vk::ClearColorValue(std::array<float, 4> {c[0] * c[3], c[1] * c[3], c[2] * c[3], 1.0f});
            commande.clearAttachments(1, &e, static_cast<uint32_t>(suite.size()), suite.data());
            suite.clear();
        };
        const auto l = static_cast<int64_t>(m_impl->taille.width), h = static_cast<int64_t>(m_impl->taille.height);
        for (const auto& q: m_impl->message->rects) {
            const auto x0 = std::clamp<int64_t>(q.x, 0, l), y0 = std::clamp<int64_t>(q.y, 0, h);
            const auto x1 = std::clamp<int64_t>(int64_t {q.x} + q.width, 0, l), y1 = std::clamp<int64_t>(int64_t {q.y} + q.height, 0, h);
            if (x1 <= x0 || y1 <= y0) continue;
            const std::size_t c = q.color < AgcDriver::OverlayColorCount ? q.color : 0;
            if (c != teinte) { vider(); teinte = c; }
            suite.push_back({vk::Rect2D {{static_cast<int32_t>(x0), static_cast<int32_t>(y0)}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}}, 0, 1});
        }
        vider();
        commande.endRendering();
        return;
    }
    const uint8_t fondu = ReglagesVif::AlphaFondu();
    if (archHudEnabled()) {
        m_impl->panneaux->draw(commande, m_impl->taille, false);
        if (fondu == 0) m_impl->panneaux->draw(commande, m_impl->taille, true);
    }
    // [intro-0113] noir plein, pose sans le shader des panneaux : drawFade lui donne une largeur de 0, et il jette alors tous ses pixels (aucun de nos
    // fondus n'a jamais rien dessine, partie48). Les autres fondus restent tels quels, invisibles : les montrer changerait les transitions du jeu.
    if (const uint64_t noir = ReglagesVif::g_noir_jusqua_ms.load(std::memory_order_acquire); noir != 0 && ReglagesVif::HorlogeMs() < noir) {
        vk::ClearAttachment e {};
        e.aspectMask       = vk::ImageAspectFlagBits::eColor;
        e.clearValue.color = vk::ClearColorValue(std::array<float, 4> {0.0f, 0.0f, 0.0f, 1.0f});
        const vk::ClearRect tout {vk::Rect2D {{0, 0}, m_impl->taille}, 0, 1};
        commande.clearAttachments(1, &e, 1, &tout);
    } else if (fondu > 0) m_impl->panneaux->drawFade(commande, m_impl->taille, fondu);
    commande.endRendering();
}
void SystemOverlay::ReleaseVulkan() { m_impl->panneaux.reset(); }
SystemOverlayVisualState GetSystemOverlayVisualState() noexcept {
    const auto f = archHudEnabled() ? ArchHud::read() : ArchHud::Frame {};
    const uint8_t fondu = ReglagesVif::AlphaFondu();
    return {AgcDriver::SystemOverlayShown() || f.menu.width > 0 || f.fps.width > 0 || fondu > 0,
            f.menu.revision + (uint64_t {f.fps.revision} << 32u) + (uint64_t {fondu} << 48u)};
}
void InitializeSystemOverlayInput() {}
void ShutdownSystemOverlayInput() {}
bool ProcessSystemOverlayInput(const SDL_Event&) { return false; }

}

extern "C" void AgcDriverAttachWindow_nid_postfix(const AgcDriver::PresentationWindow& window) {
    if (window.context == nullptr || window.createSurface == nullptr || window.getDrawableSize == nullptr) throw std::runtime_error("kyty presentation: incomplete presentation window");
    KytyShim::Entry::JoinPrestart(true);
    static_cast<void>(KytyShim::Entry::Renderer());
    auto& state = KytyShim::Present::State();
    Libs::Graphics::WindowContext* host = nullptr;
    {
        std::lock_guard lock(state.mutex);
        if (state.window == nullptr) throw std::runtime_error("kyty presentation: the Kyty GPU started without its window context");
        if (state.attaching || state.windowHandle != nullptr) throw std::runtime_error("kyty presentation: the Kyty presenter is already bound to a window and cannot move to another one");
        for (const char* needed : window.extensions) {
            bool enabled = false;
            for (const char* name : state.window->host_extensions) enabled = enabled || std::strcmp(name, needed) == 0;
            if (!enabled) throw std::runtime_error(std::string("kyty presentation: the window needs the Vulkan instance extension ") + needed + ", which the Kyty instance did not enable");
        }
        state.createSurface = window.createSurface;
        state.attaching = true;
        host = state.window.get();
    }
    KytyShim::Present::UpdateDrawableSize(*host, window);
    host->host_hwnd.store(KytyShim::Present::NotreFenetre());
    host->host_new_context.store(window.context);   // le presenteur refait surface et images au prochain affichage
    host->presenter->RequestSwapchainRecreate();
    std::fprintf(stderr, "[greffe2] fenetre branchee (%ux%u)\n", host->graphic_ctx.screen_width, host->graphic_ctx.screen_height);
    std::lock_guard lock(state.mutex);
    state.windowHandle = window.context;
    state.attaching = false;
}

namespace KytyShim::Present {
namespace {
// Secours : une image demandee sans passer par le tampon de commandes.
Libs::Graphics::Presenter::Frame& PreparerMaintenant(Libs::Graphics::RenderContext& renderer, Libs::Graphics::Presenter& presenter, const AgcDriver::DisplayBuffer& buffer) {
    const auto info = DisplayImageInfo(buffer);
    const bool hdr  = Libs::Graphics::IsHdrVideoOutPixelFormat(buffer.pixelFormat);
    Libs::Graphics::Presenter::Frame* image = nullptr;
    auto fini = std::make_shared<std::binary_semaphore>(0);
    renderer.GetGpu().SendCommandSync([&] {
        auto& scheduler = renderer.GetCommandScheduler();
        image = &presenter.PrepareFrame(scheduler.Current(), info, hdr);
        scheduler.DeferPriorityOperation([fini] { fini->release(); });
        scheduler.Flush();
    });
    fini->acquire();
    return *image;
}
extern "C" std::uint64_t ArchstoneGreffe2Fautes(int quoi);
extern "C" void ArchstoneGreffe2Origines(unsigned images);
// [f1-direct] generation d'images : le choix de F1, le mode adaptatif (GenAdaptative.h, regle de Fate du 22/12 21h00 : jamais de limite posee sur
// les vraies images) et les images affichees pour le compteur.
void GenerationDeF1() {
    using Horloge = std::chrono::steady_clock;
    static Libs::Graphics::ImageGen::Adaptatif decision;
    static auto debut = Horloge::now(), mesure = debut, compteur = debut;
    static int  plafond = -1;
    const auto  t = Horloge::now();
    const int   v = ReglagesVif::Lire("APS5_FG_VOULU", 0);
    if (ReglagesVif::g_gen_voulu.exchange(v) != v) std::fprintf(stderr, "[f1-direct] generation demandee : %d\n", v);
    const bool fsr = v == 1 || v == 21, adapte = v == 20 || v == 21;
    int        images = v == 1 ? 1 : v >= 12 && v <= 16 ? v - 11 : 0;
    if (adapte) {
        const int    max   = fsr ? 2 : ReglagesVif::g_gen_dlss_max.load() + 1;
        const double duree = std::chrono::duration<double>(t - mesure).count();
        images = std::min(decision.Actuel(), max) - 1;
        if (duree >= 0.5) {
            mesure = t;
            const double vraies = ReglagesVif::g_adapt_vraies.exchange(0) / duree;
            if (duree <= 2.0 && vraies >= 5.0) {
                const double dort   = std::clamp(ReglagesVif::Nombre("APS5_FG_DORT") / 100.0, 0.0, 0.9);
                const double limite = ReglagesVif::Nombre("APS5_FG_LIMITE"), ecran = ReglagesVif::Nombre("APS5_FG_ECRAN");
                const int    avant  = decision.Actuel();
                images = decision.Decider(vraies / (1.0 - dort), limite > 0.0 ? limite : ecran > 0.0 ? ecran : 60.0, max, std::chrono::duration<double>(t - debut).count()) - 1;
                if (images + 1 != avant) std::fprintf(stderr, "[gen-adapt] x%d -> x%d : jeu %.1f/s\n", avant, images + 1, vraies);
                if (const int voulu = static_cast<int>(limite + 0.5); voulu != plafond) { plafond = voulu; ReglagesVif::Ecrire("APS5_FG_PLAFOND", std::to_string(voulu).c_str()); }
            }
        }
    }
    Libs::Graphics::FrameGen::Regler(v != 0, fsr, images);
    if (!Libs::Graphics::FrameGen::PresenterGenerates()) ReglagesVif::NoterImages(1, 0);
    if (const double s = std::chrono::duration<double>(t - compteur).count(); s >= 0.9) {
        compteur = t;
        const double vraies = ReglagesVif::g_vraies.exchange(0) / s, generees = ReglagesVif::g_generees.exchange(0) / s;
        char texte[48];
        std::snprintf(texte, sizeof(texte), "%.0f %.0f", vraies, generees);
        ReglagesVif::Ecrire("APS5_FG_RATES", texte);
        std::snprintf(texte, sizeof(texte), "%.0f", generees < 1.0 ? 0.0 : vraies + generees);
        ReglagesVif::Ecrire("APS5_FG_AFFICHEES", texte);
    }
}
void EssaiMessage() {   // essai hors jeu seulement : une fenetre de message de la console
    static const bool essai = std::getenv("ARCHSTONE_FG_TEST") != nullptr;
    static int        avant = 0;
    if (!essai) return;
    const int v = ReglagesVif::Lire("ARCHSTONE_ESSAI_MESSAGE", 0);
    if (v == avant) return;
    avant = v;
    if (v == 0) { AgcDriverSetSystemDialog_nid_postfix(nullptr); return; }
    ModalDialogView vue; vue.message = u"SAVE DATA ?"; vue.buttons.resize(2); vue.buttons[0].label = u"YES"; vue.buttons[1].label = u"NO";
    AgcDriverSetSystemDialog_nid_postfix(&vue);
}
void Compter() {
    EssaiMessage();   // une ligne toutes les 5 s dans le journal de la partie
    static verrous::mutex m;
    static auto       debut = std::chrono::steady_clock::now();
    static unsigned   n = 0;
    std::lock_guard l(m);
    {   // [f1-direct] les choix de F1, une fois par image
        ReglagesVif::Relever(Libs::Graphics::FrameGen::UpscalerReady(), true);
        static auto& nettete = LiveSwitch::Find("fsr_sharpness_pct", -1);
        if (const int v = ReglagesVif::Lire("APS5_FSR_SHARP_PERCENT", -1); v >= 0 && v <= 100) nettete.store(v, std::memory_order_relaxed);
        GenerationDeF1();
    }
    ++n;
    const auto t = std::chrono::steady_clock::now();
    const double s = std::chrono::duration<double>(t - debut).count();
    static const double periode = [] { const char* e = std::getenv("ARCHSTONE_COMPTE_S"); return e != nullptr && std::atof(e) > 0 ? std::atof(e) : 5.0; }();
    if (s < periode) return;
    std::fprintf(stderr, "[greffe2] fps=%.1f fautes=%llu perdues=%llu\n", n / s, static_cast<unsigned long long>(ArchstoneGreffe2Fautes(0)), static_cast<unsigned long long>(ArchstoneGreffe2Fautes(1)));
    std::fflush(stderr);
    static std::uint64_t avant[LiveCounters::Count] {};   // memes compteurs que KytyPS5-DSW (LIVE_COUNTERS), par image
    std::string ligne = "[greffe2-compteurs]";
    char mot[96];
    for (std::uint32_t i = 0; i < LiveCounters::Count; ++i) {
        const auto v = LiveCounters::Value(i);
        if (v != avant[i] && n != 0) { std::snprintf(mot, sizeof mot, " %s=%.1f", LiveCounters::Names[i], static_cast<double>(v - avant[i]) / n); ligne += mot; }
        avant[i] = v;
    }
    static std::uint64_t uniques[3] {};
    const char* const noms[3] = {" unique_demandes=%.1f", " unique_sans_fond=%.1f", " unique_partage=%.1f"};
    for (int i = 0; i < 3; ++i) { const auto v = Libs::LibKernel::Memory::CompteUnique(i); if (n != 0) { std::snprintf(mot, sizeof mot, noms[i], static_cast<double>(v - uniques[i]) / n); ligne += mot; } uniques[i] = v; }
    std::fprintf(stderr, "%s\n", ligne.c_str());
    ArchstoneGreffe2Origines(n);
    std::fflush(stderr);
    n = 0; debut = t;
}
void DirePlan(const AgcDriver::DisplayBuffer* plan) {
    static std::atomic<bool> dit{false};
    if (plan != nullptr && !dit.exchange(true)) std::fprintf(stderr, "[greffe2] le jeu demande un second plan d'image : pas encore dessine\n");
}
}
}

extern "C" void AgcDriverPresentBuffer_nid_postfix(const AgcDriver::PresentationWindow& window, const AgcDriver::DisplayBuffer& buffer, const AgcDriver::DisplayBuffer* plane, void (*gpuReady)(void*), void* context) {
    if (gpuReady == nullptr || context == nullptr) throw std::runtime_error("kyty presentation: missing GPU completion callback");
    auto& host = KytyShim::Present::AttachedWindow(window);
    KytyShim::Present::UpdateDrawableSize(host, window);
    KytyShim::Present::DirePlan(plane);
    auto& presenter = *host.presenter;
    const auto flip = KytyShim::Present::TakeReadyFlip(context, presenter);
    if (flip.has_value() && flip->frame != nullptr && flip->source == buffer) {
        presenter.Submit(*flip->frame);
    } else {
        if (flip.has_value() && flip->frame != nullptr) presenter.Discard(*flip->frame);
        presenter.Submit(KytyShim::Present::PreparerMaintenant(*host.render_context, presenter, buffer));
    }
    KytyShim::Present::Compter();
    gpuReady(context);
}

extern "C" void AgcDriverPresentClear_nid_postfix(const AgcDriver::PresentationWindow& window, bool opaque, const AgcDriver::DisplayBuffer* plane, void (*gpuReady)(void*), void* context) {
    if (gpuReady == nullptr && context == nullptr) {   // menu F1 ouvert, jeu en pause : la derniere image, avec le menu a jour
        auto& host = KytyShim::Present::AttachedWindow(window);
        KytyShim::Present::UpdateDrawableSize(host, window);
        auto& p = *host.presenter;
        for (int i = 0; i < 50 && !p.PresentIdle(); ++i) Sleep(1);
        if (p.PresentIdle()) if (auto* derniere = p.PrepareLastFrame()) p.Submit(*derniere, true);
        return;
    }
    if (gpuReady == nullptr || context == nullptr) throw std::runtime_error("kyty presentation: missing GPU completion callback");
    if (window.width == 0 || window.height == 0) throw std::runtime_error("kyty presentation: invalid output extent");
    auto& host = KytyShim::Present::AttachedWindow(window);
    KytyShim::Present::UpdateDrawableSize(host, window);
    KytyShim::Present::DirePlan(plane);
    auto& presenter = *host.presenter;
    if (const auto flip = KytyShim::Present::TakeReadyFlip(context, presenter); flip.has_value() && flip->frame != nullptr) presenter.Discard(*flip->frame);
    presenter.SubmitBlank(window.width, window.height, opaque);
    gpuReady(context);
}

extern "C" void AgcDriverReleaseWindow_nid_postfix(void* window) {
    auto& state = KytyShim::Present::State();
    std::lock_guard lock(state.mutex);
    if (window != nullptr && state.windowHandle == window) state.windowHandle = nullptr;
}
