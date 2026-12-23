#include "prx/libSceAgcDriver/ArchstoneBridge/src/RecorderArch.hpp"   // [rejeu-arch]
#include "prx/libSceAgcDriver/Execution/include/FrameRecorder.hpp"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include "SceShaders.hpp"
#include "prx/libSceAgcDriver/ArchstoneBridge/src/EntryApi.hpp"
#include "prx/libSceAgcDriver/ArchstoneBridge/src/Replay.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderPreparationScope.hpp"

#include "graphics/shader/shader.h"

namespace {

namespace Arch = Libs::Graphics;

static_assert(sizeof(Shader) == sizeof(Arch::Shader));
static_assert(offsetof(Shader, user_data) == offsetof(Arch::Shader, user_data));
static_assert(offsetof(Shader, code) == offsetof(Arch::Shader, code));
static_assert(offsetof(Shader, input_semantics) == offsetof(Arch::Shader, input_semantics));
static_assert(offsetof(Shader, shader_size) == offsetof(Arch::Shader, shader_size));
static_assert(offsetof(Shader, num_input_semantics) == offsetof(Arch::Shader, num_input_semantics));
static_assert(offsetof(Shader, scratch_size_dw_per_thread) == offsetof(Arch::Shader, scratch_size_dw_per_thread));
static_assert(offsetof(Shader, type) == offsetof(Arch::Shader, type));
static_assert(sizeof(ShaderUserData) == sizeof(Arch::ShaderUserData));
static_assert(offsetof(ShaderUserData, direct_resource_offset) == offsetof(Arch::ShaderUserData, direct_resource_offset));
static_assert(offsetof(ShaderUserData, sharp_resource_offset) == offsetof(Arch::ShaderUserData, sharp_resource_offset));
static_assert(offsetof(ShaderUserData, eud_size_dw) == offsetof(Arch::ShaderUserData, eud_size_dw));
static_assert(offsetof(ShaderUserData, srt_size_dw) == offsetof(Arch::ShaderUserData, srt_size_dw));
static_assert(offsetof(ShaderUserData, direct_resource_count) == offsetof(Arch::ShaderUserData, direct_resource_count));
static_assert(offsetof(ShaderUserData, sharp_resource_count) == offsetof(Arch::ShaderUserData, sharp_resource_count));
static_assert(sizeof(ShaderSemantic) == sizeof(Arch::ShaderSemantic));
static_assert(sizeof(ShaderSharp) == sizeof(Arch::ShaderSharp));

struct ShaderMap {
    ShaderMap() { Arch::ShaderInit(); }
};

const ShaderMap shaderMap;

}

extern "C" void AgcDriverRegisterShader_nid_postfix(const Shader* shader) {
    if (auto* const recorder = ArchShim::Capture::Recorder()) recorder->RegisterShader(shader);   // [rejeu-arch]
    const bool replay = ArchShim::Replay::Tracking();
    if (replay) ArchShim::Entry::CheckGuestRange(shader, sizeof(Shader), alignof(Shader));
    if (shader->code == nullptr || shader->shader_size == 0 || shader->shader_size % sizeof(std::uint32_t) != 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "arch GPU backend: shader header 0x%llx has no code (code 0x%llx, %u bytes)", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(shader)),
                      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(shader->code)), static_cast<unsigned>(shader->shader_size));
        throw std::runtime_error(text);
    }
    if (replay) ArchShim::Entry::CheckGuestRange(const_cast<const void*>(shader->code), shader->shader_size, sizeof(std::uint32_t));
    Arch::ShaderMappedData map;
    map.type = static_cast<Arch::Prospero::ShaderBinaryType>(shader->type);
    map.user_data = reinterpret_cast<Arch::ShaderUserData*>(shader->user_data);
    map.input_semantics = reinterpret_cast<Arch::ShaderSemantic*>(shader->input_semantics);
    map.num_input_semantics = shader->num_input_semantics;
    map.code_size_bytes = shader->shader_size;
    map.scratch_size_dwords = shader->scratch_size_dw_per_thread;
    Arch::ShaderMapUserData(reinterpret_cast<std::uint64_t>(shader->code), map);
}

// [rejeu-arch] sans effet pour Arch, notes seulement pour l'enregistreur (APS5_FRAME_CAPTURE).
extern "C" void AgcDriverResolveShaderAbi_nid_postfix(const Shader* shader, std::span<const ShaderRegister> context, std::span<const ShaderRegister> primitive) {
    if (auto* const recorder = ArchShim::Capture::Recorder()) recorder->ResolveShaderAbi(shader, context, primitive);
}

extern "C" void AgcDriverResolveGraphicsStagesAbi_nid_postfix(std::span<const Shader* const> stages, std::span<const ShaderRegister> context, std::span<const ShaderRegister> primitive) {
    if (auto* const recorder = ArchShim::Capture::Recorder()) recorder->ResolveGraphicsStagesAbi(stages, context, primitive);
}

extern "C" void AgcDriverResolveGraphicsAbi_nid_postfix(const Shader* vertex, const Shader* pixel, std::uint32_t primitiveType) {
    if (auto* const recorder = ArchShim::Capture::Recorder()) recorder->ResolveGraphicsAbi(vertex, pixel, primitiveType);
}

extern "C" AgcDriver::DriverDetail::ShaderPreparationTransaction* AgcDriverBeginShaderPreparation_nid_postfix(const Shader* const*, std::size_t) {
    return nullptr;
}

extern "C" void AgcDriverCommitShaderPreparation_nid_postfix(AgcDriver::DriverDetail::ShaderPreparationTransaction*) {}

extern "C" void AgcDriverEndShaderPreparation_nid_postfix(AgcDriver::DriverDetail::ShaderPreparationTransaction*) noexcept {}
