#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/renderDiagnostics.h"

#include <atomic>
#include <chrono>
#include <cstdio>

#include "phaseProf.h"   // [phase-prof] levier 35

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/profiler.h"
#include "graphics/host_gpu/graphicContext.h"
#if defined(ARCHPC_ARCH)
#include "graphics/guest_gpu/graphicsRun.h"
#endif

#include <algorithm>
#include <chrono>   // [rb-lazy] attente reveillee
#include <limits>
#include <optional>
#include <tuple>

#if defined(ARCHPC_ARCH)
#include <cstdlib>
#include <string_view>
#include <unordered_map>
#include "common/waitSite.h"   // [wait-site] levier 44, sites 8 (fence) et 9 (rb-lazy)
#include "aps5FrameTrace.h"   // [frame-trace]
#endif

extern "C" {
void Aps5FrameLatBegin();
void Aps5FrameLatSubmit(uint64_t tick);
void Aps5FrameLatQueue(uint64_t tick);
void Aps5FrameLatLabel(uint64_t tick);
bool Aps5FrameLatOn();
void Aps5FrameLatGpuNs(uint64_t tick, uint64_t ns);
void Aps5FrameLatWatch(void* master);
void Aps5FrameLatGpuObserved(uint64_t done_tick);
void Aps5FrameLatGpuImage(uint64_t tick, uint64_t ns_total);
void Aps5SubmitWhyNote(int mechanism);   // [submit-why]
void Aps5ReadbackNoteWait(uint64_t tick);   // [readback-trace]
void Aps5ReadbackFrame();
void Aps5SubmitWhyFrame();
void Aps5SubmitWhyStart();
bool     Aps5RbTOn();      // [rb-t]
uint64_t Aps5RbTNowNs();   // [rb-t]
}

namespace Libs::Graphics {

static thread_local CommandScheduler* g_deferred_callback_scheduler = nullptr;

CommandScheduler::CommandPool::CommandPool(GraphicContext& graphics, MasterSemaphore& master, uint32_t family)
    : m_graphics(graphics), m_master(master) {
	EXIT_IF(family == static_cast<uint32_t>(-1));
	vk::CommandPoolCreateInfo create {};
	create.queueFamilyIndex = family;
	create.flags            = vk::CommandPoolCreateFlagBits::eTransient |
	                          vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
	const auto result       = graphics.device.createCommandPool(&create, nullptr, &m_pool);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_pool == nullptr);
}

CommandScheduler::CommandPool::~CommandPool() {
	m_graphics.device.destroyCommandPool(m_pool, nullptr);
}

size_t CommandScheduler::CommandPool::Grow() {
	const auto first = m_ticks.size();
	m_ticks.resize(first + GrowStep);
	m_buffers.resize(first + GrowStep);

	vk::CommandBufferAllocateInfo allocate {};
	allocate.commandPool        = m_pool;
	allocate.level              = vk::CommandBufferLevel::ePrimary;
	allocate.commandBufferCount = static_cast<uint32_t>(GrowStep);
	EXIT_IF(m_graphics.device.allocateCommandBuffers(&allocate, m_buffers.data() + first) !=
	        vk::Result::eSuccess);
	return first;
}

vk::CommandBuffer CommandScheduler::CommandPool::Commit() {
	return m_buffers[Acquire(m_master.CurrentTick())];
}

std::pair<vk::CommandBuffer, size_t> CommandScheduler::CommandPool::CommitDeferred() {
	const auto index = Acquire(std::numeric_limits<uint64_t>::max());
	return {m_buffers[index], index};
}

void CommandScheduler::CommandPool::Retire(size_t index, uint64_t tick) {
	EXIT_IF(index >= m_ticks.size() || m_ticks[index] != std::numeric_limits<uint64_t>::max());
	m_ticks[index] = tick;
}

size_t CommandScheduler::CommandPool::Acquire(uint64_t busy_until) {
	auto       gpu_tick = m_master.KnownGpuTick();
	const auto search   = [this, &gpu_tick, busy_until](size_t begin,
	                                                  size_t end) -> std::optional<size_t> {
		for (size_t index = begin; index < end; ++index) {
			if (gpu_tick >= m_ticks[index]) {
				m_ticks[index] = busy_until;
				return index;
			}
		}
		return std::nullopt;
	};

	auto found = search(m_hint, m_ticks.size());
	if (!found) {
		m_master.Refresh();
		gpu_tick = m_master.KnownGpuTick();
		found    = search(m_hint, m_ticks.size());
	}
	if (!found) {
		found = search(0, m_hint);
	}
	if (!found) {
		found           = Grow();
		m_ticks[*found] = busy_until;
	}

	m_hint = (*found + 1) % m_ticks.size();
	return *found;
}

bool CommandScheduler::InDeferredOperation() noexcept {
	return g_deferred_callback_scheduler != nullptr;
}

CommandScheduler::CommandScheduler(RenderContext& context, GraphicContext& graphics,
                                   bool deferred_recording)
    : m_master(graphics), m_context(context), m_graphics(graphics),
      m_command_pool(graphics, m_master, graphics.queue_family), m_deferred(deferred_recording),
      m_stream(&m_chunk_queue), m_command(*this, deferred_recording ? &m_stream : nullptr),
      m_priority_thread([this](std::stop_token stop) { PriorityOperationsThread(stop); }) {
	if (m_deferred && graphics.acb_queue) {   // [acb-q]
		m_acb_pool = std::make_unique<CommandPool>(graphics, m_master, graphics.acb_family);
		vk::SemaphoreTypeCreateInfo type {};
		type.semaphoreType = vk::SemaphoreType::eTimeline;
		vk::SemaphoreCreateInfo create {};
		create.pNext = &type;
		EXIT_NOT_IMPLEMENTED(graphics.device.createSemaphore(&create, nullptr, &m_acb_semaphore) != vk::Result::eSuccess);
		std::fprintf(stderr, "[acb-q] actif, mode %d : calcul async du jeu sur la famille %u\n", AcbMode(), graphics.acb_family);
		std::fflush(stderr);
	}
	if (m_deferred) {
		m_host_copies = std::make_unique<HostCopyQueue>(
		    [] { Config::ConfigureGpuStageThread(Config::GpuStageThread::HostCopy); });
		m_recording_thread = std::jthread([this] { RecordingThread(); });
	}
	Aps5FrameLatWatch(&m_master);   // [frame-lat] veille sur LE semaphore de ce scheduler
}

CommandScheduler::~CommandScheduler() {
	Shutdown();
	if (m_acb_semaphore) {   // [acb-q]
		m_graphics.device.destroySemaphore(m_acb_semaphore, nullptr);
	}
}

void CommandScheduler::Shutdown() {
	{
		std::unique_lock lock(m_operation_mutex);
		if (m_operation_state == OperationState::Closed) {
			return;
		}
		if (g_deferred_callback_scheduler == this) {
			EXIT_IF(m_operation_state == OperationState::Open);
			return;
		}
		if (m_operation_state == OperationState::Draining) {
			m_operation_available.wait(
			    lock, [this] { return m_operation_state == OperationState::Closed; });
			return;
		}
		m_operation_state = OperationState::Draining;
	}
	if (!m_command.IsInvalid()) {
		Submit();
	}
	m_master.Wait(CurrentTick() - 1);
	if (m_recording_thread.joinable()) {
		m_chunk_queue.Stop();
		m_recording_thread.join();
	}
	PopPendingOperations();
	DrainPriorityOperations();
#if defined(ARCHPC_ARCH)
	DrainFlipCompletions();
	if (m_flip_thread.joinable()) {
		m_flip_thread.request_stop();
		m_flip_thread.join();
	}
#endif
	m_priority_thread.request_stop();
	m_operation_available.notify_all();
	if (m_priority_thread.joinable()) {
		m_priority_thread.join();
	}
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(!m_pending_operations.empty() || !m_priority_operations.empty() ||
		        m_priority_active_tick != 0);
		m_operation_state = OperationState::Closed;
	}
	m_operation_available.notify_all();
}

void CommandScheduler::Begin(const HW::Context& registers, const HW::UserConfig& user_config,
                             const HW::Shader& shaders) {
	if (!m_command.IsInvalid()) {
		m_command.Bind(registers, user_config, shaders);
		return;
	}
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(m_operation_state != OperationState::Open);
	}
	m_command.Bind(registers, user_config, shaders);
	BeginNext();
}

void CommandScheduler::Flush() {
	SubmitInfo submit;
	Flush(submit);
}

void CommandScheduler::Flush(SubmitInfo& submit) {
	Aps5SubmitWhyNote(11);   // [submit-why] flush explicite (raison = dernier paquet PM4 vu)
	Submit(submit);
	BeginNext();
}

void CommandScheduler::Finish() {
	CheckActive();
	if (!m_command.IsInvalid()) {
		Aps5SubmitWhyNote(12);   // [submit-why] Finish()
		Submit();
	}
	m_master.Wait(CurrentTick() - 1);
	BeginNext();
	PopPendingOperations();
}

namespace {
// [fence-split] ou part le temps d'une attente de fence : soumission vs attente GPU.
void FenceSplitNote(std::uint64_t sub_ns, std::uint64_t wait_ns) {
	static std::atomic<std::uint64_t> s_sub{0}, s_wait{0}, s_n{0};
	s_sub.fetch_add(sub_ns, std::memory_order_relaxed);
	s_wait.fetch_add(wait_ns, std::memory_order_relaxed);
	const auto n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((n % 500) == 0) {
		const auto sub = s_sub.exchange(0, std::memory_order_relaxed);
		const auto wai = s_wait.exchange(0, std::memory_order_relaxed);
		std::fprintf(stderr, "[fence-split] n=500 soumission=%.1f us attente=%.1f us\n",
		             static_cast<double>(sub) / 500.0 / 1000.0,
		             static_cast<double>(wai) / 500.0 / 1000.0);
		std::fflush(stderr);
	}
}
}  // namespace

void CommandScheduler::Wait(uint64_t tick) {
	APS5_PHASE_SCOPE(kFenceWait);   // [phase-prof] (h) soumission forcee + attente de fence
	const bool detailTiming = ArchDiagnostics::Detailed();
	const auto fs_t0 = ArchDiagnostics::Stamp(detailTiming);
	EXIT_IF(tick > CurrentTick());
	if (tick == CurrentTick()) {
		CheckActive();
		Aps5SubmitWhyNote(10);   // [submit-why] Wait() force la soumission du tick courant
		Aps5ReadbackNoteWait(tick);   // [readback-trace] dernier tick attendu par l invite
		const auto submitted_tick = Submit();
		EXIT_IF(submitted_tick != tick);
		const auto fs_t1 = ArchDiagnostics::Stamp(detailTiming);
		{
			Common::WaitSiteScope wait_site(8);   // [wait-site] levier 44 : attente de fence du fil de commande
			m_master.Wait(tick);
		}
		const auto fs_t2 = ArchDiagnostics::Stamp(detailTiming);
		if (detailTiming) FenceSplitNote(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(fs_t1 - fs_t0).count()),
		               static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(fs_t2 - fs_t1).count()));
		BeginNext();
	} else {
		m_master.Wait(tick);
		const auto fs_t2 = ArchDiagnostics::Stamp(detailTiming);
		if (detailTiming) FenceSplitNote(0, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(fs_t2 - fs_t0).count()));
	}
}

void CommandScheduler::PopPendingOperations() {
	bool refreshed = false;
	if (const auto front = m_pending_front_tick.load(std::memory_order_acquire);
	    front == UINT64_MAX) {
		return;
	} else if (!m_master.IsFree(front)) {
		constexpr uint32_t RefreshInterval = 8;
		if (const auto skips = m_pending_skips.load(std::memory_order_relaxed) + 1;
		    skips < RefreshInterval) {
			m_pending_skips.store(skips, std::memory_order_relaxed);
			return;
		}
		m_pending_skips.store(0, std::memory_order_relaxed);
		m_master.Refresh();
		refreshed = true;
		if (!m_master.IsFree(front)) {
			return;
		}
	}
	for (;;) {
		PendingOperation operation;
		{
			std::lock_guard lock(m_operation_mutex);
			if (m_pending_operations.empty()) {
				return;
			}
			if (!m_master.IsFree(m_pending_operations.front().tick)) {
				if (refreshed) {
					return;
				}
				m_master.Refresh();
				refreshed = true;
				if (!m_master.IsFree(m_pending_operations.front().tick)) {
					return;
				}
			}
			operation = std::move(m_pending_operations.front());
			m_pending_operations.pop();
			m_pending_front_tick.store(m_pending_operations.empty()
			                               ? UINT64_MAX
			                               : m_pending_operations.front().tick,
			                           std::memory_order_release);
		}
		WaitPriorityOperations(operation.tick);
		RunOperation(std::move(operation.callback));
	}
}

void CommandScheduler::DeferOperation(Common::UniqueFunction<void>&& operation, uint64_t address,
                                      uint64_t size) {
	QueueOperation(TrackGuestOperation(std::move(operation), address, size));
}

void CommandScheduler::DeferPriorityOperation(Common::UniqueFunction<void>&& operation,
                                              uint64_t address, uint64_t size) {
	QueuePriorityOperation(TrackGuestOperation(std::move(operation), address, size));
}

void CommandScheduler::DeferPriorityOperation(Common::UniqueFunction<void>&&                     operation,
                                              const std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
	QueuePriorityOperation(TrackGuestOperation(std::move(operation), ranges));
}

#if defined(ARCHPC_ARCH)
void CommandScheduler::DeferPriorityOperationAfter(uint64_t tick, Common::UniqueFunction<void>&& operation,
                                                   uint64_t address, uint64_t size) {
	CheckActive();
	EXIT_IF(tick == 0 || tick > CurrentTick());
	auto tracked = TrackGuestOperation(std::move(operation), address, size);
	{
		std::unique_lock lock(m_operation_mutex);
		if (m_operation_state == OperationState::Open) {
			if (!m_priority_operations.empty()) {
				tick = std::max(tick, m_priority_operations.back().tick);
			}
			tick = std::max(tick, m_priority_active_tick);
			m_priority_operations.push({std::move(tracked), tick});
			lock.unlock();
			m_operation_available.notify_one();
			return;
		}
	}
	QueuePriorityOperation(std::move(tracked));
}
#endif

void CommandScheduler::DeferHostOperation(Common::UniqueFunction<void>&& operation,
                                          bool                           priority) {
	if (priority) {
		QueuePriorityOperation(std::move(operation));
	} else {
		QueueOperation(std::move(operation));
	}
}

#if defined(ARCHPC_ARCH)
static bool EarlyFlipEnabled() {
	static const bool enabled = [] {
		const char*            value = std::getenv("ARCH_EARLY_FLIP");
		const std::string_view text {value == nullptr ? "" : value};
		if (!text.empty() && text != "0" && text != "1") {
			EXIT("invalid ARCH_EARLY_FLIP: %s (0 or 1)\n", value);
		}
		return text != "0";
	}();
	return enabled;
}

void CommandScheduler::DeferFlipCompletion(Common::UniqueFunction<void>&& complete) {
	CheckActive();
	EXIT_IF(!complete);
	const uint64_t previous = std::exchange(m_last_flip_tick, CurrentTick());
	{   // [flip-tot]
		const auto rang = m_flip_exec.load(std::memory_order_relaxed) + 1;
		m_flip_exec_ticks[rang % m_flip_exec_ticks.size()].store(CurrentTick(), std::memory_order_relaxed);
		m_flip_exec.store(rang, std::memory_order_release);
		m_flip_exec.notify_all();
	}
	APS5_FT_E(23, m_last_flip_tick);   // [frame-trace] flip atteint par le fil d'execution
	if (!EarlyFlipEnabled()) {
		QueuePriorityOperation(std::move(complete));
		return;
	}
	std::call_once(m_flip_thread_once, [this] {
		m_flip_thread =
		    std::jthread([this](std::stop_token stop) { FlipCompletionThread(stop); });
	});
	std::lock_guard lock(m_flip_mutex);
	m_flip_completions.push_back({std::move(complete), m_last_flip_tick, previous});
	m_flips_pending.store(true, std::memory_order_release);
}

void CommandScheduler::FlipAttendrePrecedent(uint64_t numero, int mode) {
	if (numero < 2) { return; }
	for (auto fait = m_flip_exec.load(std::memory_order_acquire); fait < numero - 1; fait = m_flip_exec.load(std::memory_order_acquire)) {
		m_flip_exec.wait(fait, std::memory_order_acquire);
	}
	const uint64_t carte = mode >= 2 ? numero - 2 : numero - 1;
	if (carte == 0) { return; }
	const auto tick = m_flip_exec_ticks[carte % m_flip_exec_ticks.size()].load(std::memory_order_relaxed);
	// le tick du flip est soumis juste apres (Flush) : attendre la soumission, puis la fin sur la carte
	while (!WaitSubmittedFor(tick, 100'000)) {
	}
	m_master.Wait(tick);
}

void CommandScheduler::FlipCompletionThread(std::stop_token stop) {
	for (;;) {
		FlipCompletion flip;
		{
			std::unique_lock lock(m_flip_mutex);
			if (!m_flip_changed.wait(lock, stop, [this] {
				    return !m_flip_completions.empty() &&
				           SubmittedTick() >= m_flip_completions.front().submitted_tick;
			    })) {
				return;
			}
			flip = std::move(m_flip_completions.front());
			m_flip_completions.pop_front();
			m_flips_pending.store(!m_flip_completions.empty(), std::memory_order_release);
			m_flip_running = true;
		}
		if (flip.previous_tick != 0) {
			m_master.Wait(flip.previous_tick);
			WaitPriorityOperations(flip.previous_tick);
			PaceBefore(flip.previous_tick);   // [gpu-pace] inerte sans crochet
		}
		Aps5FrameLatGpuObserved(flip.previous_tick);   // [frame-lat] t4 : le GPU vient d etre vu termine
		if (Aps5FrameLatOn() && m_stamp_pool != nullptr) {
			// temps GPU de CETTE soumission + somme sur toutes les soumissions depuis le label precedent
			const uint32_t idx = m_stamp_id[flip.submitted_tick % kStampSlots].load(
			    std::memory_order_relaxed);
			const double period =
			    static_cast<double>(m_graphics.physical_device_properties.limits.timestampPeriod);
			uint64_t data[2] = {0, 0};
			const auto res   = m_graphics.device.getQueryPoolResults(
			    m_stamp_pool, idx * 2, 2, sizeof(data), data, sizeof(uint64_t),
			    vk::QueryResultFlagBits::e64);
			if (res == vk::Result::eSuccess && data[1] >= data[0]) {
				Aps5FrameLatGpuNs(flip.submitted_tick,
				                  static_cast<uint64_t>(static_cast<double>(data[1] - data[0]) * period));
			}
			// somme du temps GPU de toutes les soumissions depuis le label precedent
			const uint32_t now_count = m_stamp_counter.load(std::memory_order_relaxed);
			uint32_t       span      = now_count - m_stamp_last_label;
			if (span > kStampSlots) { span = kStampSlots; }
			uint64_t total_ns = 0;
			for (uint32_t j = 0; j < span; j++) {
				const uint32_t slot = (now_count - 1 - j) % kStampSlots;
				uint64_t       pair[2] = {0, 0};
				if (m_graphics.device.getQueryPoolResults(m_stamp_pool, slot * 2, 2, sizeof(pair), pair,
				                                          sizeof(uint64_t),
				                                          vk::QueryResultFlagBits::e64) ==
				        vk::Result::eSuccess &&
				    pair[1] >= pair[0]) {
					total_ns += static_cast<uint64_t>(static_cast<double>(pair[1] - pair[0]) * period);
				}
			}
			m_stamp_last_label = now_count;
			Aps5FrameLatGpuImage(flip.submitted_tick, total_ns);
		}
		Aps5SubmitWhyFrame();   // [submit-why] histogramme de l image
		Aps5ReadbackFrame();    // [readback-trace] compteurs de readbacks
		Aps5FrameLatLabel(flip.submitted_tick);   // [frame-lat] label/EOP ecrit en memoire invitee
		RunOperation(std::move(flip.complete));
		APS5_FT_E(22, flip.submitted_tick);   // [frame-trace] fin de flip signalee au jeu
		{
			std::lock_guard lock(m_flip_mutex);
			m_flip_running = false;
		}
		m_flip_changed.notify_all();
	}
}

void CommandScheduler::DrainFlipCompletions() {
	std::unique_lock lock(m_flip_mutex);
	m_flip_changed.wait(lock, [this] { return m_flip_completions.empty() && !m_flip_running; });
}
#endif

Common::UniqueFunction<void>
CommandScheduler::TrackGuestOperation(Common::UniqueFunction<void>&& operation, uint64_t address,
                                      uint64_t size) {
	EXIT_IF(!operation);
	uint64_t id = 0;
	{
		std::lock_guard lock(m_guest_writes_mutex);
		id = ++m_next_guest_write;
		m_guest_writes.push_back(
		    {id, address, size > UINT64_MAX - address ? UINT64_MAX : address + size});
	}
	return [this, id, operation = std::move(operation)]() mutable {
		operation();
		std::lock_guard lock(m_guest_writes_mutex);
		const auto it = std::find_if(m_guest_writes.begin(), m_guest_writes.end(),
		                             [id](const GuestWrite& write) { return write.id == id; });
		EXIT_IF(it == m_guest_writes.end());
		m_guest_writes.erase(it);
	};
}

Common::UniqueFunction<void>
CommandScheduler::TrackGuestOperation(Common::UniqueFunction<void>&&                     operation,
                                      const std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
	EXIT_IF(!operation);
	uint64_t id = 0;
	{
		std::lock_guard lock(m_guest_writes_mutex);
		id = ++m_next_guest_write;
		for (const auto& [address, size]: ranges) {
			m_guest_writes.push_back(
			    {id, address, size > UINT64_MAX - address ? UINT64_MAX : address + size});
		}
	}
	return [this, id, operation = std::move(operation)]() mutable {
		operation();
		std::lock_guard lock(m_guest_writes_mutex);
		std::erase_if(m_guest_writes, [id](const GuestWrite& write) { return write.id == id; });
	};
}

#if defined(ARCHPC_ARCH)
uint64_t CommandScheduler::NewestPendingGuestOperation(uint64_t address, uint64_t size,
                                                        uint64_t after) {
	const auto      end = size > UINT64_MAX - address ? UINT64_MAX : address + size;
	std::lock_guard lock(m_guest_writes_mutex);
	for (auto it = m_guest_writes.rbegin(); it != m_guest_writes.rend() && it->id > after; ++it) {
		if (it->begin < end && address < it->end) {
			return it->id;
		}
	}
	return 0;
}
#endif

bool CommandScheduler::HasPendingGuestOperations(uint64_t address, uint64_t size) {
	const auto      end = size > UINT64_MAX - address ? UINT64_MAX : address + size;
	std::lock_guard lock(m_guest_writes_mutex);
	return std::any_of(m_guest_writes.begin(), m_guest_writes.end(), [&](const GuestWrite& write) {
		return write.begin < end && address < write.end;
	});
}

void CommandScheduler::QueueOperation(Common::UniqueFunction<void>&& operation) {
	CheckActive();
	EXIT_IF(!operation);
	std::unique_lock lock(m_operation_mutex);
	if (m_operation_state == OperationState::Open) {
		m_pending_operations.push({std::move(operation), CurrentTick()});
		if (m_pending_operations.size() == 1) {
			m_pending_front_tick.store(m_pending_operations.front().tick,
			                           std::memory_order_release);
		}
		return;
	}
	if (g_deferred_callback_scheduler == this) {
		lock.unlock();
		operation();
		return;
	}
	m_operation_available.wait(lock,
	                           [this] { return m_operation_state == OperationState::Closed; });
	lock.unlock();
	operation();
}

void CommandScheduler::QueuePriorityOperation(Common::UniqueFunction<void>&& operation) {
	CheckActive();
	EXIT_IF(!operation);
	std::unique_lock lock(m_operation_mutex);
	if (m_operation_state == OperationState::Open) {
		m_priority_operations.push({std::move(operation), CurrentTick()});
		lock.unlock();
		m_operation_available.notify_one();
		return;
	}
	if (g_deferred_callback_scheduler == this) {
		lock.unlock();
		operation();
		return;
	}
	m_operation_available.wait(lock,
	                           [this] { return m_operation_state == OperationState::Closed; });
	lock.unlock();
	operation();
}

bool CommandScheduler::HasPendingPriorityOperations() {
	std::lock_guard lock(m_operation_mutex);
	return !m_priority_operations.empty() || m_priority_active_tick != 0;
}

void CommandScheduler::PriorityOperationsThread(std::stop_token stop) {
	while (!stop.stop_requested()) {
		PendingOperation operation;
		{
			std::unique_lock lock(m_operation_mutex);
			m_operation_available.wait(lock, [this, &stop] {
				return stop.stop_requested() || !m_priority_operations.empty();
			});
			if (stop.stop_requested()) {
				return;
			}
			operation = std::move(m_priority_operations.front());
			m_priority_operations.pop();
			m_priority_active_tick = operation.tick;
		}
		m_master.Wait(operation.tick);
		PaceBefore(operation.tick);   // [gpu-pace] inerte sans crochet
		if (!stop.stop_requested()) {
			RunOperation(std::move(operation.callback));
		}
		{
			std::lock_guard lock(m_operation_mutex);
			m_priority_active_tick = 0;
		}
		m_operation_available.notify_all();
	}
}

void CommandScheduler::DrainPriorityOperations() {
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(
	    lock, [this] { return m_priority_operations.empty() && m_priority_active_tick == 0; });
}


void CommandScheduler::WaitPriorityOperations(uint64_t tick) {
	const ArchDiagnostics::LongWait publishTime("priority");
	EXIT_IF(g_deferred_callback_scheduler == this);
#if defined(ARCHPC_ARCH)
	if (tick >= CurrentTick() && Active() && !m_command.IsInvalid() && GuestGpu::IsGpuThread() &&
	    HasPendingPriorityOperations()) {
		m_command.EndRendering();
		Flush();
	}
#endif
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(lock, [this, tick] {
		const bool active_before_or_at =
		    m_priority_active_tick != 0 && m_priority_active_tick <= tick;
		const bool queued_before_or_at =
		    !m_priority_operations.empty() && m_priority_operations.front().tick <= tick;
		return !active_before_or_at && !queued_before_or_at;
	});
}

void CommandScheduler::RunOperation(Common::UniqueFunction<void>&& operation) {
	auto* previous                = g_deferred_callback_scheduler;
	g_deferred_callback_scheduler = this;
	operation();
	g_deferred_callback_scheduler = previous;
}

bool CommandScheduler::IsFree(uint64_t tick) {
	if (m_master.IsFree(tick)) {
		return true;
	}
	m_master.Refresh();
	return m_master.IsFree(tick);
}

bool CommandScheduler::NeedsReadbackSubmit() const noexcept {
	if (!m_readback_demand.Waiting()) return false;
	static const bool targeted = [] {
		const char* v = std::getenv("ARCHSTONE_TARGET_BATCH");
		return v && v[0] == '1' && !v[1];
	}();
	return !targeted || m_readback_demand.NeedsBatch(CurrentTick());
}

bool CommandScheduler::WaitSubmittedFor(uint64_t tick, uint64_t timeout_us) {
	// Same acquire predicate as the guarded wait. Keep its recheck under
	// the mutex for submissions racing with the slow path.
	if (SubmittedTick() >= tick) return true;
	const ArchDiagnostics::LongWait submitTime("submission");
	APS5_PHASE_SCOPE(kFenceWait);   // [phase-prof] (h) attente de soumission bornee (rb-lazy)
	std::unique_lock lock(m_submitted_mutex);
	// attente AVEC delai : rend false a l expiration pour que le secours s applique
	Common::WaitSiteScope wait_site(9);   // [wait-site] levier 44 : attente bornee rb-lazy
	return m_submitted_cv.wait_for(lock, std::chrono::microseconds(timeout_us), [&] {
		return m_submitted_tick.load(std::memory_order_acquire) >= tick;
	});
}

void CommandScheduler::CheckActive() const {
	EXIT_IF(!Active());
}

CommandBuffer& CommandScheduler::Current() {
	EXIT_IF(m_command.IsInvalid());
	return m_command;
}

CommandBuffer& CommandScheduler::BeginCommand() {
	EXIT_IF(!m_command.IsInvalid());
	if (m_deferred) {
		m_command.m_open = true;
		m_acb_open       = false;   // [acb-q] un tick commence toujours cote graphique
		m_acb_need       = 0;
		m_acb_commands   = m_stream.CommandCount();
	} else {
		m_command.m_buffer = m_command_pool.Commit();
	}
	m_command.Begin();
	m_dynamic_state.Invalidate();
	Aps5FrameLatBegin();   // [frame-lat] debut d execution du DCB, inerte a 0
	return m_command;
}

uint64_t CommandScheduler::Submit(SubmitInfo submit) {
	EXIT_IF(m_command.IsInvalid());
	if (m_submit_hook != nullptr) {
		m_submit_hook(m_submit_hook_data, m_command);
	}

	m_command.End();
	const auto     tick = m_master.NextTick();
	Aps5FrameLatSubmit(tick);   // [frame-lat] fin d execution du DCB
	if (m_deferred) {
		auto* recorded = m_stream.RecordSpecial<RecordedSubmit>(CommandStream::RecordKind::Submit);
		recorded->info = submit;
		recorded->tick = tick;
		recorded->acb      = m_acb_open;   // [acb-q]
		recorded->acb_need = m_acb_need;
		if (m_acb_semaphore) { AcbReport(); }
		recorded->host_copies = m_host_copies != nullptr ? m_host_copies->Flush() : 0;
		m_stream.Publish();
		m_command.m_open = false;
		return tick;
	}

	QueueSubmit(m_command.m_buffer, submit, tick);
	m_command.m_buffer = nullptr;
	return tick;
}

void CommandScheduler::QueueSubmit(vk::CommandBuffer buffer, SubmitInfo& submit, uint64_t tick) {
	auto& graphics = m_graphics;
	EXIT_IF(graphics.queue == nullptr);
	submit.AddSignal(m_master.Handle(), tick);

	vk::TimelineSemaphoreSubmitInfo timeline_info {};
	timeline_info.waitSemaphoreValueCount   = submit.num_wait_semaphores;
	timeline_info.pWaitSemaphoreValues      = submit.wait_ticks.data();
	timeline_info.signalSemaphoreValueCount = submit.num_signal_semaphores;
	timeline_info.pSignalSemaphoreValues    = submit.signal_ticks.data();

	vk::SubmitInfo submit_info {};
	submit_info.pNext                = &timeline_info;
	submit_info.waitSemaphoreCount   = submit.num_wait_semaphores;
	submit_info.pWaitSemaphores      = submit.wait_semaphores.data();
	submit_info.pWaitDstStageMask    = submit.wait_stages.data();
	submit_info.commandBufferCount   = buffer != nullptr ? 1 : 0;
	submit_info.pCommandBuffers      = buffer != nullptr ? &buffer : nullptr;
	submit_info.signalSemaphoreCount = submit.num_signal_semaphores;
	submit_info.pSignalSemaphores    = submit.signal_semaphores.data();

	vk::Result result;
	{
		Common::LockGuard lock(graphics.queue_mutex);
		result = graphics.queue.submit(1, &submit_info, nullptr);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::QueueSubmits);

	if (result != vk::Result::eSuccess) {
		EXIT("vkQueueSubmit failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), tick);
	}
	Aps5FrameLatQueue(tick);   // [frame-lat] vkQueueSubmit rendu la main
	APS5_FT_E(7, tick);   // [frame-trace] vkQueueSubmit
	if (Aps5RbTOn()) {   // [rb-t] instant de soumission du tick
		const uint32_t at = static_cast<uint32_t>(tick % kStampSlots);
		m_rbt_sub_ns[at].store(Aps5RbTNowNs(), std::memory_order_relaxed);
		m_rbt_sub_tick[at].store(tick, std::memory_order_release);
	}
	m_submitted_tick.store(tick, std::memory_order_release);
	{
		std::lock_guard lock(m_submitted_mutex);   // [rb-lazy] la notification ne peut pas etre perdue
	}
	m_submitted_cv.notify_all();
#if defined(ARCHPC_ARCH)
	if (m_flips_pending.load(std::memory_order_acquire)) {
		{
			std::lock_guard lock(m_flip_mutex);
		}
		m_flip_changed.notify_all();
	}
#endif
}

// ============================================================================================================
// [rb-t] levier APS5_RB_T=1 (Claude 15/12, piste D2 de la deep research) : par tick, instant de vkQueueSubmit et
// debut/fin GPU (requetes timestamp), recales sur l'horloge QPC par vkGetCalibratedTimestamps (recalage toutes les
// 250 ms). 0/absent = inerte : pas d'extension, pas de requete, aucune ecriture.
// ============================================================================================================
extern "C" bool     Aps5RbTOn();
extern "C" uint64_t Aps5RbTNowNs();
extern "C" uint64_t Aps5RbTQpcToNs(uint64_t qpc);

namespace {
std::atomic<int64_t>  g_rbt_offset_ns {0};   // ns hote = ns GPU + decalage
std::atomic<uint64_t> g_rbt_calib_at {0};
std::atomic<int>      g_rbt_calib_state {0};   // 0 = pas encore, 1 = ok, -1 = indisponible

void Aps5RbTCalibrate(vk::Device device, double period) {
	if (g_rbt_calib_state.load(std::memory_order_relaxed) == -1) return;
	const uint64_t now  = Aps5RbTNowNs();
	uint64_t       last = g_rbt_calib_at.load(std::memory_order_relaxed);
	if (last != 0 && now - last < 250'000'000ull) return;
	if (!g_rbt_calib_at.compare_exchange_strong(last, now)) return;
	static const PFN_vkGetCalibratedTimestampsEXT fn = [device] {
		const auto dev = static_cast<VkDevice>(device);
		auto f = reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(
		    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR"));
		if (f == nullptr) {
			f = reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(
			    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsEXT"));
		}
		return f;
	}();
	if (fn == nullptr) {
		g_rbt_calib_state.store(-1);
		std::fprintf(stderr, "[rb-t] vkGetCalibratedTimestamps indisponible : decoupe GPU impossible\n");
		return;
	}
	VkCalibratedTimestampInfoEXT infos[2] = {};
	infos[0].sType      = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
	infos[0].timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
	infos[1].sType      = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
	infos[1].timeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT;
	uint64_t ts[2]      = {0, 0};
	uint64_t deviation  = 0;
	if (fn(static_cast<VkDevice>(device), 2, infos, ts, &deviation) != VK_SUCCESS) return;
	const int64_t gpu_ns  = static_cast<int64_t>(static_cast<double>(ts[0]) * period);
	const int64_t host_ns = static_cast<int64_t>(Aps5RbTQpcToNs(ts[1]));
	g_rbt_offset_ns.store(host_ns - gpu_ns, std::memory_order_relaxed);
	if (g_rbt_calib_state.exchange(1) == 0) {
		std::fprintf(stderr, "[rb-t] calibrage GPU/QPC ok (ecart annonce %llu ns, periode %.3f ns)\n",
		             static_cast<unsigned long long>(deviation), period);
	}
}
}   // namespace

int CommandScheduler::Aps5RbTTickSpan(uint64_t tick, uint64_t* sub_ns, uint64_t* begin_ns, uint64_t* end_ns) {
	const uint32_t at = static_cast<uint32_t>(tick % kStampSlots);
	if (m_rbt_sub_tick[at].load(std::memory_order_acquire) != tick) return 0;
	*sub_ns = m_rbt_sub_ns[at].load(std::memory_order_relaxed);
	if (m_stamp_pool == nullptr || m_rbt_id_tick[at].load(std::memory_order_acquire) != tick) return 1;
	const double period = static_cast<double>(m_graphics.physical_device_properties.limits.timestampPeriod);
	Aps5RbTCalibrate(m_graphics.device, period);
	if (g_rbt_calib_state.load(std::memory_order_relaxed) != 1) return 1;
	const uint32_t idx     = m_stamp_id[at].load(std::memory_order_relaxed);
	uint64_t       data[2] = {0, 0};
	if (m_graphics.device.getQueryPoolResults(m_stamp_pool, idx * 2, 2, sizeof(data), data, sizeof(uint64_t),
	                                          vk::QueryResultFlagBits::e64) != vk::Result::eSuccess ||
	    data[1] < data[0]) {
		return 1;
	}
	const int64_t off = g_rbt_offset_ns.load(std::memory_order_relaxed);
	*begin_ns = static_cast<uint64_t>(static_cast<int64_t>(static_cast<double>(data[0]) * period) + off);
	*end_ns   = static_cast<uint64_t>(static_cast<int64_t>(static_cast<double>(data[1]) * period) + off);
	return 2;
}

vk::Device CommandScheduler::Aps5Device() const { return m_graphics.device; }   // [op-prof]
double     CommandScheduler::Aps5TimestampPeriod() const {
	return static_cast<double>(m_graphics.physical_device_properties.limits.timestampPeriod);
}

void CommandScheduler::EnsureStampPool() {
	if (m_stamp_pool != nullptr || m_stamp_failed) {
		return;
	}
	const auto& limits = m_graphics.physical_device_properties.limits;
	if (limits.timestampComputeAndGraphics == 0) {
		return;
	}
	vk::QueryPoolCreateInfo info {};
	info.queryType  = vk::QueryType::eTimestamp;
	info.queryCount = kStampSlots * 2;
	vk::QueryPool pool = nullptr;
	if (m_graphics.device.createQueryPool(&info, nullptr, &pool) != vk::Result::eSuccess) {
		m_stamp_failed = true;   // une seule tentative : pas de boucle de creation par soumission
		return;
	}
	m_stamp_pool = pool;
	m_graphics.device.resetQueryPool(m_stamp_pool, 0, kStampSlots * 2);
}

void CommandScheduler::WriteStamp(vk::CommandBuffer buffer, uint32_t query) {
	if (m_stamp_pool == nullptr || buffer == nullptr) {
		return;
	}
	buffer.writeTimestamp(vk::PipelineStageFlagBits::eAllCommands, m_stamp_pool, query);
}

void CommandScheduler::RecordingThread() {
	ARCH_PROFILER_THREAD("Thread_GpuRecord");
	Config::ConfigureGpuStageThread(Config::GpuStageThread::Recording);
	vk::CommandBuffer buffer       = nullptr;
	size_t            buffer_index = 0;
	const auto        acquire      = [this, &buffer, &buffer_index] {
		if (buffer == nullptr) {
			std::tie(buffer, buffer_index) = g_aps5_acb_replay ? m_acb_pool->CommitDeferred() : m_command_pool.CommitDeferred();   // [acb-q]
			vk::CommandBufferBeginInfo begin_info {};
			begin_info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
			EXIT_NOT_IMPLEMENTED(buffer.begin(&begin_info) != vk::Result::eSuccess);
			if (Aps5FrameLatOn() || Aps5RbTOn()) {   // [rb-t] memes requetes que frame-lat
				EnsureStampPool();
				m_stamp_pending =
				    m_stamp_counter.fetch_add(1, std::memory_order_relaxed) % kStampSlots;
				if (Aps5RbTOn() && m_stamp_pool != nullptr) {   // [rb-t] case remise a zero avant reemploi
					buffer.resetQueryPool(m_stamp_pool, m_stamp_pending * 2, 2);
				}
				WriteStamp(buffer, m_stamp_pending * 2);
			}
		}
		return buffer;
	};
	for (;;) {
		auto chunk = m_chunk_queue.Pop();
		if (chunk == nullptr) {
			break;
		}
		CommandStream::Replay(*chunk, acquire, [&](const CommandStream::Entry& entry) {
			if (entry.kind == CommandStream::RecordKind::AcbClass) {   // [acb-q]
				EXIT_IF(buffer != nullptr);
				g_aps5_acb_replay = static_cast<const AcbClassRecord*>(entry.Payload())->acb;
				return;
			}
			EXIT_IF(entry.kind != CommandStream::RecordKind::Submit);
			SubmitRecorded(buffer, buffer_index,
			               *static_cast<const RecordedSubmit*>(entry.Payload()));
		});
		m_chunk_queue.Recycle(std::move(chunk));
	}
	EXIT_IF(buffer != nullptr);
}

void CommandScheduler::SubmitRecorded(vk::CommandBuffer& buffer, size_t buffer_index,
                                      const RecordedSubmit& recorded) {
	if (buffer != nullptr) {
		if ((Aps5FrameLatOn() || Aps5RbTOn()) && m_stamp_pool != nullptr) {
			WriteStamp(buffer, m_stamp_pending * 2 + 1);
			m_stamp_id[recorded.tick % kStampSlots].store(m_stamp_pending,
			                                              std::memory_order_relaxed);
			if (Aps5RbTOn()) {   // [rb-t]
				m_rbt_id_tick[recorded.tick % kStampSlots].store(recorded.tick, std::memory_order_release);
			}
		}
		EXIT_NOT_IMPLEMENTED(buffer.end() != vk::Result::eSuccess);
	}
	if (m_host_copies != nullptr) {
		m_host_copies->WaitFor(recorded.host_copies);
	}
	if (recorded.acb && buffer != nullptr) {   // [acb-q] 2e file, puis jonction sur la file graphique
		AcbQueueSubmit(buffer, recorded);
		m_acb_pool->Retire(buffer_index, recorded.tick);
		buffer            = nullptr;
		g_aps5_acb_replay = false;
		return;
	}
	if (recorded.acb) {   // tick async vide : le semaphore async doit quand meme avancer
		AcbQueueSubmit(nullptr, recorded);
		g_aps5_acb_replay = false;
		return;
	}
	auto submit = recorded.info;
	QueueSubmit(buffer, submit, recorded.tick);
	if (buffer != nullptr) {
		m_command_pool.Retire(buffer_index, recorded.tick);
		buffer = nullptr;
	}
}

// ============================================================================================================
// [acb-q] levier APS5_ACB_QUEUE (Claude 15/12, piste D12). Voir liaison\outils-claude\patch-acb-queue.py.
// ============================================================================================================
int CommandScheduler::AcbMode() noexcept {
	static const int mode = [] {
		const char* v = std::getenv("APS5_ACB_QUEUE");
		return v != nullptr ? std::atoi(v) : 0;
	}();
	return mode;
}

namespace AcbQ {   // fil d'execution seulement
std::atomic<CommandScheduler*> g_sched {nullptr};
uint64_t g_ticks = 0, g_force = 0, g_bascules = 0, g_libres = 0, g_finis = 0, g_attend = 0, g_distance = 0, g_next = 0;
uint64_t g_why[static_cast<size_t>(CommandScheduler::AcbWhy::Count)] {};
struct Cle { uint8_t vus = 0, deps = 0; uint16_t attente = 0; };   // par shader + file du jeu
std::unordered_map<uint64_t, Cle> g_cles;
Cle*     g_cle    = nullptr;   // calcul en cours (nullptr : deja compte)
uint64_t g_gardes = 0, g_envoyes = 0;
void Dependance() {
	if (g_cle != nullptr) { g_cle->deps++; g_cle = nullptr; }
}
}

bool CommandScheduler::AcbPick(uint64_t key) {
	static const bool on = [] {
		const char* v = std::getenv("APS5_ACB_PICK");
		return v != nullptr && std::atoi(v) != 0;
	}();
	if (!on) { return true; }
	auto& cle = AcbQ::g_cles[key];
	if (cle.attente != 0) {   // juge dependant : file graphique, re-essai apres 240 passages
		cle.attente--;
		AcbQ::g_cle = nullptr;
		AcbQ::g_gardes++;
		return false;
	}
	if (cle.vus >= 8) {
		const bool dependant = cle.deps * 2 >= cle.vus;
		cle                  = {};
		if (dependant) {
			cle.attente = 240;
			AcbQ::g_cle = nullptr;
			AcbQ::g_gardes++;
			return false;
		}
	}
	cle.vus++;
	AcbQ::g_cle = &cle;
	AcbQ::g_envoyes++;
	return true;
}

void CommandScheduler::AcbSelect(bool acb) {
	if (!m_acb_semaphore || acb == m_acb_open || m_command.IsInvalid()) {
		return;
	}
	m_command.EndRendering();
	if (m_stream.CommandCount() != m_acb_commands) {
		Flush();   // le tick suivant repart cote graphique (BeginCommand)
		AcbQ::g_bascules++;
	}
	if (acb == m_acb_open) {
		return;
	}
	m_acb_open = acb;
	m_acb_need = 0;
	m_acb_why  = 0;
	m_acb_ticks[CurrentTick() % kAcbRing].store(acb ? CurrentTick() : 0, std::memory_order_release);
	m_stream.RecordSpecial<AcbClassRecord>(CommandStream::RecordKind::AcbClass)->acb = acb;
}

}   // namespace Libs::Graphics
// [acb-q] appele quand la carte n'avance plus depuis 10 s : etat des deux files
extern "C" void Aps5AcbStall(uint64_t reached) {
	auto* s = Libs::Graphics::AcbQ::g_sched.load(std::memory_order_relaxed);
	if (s == nullptr || !s->AcbSemaphore()) return;
	uint64_t async = 0;
	(void)s->Graphics().device.getSemaphoreCounterValue(s->AcbSemaphore(), &async);
	std::fprintf(stderr, "[acb-q] BLOCAGE : graphique=%llu async=%llu soumis=%llu courant=%llu ; ticks suivants :",
	             (unsigned long long)reached, (unsigned long long)async, (unsigned long long)s->SubmittedTick(),
	             (unsigned long long)s->CurrentTick());
	for (uint64_t t = reached + 1; t < reached + 13; t++) std::fprintf(stderr, " %c", s->AcbIsTick(t) ? 'A' : 'g');
	std::fprintf(stderr, "\n");
	std::fflush(stderr);
}
namespace Libs::Graphics {

void CommandScheduler::AcbForceGraphicsSlow() {
	AcbQ::g_force++;
	AcbQ::Dependance();
	AcbSelect(false);
}

void CommandScheduler::AcbNeed(uint64_t tick, AcbWhy why) noexcept {
	if (!m_acb_open || tick <= m_acb_need || tick >= CurrentTick() || AcbIsTick(tick) || m_master.IsFree(tick)) {
		return;
	}
	m_acb_need = tick;
	m_acb_why  = static_cast<int>(why);
	AcbQ::Dependance();
}

void CommandScheduler::AcbReport() {
	AcbQ::g_sched.store(this, std::memory_order_relaxed);
	if (m_acb_open) {
		AcbQ::g_ticks++;
		if (m_acb_need == 0) {
			AcbQ::g_libres++;
		} else if (IsFree(m_acb_need)) {
			AcbQ::g_finis++;
		} else {
			AcbQ::g_attend++;
			AcbQ::g_why[m_acb_why]++;
			AcbQ::g_distance += m_master.CurrentTick() - 1 - m_acb_need;
		}
	}
	const uint64_t now = Aps5RbTNowNs();
	if (AcbQ::g_next == 0) { AcbQ::g_next = now + 5'000'000'000ull; }
	if (now < AcbQ::g_next) return;
	AcbQ::g_next = now + 5'000'000'000ull;
	const auto& w = AcbQ::g_why;
	std::fprintf(stderr,
	             "[acb-q] 5s ticks_async=%llu sans_dep=%llu dep_finie=%llu dep_attendue=%llu (ecart_moy=%.1f ; ecriture=%llu "
	             "envoi=%llu image=%llu dma=%llu gds=%llu miroir=%llu autre=%llu) bascules=%llu force_graphique=%llu tri(2e_file=%llu graphique=%llu)\n",
	             (unsigned long long)AcbQ::g_ticks, (unsigned long long)AcbQ::g_libres, (unsigned long long)AcbQ::g_finis,
	             (unsigned long long)AcbQ::g_attend, AcbQ::g_attend ? double(AcbQ::g_distance) / double(AcbQ::g_attend) : 0.0,
	             (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3],
	             (unsigned long long)w[4], (unsigned long long)w[5], (unsigned long long)w[6],
	             (unsigned long long)AcbQ::g_bascules, (unsigned long long)AcbQ::g_force,
	             (unsigned long long)AcbQ::g_envoyes, (unsigned long long)AcbQ::g_gardes);
	AcbQ::g_envoyes = AcbQ::g_gardes = 0;
	std::fflush(stderr);
	AcbQ::g_ticks = AcbQ::g_libres = AcbQ::g_finis = AcbQ::g_attend = AcbQ::g_distance = AcbQ::g_bascules = AcbQ::g_force = 0;
	for (auto& n: AcbQ::g_why) n = 0;
}

void CommandScheduler::AcbQueueSubmit(vk::CommandBuffer buffer, const RecordedSubmit& recorded) {
	SubmitInfo async = recorded.info;
	SubmitInfo join;
	join.signal_semaphores     = recorded.info.signal_semaphores;   // les signaux demandes partent avec la jonction
	join.signal_ticks          = recorded.info.signal_ticks;
	join.num_signal_semaphores = recorded.info.num_signal_semaphores;
	async.num_signal_semaphores = 0;
	if (recorded.acb_need != 0 && AcbMode() != 2) {
		async.AddWait(m_master.Handle(), recorded.acb_need);
	}
	async.AddSignal(m_acb_semaphore, recorded.tick);
	vk::TimelineSemaphoreSubmitInfo timeline {};
	timeline.waitSemaphoreValueCount   = async.num_wait_semaphores;
	timeline.pWaitSemaphoreValues      = async.wait_ticks.data();
	timeline.signalSemaphoreValueCount = async.num_signal_semaphores;
	timeline.pSignalSemaphoreValues    = async.signal_ticks.data();
	vk::SubmitInfo info {};
	info.pNext                = &timeline;
	info.waitSemaphoreCount   = async.num_wait_semaphores;
	info.pWaitSemaphores      = async.wait_semaphores.data();
	info.pWaitDstStageMask    = async.wait_stages.data();
	info.commandBufferCount   = buffer ? 1 : 0;
	info.pCommandBuffers      = buffer ? &buffer : nullptr;
	info.signalSemaphoreCount = async.num_signal_semaphores;
	info.pSignalSemaphores    = async.signal_semaphores.data();
	const auto result = m_graphics.acb_queue.submit(1, &info, nullptr);
	if (result != vk::Result::eSuccess) {
		EXIT("[acb-q] vkQueueSubmit failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), recorded.tick);
	}
	join.AddWait(m_acb_semaphore, recorded.tick);
	QueueSubmit(nullptr, join, recorded.tick);
}

void CommandScheduler::BeginNext() {
	CheckActive();
	BeginCommand();
}

}
