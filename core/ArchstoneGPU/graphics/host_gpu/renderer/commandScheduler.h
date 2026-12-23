#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_

#include "common/common.h"
#include "common/uniqueFunction.h"
#include "graphics/commandProgress.h"
#include "graphics/host_gpu/renderer/dynamicState.h"
#include "graphics/host_gpu/renderer/hostCopyQueue.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/render.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include "common/hostSync.h"   // [K1] Mutex/CondVar hote : std (winpthread) ou SRWLOCK/CONDITION_VARIABLE (levier 42)
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>
#include <vector>

#if defined(ARCHPC_ARCH)
#include <deque>
#endif

namespace Libs::Graphics {

class CommandScheduler {
public:
	CommandScheduler(RenderContext& context, GraphicContext& graphics,
	                 bool deferred_recording = false);
	~CommandScheduler();
	ARCH_CLASS_NO_COPY(CommandScheduler);

	void           Begin(const HW::Context& registers, const HW::UserConfig& user_config,
	                     const HW::Shader& shaders);
	void           EndRendering() { m_command.EndRendering(); }
	void           Flush();
	void           Flush(SubmitInfo& submit);
	void           Finish();
	CommandBuffer& BeginCommand();
	uint64_t       Submit(SubmitInfo submit = {});
	void                      Shutdown();
	void                      Wait(uint64_t tick);
	void                      PopPendingOperations();
	void                      DrainPriorityOperations();
	[[nodiscard]] bool HasPendingGuestOperations(uint64_t address, uint64_t size);
	void               WaitPriorityOperations(uint64_t tick);
	void DeferOperation(Common::UniqueFunction<void>&& operation, uint64_t address = 0,
	                    uint64_t size = UINT64_MAX);
	void DeferPriorityOperation(Common::UniqueFunction<void>&& operation, uint64_t address = 0,
	                            uint64_t size = UINT64_MAX);
	void DeferPriorityOperation(Common::UniqueFunction<void>&&                     operation,
	                            const std::vector<std::pair<uint64_t, uint64_t>>& ranges);
#if defined(ARCHPC_ARCH)
	void DeferPriorityOperationAfter(uint64_t tick, Common::UniqueFunction<void>&& operation,
	                                 uint64_t address, uint64_t size);
	[[nodiscard]] uint64_t NewestPendingGuestOperation(uint64_t address, uint64_t size,
	                                                   uint64_t after);
#endif
	void DeferHostOperation(Common::UniqueFunction<void>&& operation, bool priority = false);
#if defined(ARCHPC_ARCH)
	void DeferFlipCompletion(Common::UniqueFunction<void>&& complete);
	void FlipAttendrePrecedent(uint64_t numero, int mode);   // [flip-tot] fil du CP ; numero = rang du flip (1, 2, ...)
#endif
	[[nodiscard]] bool HasPendingPriorityOperations();
	[[nodiscard]] static bool InDeferredOperation() noexcept;

	[[nodiscard]] bool Active() const noexcept { return m_command.m_registers != nullptr; }
	void                           CheckActive() const;
	CommandBuffer&                 Current();
	[[nodiscard]] uint64_t         CurrentTick() const noexcept { return m_master.CurrentTick(); }
	[[nodiscard]] bool             IsFree(uint64_t tick);
	[[nodiscard]] MasterSemaphore& GetMasterSemaphore() noexcept { return m_master; }
	[[nodiscard]] DynamicState&    GetDynamicState() noexcept { return m_dynamic_state; }
	void BeginReadbackWait(uint64_t tick) noexcept { m_readback_demand.Begin(tick); }
	void EndReadbackWait() noexcept { m_readback_demand.End(); }
	[[nodiscard]] bool NeedsReadbackSubmit() const noexcept;
	// [rb-lazy] CB ouvert contient-il vraiment des commandes enregistrees ?
	[[nodiscard]] bool HasOpenCommands() const noexcept {
		if (m_command.IsInvalid()) { return false; }
		if (m_deferred) { return m_stream.CommandCount() != 0; }
		return true;   // non differe : pas de compteur, on garde le comportement
	}
	// [rb-lazy] attente reveillee a la soumission : rend true si le tick est soumis avant la borne
	bool WaitSubmittedFor(uint64_t tick, uint64_t timeout_us);
	// [rb-t] levier APS5_RB_T : 0 = rien, 1 = instant de soumission seul, 2 = + debut/fin GPU (ns hote QPC)
	int Aps5RbTTickSpan(uint64_t tick, uint64_t* sub_ns, uint64_t* begin_ns, uint64_t* end_ns);
	vk::Device Aps5Device() const;            // [op-prof]
	double     Aps5TimestampPeriod() const;   // [op-prof]
	Aps5Sync::Mutex         m_submitted_mutex;   // [rb-lazy] reveil a la soumission, avec delai
	Aps5Sync::CondVar       m_submitted_cv;
	[[nodiscard]] uint64_t SubmittedTick() const noexcept {
		return m_submitted_tick.load(std::memory_order_acquire);
	}
	[[nodiscard]] RenderContext&   Context() const noexcept { return m_context; }
	[[nodiscard]] GraphicContext&  Graphics() const noexcept { return m_graphics; }
	[[nodiscard]] HostCopyQueue* HostCopies() noexcept { return m_host_copies.get(); }
	// [acb-q] levier APS5_ACB_QUEUE (patch-acb-queue.py). Fil d'execution seulement, sauf AcbIsTick.
	enum class AcbWhy { Write, Upload, Image, Dma, Gds, Mirror, Other, Count };
	[[nodiscard]] static int AcbMode() noexcept;
	[[nodiscard]] bool       AcbOpen() const noexcept { return m_acb_open; }
	[[nodiscard]] uint64_t   AcbNeeded() const noexcept { return m_acb_need; }
	[[nodiscard]] bool       AcbPending(uint64_t tick) const noexcept {   // tick graphique envoye, pas fini, pas deja attendu
		return tick > m_acb_need && tick < m_master.CurrentTick() && !AcbIsTick(tick) && !m_master.IsFree(tick);
	}
	void                     AcbSelect(bool acb);
	[[nodiscard]] bool       AcbPick(uint64_t key);   // APS5_ACB_PICK : ce calcul gagne-t-il a passer sur la 2e file ?
	void                     AcbForceGraphics() { if (m_acb_open) { AcbForceGraphicsSlow(); } }
	void                     AcbNeed(uint64_t tick, AcbWhy why) noexcept;
	void                     AcbNeedPoser(uint64_t tick) noexcept { m_acb_need = tick; }   // [rapide2] comparaison seulement
	void                     AcbNeedAll(AcbWhy why) noexcept { AcbNeed(CurrentTick() - 1, why); }
	[[nodiscard]] bool       AcbIsTick(uint64_t tick) const noexcept {
		return tick != 0 && m_acb_ticks[tick % kAcbRing].load(std::memory_order_acquire) == tick;
	}
	[[nodiscard]] vk::Semaphore AcbSemaphore() const noexcept { return m_acb_semaphore; }
	using SubmitHook = void (*)(void* userdata, CommandBuffer& command);
	// [gpu-pace] crochet appele AVANT toute operation prioritaire (etiquettes, EOP, publications) du tick t et
	// avant toute fin de flip : publie les copies servies sans attente dont le tick <= t. Inerte si non pose.
	using PaceHook = void (*)(void* userdata, uint64_t tick);
	void SetPaceHook(PaceHook hook, void* userdata) noexcept {
		m_pace_hook_data.store(userdata, std::memory_order_relaxed);
		m_pace_hook.store(hook, std::memory_order_release);
	}
	// plus grand tick dont une operation prioritaire / fin de flip a commence (pose AVANT le crochet)
	[[nodiscard]] uint64_t PaceRanTick() const noexcept { return m_pace_ran_tick.load(std::memory_order_seq_cst); }
	void PaceBefore(uint64_t tick) noexcept {
		const auto hook = m_pace_hook.load(std::memory_order_acquire);
		if (hook == nullptr || tick == 0) {
			return;
		}
		uint64_t prev = m_pace_ran_tick.load(std::memory_order_seq_cst);
		while (tick > prev && !m_pace_ran_tick.compare_exchange_weak(prev, tick, std::memory_order_seq_cst)) {
		}
		hook(m_pace_hook_data.load(std::memory_order_relaxed), tick);
	}
	void SetSubmitHook(SubmitHook hook, void* userdata) noexcept {
		m_submit_hook      = hook;
		m_submit_hook_data = userdata;
	}

private:
	void QueueOperation(Common::UniqueFunction<void>&& operation);
	void QueuePriorityOperation(Common::UniqueFunction<void>&& operation);
	Common::UniqueFunction<void> TrackGuestOperation(Common::UniqueFunction<void>&& operation,
	                                                 uint64_t address, uint64_t size);
	Common::UniqueFunction<void> TrackGuestOperation(Common::UniqueFunction<void>&&                     operation,
	                                                 const std::vector<std::pair<uint64_t, uint64_t>>& ranges);

	class CommandPool {
	public:
		CommandPool(GraphicContext& graphics, MasterSemaphore& master, uint32_t family);
		~CommandPool();
		ARCH_CLASS_NO_COPY(CommandPool);

		vk::CommandBuffer Commit();
		[[nodiscard]] std::pair<vk::CommandBuffer, size_t> CommitDeferred();
		void                                               Retire(size_t index, uint64_t tick);

	private:
		static constexpr size_t GrowStep = 4;

		size_t Grow();
		size_t Acquire(uint64_t busy_until);

		GraphicContext&                m_graphics;
		MasterSemaphore&               m_master;
		vk::CommandPool                m_pool = nullptr;
		std::vector<vk::CommandBuffer> m_buffers;
		std::vector<uint64_t>          m_ticks;
		size_t                         m_hint = 0;
	};

	enum class OperationState { Open, Draining, Closed };

	struct PendingOperation {
		Common::UniqueFunction<void> callback;
		uint64_t                     tick = 0;
	};

	struct RecordedSubmit {
		SubmitInfo info;
		uint64_t   tick            = 0;
		uint64_t   host_copies     = 0;
		uint64_t   acb_need        = 0;       // [acb-q] tick graphique a attendre
		bool       acb             = false;   // [acb-q]
	};
	struct AcbClassRecord {   // [acb-q]
		bool acb = false;
	};
	static constexpr size_t kAcbRing = 8192;
	void AcbForceGraphicsSlow();
	void AcbReport();
	void AcbQueueSubmit(vk::CommandBuffer buffer, const RecordedSubmit& recorded);

	void BeginNext();
	void RecordingThread();
	void SubmitRecorded(vk::CommandBuffer& buffer, size_t buffer_index,
	                    const RecordedSubmit& recorded);
	void QueueSubmit(vk::CommandBuffer buffer, SubmitInfo& submit, uint64_t tick);
	void PriorityOperationsThread(std::stop_token stop);
	void RunOperation(Common::UniqueFunction<void>&& operation);
#if defined(ARCHPC_ARCH)
	struct FlipCompletion {
		Common::UniqueFunction<void> complete;
		uint64_t                     submitted_tick = 0;
		uint64_t                     previous_tick  = 0;
	};
	void FlipCompletionThread(std::stop_token stop);
	void DrainFlipCompletions();
#endif

	MasterSemaphore              m_master;
	RenderContext&               m_context;
	GraphicContext&              m_graphics;
	CommandPool                  m_command_pool;
	std::unique_ptr<CommandPool> m_acb_pool;                  // [acb-q]
	vk::Semaphore                m_acb_semaphore = nullptr;   // [acb-q] timeline : valeur = tick async fini
	bool                         m_acb_open      = false;
	uint64_t                     m_acb_need      = 0;
	int                          m_acb_why       = 0;
	uint64_t                     m_acb_commands  = 0;         // CommandCount au debut du tick
	std::array<std::atomic<uint64_t>, kAcbRing> m_acb_ticks {};
	std::atomic<uint64_t>                       m_flip_exec {0};   // [flip-tot] flips executes
	std::array<std::atomic<uint64_t>, 16>       m_flip_exec_ticks {};
	const bool                   m_deferred;
	CommandChunkQueue            m_chunk_queue;
	CommandStream                m_stream;
	CommandBuffer                m_command;
	DynamicState                 m_dynamic_state;
	std::queue<PendingOperation> m_pending_operations;
	std::atomic<uint64_t>        m_pending_front_tick {UINT64_MAX};
	std::atomic<uint64_t>        m_submitted_tick {0};
	ArchCommands::ReadbackDemand m_readback_demand;
	// [frame-lat] requetes timestamp Vulkan (debut / fin de command buffer)
	static constexpr uint32_t     kStampSlots = 1024;
	vk::QueryPool                 m_stamp_pool = nullptr;
	std::atomic<uint32_t>         m_stamp_counter {0};
	std::atomic<uint32_t>         m_stamp_id[kStampSlots] {};
	uint32_t                      m_stamp_pending = 0;
	uint32_t                      m_stamp_last_label = 0;
	bool                          m_stamp_failed = false;
	std::atomic<uint64_t>         m_rbt_sub_tick[kStampSlots] {};   // [rb-t] tick soumis dans la case
	std::atomic<uint64_t>         m_rbt_sub_ns[kStampSlots] {};     // [rb-t] instant de vkQueueSubmit
	std::atomic<uint64_t>         m_rbt_id_tick[kStampSlots] {};    // [rb-t] tick proprietaire de m_stamp_id
	void                          EnsureStampPool();
	void                          WriteStamp(vk::CommandBuffer buffer, uint32_t query);
	std::atomic<uint32_t>        m_pending_skips {0};
	std::queue<PendingOperation> m_priority_operations;
	Aps5Sync::Mutex              m_operation_mutex;
	Aps5Sync::CondVar            m_operation_available;
	std::jthread                 m_priority_thread;
	OperationState               m_operation_state      = OperationState::Open;
	uint64_t                     m_priority_active_tick = 0;
	struct GuestWrite {
		uint64_t id    = 0;
		uint64_t begin = 0;
		uint64_t end   = 0;
	};
	Aps5Sync::Mutex              m_guest_writes_mutex;
	std::vector<GuestWrite>      m_guest_writes;
	uint64_t                     m_next_guest_write     = 0;
	std::unique_ptr<HostCopyQueue> m_host_copies;
	std::atomic<PaceHook>          m_pace_hook {nullptr};       // [gpu-pace]
	std::atomic<void*>             m_pace_hook_data {nullptr};  // [gpu-pace]
	std::atomic<uint64_t>          m_pace_ran_tick {0};         // [gpu-pace]
	SubmitHook                     m_submit_hook      = nullptr;
	void*                          m_submit_hook_data = nullptr;
#if defined(ARCHPC_ARCH)
	Aps5Sync::Mutex             m_flip_mutex;
	Aps5Sync::CondVar           m_flip_changed;
	std::deque<FlipCompletion>  m_flip_completions;
	std::atomic<bool>           m_flips_pending {false};
	bool                        m_flip_running   = false;
	uint64_t                    m_last_flip_tick = 0;
	std::once_flag              m_flip_thread_once;
	std::jthread                m_flip_thread;
#endif
	std::jthread m_recording_thread;
};

}

#endif
