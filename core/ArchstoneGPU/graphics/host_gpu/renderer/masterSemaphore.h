#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MASTERSEMAPHORE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MASTERSEMAPHORE_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <atomic>
#include <stop_token>
#include <thread>
#if defined(ARCHPC_ARCH)
#include <array>
#endif

namespace Libs::Graphics {

struct GraphicContext;

class MasterSemaphore {
public:
	explicit MasterSemaphore(GraphicContext& graphics);
	~MasterSemaphore();
	ARCH_CLASS_NO_COPY(MasterSemaphore);

	[[nodiscard]] uint64_t CurrentTick() const noexcept {
		return m_current_tick.load(std::memory_order_acquire);
	}
	[[nodiscard]] uint64_t KnownGpuTick() const noexcept {
		return m_gpu_tick.load(std::memory_order_acquire);
	}
	[[nodiscard]] bool     IsFree(uint64_t tick) const noexcept { return KnownGpuTick() >= tick; }
	[[nodiscard]] uint64_t NextTick() noexcept {
		return m_current_tick.fetch_add(1, std::memory_order_release);
	}
	[[nodiscard]] vk::Semaphore Handle() const noexcept { return m_semaphore; }

	void Refresh();
	void Wait(uint64_t tick);
#if defined(ARCHPC_ARCH)
	void NoteWork(uint64_t tick, uint64_t shader) noexcept {
		const auto next = m_work_next.load(std::memory_order_relaxed);
		const auto at   = next % m_work.size();
		m_work_next.store(next + 1, std::memory_order_relaxed);
		m_work[at].tick.store(tick, std::memory_order_relaxed);
		m_work[at].shader.store(shader, std::memory_order_relaxed);
	}
#endif

private:
	GraphicContext&       m_graphics;
	vk::Semaphore         m_semaphore = nullptr;
	std::atomic<uint64_t> m_gpu_tick {0};
	std::atomic<uint64_t> m_current_tick {1};
#if defined(ARCHPC_ARCH)
	struct Work {
		std::atomic<uint64_t> tick {0};
		std::atomic<uint64_t> shader {0};
	};
	std::array<Work, 512> m_work {};
	std::atomic<uint32_t> m_work_next {0};
	void ReportStall(uint64_t tick);
	// [timeline-watcher] port ArchGPU (Claude, 06/12) : un fil attend chaque tick et publie m_gpu_tick ;
	// Refresh() ne lit plus le timeline sur les fils chauds. APS5_TIMELINE_WATCHER : 0/absent = inerte (defaut),
	// 1 = toujours, 2 = comme Arch (seulement si une lecture coute >= 1 us).
	void Publish(uint64_t counter) noexcept;
	void Watch(const std::stop_token& stop);
	bool         m_watched = false;
	std::jthread m_watcher;
#endif
};

}

#endif
