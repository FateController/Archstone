#include "common/assert.h"
#include "graphics/renderDiagnostics.h"
#include "../../../../ResolutionTrace.hpp"
#include "../../../../RenderRenewal.hpp"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "gpu_tiler_shaders/indirect_thread_dispatch_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include "graphics/host_gpu/renderer/occlusionQueries.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/upscaler/frameGen.h"   // [gen-images]
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "loader/demonsSoulsTitle.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <string>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
extern "C" void Aps5RbTNoteDispatch(uint64_t tick, int async_compute);   // [rb-t] v2, inerte a 0
extern "C" void Aps5OpProfNoteHash(uint64_t addr, uint64_t hash, uint32_t threads);   // [op-prof] v2, inerte a 0
// [taa-detail] (16/12) APS5_TAA_DETAIL=1 : images liees des shaders de calcul a 4 images et plus, 2 releves chacun, 90 s apres le depart.
namespace {
bool FgTraceOn() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_TAA_DETAIL");
		return v != nullptr && std::atoi(v) == 1;
	}();
	return on;
}
bool FgTraceLate() {
	static const auto start = std::chrono::steady_clock::now();
	return std::chrono::steady_clock::now() - start > std::chrono::seconds(90);
}
thread_local std::unordered_map<uint64_t, int> g_fg_trace;
bool FgTraceWants(uint64_t address) {
	const auto it = g_fg_trace.find(address);
	return it != g_fg_trace.end() && it->second < 2 && FgTraceLate();
}
bool FgTraceTake(uint64_t address) {
	auto& count = g_fg_trace[address];
	if (count >= 2 || !FgTraceLate()) { return false; }
	++count;
	return true;
}
} // namespace
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {
static bool FillSourcesDisjoint(std::span<const ShaderRecompiler::IR::DescriptorValue> sources,
                                 GuestRange destination, uint32_t output_buffer = UINT32_MAX) {
	for (uint32_t i = 0; i < sources.size(); ++i) {
		if (i == output_buffer) continue;
		const auto source = DecodeNativeDescriptor<ShaderBufferResource>(sources[i]);
		const auto bytes  = source.GetSize();
		if (source.Base48() < destination.End() && destination.address < source.Base48() + bytes)
			return false;
	}
	return true;
}

static bool MayWriteThroughDeviceAddresses(const ShaderRecompiler::IR::CompiledShaderInfo& program) {
	return program.has_address_writes ||
	       std::ranges::any_of(program.info.self_sized_buffers,
	                           [](const auto& buffer) { return buffer.written; }) ||
	       (program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::Buffers)] != 0 &&
	        std::ranges::any_of(program.info.buffers, [](const auto& buffer) {
		        return buffer.indirect_write_table;
	        }));
}

static bool PrepareSelfSizedBuffers(RenderContext& context, const ShaderStageRuntime& stage) {
	if (stage.module->info.info.self_sized_buffers.empty() || !context.CacheSelfSizedBuffers(stage)) {
		return false;
	}
	context.GetIndirectWriteTables().NotePendingWrites();
	return true;
}

static void PrepareNativeRayTracing(RenderContext& context, const CommandRecorder& command,
                                    const HW::ComputeShaderInfo& cs_regs, const PreparedBindings& bindings) {
	auto& native_rt = *context.GetRayTracing();
	if (!native_rt.Enabled()) {
		return;
	}
	const auto& module = *bindings.runtime->module;
	const auto& info   = module.info.info;
	if (RayTracing::TlasSource source; RayTracing::FindTlasSource(info, source)) {
		const auto& user    = cs_regs.cs_user_sgpr.value;
		const auto  pointer = RayTracing::UserPointer(
		    source, uint64_t {user[source.user_sgpr]} | (uint64_t {user[source.user_sgpr + 1]} << 32u),
		    [&](uint64_t address, uint64_t size) { return context.IsMapped(address, size); });
		native_rt.Prepare(command, pointer, source, bindings.flattened_srt, context.GetGpu().GetFrameNum(),
		                  module.info.shader_hash);
	} else if (info.bvh) {
		using Kind = RayTracing::GuestDispatch;
		RayTracing::NoteGuestDispatch(module.guest_traversal ? Kind::NullTlas : Kind::Unrecognized,
		                                    module.info.shader_hash);
	}
}

static bool PrepareIndirectWriteTargets(RenderContext& context, const PreparedBindings& bindings) {
	const auto& program = bindings.runtime->module->info;
	bool        prepared = false;
	for (const auto& resource: program.info.buffers) {
		if (!resource.indirect_write_table || resource.descriptor_index == UINT32_MAX ||
		    resource.descriptor_index >= bindings.buffer_sources.size()) {
			continue;
		}
		const auto& table = bindings.buffer_sources[resource.descriptor_index];
		if (table.address == 0 || table.size <= resource.indirect_table_offset) {
			continue;
		}
		prepared |= context.GetIndirectWriteTables().Prepare(
		    table.address + resource.indirect_table_offset,
		    table.size - resource.indirect_table_offset);
	}
	return prepared;
}

bool RenderExecutor::TryConsumeComputeMetaClear(const ShaderComputeInputInfo& input,
                                                const CommandBuffer&          buffer) {
	const auto& program   = input.stage.module->info;
	const auto& resources = *input.stage.resources;
	if (resources.buffers.size() != program.info.buffers.size()) {
		EXIT("compute runtime buffer count does not match shader metadata\n");
	}
	auto& cache = buffer.GetContext().GetTextureCache();
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		const auto& resource   = program.info.buffers[i];
		const auto  descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
		if ((!resource.written || resource.read) && cache.IsMeta(descriptor.Base48())) {
			return false;
		}
	}

	if (program.info.has_bitwise_xor) {
		return false;
	}
	bool clears = false;
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		if (!program.info.buffers[i].written) {
			continue;
		}
		const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
		if (!cache.CoversMeta(descriptor.Base48(), descriptor.GetSize())) {
			return false;
		}
		clears = true;
	}
	for (uint32_t i = 0; clears && i < program.info.buffers.size(); i++) {
		if (program.info.buffers[i].written) {
			const auto descriptor =
			    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
			(void)cache.ClearMeta(descriptor.Base48());
		}
	}
	return clears;
}

bool ResolveComputeBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x,
                              uint32_t group_y, uint32_t group_z, uint32_t mode,
                              ShaderBufferResource& resolved_descriptor, uint32_t& resolved_clear,
                              uint64_t& resolved_size) {
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	if (fill.kind != ShaderRecompiler::IR::UniformFillKind::Buffer) {
		return false;
	}
	const auto element_size = fill.words * sizeof(uint32_t);
	const auto descriptor =
	    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.resource]);
	constexpr std::array formats {
	    Prospero::BufferFormat::k32UInt, Prospero::BufferFormat::k32_32UInt,
	    Prospero::BufferFormat::k32_32_32UInt, Prospero::BufferFormat::k32_32_32_32UInt};
	if (descriptor.Stride() != element_size || descriptor.Format() != formats[fill.words - 1] ||
	    descriptor.SwizzleEnabled() || descriptor.IndexStride() != 0 || descriptor.AddTid() ||
	    descriptor.OutOfBounds() == 3 || descriptor.Base48() == 0) {
		return false;
	}
	if (input.threads_num[0] == 0 || input.threads_num[0] != fill.group_stride[0] ||
	    input.threads_num[1] != 1 || input.threads_num[2] != 1 || group_x == 0 || group_y != 1 ||
	    group_z != 1 || mode != (input.dispatch_thread_dimensions ? 0x61u : 0x41u)) {
		return false;
	}
	const uint64_t invocations = input.dispatch_thread_dimensions
	                                 ? group_x
	                                 : static_cast<uint64_t>(group_x) * input.threads_num[0];
	const auto     size        = descriptor.GetSize();
	const auto elements = descriptor.NumRecords();
	const bool covered = fill.bounded_elements != 0
	                         ? fill.bounded_elements == elements && invocations >= elements
	                         : invocations == elements;
	if (!covered || invocations > uint64_t {UINT32_MAX} + 1 || size == 0 || size > UINT32_MAX ||
	    (input.dispatch_thread_dimensions &&
	     (group_x % input.threads_num[0] != 0 || input.dispatch_threads_num[0] != group_x ||
	      input.dispatch_threads_num[1] != 1 || input.dispatch_threads_num[2] != 1))) {
		return false;
	}
	if (!FillSourcesDisjoint(resources.buffers, {descriptor.Base48(), size}, fill.resource))
		return false;
	resolved_descriptor = descriptor;
	resolved_clear      = fill.value;
	resolved_size       = size;
	return true;
}

bool RenderExecutor::ConsumeReplicate(const ShaderBufferResource& destination, const ShaderBufferResource& source,
                                      uint64_t count, uint64_t pattern, uint32_t group_x) {
	const auto plain = [](const ShaderBufferResource& buffer) {
		const auto format = buffer.Format();
		return buffer.Stride() == 4 && !buffer.SwizzleEnabled() && buffer.IndexStride() == 0 &&
		       !buffer.AddTid() && buffer.Base48() != 0 &&
		       (format == Prospero::BufferFormat::k32UInt ||
		        format == Prospero::BufferFormat::k32SInt ||
		        format == Prospero::BufferFormat::k32Float);
	};
	if (!plain(destination) || !plain(source) || destination.Format() != source.Format() ||
	    destination.DstSelX() != source.DstSelX() || uint64_t {group_x} * 64u < count ||
	    count > destination.NumRecords() || pattern > source.NumRecords() ||
	    !m_context.IsMapped(destination.Base48(), count * 4u) ||
	    !m_context.IsMapped(source.Base48(), pattern * 4u) ||
	    m_context.GetTextureCache().IsRegionRegistered(destination.Base48(), count * 4u))
		return false;
	auto& buffers = m_context.GetBufferCache();
	if (buffers.ReplicateBuffer(destination.Base48(), count, source.Base48(), pattern)) {
		m_replicated = {destination.Base48(), source.Base48(), count, pattern};
		return true;
	}
	const uint64_t bytes = count * 4u;
	if (pattern < count || (destination.Base48() < source.Base48() + bytes &&
	                        source.Base48() < destination.Base48() + bytes))
		return false;
	buffers.CopyBuffer(destination.Base48(), source.Base48(), bytes, false, false);
	buffers.ScheduleCopyFeedback(destination.Base48(), bytes);
	m_replicated = {destination.Base48(), source.Base48(), count, pattern};
	return true;
}

bool RenderExecutor::TryLinearCopy(const HW::ComputeShaderInfo& cs, uint32_t group_x, uint32_t group_y,
                                   uint32_t group_z, uint32_t mode) {
	const auto& regs = cs.cs_regs;
	if (regs.user_sgpr != 12 || mode != 0x41u || regs.wave_size != 64 || regs.num_thread_x != 64 ||
	    regs.num_thread_y != 1 || regs.num_thread_z != 1 || !regs.tgid_x_en || regs.tgid_y_en || regs.tgid_z_en ||
	    regs.tg_size_en || regs.tidig_comp_cnt != 0 || group_y != 1 || group_z != 1)
		return false;
	ShaderBufferResource source, destination, parameters;
	std::memcpy(source.fields, cs.cs_user_sgpr.value, sizeof(source.fields));
	std::memcpy(destination.fields, cs.cs_user_sgpr.value + 4, sizeof(destination.fields));
	std::memcpy(parameters.fields, cs.cs_user_sgpr.value + 8, sizeof(parameters.fields));
	std::array<uint32_t, 2> controls {};
	if (parameters.Base48() == 0 || (parameters.Base48() & 3u) != 0 || parameters.GetSize() < sizeof(controls) ||
	    !LibKernel::Memory::TryReadGpuCleanBacking(parameters.Base48(), controls.data(), sizeof(controls)))
		return false;
	return controls[0] != 0 && ConsumeReplicate(destination, source, controls[0], controls[1], group_x);
}

bool RenderExecutor::TryConsumeComputeFill(const ShaderComputeInputInfo& input,
                                          CommandBuffer& command, uint32_t group_x,
                                          uint32_t group_y, uint32_t group_z, uint32_t mode) {
	const auto& program   = input.stage.module->info;
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	auto&       cache     = command.GetContext().GetTextureCache();
	if (fill.kind == ShaderRecompiler::IR::UniformFillKind::Replicate) {
		if (!(mode == 0x41u && !input.dispatch_thread_dimensions &&
		      input.threads_num[0] == 64 && input.threads_num[1] == 1 && input.threads_num[2] == 1 &&
		      group_y == 1 && group_z == 1))
			return false;
		const auto destination =
		    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.resource]);
		const auto source =
		    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.source]);
		return ConsumeReplicate(destination, source, fill.bounded_elements, fill.pattern_elements, group_x);
	}
	if (fill.kind == ShaderRecompiler::IR::UniformFillKind::Image) {
		if (mode != 0x41u || input.dispatch_thread_dimensions || fill.value > 255 ||
		    input.threads_num[2] != 1)
			return false;
		const auto  descriptor = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[0]);
		const auto& resource   = program.info.images[0];
		if (descriptor.IsNull() || descriptor.Format() != Prospero::BufferFormat::k8UInt ||
		    descriptor.Type() != Prospero::ImageType::kColor2DArray || descriptor.MetaCompress() ||
		    descriptor.WriteCompress() || descriptor.BaseLevel() > descriptor.LastLevel() ||
		    descriptor.BaseLevel() > descriptor.MaxMip() ||
		    descriptor.BaseArray5() > descriptor.Depth() || descriptor.DstSelX() != 4)
			return false;
		const std::array extents {
		    std::max(1u, (descriptor.Width5() + 1u) >> descriptor.BaseLevel()),
		    std::max(1u, (descriptor.Height5() + 1u) >> descriptor.BaseLevel()),
		    descriptor.Depth() - descriptor.BaseArray5() + 1u};
		const std::array groups {group_x, group_y, group_z};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const uint64_t threads = input.threads_num[axis];
			if (threads == 0 || threads != fill.group_stride[axis] ||
			    groups[axis] != (extents[axis] + threads - 1) / threads ||
			    groups[axis] * threads > UINT32_MAX) return false;
		}
		const auto  binding     = ResolveTexture(resource, resources.images[0]);
		const auto& destination = binding.desc.info.data;
		if (!FillSourcesDisjoint(resources.buffers, destination)) return false;
		std::scoped_lock lock {cache.m_lock};
		const auto&      image = cache.GetImage(binding.image_id);
		const auto&      view  = binding.desc.view_info;
		if (image.backing.format != vk::Format::eD32SfloatS8Uint || image.info.samples != 1 ||
		    image.info.stencil != destination || view.base_level >= image.backing.mip_levels ||
		    view.base_layer >= image.backing.layers || view.layer_count != extents[2] ||
		    view.layer_count > image.backing.layers - view.base_layer ||
		    std::max(1u, image.info.extent.width >> view.base_level) != extents[0] ||
		    std::max(1u, image.info.extent.height >> view.base_level) != extents[1]) return false;
		const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eStencil, view.base_level,
		                                       1, view.base_layer, view.layer_count};
		vk::ClearValue clear {};
		clear.depthStencil = vk::ClearDepthStencilValue {0.0f, fill.value};
		cache.ClearImage(command, binding.image_id, image.backing.format, range, clear);
		return true;
	}
	ShaderBufferResource descriptor;
	uint32_t             packed_clear = 0;
	uint64_t             size         = 0;
	if (!ResolveComputeBufferFill(input, group_x, group_y, group_z, mode, descriptor, packed_clear,
	                              size)) {
		return false;
	}
	const bool image_clear =
	    cache.ClearImageFromBuffer(command, descriptor.Base48(), size, packed_clear);
	if (!image_clear) {
		if ((descriptor.Base48() & 3u) != 0 ||
		    !m_context.IsMapped(descriptor.Base48(), size) ||
		    cache.IsRegionRegistered(descriptor.Base48(), size)) {
			return false;
		}
		m_context.GetBufferCache().FillBuffer(descriptor.Base48(), size, packed_clear, false);
	}
	static std::atomic<uint32_t> logged_clears {0};
	if (logged_clears.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("GraphicsRenderDispatchDirect: compute %s shader=0x%016" PRIx64
		     " addr=0x%016" PRIx64 " size=0x%016" PRIx64 " value=0x%08" PRIx32 "\n",
		     image_clear ? "image clear" : "buffer fill", input.stage.module->info.shader_hash,
		     descriptor.Base48(), size, packed_clear);
	}
	return true;
}

static void CacheDmaBases(RenderContext& context, const ShaderStageRuntime& stage) {
	const auto back = [&context](uint32_t low, uint32_t high) {
		const auto base = low | uint64_t {high} << 32u;
		for (uint64_t index = 0; index <= 2; ++index) {
			const auto page = base + index * BufferCache::CACHING_PAGESIZE;
			if (context.IsMapped(page, 1)) (void)context.GetBufferCache().FindBuffer(page, 1);
		}
	};
	const auto& info = stage.module->info.info;
	const auto& flat = stage.resources->flattened_srt;
	const auto& user = stage.resources->user_data;
	for (const auto [low, high]: info.address_bases) back(flat[low], flat[high]);
	for (const auto [low, high]: info.user_address_bases) back(user[low], user[high]);
}

static void PrepareRayQuery(RenderContext& context, const ShaderStageRuntime& stage,
                            PreparedBindings& bindings) {
	const auto& program = stage.module->info;
	const auto  dword   = program.bindings.ray_query_dword;
	if (dword == ShaderRecompiler::IR::PushData::NoStart) return;
	const auto& flat       = stage.resources->flattened_srt;
	const auto [low, high] = program.info.ray_query_tlas;
	const auto address =
	    context.GetRayTracing()->Prepare(flat[low] | uint64_t {flat[high]} << 32u, context.GetGpu().GetFrameNum());
	bindings.shader_data[dword]     = static_cast<uint32_t>(address);
	bindings.shader_data[dword + 1] = static_cast<uint32_t>(address >> 32u);
}

// [lds-sans-relecture] APS5_LDS_NO_READBACK=1 (0 par defaut) : un dispatch INDIRECT qui utilise de la
// memoire partagee lisait ses arguments cote CPU (ReadMemory) uniquement pour dimensionner la liaison de
// la memoire partagee. Arguments ecrits par un shader => vidage complet du GPU (~7 ms, site d'attente 21,
// mesure de Fate au Nexus le 05/12). Avec le levier, on lie tout le tampon utilitaire (la borne que le
// code d'origine accepte deja, au-dela il s'arretait sur EXIT_IF) et on ne relit plus rien.
static bool LdsNoReadback() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_LDS_NO_READBACK");
		const bool  r = v != nullptr && v[0] == '1';
		std::fprintf(stderr, "[lds-sans-relecture] APS5_LDS_NO_READBACK=%d\n", r ? 1 : 0);
		std::fflush(stderr);
		return r;
	}();
	return on;
}

static void BindSharedMemoryUnbounded(RenderContext& context, ShaderComputeInputInfo& input,
                                      PreparedBindings& bindings) {
	if (input.stage.module->info.bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0) {
		return;
	}
	auto& storage = context.GetBufferCache().GetUtilityBuffer(MemoryUsage::DeviceLocal);
	const auto limit = std::min<uint64_t>(storage.Size(),
	    context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
	bindings.shared_memory = {storage.Handle(), 0, limit & ~uint64_t {3}};
}

// [cuisson] (Claude, 22/12, visage) ARCHSTONE_TEX_TRACE=1 : quels calculs ecrivent les images qui deviennent la peau du personnage
static std::array<uint64_t, 32> g_cuisson_cs {};
template <typename Program, typename Bindings>
static void CuissonNote(const Program& program, const Bindings& bindings, uint32_t gx, uint32_t gy, uint32_t gz, uint64_t cs, const char* voie) {
		static const bool cuisson = [] { const char* v = std::getenv("ARCHSTONE_TEX_TRACE"); return v != nullptr && v[0] == '1'; }();
		static uint32_t lignes = 0;
		if (cuisson && lignes < 1500) {
			bool cible = false;
			for (size_t i = 0; i < bindings.images.size() && i < program.info.images.size(); ++i) {
				const auto& info = bindings.images[i].desc.info;
				cible = cible || (program.info.images[i].written && ((info.bytes_per_block == 16 && static_cast<uint32_t>(info.guest_format) == 75 && info.resources.levels > 4) ||
				                  (info.bytes_per_block == 4 && info.extent.width >= 1024 && info.resources.levels >= 10)));
			}
			if (cible) {
				lignes++;
				g_cuisson_cs[lignes % g_cuisson_cs.size()] = cs;
				std::string ligne;
				char        part[176];
				for (size_t i = 0; i < bindings.images.size() && i < program.info.images.size() && i < 16; ++i) {
					const auto& b = bindings.images[i];
					std::snprintf(part, sizeof(part), " | %s%zu %llx %ux%u f%u n%u vue %u+%u", program.info.images[i].written ? "E" : "L", i, static_cast<unsigned long long>(b.desc.info.data.address),
					              b.desc.info.extent.width, b.desc.info.extent.height, static_cast<uint32_t>(b.desc.info.guest_format), b.desc.info.resources.levels, b.desc.view_info.base_level, b.desc.view_info.level_count);
					ligne += part;
				}
				std::fprintf(stderr, "[cuisson] calcul %016llx cs=%llx groupes=%ux%ux%u %s%s\n", static_cast<unsigned long long>(program.shader_hash), static_cast<unsigned long long>(cs), gx, gy, gz, voie, ligne.c_str());
			}
		}
	}
static void CuissonRapide(uint64_t cs, uint32_t gx, uint32_t gy, uint32_t gz, const char* voie) {
	static uint32_t lignes = 0;
	if (cs == 0 || lignes >= 1500) return;
	for (const auto connu: g_cuisson_cs) {
		if (connu != cs) continue;
		lignes++;
		std::fprintf(stderr, "[cuisson] VOIE RAPIDE cs=%llx groupes=%ux%ux%u %s\n", static_cast<unsigned long long>(cs), gx, gy, gz, voie);
		return;
	}
}

static void BindSharedMemory(RenderContext& context, ShaderComputeInputInfo& input,
                             PreparedBindings& bindings, uint64_t indirect_args = 0) {
	if (indirect_args != 0 && LdsNoReadback()) {
		BindSharedMemoryUnbounded(context, input, bindings);
		return;
	}
	if (input.stage.module->info.bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0) {
		return;
	}
	auto& cache = context.GetBufferCache();
	if (indirect_args != 0) {
		Aps5ReadbackCaller(22);
		cache.ReadMemory(indirect_args, sizeof(vk::DispatchIndirectCommand));
		Aps5ReadbackCaller(0);
		std::memcpy(input.workgroup_counts, reinterpret_cast<const void*>(indirect_args),
		            sizeof(input.workgroup_counts));
	}
	auto& storage = cache.GetUtilityBuffer(MemoryUsage::DeviceLocal);
	const auto limit = std::min<uint64_t>(storage.Size(),
	    context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
	uint64_t size = sizeof(uint32_t);
	if (std::ranges::find(input.workgroup_counts, 0u) == std::end(input.workgroup_counts)) {
		size = uint64_t {input.lds_size_dwords} * sizeof(uint32_t);
		EXIT_IF(size == 0 || size > limit);
		for (const auto count: input.workgroup_counts) {
			EXIT_IF(size > limit / count);
			size *= count;
		}
	}
	bindings.shared_memory = {storage.Handle(), 0, size};
}

static bool HasStorageWrites(const ShaderComputeInputInfo& input_info,
                             const PreparedBindings&       bindings, bool indirect_writes) {
	const auto& images = input_info.stage.module->info.info.images;
	return bindings.shared_memory.buffer != nullptr || HasShaderBufferWrites(input_info.stage) ||
	       indirect_writes ||
	       std::ranges::any_of(images, [](const auto& image) {
		       return image.written &&
			          image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Storage;
	       });
}

// [rapide2] En mode 2, la voie rapide declare ses dependances sans rien lancer, puis la voie lente les redeclare : si la lente attend un tick
// PLUS RECENT, la rapide aurait lu trop tot (manque). L'attente gardee est toujours la plus grande des deux.
struct Rapide2Essai {
	explicit Rapide2Essai(CommandScheduler& p): p(p), acb(p.AcbOpen()), mode(RenderExecutor::TableRapide2()), avant(p.AcbNeeded()), essais(RenderExecutor::s_rapide2.essais) {}
	~Rapide2Essai() {
		if (!pose || !p.AcbOpen()) return;   // ferme : renvoye sur la file graphique, plus rien a attendre
		const auto lente = p.AcbNeeded();
		auto&      c     = RenderExecutor::s_rapide2;
		++(lente > rapide ? c.manques : lente == rapide ? c.egaux : c.plus);
		if (rapide > lente) p.AcbNeedPoser(rapide);
	}
	ARCH_CLASS_NO_COPY(Rapide2Essai);
	[[nodiscard]] bool Permis() const { return !acb || mode != 0; }
	void Comparer() const {   // juste apres le refus de TableDispatch
		if (!acb || mode != 2 || RenderExecutor::s_rapide2.essais == essais || !p.AcbOpen()) return;
		rapide = p.AcbNeeded();
		pose   = true;
		p.AcbNeedPoser(avant);
	}
	CommandScheduler& p;
	const bool        acb;
	const int         mode;
	const uint64_t    avant, essais;
	mutable uint64_t  rapide = 0;
	mutable bool      pose   = false;
};
static void Rapide2Bilan() {
	static uint64_t suivant = 0;
	auto&           c       = RenderExecutor::s_rapide2;
	if (RenderExecutor::TableRapide2() == 0 || (c.vus & 0x3ffu) != 0 || c.vus == 0) return;
	const auto maintenant = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	if (maintenant < suivant) return;
	suivant = maintenant + 5000;
	std::fprintf(stderr, "[rapide2] mode=%d vus=%llu faits=%llu | compares : egaux=%llu MANQUES=%llu plus=%llu | renvoyes : prives=%llu envois=%llu\n", RenderExecutor::TableRapide2(),
	             (unsigned long long)c.vus, (unsigned long long)c.faits, (unsigned long long)c.egaux, (unsigned long long)c.manques, (unsigned long long)c.plus,
	             (unsigned long long)c.prives, (unsigned long long)c.envois);
	std::fflush(stderr);
	c = RenderExecutor::Rapide2 {};
}

void RenderExecutor::DispatchDirect(CommandBuffer& buffer, uint32_t thread_group_x,
                                    uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode,
                                    bool async_compute) {
	m_context.GetCommandScheduler().PopPendingOperations();
	Aps5RbTNoteDispatch(m_context.GetCommandScheduler().CurrentTick(), async_compute ? 1 : 0);   // [rb-t] v2
	auto& sh_ctx = buffer.GetShaders();

	if (thread_group_x == 0 || thread_group_y == 0 || thread_group_z == 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: skipping zero-sized dispatch groups=%ux%ux%u "
			     "mode=0x%08" PRIx32 " shader=0x%016" PRIx64 "\n",
			     thread_group_x, thread_group_y, thread_group_z, mode,
			     sh_ctx.GetCs().cs_regs.data_addr);
		}
		return;
	}

	Common::LockGuard lock(m_context.GetMutex());
	if (sh_ctx.GetCs().cs_regs.data_addr == 0) {
		LOGF("GraphicsRenderDispatchDirect: temporary: ignoring dispatch with null CS shader, "
		     "groups=%ux%ux%u mode=%u\n",
		     thread_group_x, thread_group_y, thread_group_z, mode);
		return;
	}

	constexpr uint32_t DISPATCH_INITIATOR_BASE_BITS     = 0x41u;
	constexpr uint32_t DISPATCH_INITIATOR_MODIFIER_BITS = 0xa038u;
	constexpr uint32_t DISPATCH_INITIATOR_KNOWN_MASK =
	    DISPATCH_INITIATOR_BASE_BITS | DISPATCH_INITIATOR_MODIFIER_BITS;

	const uint32_t unknown_mode_bits = mode & ~DISPATCH_INITIATOR_KNOWN_MASK;
	if (unknown_mode_bits != 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: unknown dispatch initiator bits "
			     "mode=0x%08" PRIx32 " unknown=0x%08" PRIx32 " shader=0x%016" PRIx64
			     " groups=%ux%ux%u\n",
			     mode, unknown_mode_bits, sh_ctx.GetCs().cs_regs.data_addr, thread_group_x,
			     thread_group_y, thread_group_z);
		}
	}

	const auto& cs_regs = sh_ctx.GetCs();

	const auto shader_generation = ShaderMapGeneration();
	if (m_linear_copy_shader != 0 && cs_regs.cs_regs.data_addr == m_linear_copy_shader &&
	    shader_generation == m_linear_copy_generation && (++m_linear_copy_uses & 63u) != 0 &&
	    TryLinearCopy(cs_regs, thread_group_x, thread_group_y, thread_group_z, mode)) {
		ResetBindings();
		return;
	}

	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	const bool use_thread_dimensions =
	    (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	input_info.dispatch_thread_dimensions = use_thread_dimensions;
	input_info.workgroup_counts[0]        = thread_group_x;
	input_info.workgroup_counts[1]        = thread_group_y;
	input_info.workgroup_counts[2]        = thread_group_z;
	if (use_thread_dimensions) {
		const uint32_t group_sizes[] = {cs_regs.cs_regs.num_thread_x, cs_regs.cs_regs.num_thread_y,
		                                cs_regs.cs_regs.num_thread_z};
		for (uint32_t axis = 0; axis < 3u; ++axis) {
			const auto size = std::max(group_sizes[axis], 1u);
			const auto threads = input_info.workgroup_counts[axis];
			input_info.workgroup_counts[axis] = threads / size + (threads % size != 0u);
		}
	}
	const bool fg_watch = FgTraceOn() && FgTraceWants(cs_regs.cs_regs.data_addr);   // [taa-detail] diagnostic seul
	const bool fg_taa = ImageGen::Enabled() && ImageGen::IsTaaAddress(cs_regs.cs_regs.data_addr);   // [gen-images] liaisons du TAA connues
	Rapide2Bilan();
	const Rapide2Essai essai2 {m_context.GetCommandScheduler()};   // [rapide2]
	if (!fg_taa && !fg_watch && essai2.Permis() &&   // [acb-q] 2e file : seulement si rapide2 est allume, dependances declarees dans TableDispatch
	    TableDispatch(buffer, thread_group_x, thread_group_y, thread_group_z, 0, use_thread_dimensions)) {
		CuissonRapide(cs_regs.cs_regs.data_addr, thread_group_x, thread_group_y, thread_group_z, "direct");
		TableNoteDispatched(cs_regs, true);
		m_resolved_draw = nullptr;
		return;
	}
	essai2.Comparer();
	TableNoteDispatched(cs_regs, false);
	m_context.GetImageHeap().BeginDraw();
	const ShaderModule* compute_module = nullptr;
	if (!TakeResolvedDispatch(input_info, compute_module)) {
		compute_module = m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info);
	}
	if (compute_module == nullptr) return;
	if (use_thread_dimensions) {
		input_info.dispatch_threads_num[0]    = thread_group_x;
		input_info.dispatch_threads_num[1]    = thread_group_y;
		input_info.dispatch_threads_num[2]    = thread_group_z;
	}

	const auto& program   = input_info.stage.module->info;
	const auto& resources = *input_info.stage.resources;
	m_replicated[2] = 0;
	if (resources.specialization_reads.empty() &&
	    (TryConsumeComputeMetaClear(input_info, buffer) ||
	     TryConsumeComputeFill(input_info, buffer, thread_group_x, thread_group_y,
	                           thread_group_z, mode))) {
		TableDispatchSpecial(cs_regs, use_thread_dimensions, "dispatch: a metadata clear or fill");
		if (m_replicated[2] != 0 && ::Loader::DemonsSoulsTitle::IsSupportedGame() &&
		    (cs_regs.cs_regs.data_addr != m_linear_copy_shader || shader_generation != m_linear_copy_generation) &&
		    cs_regs.cs_regs.user_sgpr == 12) {
			ShaderBufferResource source, destination, parameters;
			std::memcpy(source.fields, cs_regs.cs_user_sgpr.value, sizeof(source.fields));
			std::memcpy(destination.fields, cs_regs.cs_user_sgpr.value + 4, sizeof(destination.fields));
			std::memcpy(parameters.fields, cs_regs.cs_user_sgpr.value + 8, sizeof(parameters.fields));
			std::array<uint32_t, 2> controls {};
			if (destination.Base48() == m_replicated[0] && source.Base48() == m_replicated[1] &&
			    parameters.Base48() != 0 && (parameters.Base48() & 3u) == 0 &&
			    LibKernel::Memory::TryReadGpuCleanBacking(parameters.Base48(), controls.data(), sizeof(controls)) &&
			    controls[0] == m_replicated[2] && controls[1] == m_replicated[3]) {
				m_linear_copy_shader     = cs_regs.cs_regs.data_addr;
				m_linear_copy_generation = shader_generation;
				m_linear_copy_uses       = 0;
			}
		}
		ResetBindings();
		return;
	}

	TableDispatchLearn(cs_regs, *compute_module, async_compute, use_thread_dimensions);

	if (use_thread_dimensions) {
		thread_group_x = input_info.workgroup_counts[0];
		thread_group_y = input_info.workgroup_counts[1];
		thread_group_z = input_info.workgroup_counts[2];
	}

	buffer.EndRendering();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info);
	auto& bindings = m_compute_bindings;
	PrepareBindings(input_info.stage, bindings);
	if (program.bindings.dispatch_thread_dword != ShaderRecompiler::IR::PushData::NoStart) {
		std::copy(std::begin(input_info.dispatch_threads_num), std::end(input_info.dispatch_threads_num),
		          bindings.shader_data.begin() + program.bindings.dispatch_thread_dword);
	}
	PreparedBindings* descriptor_stage = &bindings;
	CacheDmaBases(m_context, input_info.stage);
	FindBuffers(std::span {&descriptor_stage, 1u});
	const bool indirect_writes = PrepareIndirectWriteTargets(m_context, bindings) |
	                             PrepareSelfSizedBuffers(m_context, input_info.stage);
	if (program.info.uses_dma) {
		m_context.CacheDmaBases(input_info.stage);
		const ShaderStageRuntime* const dma_stage = &input_info.stage;
		const bool reach_synchronized = m_context.SynchronizeDmaFootprint(std::span {&dma_stage, 1});
		m_context.PrepareBda(MayWriteThroughDeviceAddresses(program), !reach_synchronized);
		if (program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::Buffers)] != 0) {
			m_context.GetBufferCache().RequestFlushForReadbacks();
		}
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	if (program.info.uses_image_heap) {
		m_context.GetCommandScheduler().AcbForceGraphics();   // [acb-q]
		m_context.GetImageHeap().Rebind(*this);
	}
	RebindImages(bindings);
	if (ImageGen::Enabled()) {
		// Optional one-time candidate list. No change to the selected TAA shader.
		static const bool trace_taa = [] {
			const char* v = std::getenv("APS5_TRACE_TAA");
			return v && std::atoi(v) == 1;
		}();
		if (trace_taa && program.info.images.size() >= 4) {
			static thread_local std::unordered_map<uint64_t, bool> seen;
			if (seen.emplace(program.shader_hash, true).second) {
				std::fprintf(stderr, "[taa-candidate] hash=%016llx cs=%llx images=%zu samplers=%zu buffers=%zu bound=%zu groups=%ux%ux%u\n",
					static_cast<unsigned long long>(program.shader_hash),
					static_cast<unsigned long long>(cs_regs.cs_regs.data_addr),
					static_cast<size_t>(program.info.images.size()), static_cast<size_t>(program.info.samplers.size()),
					static_cast<size_t>(program.info.buffers.size()), static_cast<size_t>(bindings.images.size()),
					thread_group_x, thread_group_y, thread_group_z);
			}
		}
	}
	if (FgTraceOn() && program.info.images.size() >= 4 && FgTraceTake(cs_regs.cs_regs.data_addr)) {   // [taa-detail]
		std::string line;
		char        part[160];
		for (size_t i = 0; i < bindings.images.size() && i < 12; ++i) {
			const auto& bound = bindings.images[i];
			if (bound.desc.info.data.address == 0) {
				std::snprintf(part, sizeof(part), " | %zu vide", i);
			} else {
				const auto& image = m_context.GetTextureCache().GetImage(bound.image_id);
				std::snprintf(part, sizeof(part), " | %zu %llx %ux%u %s", i, static_cast<unsigned long long>(bound.desc.info.data.address),
				              image.backing.extent.width, image.backing.extent.height, vk::to_string(image.backing.format).c_str());
			}
			line += part;
		}
		std::fprintf(stderr, "[taa-detail] hash=%016llx cs=%llx ech=%zu tamp=%zu groupes=%ux%ux%u%s\n", static_cast<unsigned long long>(program.shader_hash),
		             static_cast<unsigned long long>(cs_regs.cs_regs.data_addr), static_cast<size_t>(program.info.samplers.size()),
		             static_cast<size_t>(program.info.buffers.size()), thread_group_x, thread_group_y, thread_group_z, line.c_str());
	}
	if (ImageGen::IsTaaHash(program.shader_hash)) {
		ImageGen::NoteTaaAddress(cs_regs.cs_regs.data_addr);
		if (bindings.images.size() > 3 &&
		    bindings.images[1].desc.info.data.address && bindings.images[3].desc.info.data.address) {
			const auto depth = bindings.images[1].desc.info.extent;
			const auto motion = bindings.images[3].desc.info.extent;
			if (depth.width == motion.width && depth.height == motion.height && depth.depth == 1 && motion.depth == 1) {
				m_context.GetSamplerCache().ObserveRenderSize(depth.width, depth.height);
				if (RenderRenewal::watching.load(std::memory_order_relaxed)) {
					const auto tracked = [&](size_t slot) {
						const auto& im = m_context.GetTextureCache().GetImage(bindings.images[slot].image_id);
						return RenderRenewal::Image{im.backing.image ? im.serial : 0, im.backing.extent.width,
						    im.backing.extent.height, im.backing.reused_from_pool, im.backing.extent.depth != 1};
					};
					RenderRenewal::observe(depth.width, depth.height, 0, 0, tracked(1), tracked(3));
				}
			}
			static thread_local uint32_t dw = 0, dh = 0, mw = 0, mh = 0;
			if (ResolutionTrace::Enabled() && (dw != depth.width || dh != depth.height || mw != motion.width || mh != motion.height)) {
				dw = depth.width;
				dh = depth.height;
				mw = motion.width;
				mh = motion.height;
				std::fprintf(stderr, "[res-trace] t=%lld taa depth=%ux%u motion=%ux%u\n",
				             ResolutionTrace::TimeMs(), dw, dh, mw, mh);
			}
		}
	}
	if (ImageGen::Enabled() && ImageGen::IsTaaHash(program.shader_hash) && bindings.images.size() > 3) {   // [gen-images]
		ImageGen::OnTaa(m_context, cs_regs.cs_regs.data_addr, bindings.images[1].image_id, bindings.images[1].desc.info.data.address, bindings.images[3].image_id,
		                bindings.images[3].desc.info.data.address);
	}
	CuissonNote(program, bindings, thread_group_x, thread_group_y, thread_group_z, cs_regs.cs_regs.data_addr, "direct");
	BindSharedMemory(m_context, input_info, bindings);
	RebindBuffers(bindings);
	m_context.GetOcclusionQueries().WriteForReaders();

	const auto vk_buffer = buffer.Handle();
	PrepareNativeRayTracing(m_context, vk_buffer, cs_regs, bindings);
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
#if defined(ARCHPC_ARCH)
	m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
	                                                              program.shader_hash);
#endif
	Aps5OpProfNoteHash(cs_regs.cs_regs.data_addr, program.shader_hash,
	                   cs_regs.cs_regs.num_thread_x * cs_regs.cs_regs.num_thread_y * cs_regs.cs_regs.num_thread_z);   // [op-prof] v2
	bool has_storage_writes = HasStorageWrites(input_info, bindings, indirect_writes);
	const bool chained = std::exchange(m_dispatch_chained, false) && m_deferred_barrier;
	if (has_storage_writes && !chained) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	if (Config::GraphicsDebugDumpEnabled()) {
		const auto sampled_images = std::count_if(
		    program.info.images.begin(), program.info.images.end(), [](const auto& image) {
			    return image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled;
		    });
		const uint32_t frame_num = static_cast<uint32_t>(m_context.GetGpu().GetFrameNum());
		LOGF("GraphicsRenderDispatchDirect: frame=%u shader=0x%016" PRIx64
		     " hash=0x%016" PRIx64 " tick=%" PRIu64 " completed_tick=%" PRIu64
		     " groups=%ux%ux%u mode=0x%08" PRIx32 " local=%ux%ux%u "
		     "buffers=%zu textures=%zu sampled=%zu storage=%zu samplers=%zu push=%u\n",
		     frame_num, sh_ctx.GetCs().cs_regs.data_addr, program.shader_hash,
		     m_context.GetCommandScheduler().CurrentTick(),
		     m_context.GetCommandScheduler().GetMasterSemaphore().KnownGpuTick(),
		     thread_group_x, thread_group_y, thread_group_z, mode,
		     input_info.threads_num[0], input_info.threads_num[1],
		     input_info.threads_num[2], program.info.buffers.size(), program.info.images.size(),
		     sampled_images, program.info.images.size() - sampled_images,
		     program.info.samplers.size(),
		     program.bindings.UsesPushData()
		         ? static_cast<uint32_t>(sizeof(ShaderRecompiler::IR::PushData))
		         : 0u);
		for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
			const auto& buffer = program.info.buffers[i];
			const auto  r      = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
			LOGF("  CS buffer[%u]: source=%u usage=%s addr=0x%012" PRIx64
			     " stride=%u records=%u format=%u\n",
			     i, buffer.source, buffer.written ? "read-write" : "read-only", r.Base48(),
			     r.Stride(), r.NumRecords(), r.RawFormat());
		}
		for (uint32_t i = 0; i < program.info.images.size(); i++) {
			const auto& image = program.info.images[i];
			const auto  r     = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[i]);
			const auto  max_mip = image.r128 ? r.LastLevel() : r.MaxMip();
			LOGF("  CS texture[%u]: source=%u usage=%s sampled=%s addr=0x%010" PRIx64
			     " type=%u fmt=%u extent=%ux%u depth=%u levels=%u tile=%u\n",
			     i, image.source, image.written ? "read-write" : "read-only",
			     image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled
			         ? "true"
			         : "false",
			     r.Base40(), static_cast<uint32_t>(r.Type()), static_cast<uint32_t>(r.Format()),
			     static_cast<uint32_t>(r.Width5()) + 1u, static_cast<uint32_t>(r.Height5()) + 1u,
			     static_cast<uint32_t>(r.Depth()) + 1u,
			     r.Type() == Prospero::ImageType::kColor2DMsaa ||
			             r.Type() == Prospero::ImageType::kColor2DMsaaArray
			         ? 1u
			         : static_cast<uint32_t>(max_mip) + 1u,
			     static_cast<uint32_t>(r.TileMode()));
		}
		for (uint32_t i = 0; i < program.info.samplers.size(); i++) {
			const auto r = DecodeNativeDescriptor<ShaderSamplerResource>(
			    resources.samplers[program.info.samplers[i].snapshot_index]);
			LOGF("  CS sampler[%u]: source=%u clamp=%u/%u/%u filter=%u/%u/%u mip=%u "
			     "lod=%u-%u bias=%d\n",
			     i, program.info.samplers[i].source, static_cast<uint32_t>(r.ClampX()),
			     static_cast<uint32_t>(r.ClampY()), static_cast<uint32_t>(r.ClampZ()),
			     static_cast<uint32_t>(r.XyMagFilter()), static_cast<uint32_t>(r.XyMinFilter()),
			     static_cast<uint32_t>(r.ZFilter()), static_cast<uint32_t>(r.MipFilter()),
			     static_cast<uint32_t>(r.MinLod()), static_cast<uint32_t>(r.MaxLod()),
			     static_cast<int32_t>(r.LodBias()));
		}
	}

	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	// [a1-trace] levier APS5_A1_TRACE : binds en ecriture recouvrant le tampon du Nexus.
	if (Aps5A1On() != 0) {
		const Aps5A1StageRef a1_stage {&input_info.stage, &bindings};
		Aps5A1NoteOp("dispatch", 0u, 0u, thread_group_x, thread_group_y, thread_group_z, 0u,
		             &a1_stage, 1u);
	}
	constexpr uint32_t DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE = 1u << 3u;
	const uint64_t     group_threads = uint64_t {std::max(input_info.threads_num[0], 1u)} *
	                                   std::max(input_info.threads_num[1], 1u) *
	                                   std::max(input_info.threads_num[2], 1u);
	if ((mode & DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE) != 0 && program.info.uses_gds &&
	    group_threads <= input_info.wave_size && !input_info.lds_storage) {
		for (uint32_t z = 0; z < thread_group_z; ++z) {
			for (uint32_t y = 0; y < thread_group_y; ++y) {
				for (uint32_t x = 0; x < thread_group_x; ++x) {
					if ((x | y | z) != 0u) {
						ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
					}
					vk_buffer.dispatchBase(x, y, z, 1, 1, 1);
				}
			}
		}
	} else {
		vk_buffer.dispatch(thread_group_x, thread_group_y, thread_group_z);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);

	m_deferred_barrier       = true;
	m_deferred_barrier_queue = m_guest_queue;
	ResetBindings();
}

struct IndirectThreadPass {
	explicit IndirectThreadPass(GraphicContext& graphics): graphics(graphics) {
		const vk::DescriptorSetLayoutBinding bindings[] {
		    {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		    {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		    {2, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		};
		vk::DescriptorSetLayoutCreateInfo layout_info {};
		layout_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		layout_info.bindingCount = static_cast<uint32_t>(std::size(bindings));
		layout_info.pBindings    = bindings;
		RequireVulkanSuccess(graphics.device.createDescriptorSetLayout(&layout_info, nullptr,
		                                                               &descriptor_layout),
		                     "create indirect-thread descriptor layout");
		vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0, sizeof(Push)};
		vk::PipelineLayoutCreateInfo pipeline_layout_info {};
		pipeline_layout_info.setLayoutCount         = 1;
		pipeline_layout_info.pSetLayouts            = &descriptor_layout;
		pipeline_layout_info.pushConstantRangeCount = 1;
		pipeline_layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(graphics.device.createPipelineLayout(&pipeline_layout_info, nullptr,
		                                                          &pipeline_layout),
		                     "create indirect-thread pipeline layout");
		const auto module = CompileSPV(INDIRECT_THREAD_DISPATCH_SPV, graphics.device);
		vk::PipelineShaderStageCreateInfo stage {};
		stage.stage  = vk::ShaderStageFlagBits::eCompute;
		stage.module = module;
		stage.pName  = "main";
		vk::ComputePipelineCreateInfo pipeline_info {};
		pipeline_info.stage  = stage;
		pipeline_info.layout = pipeline_layout;
		const auto result =
		    graphics.device.createComputePipelines(nullptr, 1, &pipeline_info, nullptr, &pipeline);
		graphics.device.destroyShaderModule(module, nullptr);
		RequireVulkanSuccess(result, "create indirect-thread pipeline");
	}
	~IndirectThreadPass() {
		graphics.device.destroyPipeline(pipeline, nullptr);
		graphics.device.destroyPipelineLayout(pipeline_layout, nullptr);
		graphics.device.destroyDescriptorSetLayout(descriptor_layout, nullptr);
	}
	ARCH_CLASS_NO_COPY(IndirectThreadPass);

	struct Push {
		uint32_t local_size[3];
		uint32_t args_index;
		uint32_t groups_index;
		uint32_t limit_index;
	};

	GraphicContext&         graphics;
	vk::DescriptorSetLayout descriptor_layout = nullptr;
	vk::PipelineLayout      pipeline_layout   = nullptr;
	vk::Pipeline            pipeline          = nullptr;
};

void RenderExecutor::DispatchIndirectThreads(CommandBuffer& buffer, uint64_t args_addr,
                                             uint32_t mode, bool async_compute) {
	EXIT_IF(args_addr == 0 || (args_addr & 3u) != 0 ||
	        (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) == 0);
	m_context.GetCommandScheduler().PopPendingOperations();
	Aps5RbTNoteDispatch(m_context.GetCommandScheduler().CurrentTick(), async_compute ? 1 : 0);   // [rb-t] v2
	Common::LockGuard lock(m_context.GetMutex());
	const auto& cs_regs = buffer.GetShaders().GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		return;
	}
	ShaderComputeInputInfo input_info {};
	m_context.GetImageHeap().BeginDraw();
	const ShaderModule*    compute_module = nullptr;
	if (!TakeResolvedDispatch(input_info, compute_module)) {
		input_info.async_compute              = async_compute;
		input_info.dispatch_thread_dimensions = true;
		input_info.dispatch_indirect_threads  = true;
		compute_module = m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info);
	}
	if (compute_module == nullptr) {
		return;
	}
	const auto& program = input_info.stage.module->info;
	EXIT_IF(program.bindings.UsesPushData());
	if (input_info.stage.resources->specialization_reads.empty()) {
		(void)TryConsumeComputeMetaClear(input_info, buffer);
	}
	buffer.EndRendering();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info);
	auto& bindings = m_compute_bindings;
	PrepareBindings(input_info.stage, bindings);
	PreparedBindings* descriptor_stage = &bindings;
	FindBuffers(std::span {&descriptor_stage, 1u});
	const bool self_sized_writes = PrepareSelfSizedBuffers(m_context, input_info.stage);
	if (program.info.uses_dma) {
		m_context.CacheDmaBases(input_info.stage);
		const ShaderStageRuntime* const dma_stage = &input_info.stage;
		const bool reach_synchronized = m_context.SynchronizeDmaFootprint(std::span {&dma_stage, 1});
		m_context.PrepareBda(MayWriteThroughDeviceAddresses(program), !reach_synchronized);
		if (program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::Buffers)] != 0) {
			m_context.GetBufferCache().RequestFlushForReadbacks();
		}
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	if (program.info.uses_image_heap) {
		m_context.GetCommandScheduler().AcbForceGraphics();   // [acb-q]
		m_context.GetImageHeap().Rebind(*this);
	}
	RebindImages(bindings);
	(void)PrepareIndirectWriteTargets(m_context, bindings);
	constexpr uint64_t ArgsSize = 3 * sizeof(uint32_t);
	if (program.bindings.descriptor_counts[static_cast<size_t>(
	        ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] != 0 && LdsNoReadback()) {
		BindSharedMemoryUnbounded(m_context, input_info, bindings);   // [lds-sans-relecture]
	} else if (program.bindings.descriptor_counts[static_cast<size_t>(
	        ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] != 0) {
		Aps5ReadbackCaller(22);
		m_context.GetBufferCache().ReadMemory(args_addr, ArgsSize);
		Aps5ReadbackCaller(0);
		const auto* threads = reinterpret_cast<const uint32_t*>(args_addr);
		const uint32_t group_sizes[] = {cs_regs.cs_regs.num_thread_x, cs_regs.cs_regs.num_thread_y,
		                                cs_regs.cs_regs.num_thread_z};
		for (uint32_t axis = 0; axis < 3u; ++axis) {
			const auto size = std::max(group_sizes[axis], 1u);
			input_info.workgroup_counts[axis] = threads[axis] / size + (threads[axis] % size != 0u);
		}
		BindSharedMemory(m_context, input_info, bindings);
	}
	const auto [args_buffer, args_offset] =
	    m_context.GetBufferCache().ObtainBuffer(args_addr, ArgsSize, false);
	EXIT_IF(args_buffer == nullptr || (args_offset & 3u) != 0);
	RebindBuffers(bindings);
	m_context.GetOcclusionQueries().WriteForReaders();
	PrepareNativeRayTracing(m_context, buffer.Handle(), cs_regs, bindings);
	const auto& shader_data = bindings.shader_data_buffer;
	const bool  thread_limit =
	    program.bindings.dispatch_thread_dword != ShaderRecompiler::IR::PushData::NoStart;
	EXIT_IF(thread_limit && shader_data.buffer == nullptr);

	auto&      stream  = m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
	const std::array<uint32_t, 8> scratch_init {};
	const auto scratch_offset =
	    m_context.GetBufferCache().StreamUpload(scratch_init.data(), sizeof(scratch_init), 256);

	if (!m_indirect_thread_pass) {
		m_indirect_thread_pass = {new IndirectThreadPass(m_context.GetGraphics()),
		                          [](IndirectThreadPass* pass) { delete pass; }};
	}
	auto&      pass      = *m_indirect_thread_pass;
	const auto vk_buffer = buffer.Handle();
	const auto alignment = m_context.GetGraphics().StorageMinAlignment();
	const auto args_base = Common::AlignDown(args_offset, alignment);
	const vk::DescriptorBufferInfo infos[] {
	    {args_buffer->Handle(), args_base, args_offset - args_base + ArgsSize},
	    {stream.Handle(), scratch_offset, sizeof(scratch_init)},
	    thread_limit
	        ? vk::DescriptorBufferInfo {shader_data.buffer, shader_data.offset, shader_data.range}
	        : vk::DescriptorBufferInfo {stream.Handle(), scratch_offset, sizeof(scratch_init)},
	};
	std::array<vk::WriteDescriptorSet, 3> writes {};
	for (uint32_t index = 0; index < writes.size(); ++index) {
		writes[index].dstBinding      = index;
		writes[index].descriptorCount = 1;
		writes[index].descriptorType  = vk::DescriptorType::eStorageBuffer;
		writes[index].pBufferInfo     = &infos[index];
	}
	IndirectThreadPass::Push push {};
	push.local_size[0] = std::max(cs_regs.cs_regs.num_thread_x, 1u);
	push.local_size[1] = std::max(cs_regs.cs_regs.num_thread_y, 1u);
	push.local_size[2] = std::max(cs_regs.cs_regs.num_thread_z, 1u);
	push.args_index    = static_cast<uint32_t>((args_offset - args_base) / sizeof(uint32_t));
	push.groups_index  = 0;
	push.limit_index   = thread_limit ? program.bindings.dispatch_thread_dword : 4u;

	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite |
	                       vk::AccessFlagBits::eHostWrite;
	before.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                          vk::PipelineStageFlagBits::eComputeShader, {}, 1, &before, 0, nullptr,
	                          0, nullptr);
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pass.pipeline);
	vk_buffer.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pass.pipeline_layout, 0,
	                               writes);
	vk_buffer.pushConstants(pass.pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
	                        sizeof(push), &push);
	vk_buffer.dispatch(1, 1, 1);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	after.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead |
	                      vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eUniformRead;
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                          vk::PipelineStageFlagBits::eDrawIndirect |
	                              vk::PipelineStageFlagBits::eComputeShader,
	                          {}, 1, &after, 0, nullptr, 0, nullptr);

	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
#if defined(ARCHPC_ARCH)
	m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
	                                                              program.shader_hash);
#endif
	Aps5OpProfNoteHash(cs_regs.cs_regs.data_addr, program.shader_hash,
	                   cs_regs.cs_regs.num_thread_x * cs_regs.cs_regs.num_thread_y * cs_regs.cs_regs.num_thread_z);   // [op-prof] v2
	const bool has_storage_writes = bindings.shared_memory.buffer != nullptr ||
	    HasShaderBufferWrites(input_info.stage) || self_sized_writes ||
	    std::any_of(program.info.images.begin(), program.info.images.end(), [](const auto& image) {
		    return image.written && image.resource_class ==
		                                ShaderRecompiler::IR::ImageResourceClass::Storage;
	    });
	if (has_storage_writes) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	// [a1-trace] levier APS5_A1_TRACE : dispatch indirect (fils lus en memoire invitee).
	if (Aps5A1On() != 0) {
		const Aps5A1StageRef a1_stage {&input_info.stage, &bindings};
		Aps5A1NoteOp("dispatch-indirect-fils", 0u, 0u, args_addr, 0u, 0u, 0u, &a1_stage, 1u);
	}
	vk_buffer.dispatchIndirect(stream.Handle(), scratch_offset);
	ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	ResetBindings();
}

namespace {
// [disp-split2] levier APS5_DISP_SPLIT2 (0 par defaut). Sous-decoupe la tranche Â« prog Â»
// (TableDispatch -> TakeResolvedDispatch -> GetComputeProgram) et compte les chemins pris.
bool DispSplit2On() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_DISP_SPLIT2");
		return v != nullptr && std::atoi(v) != 0;
	}();
	return on;
}

// 10 marques : 0 args, 1 cs, 2 table, 3 begin, 4 prog, 5 prog_total,
//              6 bind_desc, 7 bind_img, 8 bind_obtain, 9 bind_commit
struct DispSplit2Marks {
	bool          on = false;
	std::uint64_t m[16] {};
	std::chrono::steady_clock::time_point t {};
};

struct DispSplit2Top {
	static constexpr size_t kSlots = 16;
	std::uint64_t hash[kSlots] {};
	std::uint64_t ns[kSlots] {};
	std::uint64_t cnt[kSlots] {};
};

void DispSplit2Note(const DispSplit2Marks& d, std::uint64_t table_hit, std::uint64_t resolved_hit,
                    std::uint64_t cache_hit, std::uint64_t absent, std::uint64_t shader_hash) {
	if (!d.on) {
		return;
	}
	static std::atomic<std::uint64_t> sub[16];
	static std::atomic<std::uint64_t> n {0};
	static std::atomic<std::uint64_t> c_table_hit {0}, c_resolved_hit {0}, c_cache_hit {0}, c_absent {0};
	static DispSplit2Top top;
	// les marques sont cumulees depuis le debut de l'appel : on accumule des differences, et
	// seulement jusqu'a la derniere marque valide (les sorties anticipees n'ont pas de tranche bind).
	{
		// ordre reel : args, cs, table, note, input_info, BeginDraw, prog, (bind), prep, dma, find,
		//               img, obtain, commit  -> les sorties anticipees s'arretent ou elles tombent
		static constexpr int kOrder[16] = {0, 1, 2, 10, 11, 12, 15, 5, 3, 4, 13, 14, 6, 7, 8, 9};
		std::uint64_t prev = 0;
		for (size_t j = 0; j < 16; j++) {
			const int k = kOrder[j];
			if (d.m[k] == 0 && k != 0) { break; }
			sub[k].fetch_add(d.m[k] - prev, std::memory_order_relaxed);
			prev = d.m[k];
		}
	}
	c_table_hit.fetch_add(table_hit, std::memory_order_relaxed);
	c_resolved_hit.fetch_add(resolved_hit, std::memory_order_relaxed);
	c_cache_hit.fetch_add(cache_hit, std::memory_order_relaxed);
	c_absent.fetch_add(absent, std::memory_order_relaxed);
	// top des shaders par temps cumule (programme + bindings) : un des 16 emplacements.
	if (shader_hash != 0) {
		size_t slot = DispSplit2Top::kSlots;
		for (size_t k = 0; k < DispSplit2Top::kSlots; k++) {
			if (top.hash[k] == shader_hash) { slot = k; break; }
			if (top.hash[k] == 0 && slot == DispSplit2Top::kSlots) { slot = k; }
		}
		if (slot == DispSplit2Top::kSlots) {   // table pleine : on remplace le plus petit total
			slot = 0;
			for (size_t k = 1; k < DispSplit2Top::kSlots; k++) {
				if (top.ns[k] < top.ns[slot]) { slot = k; }
			}
			top.hash[slot] = shader_hash; top.ns[slot] = 0; top.cnt[slot] = 0;
		}
		top.ns[slot] += d.m[3];   // temps cumule jusqu'a la fin du programme
		top.cnt[slot]++;
	}
	const std::uint64_t total = n.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((total % 500) != 0) {
		return;
	}
	// lecture sequentielle (les exchange(0) dans une seule liste d'arguments n'ont pas d'ordre garanti)
	std::uint64_t raw[16];
	for (size_t k = 0; k < 16; k++) {
		raw[k] = sub[k].exchange(0, std::memory_order_relaxed);
	}
	const std::uint64_t c_th = c_table_hit.exchange(0, std::memory_order_relaxed);
	const std::uint64_t c_rh = c_resolved_hit.exchange(0, std::memory_order_relaxed);
	const std::uint64_t c_ch = c_cache_hit.exchange(0, std::memory_order_relaxed);
	const std::uint64_t c_ab = c_absent.exchange(0, std::memory_order_relaxed);
	constexpr double kDiv = 500000.0;   // 500 operations, ns -> us
	// les marques sont cumulees depuis le debut de l'appel : on imprime les differences
	auto us = [&](int k) { return static_cast<double>(raw[k]) / kDiv; };   // deja des differences
	std::fprintf(stderr,
	             "[disp-split2] n=500 args=%.2f cs=%.2f table=%.2f note=%.2f info=%.2f init=%.2f "
	             "resolved=%.2f prog=%.2f prep=%.2f dma=%.2f find=%.2f img=%.2f obtain=%.2f commit=%.2f us | "
	             "table_hit=%llu/500 resolved_hit=%llu/500 cache_hit=%llu/500 absent=%llu/500\n",
	             us(0), us(1), us(2), us(10), us(11), us(12), us(5), us(3), us(13), us(14), us(6), us(7),
	             us(8), us(9), static_cast<unsigned long long>(c_th), static_cast<unsigned long long>(c_rh),
	             static_cast<unsigned long long>(c_ch), static_cast<unsigned long long>(c_ab));
	if ((total % 50000) == 0) {
		std::fprintf(stderr, "[disp-split2-top] n=%llu shaders=%zu\n",
		             static_cast<unsigned long long>(total), DispSplit2Top::kSlots);
		for (size_t k = 0; k < DispSplit2Top::kSlots; k++) {
			if (top.hash[k] == 0) { continue; }
			std::fprintf(stderr, "[disp-split2-top]   hash=0x%016llx n=%llu moy=%.2f us cumul=%.1f ms\n",
			             static_cast<unsigned long long>(top.hash[k]),
			             static_cast<unsigned long long>(top.cnt[k]),
			             top.cnt[k] == 0 ? 0.0 : static_cast<double>(top.ns[k]) / static_cast<double>(top.cnt[k]) / 1000.0,
			             static_cast<double>(top.ns[k]) / 1e6);
		}
	}
	std::fflush(stderr);
}
}  // namespace

namespace {
// [disp-split] ou partent les ~33 us d'un dispatch indirect.
void DispSplitNote(std::uint64_t s0, std::uint64_t s1, std::uint64_t s2, std::uint64_t s3, std::uint64_t s4) {
	static std::atomic<std::uint64_t> sub[5];
	static std::atomic<std::uint64_t> n {0};
	const std::uint64_t v[5] = {s0, s1, s2, s3, s4};
	for (size_t k = 0; k < 5; k++) {
		sub[k].fetch_add(v[k], std::memory_order_relaxed);
	}
	if ((n.fetch_add(1, std::memory_order_relaxed) + 1) % 500 == 0) {
		std::fprintf(stderr,
		             "[disp-split] n=500 pop=%.1f verrou=%.1f prog=%.1f bind=%.1f commit=%.1f us\n",
		             static_cast<double>(sub[0].exchange(0, std::memory_order_relaxed)) / 500000.0,
		             static_cast<double>(sub[1].exchange(0, std::memory_order_relaxed)) / 500000.0,
		             static_cast<double>(sub[2].exchange(0, std::memory_order_relaxed)) / 500000.0,
		             static_cast<double>(sub[3].exchange(0, std::memory_order_relaxed)) / 500000.0,
		             static_cast<double>(sub[4].exchange(0, std::memory_order_relaxed)) / 500000.0);
		std::fflush(stderr);
	}
}
}  // namespace

void RenderExecutor::DispatchIndirect(CommandBuffer& buffer, uint64_t args_addr, uint32_t mode,
                                      bool async_compute) {
	EXIT_IF(args_addr == 0 || (args_addr & 3u) != 0 ||
	        (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0);
	const bool detailTiming = ArchDiagnostics::Detailed() || DispSplit2On();
	const auto ds_t0 = ArchDiagnostics::Stamp(detailTiming);
	m_context.GetCommandScheduler().PopPendingOperations();
	Aps5RbTNoteDispatch(m_context.GetCommandScheduler().CurrentTick(), async_compute ? 1 : 0);   // [rb-t] v2
	const auto ds_t1 = ArchDiagnostics::Stamp(detailTiming);
	Common::LockGuard lock(m_context.GetMutex());
	const auto ds_t2 = ArchDiagnostics::Stamp(detailTiming);
	DispSplit2Marks d2;
	d2.on = DispSplit2On();
	if (d2.on) {
		d2.t = std::chrono::steady_clock::now();
	}
	const auto d2_mark = [&](int index) {
		if (d2.on) {
			d2.m[index] = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			    std::chrono::steady_clock::now() - d2.t).count());
		}
	};
	std::uint64_t d2_table_hit = 0, d2_resolved_hit = 0, d2_absent = 0, d2_cache_hit = 0;
	std::uint64_t d2_hash = 0;
	vk::DispatchIndirectCommand args {};
	if (!m_context.GetBufferCache().HasGpuDirtyBytes(args_addr, sizeof(args)) &&
	    LibKernel::Memory::TryReadBacking(args_addr, &args, sizeof(args)) &&
	    (args.x == 0 || args.y == 0 || args.z == 0)) {
		return;
	}
	d2_mark(0);
	const auto& cs_regs = buffer.GetShaders().GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		return;
	}
	d2_mark(1);

	Rapide2Bilan();
	const Rapide2Essai essai2 {m_context.GetCommandScheduler()};   // [rapide2]
	const bool d2_tabled = essai2.Permis() && TableDispatch(buffer, 0, 0, 0, args_addr, false);
	d2_mark(2);
	if (d2_tabled) {
		d2_table_hit = 1;
		CuissonRapide(cs_regs.cs_regs.data_addr, 0, 0, 0, "indirect");
		TableNoteDispatched(cs_regs, true);
		m_resolved_draw = nullptr;
		return;
	}
	essai2.Comparer();
	TableNoteDispatched(cs_regs, false);
	d2_mark(10);
	ShaderComputeInputInfo input_info {};
	d2_mark(11);
	m_context.GetImageHeap().BeginDraw();
	d2_mark(12);
	const ShaderModule* compute_module = nullptr;
	d2_mark(15);
	const bool d2_took = TakeResolvedDispatch(input_info, compute_module);
	d2_mark(5);
	if (!d2_took) {
		input_info.async_compute         = async_compute;
		input_info.indirect_args_address = args_addr;
		compute_module = m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info);
	}
	d2_resolved_hit = d2_took ? 1 : 0;
	d2_cache_hit = (compute_module != nullptr) ? 1 : 0;
	if (compute_module != nullptr) {
		d2_hash = compute_module->info.shader_hash;   // cle reelle du top
		if (d2_hash == 0) {   // certains programmes sortent avec un hash nul : repli sur les cs_regs
			const auto* raw = reinterpret_cast<const std::uint8_t*>(&cs_regs);
			std::uint64_t h = 1469598103934665603ull;
			for (size_t k = 0; k < sizeof(cs_regs); k++) { h ^= raw[k]; h *= 1099511628211ull; }
			d2_hash = h != 0 ? h : 1;
		}
	}
	d2_mark(3);
	if (compute_module == nullptr) {
		d2_absent = 1;
		DispSplit2Note(d2, d2_table_hit, d2_resolved_hit, d2_cache_hit, d2_absent, d2_hash);
		return;
	}
	d2_mark(4);
	const auto ds_t3 = ArchDiagnostics::Stamp(detailTiming);
	TableDispatchLearn(cs_regs, *compute_module, async_compute, false);
	buffer.EndRendering();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info);
	auto& bindings = m_compute_bindings;
	PrepareBindings(input_info.stage, bindings);
	d2_mark(13);
	PreparedBindings* descriptor_stage = &bindings;
	CacheDmaBases(m_context, input_info.stage);
	d2_mark(14);
	FindBuffers(std::span {&descriptor_stage, 1u});
	d2_mark(6);
	const auto& program = input_info.stage.module->info;
	const bool indirect_writes = PrepareIndirectWriteTargets(m_context, bindings) |
	                             PrepareSelfSizedBuffers(m_context, input_info.stage);
	if (program.info.uses_dma) {
		m_context.CacheDmaBases(input_info.stage);
		const ShaderStageRuntime* const dma_stage = &input_info.stage;
		const bool reach_synchronized = m_context.SynchronizeDmaFootprint(std::span {&dma_stage, 1});
		m_context.PrepareBda(MayWriteThroughDeviceAddresses(program), !reach_synchronized);
		if (program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::Buffers)] != 0) {
			m_context.GetBufferCache().RequestFlushForReadbacks();
		}
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	CuissonNote(program, bindings, 0, 0, 0, cs_regs.cs_regs.data_addr, "indirect");
	BindSharedMemory(m_context, input_info, bindings, args_addr);
	if (program.info.uses_image_heap) {
		m_context.GetCommandScheduler().AcbForceGraphics();   // [acb-q]
		m_context.GetImageHeap().Rebind(*this);
	}
	RebindImages(bindings);
	d2_mark(7);
	const auto [args_buffer, args_offset] = m_context.GetBufferCache().ObtainBuffer(
	    args_addr, sizeof(vk::DispatchIndirectCommand), false);
	EXIT_IF((args_offset & 3u) != 0);
	d2_mark(8);
	// [commit-split] (Claude 20/12) : decoupe de l'etape commit des dispatchs indirects. ARCHSTONE_COMMIT_SPLIT=1 ; 0 = inerte.
	static const bool cs_on = [] { const char* v = std::getenv("ARCHSTONE_COMMIT_SPLIT"); return v != nullptr && v[0] == '1'; }();
	const auto cs_now = [] { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); };
	uint64_t cs_t[5] {};
	if (cs_on) cs_t[0] = cs_now();
	RebindBuffers(bindings);
	if (cs_on) cs_t[1] = cs_now();
	m_context.GetOcclusionQueries().WriteForReaders();
	if (cs_on) cs_t[2] = cs_now();
	PrepareNativeRayTracing(m_context, buffer.Handle(), cs_regs, bindings);
	if (cs_on) cs_t[3] = cs_now();
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	if (cs_on) {
		cs_t[4] = cs_now();
		static thread_local uint64_t acc[4] {}, n = 0;
		for (int q = 0; q < 4; q++) acc[q] += cs_t[q + 1] - cs_t[q];
		if (++n == 500) {
			std::fprintf(stderr, "[commit-split] n=500 rebind=%.2f occl=%.2f rt=%.2f commit=%.2f us\n", acc[0] / 500e3, acc[1] / 500e3, acc[2] / 500e3, acc[3] / 500e3);
			std::fflush(stderr);
			n = 0; for (auto& a: acc) a = 0;
		}
	}
	const auto ds_t4 = ArchDiagnostics::Stamp(detailTiming);
	d2_mark(9);
#if defined(ARCHPC_ARCH)
	m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
	                                                              program.shader_hash);
#endif
	Aps5OpProfNoteHash(cs_regs.cs_regs.data_addr, program.shader_hash,
	                   cs_regs.cs_regs.num_thread_x * cs_regs.cs_regs.num_thread_y * cs_regs.cs_regs.num_thread_z);   // [op-prof] v2
	const auto vk_buffer = buffer.Handle();
	const bool chained = std::exchange(m_dispatch_chained, false) && m_deferred_barrier;
	if (!chained) {
		if (HasStorageWrites(input_info, bindings, indirect_writes)) {
			ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		}
		vk::MemoryBarrier barrier {};
		barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead;
		vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllGraphics |
		                              vk::PipelineStageFlagBits::eComputeShader |
		                              vk::PipelineStageFlagBits::eTransfer,
		                          vk::PipelineStageFlagBits::eDrawIndirect, {},
		                          1, &barrier, 0, nullptr, 0, nullptr);
	}
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	// [a1-trace] levier APS5_A1_TRACE : dispatch indirect (compteurs non connus avant la carte).
	if (Aps5A1On() != 0) {
		const Aps5A1StageRef a1_stage {&input_info.stage, &bindings};
		Aps5A1NoteOp("dispatch-indirect", 0u, 0u, args_addr, 0u, 0u, 0u, &a1_stage, 1u);
	}
	vk_buffer.dispatchIndirect(args_buffer->Handle(), args_offset);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	m_deferred_barrier       = true;
	m_deferred_barrier_queue = m_guest_queue;
	ResetBindings();
	if (detailTiming) {
		const auto ds_t5 = std::chrono::steady_clock::now();
		const auto ns    = [](auto a, auto b) {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
		};
		DispSplitNote(ns(ds_t0, ds_t1), ns(ds_t1, ds_t2), ns(ds_t2, ds_t3), ns(ds_t3, ds_t4), ns(ds_t4, ds_t5));
		d2.m[5] = ns(ds_t2, ds_t3);   // tranche Â« prog Â» entiere, pour comparaison avec [disp-split]
		DispSplit2Note(d2, d2_table_hit, d2_resolved_hit, d2_cache_hit, d2_absent, d2_hash);
	}
}

}
