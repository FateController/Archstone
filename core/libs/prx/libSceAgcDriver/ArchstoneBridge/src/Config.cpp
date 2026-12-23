#include "prx/libSceAgcDriver/ArchstoneBridge/src/Runtime.hpp"
#include "prx/libSceAgcDriver/ArchstoneBridge/src/NativeRt.hpp"
#include "prx/libSceVideoOut/include/VblankSchedule.hpp"

#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <magic_enum.hpp>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ArchShim {
namespace {

using Options = Config::ConfigOptions;

std::atomic<NativeRt::Mode> nativeRtMode{NativeRt::Mode::Auto};

struct Flag {
    const char* variable;
    bool Options::* field;
};

constexpr Flag Flags[] = {
    {"ARCH_FULLSCREEN", &Options::fullscreen_enabled},
    {"ARCH_HDR", &Options::hdr_enabled},
    {"ARCH_HIDE_CURSOR", &Options::hide_cursor_enabled},
    {"ARCH_STRETCH", &Options::stretch_enabled},
    {"ARCH_VR", &Options::vr_enabled},
    {"ARCH_TRINITY", &Options::pro_enabled},
    {"ARCH_VULKAN_VALIDATION", &Options::vulkan_validation_enabled},
    {"ARCH_GPU_ASSISTED_VALIDATION", &Options::gpu_assisted_validation_enabled},
    {"ARCH_SHADER_VALIDATION", &Options::shader_validation_enabled},
    {"ARCH_SHADER_CACHE", &Options::shader_cache_enabled},
    {"ARCH_PIPELINE_MANIFEST", &Options::pipeline_manifest_enabled},
    {"ARCH_RECORD_PIPELINE_MANIFEST", &Options::pipeline_manifest_record},
    {"ARCH_STRICT_PIPELINE_MANIFEST", &Options::pipeline_manifest_strict},
    {"ARCH_TESSELLATION", &Options::tessellation_enabled},
    {"ARCH_OCCLUSION_QUERIES", &Options::occlusion_queries_enabled},
    {"ARCH_RELAXED_SHADER_FLOAT", &Options::relaxed_shader_float},
    {"ARCH_ASYNC_PIPELINES", &Options::async_pipelines_enabled},
    {"ARCH_RT_STATS", &Options::rt_stats_enabled},
    {"ARCH_COMMAND_BUFFER_DUMP", &Options::command_buffer_dump_enabled},
    {"ARCH_GRAPHICS_DEBUG_DUMP", &Options::graphics_debug_dump_enabled},
    {"ARCH_PROFILE", &Options::profiler_enabled},
    {"ARCH_SPIRV_DEBUG_PRINTF", &Options::spirv_debug_printf_enabled},
    {"ARCH_RENDERDOC", &Options::renderdoc_enabled},
    {"ARCH_READBACK_LINEAR_IMAGES", &Options::readback_linear_images},
    {"ARCH_READBACK_TILED_IMAGES", &Options::readback_tiled_images},
    {"ARCH_READBACK_STORAGE_IMAGES", &Options::readback_storage_images},
    {"ARCH_SYNC_RAW_IMAGE_BUFFERS", &Options::sync_raw_image_buffers},
    {"ARCH_PERF_OVERLAY", &Options::perf_overlay_enabled},
    {"ARCH_TROPHY_NOTIFICATIONS", &Options::trophy_enabled},
};

struct Number {
    const char* variable;
    std::uint32_t Options::* field;
    std::uint32_t minimum;
    std::uint32_t maximum;
};

constexpr Number Numbers[] = {
    {"ARCH_SCREEN_WIDTH", &Options::screen_width, 1, 0xffffffffu},
    {"ARCH_SCREEN_HEIGHT", &Options::screen_height, 1, 0xffffffffu},
    {"ARCH_VBLANK_FREQUENCY", &Options::vblank_frequency, 0, 0xffffffffu},
    {"ARCH_FLUSH_DRAWS", &Options::flush_draws, 0, 0xffffffffu},
    {"ARCH_TROPHY_DURATION", &Options::trophy_duration_seconds, 0, 0xffffffffu},
    {"ARCH_CONSOLE_LANGUAGE", &Options::console_language, 0, Config::MAX_CONSOLE_LANGUAGE},
};

struct Path {
    const char* variable;
    std::filesystem::path Options::* field;
};

constexpr Path Paths[] = {
    {"ARCH_DLSS_FOLDER", &Options::dlss_folder},
    {"ARCH_FSR_FOLDER", &Options::fsr_folder},
    {"ARCH_SHADER_LOG_FOLDER", &Options::shader_log_folder},
    {"ARCH_COMMAND_BUFFER_DUMP_FOLDER", &Options::command_buffer_dump_folder},
    {"ARCH_PRINTF_OUTPUT_FILE", &Options::printf_output_file},
    {"ARCH_SESSION_LOG", &Options::session_log_file},
};

const char* Read(const char* variable, std::string& applied) {
    const char* value = std::getenv(variable);
    if (value == nullptr || *value == '\0') return nullptr;
    applied += applied.empty() ? "" : " ";
    applied += variable;
    applied += '=';
    applied += value;
    return value;
}

template <typename Integer>
bool ParseInteger(std::string_view text, Integer& out) {
    Integer value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return false;
    out = value;
    return true;
}

template <typename Enum>
void ReadEnum(const char* variable, Enum& out, std::string& applied) {
    const char* value = Read(variable, applied);
    if (value == nullptr) return;
    const auto parsed = magic_enum::enum_cast<Enum>(std::string_view(value), magic_enum::case_insensitive);
    if (!parsed.has_value()) {
        std::string expected;
        for (const auto name : magic_enum::enum_names<Enum>()) {
            expected += expected.empty() ? "" : ", ";
            expected += name;
        }
        EXIT("ArchShim: %s=%s is not one of %s\n", variable, value, expected.c_str());
    }
    out = *parsed;
}

Options OptionsFromEnvironment(std::string& applied) {
    Options options;
    for (const auto& flag : Flags) {
        const char* value = Read(flag.variable, applied);
        if (value == nullptr) continue;
        const std::string_view text(value);
        if (text != "0" && text != "1") EXIT("ArchShim: %s=%s is neither 0 nor 1\n", flag.variable, value);
        options.*flag.field = text == "1";
    }
    const char* nativeRt = Read("ARCH_NATIVE_RT", applied);
    const auto mode = NativeRt::ParseMode(nativeRt);
    if (!mode.has_value()) EXIT("ArchShim: ARCH_NATIVE_RT=%s is neither 0 nor 1\n", nativeRt);
    options.native_rt = *mode != NativeRt::Mode::Off;
    nativeRtMode.store(*mode, std::memory_order_relaxed);
    for (const auto& number : Numbers) {
        const char* value = Read(number.variable, applied);
        if (value == nullptr) continue;
        std::uint32_t parsed = 0;
        if (!ParseInteger(value, parsed) || parsed < number.minimum || parsed > number.maximum) EXIT("ArchShim: %s=%s is not a whole number from %u to %u\n", number.variable, value, number.minimum, number.maximum);
        options.*number.field = parsed;
    }
    try {
        if (const auto hertz = VideoOutVblank::ConfiguredVblankHz()) options.vblank_frequency = *hertz;
    } catch (const std::runtime_error& error) {
        EXIT("ArchShim: %s\n", error.what());
    }
    for (const auto& path : Paths) {
        if (const char* value = Read(path.variable, applied)) options.*path.field = std::filesystem::path(value);
    }
    if (const char* value = Read("ARCH_GPU", applied); value != nullptr && !ParseInteger(value, options.gpu_index)) EXIT("ArchShim: ARCH_GPU=%s is not a GPU index\n", value);
    if (const char* value = Read("ARCH_DLSS_PRESET", applied); value != nullptr) {
        const std::string_view text(value);
        if (text.size() != 1 || text[0] < 'A' || text[0] > 'O') EXIT("ArchShim: ARCH_DLSS_PRESET=%s is not a letter from A to O\n", value);
        options.dlss_preset = static_cast<std::uint32_t>(text[0] - 'A' + 1);
    }
    ReadEnum("ARCH_PRESENT_MODE", options.present_mode, applied);
    ReadEnum("ARCH_PSSR_UPSCALER", options.pssr_upscaler, applied);
    ReadEnum("ARCH_PIPELINE_PRECOMPILE", options.pipeline_precompile, applied);
    ReadEnum("ARCH_SHADER_LOG_DIRECTION", options.shader_log_direction, applied);
    ReadEnum("ARCH_PRINTF_DIRECTION", options.printf_direction, applied);
    if (options.gpu_assisted_validation_enabled) options.vulkan_validation_enabled = true;
    return options;
}

bool HasExtension(const std::vector<vk::ExtensionProperties>& extensions, std::string_view name) {
    for (const auto& extension : extensions) {
        if (name == extension.extensionName.data()) return true;
    }
    return false;
}

NativeRt::DeviceSupport QueryDeviceSupport(vk::PhysicalDevice device) {
    std::uint32_t count = 0;
    auto result = device.enumerateDeviceExtensionProperties(nullptr, &count, nullptr);
    std::vector<vk::ExtensionProperties> extensions(count);
    if (result == vk::Result::eSuccess) result = device.enumerateDeviceExtensionProperties(nullptr, &count, extensions.data());
    extensions.resize(count);
    if (result != vk::Result::eSuccess) EXIT("ArchShim: vkEnumerateDeviceExtensionProperties failed (%s) while checking native ray tracing\n", vk::to_string(result).c_str());
    NativeRt::DeviceSupport support;
    support.deferredHostOperations = HasExtension(extensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    support.accelerationStructureExtension = HasExtension(extensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    support.rayQueryExtension = HasExtension(extensions, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    if (support.deferredHostOperations && support.accelerationStructureExtension && support.rayQueryExtension) {
        vk::PhysicalDeviceRayQueryFeaturesKHR rayQuery{};
        vk::PhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructure{};
        accelerationStructure.pNext = &rayQuery;
        vk::PhysicalDeviceFeatures2 features{};
        features.pNext = &accelerationStructure;
        device.getFeatures2(&features);
        support.accelerationStructureFeature = accelerationStructure.accelerationStructure == VK_TRUE;
        support.rayQueryFeature = rayQuery.rayQuery == VK_TRUE;
    }
    return support;
}

}

void StartRuntime() {
    static std::once_flag started;
    std::call_once(started, [] {
        std::string applied;
        const auto options = OptionsFromEnvironment(applied);
        Config::Initialize();
        Config::Load(options);
        Log::Initialize();
        std::fprintf(stderr, "[arch] runtime started, settings: %s\n", applied.empty() ? "Arch's defaults" : applied.c_str());
    });
}

void ReportNativeRayTracing(const Libs::Graphics::GraphicContext& graphics) {
    const auto mode = nativeRtMode.load(std::memory_order_relaxed);
    const bool enabled = graphics.native_ray_tracing_enabled;
    const auto support = mode != NativeRt::Mode::Off && !enabled ? QueryDeviceSupport(graphics.physical_device) : NativeRt::DeviceSupport{};
    const auto outcome = NativeRt::Decide(mode, enabled, graphics.physical_device_properties.deviceName.data(), support);
    if (outcome.verdict == NativeRt::Verdict::Refused) EXIT("%s", outcome.message.c_str());
    std::fputs(outcome.message.c_str(), stderr);
}

void RouteInterrupts(Libs::Graphics::RenderContext& renderer) {
    renderer.AddInterruptEq(InterruptRoute, GraphicsInterruptEvent);
    for (int event = FirstComputeInterruptEvent; event < FirstComputeInterruptEvent + ComputeInterruptEvents; ++event) renderer.AddInterruptEq(InterruptRoute, event);
}

}
