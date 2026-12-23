#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SAMPLERCACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SAMPLERCACHE_H_

#include "materialAniso.h"
#include "materialLod.h"
#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shaderBindings.h"

#include <array>
#include <cstddef>
#include <unordered_map>

namespace Libs::Graphics {

struct GraphicContext;

class SamplerCache {
public:
	explicit SamplerCache(GraphicContext& graphics): m_lod(InitialLod()), m_aniso_level(InitialAniso()), m_graphics(graphics) {
		EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	}
	~SamplerCache();
	// Jeton d'invalidation lu par descriptors.cpp : la finesse (bits 0-15) et le filtrage anisotrope du menu (bits 16+).
	// Les deux ne changent que dans ObserveRenderSize, une fois par image, entre deux dessins.
	uint32_t LodKey() const { return m_lod.Key() | (m_aniso_level << 16u); }
	void ObserveRenderSize(uint32_t width, uint32_t height);
	ARCH_CLASS_NO_COPY(SamplerCache);

	vk::Sampler GetSampler(const ShaderSamplerResource& r, bool integer_border);

private:
	static MaterialLod InitialLod();
	static uint32_t    InitialAniso();
	void               PollAniso();
	MaterialLod m_lod;
	uint32_t    m_aniso_level = 0;
	uint32_t    m_aniso_told  = 0;   // niveaux deja journalises (bit = niveau)
	using SamplerKey = std::array<uint32_t, 6>;

	struct SamplerKeyHash {
		std::size_t operator()(const SamplerKey& key) const {
			std::size_t hash = 0;
			for (auto value: key) {
				hash ^= static_cast<std::size_t>(value) +
				        static_cast<std::size_t>(0x9e3779b97f4a7c15ull) + (hash << 6u) +
				        (hash >> 2u);
			}
			return hash;
		}
	};

	GraphicContext&                                             m_graphics;
	std::unordered_map<SamplerKey, vk::Sampler, SamplerKeyHash> m_samplers;
};

}

#endif
