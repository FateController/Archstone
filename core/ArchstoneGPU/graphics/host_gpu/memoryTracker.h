#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_

#include "common/assert.h"
#include "common/threadLocalStorage.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/regionManager.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <cstdlib>
#include <type_traits>
#include <utility>
#include <vector>

namespace Libs::Graphics {


extern "C" unsigned long long Aps5HotPagesSkippedTotal();   // [hot-pages] defini dans memoryTracker.cpp

class MemoryTracker final {
public:
	explicit MemoryTracker(PageManager& page_manager);
	~MemoryTracker();

	ARCH_CLASS_NO_COPY(MemoryTracker);

	[[nodiscard]] bool IsRegionCpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionGpuModified(uint64_t vaddr, uint64_t size);
	// [dirty-ring] region proprietaire d'une adresse, SANS creation (nullptr si absente ou
	// hors arene). Le pointeur reste valide tant que le MemoryTracker vit : les regions ne
	// sont detruites qu'avec lui.
	[[nodiscard]] RegionManager* FindRegionByAddress(uint64_t vaddr) const noexcept;
	[[nodiscard]] bool MayBeGpuModified(uint64_t vaddr, uint64_t size) const {
		if (size == 0 || size > TRACKER_ADDRESS_SIZE || vaddr > TRACKER_ADDRESS_SIZE - size) {
			return true;
		}
		const auto last = (vaddr + size - 1) / TRACKER_REGION_SIZE;
		for (auto index = vaddr / TRACKER_REGION_SIZE; index <= last && index < REGION_COUNT;
		     index++) {
			const auto* manager = m_regions[index].load(std::memory_order_acquire);
			if (manager != nullptr && manager->HasGpuDirty()) {
				return true;
			}
		}
		return false;
	}
	void               MarkRegionAsCpuModified(uint64_t vaddr, uint64_t size);
	void               UnmarkRegionAsGpuModified(uint64_t vaddr, uint64_t size);
	template <typename Flush>
	void InvalidateRegion(uint64_t vaddr, uint64_t size, Flush&& on_flush) noexcept {
		static_assert(std::is_invocable_v<Flush&>);
		Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			const bool should_flush = [&] {
				std::scoped_lock lock(manager->lock);
				if (manager->IsModified<DirtySource::Gpu>(offset, bytes)) {
					return true;
				}
				manager->ChangeState<DirtySource::Cpu, true>(offset, bytes);
				return false;
			}();
			if (should_flush) {
				on_flush();
			}
		});
	}
#if ARCH_BUILD == ARCH_BUILD_DEBUG
	void ValidateGpuDirtyPages(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
	                           const char* operation) const noexcept;
	void ValidateGpuDirtyOwnership(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
	                               const char* operation);
#else
	void ValidateGpuDirtyPages(const RangeSet&, uint64_t, uint64_t, const char*) const noexcept {}
	void ValidateGpuDirtyOwnership(const RangeSet&, uint64_t, uint64_t, const char*) {}
#endif

	template <bool clear, typename Func>
	void ForEachDownloadRange(uint64_t vaddr, uint64_t size, Func&& func) {
		static_assert(std::is_nothrow_invocable_v<Func&, uint64_t, uint64_t>);
		Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			std::scoped_lock lock(manager->lock);
			manager->ForEachModifiedRange<DirtySource::Gpu, false>(offset, bytes, func);
			if constexpr (clear) {
				manager->ChangeState<DirtySource::Gpu, false>(offset, bytes);
			}
		});
	}

	[[nodiscard]] uint32_t RegionKeptSync(uint64_t index) const {
		if (index >= REGION_COUNT) {
			EXIT("invalid memory tracker region\n");
		}
		const auto* manager = m_regions[index].load(std::memory_order_acquire);
		return manager != nullptr ? manager->KeptSync() : 0;
	}

	void NoteGuestWriteFault(uint64_t vaddr) {
		const auto index = vaddr / TRACKER_REGION_SIZE;
		if (index >= REGION_COUNT) {
			return;
		}
		if (auto* manager = m_regions[index].load(std::memory_order_acquire); manager != nullptr) {
			std::scoped_lock lock(manager->lock);
			manager->NoteGuestWriteFault(vaddr % TRACKER_REGION_SIZE);
		}
	}

	[[nodiscard]] bool TakeKeptPages() {
		return m_kept_pages.exchange(false, std::memory_order_relaxed);
	}

	[[nodiscard]] uint64_t RegionCpuDirtyEpoch(uint64_t index) const {
		if (index >= REGION_COUNT) {
			EXIT("invalid memory tracker region\n");
		}
		const auto* manager = m_regions[index].load(std::memory_order_acquire);
		return manager != nullptr ? manager->RegionCpuDirtyEpoch() : 0;
	}

	[[nodiscard]] uint64_t CpuModificationEpoch(uint64_t vaddr, uint64_t size) const {
		if (size == 0 || !GuestRange {vaddr, size}.Valid() ||
		    vaddr / TRACKER_REGION_SIZE != (vaddr + size - 1) / TRACKER_REGION_SIZE)
			return 0;
		const auto* manager = m_regions[vaddr / TRACKER_REGION_SIZE].load(std::memory_order_acquire);
		return manager == nullptr ? 0 : manager->CpuModificationEpoch();
	}
	[[nodiscard]] bool DeferredProtectionPending(uint64_t vaddr) const {
		if (!GuestRange {vaddr, 1}.Valid()) return false;
		const auto* manager = m_regions[vaddr / TRACKER_REGION_SIZE].load(std::memory_order_acquire);
		return manager != nullptr && manager->DeferredProtectionPending();
	}
	void NoteHostWrite(uint64_t vaddr, uint64_t size) {
		if (size == 0 || !GuestRange {vaddr, size}.Valid()) return;
		for (auto index = vaddr / TRACKER_REGION_SIZE; index * TRACKER_REGION_SIZE < vaddr + size; ++index)
			if (auto* manager = m_regions[index].load(std::memory_order_acquire); manager != nullptr) manager->NoteHostWrite();
	}

	[[nodiscard]] uint64_t RegionGpuCleanEpoch(uint64_t index) const {
		if (index >= REGION_COUNT) {
			EXIT("invalid memory tracker region\n");
		}
		const auto* manager = m_regions[index].load(std::memory_order_acquire);
		return manager != nullptr ? manager->RegionGpuCleanEpoch() : 0;
	}

	template <typename Func>
	void ForEachCpuDirtySpan(uint64_t vaddr, uint64_t size, uint64_t max_gap, Func&& func) {
		ValidateRange(vaddr, size);
		const auto                                  end = vaddr + size;
		std::vector<std::pair<uint64_t, uint64_t>> spans;
		const auto add = [&](uint64_t begin, uint64_t finish) {
			begin  = std::max(begin, vaddr);
			finish = std::min(finish, end);
			if (begin >= finish) {
				return;
			}
			if (!spans.empty() && begin <= spans.back().second + max_gap) {
				spans.back().second = finish;
			} else {
				spans.emplace_back(begin, finish);
			}
		};
		for (uint64_t index = vaddr / TRACKER_REGION_SIZE; index * TRACKER_REGION_SIZE < end;
		     index++) {
			auto*      manager = m_regions[index].load(std::memory_order_acquire);
			const auto start   = std::max(index * TRACKER_REGION_SIZE, vaddr);
			const auto finish  = std::min((index + 1) * TRACKER_REGION_SIZE, end);
			if (manager == nullptr) {
				add(start, finish);
				continue;
			}
			if (!manager->HasCpuDirty()) {
				continue;
			}
			std::scoped_lock lock(manager->lock);
			manager->ForEachModifiedRange<DirtySource::Cpu, false>(
			    start - index * TRACKER_REGION_SIZE, finish - start,
			    [&](uint64_t address, uint64_t bytes) { add(address, address + bytes); });
		}
		for (const auto& [begin, finish]: spans) {
			func(begin, finish - begin);
		}
	}

	bool CopyRegionCpuDirty(uint64_t index, RegionBits& pages) {
		if (index >= REGION_COUNT) {
			EXIT("invalid memory tracker region\n");
		}
		auto* manager = m_regions[index].load(std::memory_order_acquire);
		if (manager == nullptr) {
			pages.Fill();
			return true;
		}
		if (!manager->HasCpuDirty()) {
			return false;
		}
		std::scoped_lock lock(manager->lock);
		return manager->CopyCpuDirty(pages);
	}

	template <typename Func>
	void ConsumeCpuWrites(CpuWriteConsumer consumer, uint64_t vaddr, uint64_t size, Func&& func) {
		std::vector<std::pair<uint64_t, uint64_t>> runs;
		Iterate<true>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			std::scoped_lock lock(manager->lock);
			manager->ConsumeCpuWritten(consumer, offset, bytes,
			                           [&](uint64_t address, uint64_t length) {
				                           if (!runs.empty() &&
				                               runs.back().first + runs.back().second == address) {
					                           runs.back().second += length;
				                           } else {
					                           runs.emplace_back(address, length);
				                           }
			                           });
		});
		const auto end = vaddr + size;
		for (const auto& [address, length]: runs) {
			const auto begin  = std::max(address, vaddr);
			const auto finish = std::min(address + length, end);
			if (begin < finish) {
				func(begin, finish - begin);
			}
		}
	}

	template <typename Func>
	void MarkRegionAsGpuModifiedUnlessCpuDirty(uint64_t vaddr, uint64_t size, Func&& func) {
		std::vector<std::pair<uint64_t, uint64_t>> runs;
		Iterate<true>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			std::scoped_lock lock(manager->lock);
			manager->MarkGpuDirtyUnlessCpuDirty(
			    offset, bytes,
			    [&](uint64_t address, uint64_t length) { runs.emplace_back(address, length); });
		});
		for (const auto& [address, length]: runs) {
			func(address, length);
		}
	}

	template <typename RangeFunc, typename UploadFunc>
	void ForEachUploadRange(uint64_t vaddr, uint64_t size, bool is_written, RangeFunc&& range_func,
	                        UploadFunc&& upload_func, uint32_t device_sync = 0) {
		static_assert(std::is_nothrow_invocable_v<RangeFunc&, uint64_t, uint64_t>);
		static_assert(std::is_nothrow_invocable_v<UploadFunc&>);
		const bool defer = !is_written && DeferProtections();
		Iterate<true>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			if (!is_written && (!manager->HasCpuDirty() ||
			                    !manager->IsModified<DirtySource::Cpu>(offset, bytes))) {
				return;
			}
			if (!is_written && device_sync != 0) {
				const std::pair<uint64_t, uint64_t> range {offset, bytes};
				std::scoped_lock                    lock(manager->lock);
				DeferScope deferred(defer, manager);
				if (manager->ConsumeCpuDirtyRangesKeepingBusy(
				        std::span(&range, 1), device_sync,
				        [&](size_t, uint64_t address, uint64_t run) noexcept { range_func(address, run); })) {
					m_kept_pages.store(true, std::memory_order_relaxed);
				}
				return;
			}
			manager->lock.lock();
			{
				DeferScope deferred(defer, manager);
				manager->template ForEachModifiedRange<DirtySource::Cpu, true, false>(offset, bytes, range_func);
			}
			if (!is_written) {
				manager->lock.unlock();
			}
		});
		upload_func();
		ApplyDeferredProtections();
		if (is_written) {
			Iterate<false>(vaddr, size,
			               [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
				               manager->ChangeState<DirtySource::Gpu, true>(offset, bytes);
				               manager->lock.unlock();
			               });
		}
	}

	template <typename RangeFunc, typename UploadFunc>
	void ForEachUploadRanges(std::span<const std::pair<uint64_t, uint64_t>> ranges,
	                         RangeFunc&& range_func, UploadFunc&& upload_func,
	                         uint32_t device_sync = 0) {
		static_assert(std::is_nothrow_invocable_v<RangeFunc&, size_t, uint64_t, uint64_t>);
		static_assert(std::is_nothrow_invocable_v<UploadFunc&>);
		const bool defer = DeferProtections();
		struct Piece {
			uint64_t region;
			uint64_t offset;
			uint64_t size;
			size_t   range;
		};
		struct PiecesTls {};
		struct OffsetsTls {};
		auto& pieces  = Host::ThreadLocalLeak<PiecesTls, std::vector<Piece>>();
		auto& offsets = Host::ThreadLocalLeak<OffsetsTls, std::vector<std::pair<uint64_t, uint64_t>>>();
		pieces.clear();
		for (size_t index = 0; index < ranges.size(); index++) {
			const auto [address, size] = ranges[index];
			ValidateRange(address, size);
			for (auto at = address; at < address + size;) {
				const auto region = at / TRACKER_REGION_SIZE;
				const auto end    = std::min(address + size, (region + 1) * TRACKER_REGION_SIZE);
				pieces.push_back({region, at - region * TRACKER_REGION_SIZE, end - at, index});
				at = end;
			}
		}
		for (size_t first = 0; first < pieces.size();) {
			auto last = first + 1;
			while (last < pieces.size() && pieces[last].region == pieces[first].region) {
				last++;
			}
			auto* manager = GetOrCreateRegion(pieces[first].region);
			if (manager->HasCpuDirty()) {
				offsets.clear();
				for (auto piece = first; piece < last; piece++) {
					offsets.emplace_back(pieces[piece].offset, pieces[piece].size);
				}
				std::scoped_lock lock(manager->lock);
				DeferScope       deferred(defer, manager);
				const auto piece_func = [&](size_t piece, uint64_t address, uint64_t bytes) noexcept {
					range_func(pieces[first + piece].range, address, bytes);
				};
				const std::span<const std::pair<uint64_t, uint64_t>> region_ranges(offsets);
				if (device_sync == 0) {
					manager->ConsumeCpuDirtyRanges(region_ranges, piece_func);
				} else if (manager->ConsumeCpuDirtyRangesKeepingBusy(region_ranges, device_sync,
				                                                    piece_func)) {
					m_kept_pages.store(true, std::memory_order_relaxed);
				}
			}
			first = last;
		}
		upload_func();
		ApplyDeferredProtections();
	}

	struct DeferredProtect {
		RegionManager* manager = nullptr;
		uint64_t       address = 0, size = 0;
	};
	struct UploadScope {
		bool previous;
		UploadScope() noexcept: previous(std::exchange(s_upload_takes_protections, true)) {}
		~UploadScope() { s_upload_takes_protections = previous; }
		UploadScope(const UploadScope&)            = delete;
		UploadScope& operator=(const UploadScope&) = delete;
	};
	[[nodiscard]] static std::vector<DeferredProtect>& DeferredProtects() noexcept { return DeferredStorage(); }
	[[nodiscard]] static bool AsyncReprotect() noexcept {
		static const bool on = [] {
			const char* value = std::getenv("ARCH_ASYNC_REPROTECT");
			return value == nullptr || value[0] != '0';
		}();
		return on;
	}

private:
	static constexpr size_t REGION_COUNT = TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE;

	inline static thread_local bool                         s_upload_takes_protections = false;
	// Le stockage des protections differees appartient au fil : il est alloue a la
	// premiere utilisation et jamais detruit (voir common/threadLocalStorage.h).
	[[nodiscard]] static std::vector<DeferredProtect>& DeferredStorage() noexcept {
		struct DeferredTls {};
		return Host::ThreadLocalLeak<DeferredTls, std::vector<DeferredProtect>>();
	}
	[[nodiscard]] static bool DeferProtections() noexcept { return s_upload_takes_protections && AsyncReprotect(); }
	struct DeferScope {
		RegionManager*                          manager = nullptr;
		std::vector<PageManager::DeferredRange> ranges;
		DeferScope(bool defer, RegionManager* region) noexcept: manager(defer ? region : nullptr) {
			if (manager != nullptr) PageManager::SetDeferredWriteProtectSink(&ranges);
		}
		~DeferScope() {
			if (manager == nullptr) return;
			PageManager::SetDeferredWriteProtectSink(nullptr);
			for (const auto& range: ranges) {
				manager->BeginDeferredProtection();
				DeferredStorage().push_back({manager, range.address, range.size});
			}
		}
		DeferScope(const DeferScope&)            = delete;
		DeferScope& operator=(const DeferScope&) = delete;
	};
	static void ApplyDeferredProtections() {
		const bool prof = Aps5TuneGet(12) != 0;   // [vp-merge-prof] instrumentation seule
		const bool coal = Aps5TuneGet(32) != 0;   // [prot-coal] levier 39 (Tune.cpp)
		if (prof) Aps5VpMergeBegin();
		auto& list = DeferredStorage();
		if (coal && list.size() > 1) {
			// [prot-coal] levier 39 : toutes ces plages sont appliquees au MEME instant (fin de
			// lot). On les trie par adresse puis on ne fusionne que des plages STRICTEMENT
			// contigues du meme gestionnaire : l'union des pages couvertes est alors identique
			// a celle des appels separes, sans trou comble ni page hors requete. Reappliquer
			// une page deja traitee serait sans effet (ReapplyProtection lit l'etat courant).
			std::sort(list.begin(), list.end(),
			          [](const DeferredProtect& a, const DeferredProtect& b) { return a.address < b.address; });
			for (size_t first = 0; first < list.size();) {
				size_t   last = first + 1;
				uint64_t end  = list[first].address + list[first].size;
				while (last < list.size() && list[last].manager == list[first].manager &&
				       list[last].address == end) {
					end += list[last].size;
					last++;
				}
				if (prof) {
					for (size_t index = first; index < last; index++) Aps5VpMergeRange(list[index].size);
				}
				if (last - first == 1) {
					list[first].manager->ApplyDeferredProtection(list[first].address, list[first].size);
				} else {
					list[first].manager->ApplyDeferredProtectionMerged(
					    list[first].address, end - list[first].address,
					    static_cast<uint32_t>(last - first));
				}
				first = last;
			}
			list.clear();
			if (prof) Aps5VpMergeEnd();
			return;
		}
		for (const auto& deferred: list) {
			if (prof) Aps5VpMergeRange(deferred.size);
			deferred.manager->ApplyDeferredProtection(deferred.address, deferred.size);
		}
		if (prof) Aps5VpMergeEnd();
		list.clear();
	}

	template <bool create, typename Func>
	bool Iterate(uint64_t vaddr, uint64_t size, Func&& func) {
		ValidateRange(vaddr, size);
		using Result = std::invoke_result_t<Func, RegionManager*, uint64_t, uint64_t>;
		constexpr bool returns_bool = std::is_same_v<Result, bool>;
		uint64_t       remaining    = size;
		uint64_t       index        = vaddr / TRACKER_REGION_SIZE;
		uint64_t       offset       = vaddr % TRACKER_REGION_SIZE;
		while (remaining != 0) {
			const auto bytes   = std::min(TRACKER_REGION_SIZE - offset, remaining);
			auto*      manager = m_regions[index].load(std::memory_order_acquire);
			if (manager == nullptr && create) {
				manager = GetOrCreateRegion(index);
			}
			if (manager != nullptr) {
				if constexpr (returns_bool) {
					if (func(manager, offset, bytes)) {
						return true;
					}
				} else {
					func(manager, offset, bytes);
				}
			}
			remaining -= bytes;
			offset = 0;
			index++;
		}
		return false;
	}

	static void    ValidateRange(uint64_t vaddr, uint64_t size);
	RegionManager* GetOrCreateRegion(uint64_t index);

	std::atomic<bool> m_kept_pages {false};

	std::unique_ptr<std::atomic<RegionManager*>[]> m_regions;
	std::vector<std::unique_ptr<RegionManager>>    m_region_storage;
	std::mutex                                     m_region_mutex;
	PageManager&                                   m_page_manager;
};

}

#endif
