#pragma once

// Stored pipelines found by their shaders' identifiers (KYTY_PIPELINE_KEY_IDS, live pipeline_key_ids, 1 with the weave:
// LiveSwitch::BaseValues). A pipeline the static store or an earlier session holds is found by the driver's key
// (vkGetPipelineKeyKHR), and AMD's Windows driver compiled half of each shader to give it: 8.5 ms a pipeline, a new
// player's frame of 1.2 s on 110 of them. VK_EXT_shader_module_identifier names a shader by its hash instead; the key is
// the same, in microseconds, and the pipeline is then made of its binaries with no SPIR-V read (KytyPS5 v3 S369).
// On for every driver that has the extension. What guards one that breaks the specification, each way back to the key of
// the SPIR-V: the stores' signature is checked as the device is made (vulkanWindow.cpp DeviceForStores), the first keys of
// a session and every miss are asked both ways (one difference turns this off), and a miss is looked up again by the
// SPIR-V's key before anything compiles.

#include "graphics/host_gpu/renderer/pipeline/pipelineBinaries.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace Libs::Graphics {
struct GraphicContext;
} // namespace Libs::Graphics

namespace Libs::Graphics::PipelineKeyIds {

// A shader module's identifier as the driver gives it (16 bytes on AMD); size 0: none.
struct Identifier {
	uint8_t                                                       size = 0;
	std::array<uint8_t, VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT> bytes {};
};

// Why the keys come from the SPIR-V this session (the extension not asked for, or left out again): OnDevice's line.
void Off(const char* why);
// The window's device is made and kept: the switch takes its value, the start line says what the keys are made from.
void OnDevice(const GraphicContext& graphics);
// The device has the extension.
[[nodiscard]] bool On();
// The identifier of a module of this SPIR-V (~10 us), of a driver's module; none without the extension. Any thread.
[[nodiscard]] Identifier Of(const std::vector<uint32_t>& spirv);
[[nodiscard]] Identifier Of(vk::ShaderModule module);

// What the next stored pipeline does with its identifiers' key: nothing (the switch at 0, no extension, or a difference
// met), finds its binaries by it, or only compares it with the SPIR-V's, which is used (the switch at 2, and the first
// CheckedKeys of a session at 1).
enum class Use { None, Find, Compare };
inline constexpr uint64_t CheckedKeys = 16;
[[nodiscard]] Use Next();

// A pipeline's stages without their code: `named`, each by its module's identifier (what the key is asked with), and
// `bare`, with none (what a pipeline is made with from its binaries: nothing may be compiled of it). All else of a stage
// stays, its required subgroup size too. They point into this.
struct Stages {
	static constexpr uint32_t                                                  Most = 8;
	std::array<vk::PipelineShaderStageCreateInfo, Most>                        named {}, bare {};
	std::array<VkPipelineShaderStageModuleIdentifierCreateInfoEXT, Most>       infos {};
	std::array<Identifier, Most>                                               identifiers {};
	Stages() = default;
	Stages(const Stages&)            = delete;
	Stages& operator=(const Stages&) = delete;
	// False where a stage's module gives no identifier.
	bool Name(const vk::PipelineShaderStageCreateInfo* stages, uint32_t count);
	bool Name(const vk::GraphicsPipelineCreateInfo& info) { return Name(info.pStages, info.stageCount); }
	bool Name(const vk::ComputePipelineCreateInfo& info) { return Name(&info.stage, 1); }
};
inline void SetStages(vk::GraphicsPipelineCreateInfo& info, const vk::PipelineShaderStageCreateInfo* stages) { info.pStages = stages; }
inline void SetStages(vk::ComputePipelineCreateInfo& info, const vk::PipelineShaderStageCreateInfo* stages) { info.stage = *stages; }

// The driver's key of `info` (its modules in place: no SPIR-V inline yet) by its shaders' identifiers, `stages` filled;
// false, `key` left empty, where there is none. Timed and counted, with the identifiers not kept yet.
bool KeyByIdentifiers(vk::Device device, const void* create_info, std::chrono::steady_clock::time_point since,
                      PipelineBinaries::Key& key);
template <typename Info>
bool KeyByIdentifiers(vk::Device device, const Info& info, Stages& stages, PipelineBinaries::Key& key) {
	const auto since = std::chrono::steady_clock::now();
	if (!stages.Name(info)) return false;
	Info named = info;
	SetStages(named, stages.named.data());
	// (Identifiers alone may compile nothing: VUID-VkPipelineShaderStageModuleIdentifierCreateInfoEXT-pNext-06851. The key
	// is the same with and without the flag.)
	named.flags |= vk::PipelineCreateFlagBits::eFailOnPipelineCompileRequired;
	return KeyByIdentifiers(device, &named, since, key);
}
// PipelineBinaries::PipelineKey (the key from the SPIR-V), timed and counted on every driver, and compared with
// `by_identifiers` where that was asked (size 0: not). A difference ends the identifiers' use for the session.
bool KeyBySpirv(vk::Device device, const void* create_info, PipelineBinaries::Key& key, const PipelineBinaries::Key& by_identifiers);
// A stored pipeline was made by its identifiers' key, no SPIR-V read.
void NoteMade();

// The session's counts: in words (PipelineCache::ReportSession), and a line of the live `objects` command.
[[nodiscard]] std::string Summary();
// (`claimed`, `claimed_run`: the prefetch's; `recorded_form`, `portable_form`: ProgramCache::MadePortable's.)
void ReportLive(uint64_t id, size_t claimed, size_t claimed_run, size_t recorded_form, size_t portable_form);

} // namespace Libs::Graphics::PipelineKeyIds
