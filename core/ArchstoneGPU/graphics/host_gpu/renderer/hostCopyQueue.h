#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_

#include "common/alignment.h"
#include "common/common.h"
#include "common/spscQueue.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <immintrin.h>
#include <memory>
#include <thread>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <chrono>

// [hcq] levier APS5_HCQ=1 : debit et blocages de la file de copie hote (batchs, octets, duree
// d execution cote fil de copie, attentes de rotation d anneau). Inerte a 0.
static inline bool Aps5HcqOn() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_HCQ");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}
static inline uint64_t Aps5HcqNowUs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}
static std::atomic<uint64_t> g_hcq_batches {0};
static std::atomic<uint64_t> g_hcq_jobs {0};
static std::atomic<uint64_t> g_hcq_bytes {0};
static std::atomic<uint64_t> g_hcq_busy_us {0};
static std::atomic<uint64_t> g_hcq_ring_attentes {0};
static std::atomic<uint64_t> g_hcq_ring_us {0};
static std::atomic<uint64_t> g_hcq_flush_partiels {0};
static uint64_t g_hcq_t0_us = 0;   // [hcq] debut du chrono global (pose au premier batch)

namespace Libs::Graphics {

class HostCopyQueue {
public:
	static constexpr size_t BatchSize = 8;
	static constexpr size_t Batches   = 2048;

	explicit HostCopyQueue(std::function<void()> configure_thread = {})
	    : m_batches(Batches), m_thread([this, configure = std::move(configure_thread)] {
		      if (configure) {
			      configure();
		      }
		      Run();
	      }) {}
	~HostCopyQueue() {
		(void)Flush();
		m_batches.Stop();
		if (m_thread.joinable()) {
			m_thread.join();
		}
	}
	ARCH_CLASS_NO_COPY(HostCopyQueue);

	void Copy(void* destination, const void* source, size_t size) {
		Queue(destination, source, size);
		m_source_copies = m_queued + m_pending.count;
	}
	void CopyInline(void* destination, const void* source, size_t size) {
		if (size > RingChunkSize) {
			std::memcpy(destination, source, size);
			return;
		}
		if (m_ring_offset + size > RingChunkSize) {
			NextRingChunk();
		}
		auto* staged = m_ring.get() + m_ring_chunk * RingChunkSize + m_ring_offset;
		std::memcpy(staged, source, size);
		m_ring_offset += Common::AlignUp(size, size_t {16});
		m_ring_users[m_ring_chunk] = m_queued + m_pending.count + 1;
		Queue(destination, staged, size);
	}
	void Call(void (*call)(void*, uint64_t, uint64_t), void* context, uint64_t a, uint64_t b) {
		m_pending.jobs[m_pending.count++] = {reinterpret_cast<void*>(a), context, static_cast<size_t>(b), call};
		if (m_pending.count == BatchSize) {
			(void)Flush();
		}
	}
	uint64_t Flush() {
		if (Aps5HcqOn() && m_pending.count != 0 && m_pending.count != BatchSize) {
			g_hcq_flush_partiels.fetch_add(1, std::memory_order_relaxed);
		}
		if (m_pending.count != 0) {
			m_queued += m_pending.count;
			m_batches.Push(std::move(m_pending));
			m_pending.count = 0;
		}
		return m_queued;
	}
	void WaitFor(uint64_t count) noexcept { m_completed.WaitFor(count); }
	void Drain() {
		if (m_completed.Load() >= m_source_copies) {
			return;
		}
		if ((Common::g_aps5_nuit.load(std::memory_order_relaxed) & 2) != 0) {   // [nuit] le reveil du fil de copie coute plus que le reste a copier
			if (m_pending.count != 0 && m_completed.Load() >= m_queued) {
				FinishPendingHere();
				return;
			}
			(void)Flush();
			for (uint32_t i = 0; i < 1500; i++) {   // environ 50 us
				if (m_completed.Load() >= m_source_copies) {
					return;
				}
				Common::SpinPause();
			}
		}
		(void)Flush();
		m_completed.WaitFor(m_source_copies);
	}

private:
	static constexpr size_t RingChunkSize = size_t {128} << 10u;
	static constexpr size_t RingChunks    = 64;

	void NextRingChunk() {
		m_ring_chunk  = (m_ring_chunk + 1) % RingChunks;
		m_ring_offset = 0;
		if (const auto user = m_ring_users[m_ring_chunk]; user != 0 && m_completed.Load() < user) {
			(void)Flush();
			if (Aps5HcqOn()) {
				const auto t = Aps5HcqNowUs();
				m_completed.WaitFor(user);
				g_hcq_ring_attentes.fetch_add(1, std::memory_order_relaxed);
				g_hcq_ring_us.fetch_add(Aps5HcqNowUs() - t, std::memory_order_relaxed);
			} else {
				m_completed.WaitFor(user);
			}
		}
	}

	// Le fil de copie a tout fini : les travaux pas encore confies s'executent ici, dans l'ordre.
	void FinishPendingHere() {
		for (size_t i = 0; i < m_pending.count; i++) {
			const auto& job = m_pending.jobs[i];
			if (job.call != nullptr) {
				job.call(const_cast<void*>(job.source), reinterpret_cast<uint64_t>(job.destination), job.size);
			} else {
				std::memcpy(job.destination, job.source, job.size);
			}
		}
		_mm_sfence();
		m_pending.count = 0;
		m_source_copies = std::min(m_source_copies, m_queued);
		for (auto& user: m_ring_users) {
			user = std::min(user, m_queued);
		}
	}

	void Queue(void* destination, const void* source, size_t size) {
		m_pending.jobs[m_pending.count++] = {destination, source, size};
		if (m_pending.count == BatchSize) {
			(void)Flush();
		}
	}

	struct Job {
		void*       destination = nullptr;
		const void* source      = nullptr;
		size_t      size        = 0;
		void (*call)(void*, uint64_t, uint64_t) = nullptr;
	};
	struct Batch {
		std::array<Job, BatchSize> jobs {};
		size_t                     count = 0;
	};

	void Run() {
		uint64_t done = 0;
		for (;;) {
			auto batch = m_batches.TryPop();
			if (!batch) {
				m_completed.Notify();
				batch = m_batches.Pop();
				if (!batch) {
					break;
				}
			}
			const uint64_t hcq_t0 = Aps5HcqOn() ? Aps5HcqNowUs() : 0;
			uint64_t       hcq_octets = 0;
			for (size_t i = 0; i < batch->count; i++) {
				const auto& job = batch->jobs[i];
				if (job.call != nullptr) [[unlikely]] {
					job.call(const_cast<void*>(job.source), reinterpret_cast<uint64_t>(job.destination), job.size);
				} else {
					std::memcpy(job.destination, job.source, job.size);
				}
				hcq_octets += job.size;
			}
			done += batch->count;
			_mm_sfence();
			m_completed.Publish(done);
			if (Aps5HcqOn()) {
				if (g_hcq_t0_us == 0) { g_hcq_t0_us = Aps5HcqNowUs(); }
				const uint64_t n = g_hcq_batches.fetch_add(1, std::memory_order_relaxed) + 1;
				g_hcq_jobs.fetch_add(batch->count, std::memory_order_relaxed);
				g_hcq_bytes.fetch_add(hcq_octets, std::memory_order_relaxed);
				g_hcq_busy_us.fetch_add(Aps5HcqNowUs() - hcq_t0, std::memory_order_relaxed);
				if ((n % 4096) == 0) {
					const double mo = static_cast<double>(g_hcq_bytes.load()) / (1024.0 * 1024.0);
					std::fprintf(stderr,
					             "[hcq] batchs=%llu jobs=%llu Mo=%.1f occupe=%.1f%% "
					             "moy_jobs=%.1f anneau_attentes=%llu anneau_us=%llu flush_partiels=%llu\n",
					             static_cast<unsigned long long>(n),
					             static_cast<unsigned long long>(g_hcq_jobs.load()), mo,
					             100.0 * static_cast<double>(g_hcq_busy_us.load()) /
					                 static_cast<double>(std::max<uint64_t>(1, Aps5HcqNowUs() - g_hcq_t0_us)),
					             static_cast<double>(g_hcq_jobs.load()) / static_cast<double>(n),
					             static_cast<unsigned long long>(g_hcq_ring_attentes.load()),
					             static_cast<unsigned long long>(g_hcq_ring_us.load()),
					             static_cast<unsigned long long>(g_hcq_flush_partiels.load()));
					std::fflush(stderr);
				}
			}
		}
		m_completed.Notify();
	}

	Common::SpscQueue<Batch> m_batches;
	Common::ProgressCounter  m_completed;
	alignas(64) Batch m_pending;
	uint64_t    m_queued = 0;
	uint64_t    m_source_copies = 0;
	std::unique_ptr<std::byte[]>     m_ring = std::make_unique<std::byte[]>(RingChunkSize * RingChunks);
	std::array<uint64_t, RingChunks> m_ring_users {};
	size_t                           m_ring_chunk  = 0;
	size_t                           m_ring_offset = 0;
	std::thread m_thread;
};

}

#endif
