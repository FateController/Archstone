#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/renderDiagnostics.h"
#include "graphics/guest_gpu/graphicsRun.h"   // [serve-gpu-wait]

#include "common/assert.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"

#if defined(ARCHPC_ARCH)
#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>
#include <cinttypes>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "aps5FrameTrace.h"   // [frame-trace]
#endif

extern "C" void Aps5FrameLatGpu(uint64_t counter);
extern "C" uint64_t Aps5SemWaitBegin();          // [wait-prof], inerte a 0 (rend 0)
extern "C" void     Aps5SemWaitEnd(uint64_t t0);   // [wait-prof], inerte a 0

extern "C" void Aps5FrameLatWatch(void* master);
extern "C" void Aps5AcbStall(uint64_t reached);   // [acb-q]

namespace Libs::Graphics {

#if defined(ARCHPC_ARCH)
void MasterSemaphore::ReportStall(uint64_t tick) {
	static std::atomic_flag reported_gpu     = ATOMIC_FLAG_INIT;
	static std::atomic_flag reported_pending = ATOMIC_FLAG_INIT;
	const bool              pending          = tick >= CurrentTick();
	if ((pending ? reported_pending : reported_gpu).test_and_set()) {
		return;
	}
	uint64_t reached = 0;
	(void)m_graphics.device.getSemaphoreCounterValue(m_semaphore, &reached);
	if (pending) {
		std::fprintf(stderr,
		             "[arch] tick %" PRIu64 " has been awaited for 10 s and is not submitted yet (next tick %" PRIu64
		             ", the GPU is at %" PRIu64 "): the CPU side holds it\n",
		             tick, CurrentTick(), reached);
		return;
	}
	Aps5AcbStall(reached);   // [acb-q]
	std::fprintf(stderr,
	             "[arch] the GPU has not reached tick %" PRIu64 " in 10 s (it is at %" PRIu64 ", %" PRIu64
	             " ticks issued after it): the GPU stopped, look for an NVIDIA Xid in dmesg\n",
	             tick, reached, CurrentTick() - 1 - reached);
	std::array<uint64_t, 24> shaders {};
	size_t                   count = 0;
	const auto               next  = m_work_next.load(std::memory_order_relaxed);
	for (uint32_t i = 1; i <= m_work.size() && count < shaders.size(); i++) {
		const auto& work = m_work[(next - i) % m_work.size()];
		if (work.tick.load(std::memory_order_relaxed) != reached + 1) {
			continue;
		}
		const auto shader = work.shader.load(std::memory_order_relaxed);
		if (std::find(shaders.begin(), shaders.begin() + count, shader) == shaders.begin() + count) {
			shaders[count++] = shader;
		}
	}
	std::fprintf(stderr, "[arch] compute shaders of the unfinished tick %" PRIu64 ", last first:", reached + 1);
	for (size_t i = 0; i < count; i++) {
		std::fprintf(stderr, " 0x%016" PRIx64, shaders[i]);
	}
	std::fprintf(stderr, count == 0 ? " none recorded\n" : "\n");
}
#endif

MasterSemaphore::MasterSemaphore(GraphicContext& graphics): m_graphics(graphics) {
	vk::SemaphoreTypeCreateInfo type_info {};
	type_info.semaphoreType = vk::SemaphoreType::eTimeline;
	type_info.initialValue  = 0;

	vk::SemaphoreCreateInfo create_info {};
	create_info.pNext = &type_info;

	const auto result = m_graphics.device.createSemaphore(&create_info, nullptr, &m_semaphore);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_semaphore == nullptr);
	Aps5FrameLatWatch(this);   // [frame-lat] fil de veille 1 kHz, inerte si APS5_FRAME_LAT=0
#if defined(ARCHPC_ARCH)
	const char* setting = std::getenv("APS5_TIMELINE_WATCHER");
	const int   mode    = setting != nullptr ? std::atoi(setting) : 0;
	if (mode == 1) {
		m_watched = true;
	} else if (mode == 2) {
		uint64_t   counter = 0;
		const auto read    = [&] { (void)m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter); };
		for (int i = 0; i < 16; i++) read();
		const auto begin = std::chrono::steady_clock::now();
		for (int i = 0; i < 16; i++) read();
		const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count() / 16;
		m_watched = us >= 1.0;
		std::fprintf(stderr, "[timeline-watcher] lecture du timeline : %.2f us\n", us);
	}
	if (m_watched) {
		m_watcher = std::jthread([this](const std::stop_token& stop) { Watch(stop); });
		std::fprintf(stderr, "[timeline-watcher] actif (mode %d) : un fil publie le tick GPU\n", mode);
	}
#endif
}

#if defined(ARCHPC_ARCH)
void MasterSemaphore::Publish(uint64_t counter) noexcept {
	auto known = m_gpu_tick.load(std::memory_order_acquire);
	while (known < counter &&
	       !m_gpu_tick.compare_exchange_weak(known, counter, std::memory_order_release, std::memory_order_relaxed)) {
	}
	Aps5FrameLatGpu(counter);
}

// Le fil : attend le tick suivant celui connu (20 ms max pour voir l'arret), puis lit le timeline une fois.
void MasterSemaphore::Watch(const std::stop_token& stop) {
	while (!stop.stop_requested()) {
		const uint64_t        next = KnownGpuTick() + 1;
		vk::SemaphoreWaitInfo wait_info {};
		wait_info.semaphoreCount = 1;
		wait_info.pSemaphores    = &m_semaphore;
		wait_info.pValues        = &next;
		const auto result        = m_graphics.device.waitSemaphores(&wait_info, 20'000'000ull);
		if (result == vk::Result::eTimeout) continue;
		EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
		uint64_t counter = next;
		(void)m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter);
		Publish(std::max(counter, next));
	}
}
#endif

extern "C" void Aps5MasterSemaphoreRefresh(void* self) {
	static_cast<MasterSemaphore*>(self)->Refresh();
}

extern "C" uint64_t Aps5MasterSemaphoreTick(void* self) {
	return static_cast<MasterSemaphore*>(self)->KnownGpuTick();
}

MasterSemaphore::~MasterSemaphore() {
#if defined(ARCHPC_ARCH)
	if (m_watcher.joinable()) {
		m_watcher.request_stop();
		m_watcher.join();
	}
#endif
	m_graphics.device.destroySemaphore(m_semaphore, nullptr);
}

void MasterSemaphore::Refresh() {
#if defined(ARCHPC_ARCH)
	if (m_watched) return;
#endif
	uint64_t   counter = 0;
	const auto result  = m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);

	auto known = m_gpu_tick.load(std::memory_order_acquire);
	while (known < counter &&
	       !m_gpu_tick.compare_exchange_weak(known, counter, std::memory_order_release,
	                                         std::memory_order_relaxed)) {
	}	Aps5FrameLatGpu(counter);   // [frame-lat] tick GPU observe
}

static std::atomic<const GraphicContext*> g_faute_ctx {nullptr};
static void Aps5Marques() {   // [marques]
	const auto* ctx  = g_faute_ctx.load();
	const auto  lire = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueueCheckpointDataNV;
	if (ctx == nullptr || !ctx->diagnostic_checkpoints || lire == nullptr) { return; }
	for (const auto& [nom, file]: {std::pair<const char*, vk::Queue> {"graphique", ctx->queue}, std::pair<const char*, vk::Queue> {"2e file", ctx->acb_queue}}) {
		if (!file) { continue; }
		uint32_t n = 0;
		lire(static_cast<VkQueue>(file), &n, nullptr);
		std::vector<VkCheckpointDataNV> d(n, VkCheckpointDataNV {VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV});
		lire(static_cast<VkQueue>(file), &n, d.data());
		for (uint32_t i = 0; i < n; i++) {
			const auto m = reinterpret_cast<uint64_t>(d[i].pCheckpointMarker);
			std::fprintf(stderr, "[marques] %s etage=%x nature=%llu file_jeu=%llx shader=%llx\n", nom, static_cast<unsigned>(d[i].stage),
			             static_cast<unsigned long long>(m >> 56u), static_cast<unsigned long long>((m >> 48u) & 0xffu), static_cast<unsigned long long>(m & 0xffffffffffffull));
		}
	}
	std::fflush(stderr);
}
void Aps5FauteCarte(vk::Device device, vk::Result result) {   // [faute-carte]
	if (result != vk::Result::eErrorDeviceLost) { return; }
	static std::atomic<bool> fait {false};
	if (fait.exchange(true)) { std::this_thread::sleep_for(std::chrono::seconds(3)); return; }
	Aps5Marques();
	const auto lire = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(static_cast<VkDevice>(device), "vkGetDeviceFaultInfoEXT"));
	if (lire == nullptr) { std::fprintf(stderr, "[faute-carte] carte perdue (rapport eteint)\n"); std::fflush(stderr); return; }
	VkDeviceFaultCountsEXT n {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
	(void)lire(static_cast<VkDevice>(device), &n, nullptr);
	n.vendorBinarySize = 0;
	std::vector<VkDeviceFaultAddressInfoEXT> adresses(n.addressInfoCount + 1);
	std::vector<VkDeviceFaultVendorInfoEXT>  details(n.vendorInfoCount + 1);
	VkDeviceFaultInfoEXT                     info {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
	info.pAddressInfos = adresses.data();
	info.pVendorInfos  = details.data();
	const auto r       = lire(static_cast<VkDevice>(device), &n, &info);
	std::fprintf(stderr, "[faute-carte] r=%d \"%s\" adresses=%u details=%u\n", static_cast<int>(r), info.description, n.addressInfoCount, n.vendorInfoCount);
	for (uint32_t i = 0; i < n.addressInfoCount; i++) {
		std::fprintf(stderr, "[faute-carte] type=%d adresse=%llx precision=%llx\n", static_cast<int>(adresses[i].addressType),
		             static_cast<unsigned long long>(adresses[i].reportedAddress), static_cast<unsigned long long>(adresses[i].addressPrecision));
	}
	for (uint32_t i = 0; i < n.vendorInfoCount; i++) {
		std::fprintf(stderr, "[faute-carte] \"%s\" code=%llx donnee=%llx\n", details[i].description, static_cast<unsigned long long>(details[i].vendorFaultCode),
		             static_cast<unsigned long long>(details[i].vendorFaultData));
	}
	std::fflush(stderr);
}

void MasterSemaphore::Wait(uint64_t tick) {
	if (IsFree(tick)) {
		return;
	}
	const ArchDiagnostics::LongWait gpuTime("gpu_wait");
	g_faute_ctx.store(&m_graphics, std::memory_order_relaxed);   // [marques]
	APS5_FT_SCOPE(8, 9, tick);   // [frame-trace] attente GPU
	APS5_FT_PILE();              // [frame-trace] qui la demande
	Refresh();
	if (IsFree(tick)) {
		return;
	}

	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores    = &m_semaphore;
	wait_info.pValues        = &tick;

	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::GpuWaits,
	                                         Common::DebugCounters::Counter::GpuWaitNs);
	const uint64_t sem_wait_t0 = Aps5SemWaitBegin();   // [wait-prof] inerte a 0
#if defined(ARCHPC_ARCH)
	constexpr uint64_t StallNs = 10'000'000'000ull;
	// [serve-gpu-wait] 20/12 (Claude) : le fil de commande attend la carte jusqu'a 1 s pendant que les fils
	// du jeu attendent leurs lectures urgentes. Avec ARCHSTONE_SERVE_GPU_WAIT=1, attente par tranches de 2 ms
	// et service des commandes urgentes entre deux tranches (fil GPU seulement, sans imbrication).
	static const bool serve_gpu_wait = [] {
		const char* v = std::getenv("ARCHSTONE_SERVE_GPU_WAIT");
		return v != nullptr && v[0] == '1';
	}();
	thread_local int serving_gpu_wait = 0;
	vk::Result result;
	if (serve_gpu_wait && serving_gpu_wait == 0 && GuestGpu::IsGpuThread()) {
		++serving_gpu_wait;
		constexpr uint64_t SliceNs = 2'000'000ull;
		uint64_t slices = 0;
		result = m_graphics.device.waitSemaphores(&wait_info, SliceNs);
		while (result == vk::Result::eTimeout) {
			GuestGpu::RunUrgentCommandsWhileWaiting();
			if (IsFree(tick)) { result = vk::Result::eSuccess; break; }
			if (++slices % 5000 == 0) ReportStall(tick);
			result = m_graphics.device.waitSemaphores(&wait_info, SliceNs);
		}
		--serving_gpu_wait;
	} else {
		result = m_graphics.device.waitSemaphores(&wait_info, StallNs);
		while (result == vk::Result::eTimeout) {
			ReportStall(tick);
			result = m_graphics.device.waitSemaphores(&wait_info, StallNs);
		}
	}
#else
	const auto result = m_graphics.device.waitSemaphores(&wait_info, UINT64_MAX);
#endif
	Aps5SemWaitEnd(sem_wait_t0);   // [wait-prof] inerte a 0
	if (result != vk::Result::eSuccess) { Aps5FauteCarte(m_graphics.device, result); std::fprintf(stderr, "[faute-carte] tick attendu=%llu atteint=%llu\n", static_cast<unsigned long long>(tick), static_cast<unsigned long long>(KnownGpuTick())); Aps5AcbStall(KnownGpuTick()); }   // [faute-carte]
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
#if defined(ARCHPC_ARCH)
	if (m_watched) Publish(tick);   // le tick attendu est atteint : le publier sans attendre le fil
#endif
	Refresh();
}

}
