#include "graphics/host_gpu/renderer/pipeline/pipelineKeyIds.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/moduleStore.h"
#include "live-switch.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fmt/format.h>

namespace Libs::Graphics::PipelineKeyIds {
namespace {
vk::Device            g_device; // (set once, before any pipeline is made)
std::atomic<bool>     g_on {false};
std::atomic<int64_t>* g_switch = nullptr;
const char*           g_why    = "the device was not asked for identifiers";
std::atomic<bool>     g_differed {false}; // the two keys were not the same once: the SPIR-V's from there on
std::atomic<uint64_t> g_by_identifiers {0}, g_by_identifiers_us {0}, g_by_spirv {0}, g_by_spirv_us {0}, g_compared {0},
    g_different {0}, g_made {0};

uint64_t MicrosecondsSince(std::chrono::steady_clock::time_point since) {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - since).count());
}
double Milliseconds(const std::atomic<uint64_t>& microseconds) {
	return static_cast<double>(microseconds.load(std::memory_order_relaxed)) / 1000.0;
}
unsigned long long Value(const std::atomic<uint64_t>& count) {
	return count.load(std::memory_order_relaxed);
}

Identifier Kept(const VkShaderModuleIdentifierEXT& given) {
	Identifier out;
	if (given.identifierSize > out.bytes.size()) return out;
	out.size = static_cast<uint8_t>(given.identifierSize);
	std::copy_n(given.identifier, given.identifierSize, out.bytes.begin());
	return out;
}
} // namespace

void Off(const char* why) {
	g_why = why;
}

bool On() {
	return g_on.load(std::memory_order_acquire);
}

Identifier Of(const std::vector<uint32_t>& spirv) {
	if (!On() || spirv.empty()) return {};
	VkShaderModuleCreateInfo create {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	create.codeSize = spirv.size() * sizeof(uint32_t);
	create.pCode    = spirv.data();
	VkShaderModuleIdentifierEXT given {VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT};
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetShaderModuleCreateInfoIdentifierEXT(static_cast<VkDevice>(g_device), &create, &given);
	return Kept(given);
}

Identifier Of(vk::ShaderModule module) {
	if (!On() || !module) return {};
	VkShaderModuleIdentifierEXT given {VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT};
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetShaderModuleIdentifierEXT(static_cast<VkDevice>(g_device),
	                                                             static_cast<VkShaderModule>(module), &given);
	return Kept(given);
}

Use Next() {
	if (!On()) return Use::None;
	const auto value = g_switch->load(std::memory_order_relaxed);
	if (value == 2) return Use::Compare;
	if (value != 1 || g_differed.load(std::memory_order_relaxed)) return Use::None;
	return g_compared.load(std::memory_order_relaxed) < CheckedKeys ? Use::Compare : Use::Find;
}

bool Stages::Name(const vk::PipelineShaderStageCreateInfo* stages, uint32_t count) {
	if (count == 0 || count > Most) return false;
	for (uint32_t i = 0; i < count; i++) {
		const auto& stage = stages[i];
		identifiers[i]    = ModuleStore::Holds(stage.module) ? ModuleStore::Identifier(stage.module) : Of(stage.module);
		if (identifiers[i].size == 0) return false;
		infos[i]                = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT};
		infos[i].pNext          = stage.pNext;
		infos[i].identifierSize = identifiers[i].size;
		infos[i].pIdentifier    = identifiers[i].bytes.data();
		bare[i]                 = stage;
		bare[i].module          = nullptr;
		named[i]                = bare[i];
		named[i].pNext          = &infos[i];
	}
	return true;
}

bool KeyByIdentifiers(vk::Device device, const void* create_info, std::chrono::steady_clock::time_point since,
                      PipelineBinaries::Key& key) {
	const bool keyed = PipelineBinaries::PipelineKey(device, create_info, key);
	g_by_identifiers.fetch_add(1, std::memory_order_relaxed);
	g_by_identifiers_us.fetch_add(MicrosecondsSince(since), std::memory_order_relaxed);
	return keyed;
}

bool KeyBySpirv(vk::Device device, const void* create_info, PipelineBinaries::Key& key, const PipelineBinaries::Key& by_identifiers) {
	const auto since = std::chrono::steady_clock::now();
	const bool keyed = PipelineBinaries::PipelineKey(device, create_info, key);
	g_by_spirv.fetch_add(1, std::memory_order_relaxed);
	g_by_spirv_us.fetch_add(MicrosecondsSince(since), std::memory_order_relaxed);
	if (!keyed || by_identifiers.size == 0) return keyed;
	const auto compared = g_compared.fetch_add(1, std::memory_order_relaxed) + 1;
	if (key == by_identifiers) return keyed;
	const auto different = g_different.fetch_add(1, std::memory_order_relaxed) + 1;
	const bool first     = !g_differed.exchange(true, std::memory_order_relaxed);
	if (first || different <= 8) {
		// (At 2 the keys are the SPIR-V's already, and stay compared.)
		const bool ends = first && g_switch->load(std::memory_order_relaxed) == 1;
		std::printf("Pipeline keys: key %llu compared: the identifiers gave another than the SPIR-V%s\n",
		            static_cast<unsigned long long>(compared), ends ? "; from the SPIR-V for the rest of the session" : "");
		std::fflush(stdout);
	}
	return keyed;
}

void NoteMade() {
	g_made.fetch_add(1, std::memory_order_relaxed);
}

std::string Summary() {
	return fmt::format("Pipeline keys: {} by the shaders' identifiers ({:.1f} ms), {} from their SPIR-V ({:.0f} ms); {} compared, "
	                   "{} different; {} stored pipelines made with no SPIR-V read",
	                   Value(g_by_identifiers), Milliseconds(g_by_identifiers_us), Value(g_by_spirv), Milliseconds(g_by_spirv_us),
	                   Value(g_compared), Value(g_different), Value(g_made));
}

void ReportLive(uint64_t id, size_t claimed, size_t claimed_run, size_t recorded_form, size_t portable_form) {
	std::printf("LIVE_PIPELINE_KEYS id=%llu on=%d switch=%lld by_identifiers=%llu by_identifiers_ms=%.1f by_spirv=%llu "
	            "by_spirv_ms=%.1f compared=%llu different=%llu made_without_spirv=%llu prefetch_claimed=%zu "
	            "prefetch_claimed_run=%zu recorded_form=%zu portable_form=%zu\n",
	            static_cast<unsigned long long>(id), On() ? 1 : 0,
	            g_switch != nullptr ? static_cast<long long>(g_switch->load(std::memory_order_relaxed)) : 0,
	            Value(g_by_identifiers), Milliseconds(g_by_identifiers_us), Value(g_by_spirv), Milliseconds(g_by_spirv_us),
	            Value(g_compared), Value(g_different), Value(g_made), claimed, claimed_run, recorded_form, portable_form);
}

void OnDevice(const GraphicContext& graphics) {
	// (A driver with the extension gives both functions; a layer between, Streamline or an overlay, might not pass one on,
	// and the first shader would call a null pointer.)
	const auto& calls = VULKAN_HPP_DEFAULT_DISPATCHER;
	const bool  given = calls.vkGetShaderModuleCreateInfoIdentifierEXT != nullptr && calls.vkGetShaderModuleIdentifierEXT != nullptr;
	const bool  named = graphics.module_identifiers_enabled && given;
	if (graphics.module_identifiers_enabled && !given)
		Off("the device has VK_EXT_shader_module_identifier, but not its functions");
	// (Made here with the weave's value, as the device was: the start gates decide after the first pipelines are made, and
	// FollowWeave sets it again then.)
	g_switch = &LiveSwitch::Find("pipeline_key_ids", named ? LiveSwitch::BaseValueOf("pipeline_key_ids") : 0);
	if (!named) {
		std::printf("Pipeline keys: from the shaders' SPIR-V (%s)\n", g_why);
		std::fflush(stdout);
		return;
	}
	g_device = graphics.device;
	g_on.store(true, std::memory_order_release);
	const auto value = static_cast<long long>(g_switch->load(std::memory_order_relaxed));
	std::printf("Pipeline keys: %s (KYTY_PIPELINE_KEY_IDS=%lld)\n",
	            value == 1   ? "from the shaders' identifiers"
	            : value == 2 ? "from the shaders' SPIR-V, compared with the identifiers'"
	                         : "from the shaders' SPIR-V",
	            value);
	std::fflush(stdout);
}

} // namespace Libs::Graphics::PipelineKeyIds
