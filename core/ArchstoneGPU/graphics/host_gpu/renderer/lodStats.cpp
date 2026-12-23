#include "graphics/host_gpu/renderer/lodStats.h"
#include "common/waitSite.h"   // [wait-site] levier 44

#include "common/assert.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {

namespace {

constexpr uint64_t CounterBytes = uint64_t {LodStatsCounter::Entries} * 2u * sizeof(uint32_t);

// [finesse] ARCHSTONE_FINESSE=0 : ancien comportement, aucun rapport (textures en miniature).
bool FinesseActive() {
	static const bool active = [] {
		const char* value = std::getenv("ARCHSTONE_FINESSE");
		return value == nullptr || value[0] != '0';
	}();
	return active;
}

// [finesse] Journal : combien de textures la carte a vues, et a quel niveau.
void NoterRapport(const uint32_t* words, uint64_t numero) {
	if (numero > 3 && numero % 600 != 0) {
		return;
	}
	uint32_t vues = 0, trop_grosses = 0;
	uint32_t niveaux[15] {};
	for (uint32_t i = 0; i < LodStatsReport::Counters; i++) {
		if (words[i] == LodStatsReport::Unsampled) {
			continue;
		}
		vues++;
		niveaux[std::min<uint32_t>(words[i], 14u)]++;
		trop_grosses += words[LodStatsReport::Entries + i] != 0u ? 1u : 0u;
	}
	std::fprintf(stderr, "[finesse] rapport %llu : %u compteurs vus sur 256, %u demandent plus fin, niveaux 0:%u 1:%u 2:%u 3:%u 4+:%u\n",
	             static_cast<unsigned long long>(numero), vues, trop_grosses, niveaux[0], niveaux[1], niveaux[2], niveaux[3],
	             vues - niveaux[0] - niveaux[1] - niveaux[2] - niveaux[3]);
}

}

LodStatsCounter::LodStatsCounter(RenderContext& context): m_context(context) {}

LodStatsCounter::~LodStatsCounter() = default;

Buffer& LodStatsCounter::CounterBuffer() {
	if (m_counters == nullptr) {
		const auto usage = vk::BufferUsageFlagBits::eStorageBuffer |
		                   vk::BufferUsageFlagBits::eTransferSrc |
		                   vk::BufferUsageFlagBits::eTransferDst;
		m_counters = std::make_unique<Buffer>(m_context.GetGraphics(),
		                                      m_context.GetCommandScheduler(),
		                                      MemoryUsage::DeviceLocal, 0, usage, CounterBytes);
	}
	return *m_counters;
}

void LodStatsCounter::Report(uint64_t destination, uint32_t size, uint32_t control) {
	if (!FinesseActive()) {
		return;
	}
	const bool reset_requested = ((control >> 18u) & 3u) != 0u;
	const bool writes_report   = destination != 0 && size >= sizeof(uint32_t);
	if (m_initialized && !writes_report && !reset_requested) {
		return;
	}
	if (m_initialized && writes_report) {
		const uint64_t report_size = std::min<uint32_t>(size, ReportSize);
		if (GuestRange {destination, report_size}.Valid() &&
		    m_context.GetBufferCache().HasGpuDirtyBytes(destination, report_size)) {
			m_context.PrepareGpuWrite(reinterpret_cast<const void*>(destination), report_size);
		}
	}
	auto& scheduler = m_context.GetCommandScheduler();
	scheduler.EndRendering();
	auto& counters = CounterBuffer();
	if (m_publish == nullptr) {
		m_publish = std::make_unique<Buffer>(m_context.GetGraphics(), scheduler,
		                                     MemoryUsage::Download, 0,
		                                     vk::BufferUsageFlagBits::eTransferDst,
		                                     PublishSlots * PublishSlotSize);
	}
	const bool publish     = m_initialized && writes_report;
	uint64_t   slot_offset = 0;
	if (publish) {
		const auto slot = static_cast<uint32_t>(m_issued % PublishSlots);
		if (m_issued >= PublishSlots) {
			const auto tick = m_slot_ticks[slot];
			if (!scheduler.IsFree(tick)) {
				{
					Common::WaitSiteScope wait_site(11);   // [wait-site] levier 44
					scheduler.Wait(tick);
				}
			}
			scheduler.WaitPriorityOperations(tick);
		}
		slot_offset = uint64_t {slot} * PublishSlotSize;
	}
	const auto native = scheduler.Current().Handle();

	vk::MemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, {}, 1, &barrier, 0, nullptr, 0,
	                       nullptr);
	if (publish) {
		const vk::BufferCopy copy {0, slot_offset, CounterBytes};
		native.copyBuffer(counters.Handle(), m_publish->Handle(), 1, &copy);
	}
	const bool reset = !m_initialized || reset_requested;
	if (reset && publish) {
		vk::MemoryBarrier war {};
		war.srcAccessMask = vk::AccessFlagBits::eTransferRead;
		war.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
		native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
		                       vk::PipelineStageFlagBits::eTransfer, {}, 1, &war, 0, nullptr, 0,
		                       nullptr);
	}
	if (reset) {
		constexpr uint64_t WordBytes = uint64_t {Entries} * sizeof(uint32_t);
		native.fillBuffer(counters.Handle(), 0, WordBytes, LodStatsReport::Unsampled);
		native.fillBuffer(counters.Handle(), WordBytes, WordBytes, 0u);
	}
	barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                        vk::AccessFlagBits::eHostRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands |
	                           vk::PipelineStageFlagBits::eHost,
	                       {}, 1, &barrier, 0, nullptr, 0, nullptr);
	m_initialized = true;

	if (!publish) {
		return;
	}
	m_slot_ticks[m_issued % PublishSlots] = scheduler.CurrentTick();
	++m_issued;
	const uint64_t numero = m_issued;
	const auto write_size = std::min<uint32_t>(size, ReportSize);
	scheduler.DeferPriorityOperation(
	    [this, slot_offset, destination, write_size, numero] {
		    m_publish->Invalidate(slot_offset, CounterBytes);
		    const auto* words =
		        reinterpret_cast<const uint32_t*>(m_publish->Mapped().data() + slot_offset);
		    NoterRapport(words, numero);
		    std::array<uint8_t, ReportSize> report {};
		    LodStatsReport::PackReport(words, report.data());
		    m_context.WriteFromCompletion(reinterpret_cast<void*>(destination), report.data(),
		                                  write_size);
	    },
	    destination, write_size);
}

}
