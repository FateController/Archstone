#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_

#include "graphics/host_gpu/renderer/cache/plagesTicks.h"
#include "common/abi.h"
#include "common/common.h"
#include "common/lruCache.h"
#include "common/slotVector.h"
#include "common/uniqueFunction.h"   // [A3 axe1 / rr-local] descripteur de publication
#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/renderer/cache/faultManager.h"
#include "graphics/host_gpu/renderer/cache/multiLevelPageTable.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"

#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <type_traits>
#include <utility>
#include <vector>

namespace Libs::Graphics {

struct GraphicContext;
class CommandScheduler;
class CommandRecorder;
class TextureCache;
class RenderContext;

using BufferId = Common::SlotId;
inline constexpr BufferId NULL_BUFFER_ID {0};

enum class HackMark : uint32_t {
	Count,
};

// [wait-site] levier 44 : etiquette de l appelant de ReadMemory sur le fil GPU (bufferCache.cpp), 0 = aucune
void Aps5ReadbackCaller(int site);

class BufferCache {
public:
	static constexpr uint32_t CACHING_PAGEBITS  = 14;
	static constexpr uint64_t CACHING_PAGESIZE  = uint64_t {1} << CACHING_PAGEBITS;
	static constexpr uint64_t CACHING_NUMPAGES  = (LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemorySize) >> CACHING_PAGEBITS;
	static constexpr uint64_t NATIVE_RT_CONTEXT_PAGE = CACHING_NUMPAGES;
	static constexpr uint64_t BDA_PAGETABLE_SIZE =
	    (CACHING_NUMPAGES + 1) * sizeof(vk::DeviceAddress);
	static constexpr uint64_t WRITE_BITMAP_OFFSET = CACHING_NUMPAGES / 8;
	static constexpr uint64_t USE_BITMAP_OFFSET   = 2 * WRITE_BITMAP_OFFSET;
	static constexpr uint64_t HACK_MARKS_OFFSET   = 3 * WRITE_BITMAP_OFFSET;
	static constexpr uint32_t HACK_MARK_ENTRIES   = 256;
	static constexpr uint32_t HACK_MARK_DWORDS    = 8;
	static constexpr uint32_t HACK_MARK_COUNTS    = 4;
	static constexpr uint32_t HACK_MARK_GUEST_RAYS = HACK_MARK_COUNTS + static_cast<uint32_t>(HackMark::Count);
	static constexpr uint64_t HACK_MARKS_SIZE     = uint64_t {HACK_MARK_ENTRIES} * HACK_MARK_DWORDS * 4;
	static constexpr uint64_t FAULT_BUFFER_SIZE   = HACK_MARKS_OFFSET + HACK_MARKS_SIZE;
	static_assert(HACK_MARK_GUEST_RAYS < HACK_MARK_DWORDS);

	static constexpr uint32_t HackMarkEntry(uint64_t shader_hash) {
		return (static_cast<uint32_t>(shader_hash) ^ static_cast<uint32_t>(shader_hash >> 32u)) %
		       HACK_MARK_ENTRIES;
	}

	static constexpr uint64_t PageIndex(uint64_t address) {
		return (address < LOWER_ADDRESS_SIZE
		            ? address
		            : address - LibKernel::Memory::kExtendedMemoryBase + LOWER_ADDRESS_SIZE) >>
		       CACHING_PAGEBITS;
	}
	static constexpr uint64_t GuestAddress(uint64_t offset) {
		return offset < LOWER_ADDRESS_SIZE
		           ? offset
		           : offset - LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemoryBase;
	}

	BufferCache(GraphicContext& graphics, CommandScheduler& scheduler, PageManager& page_manager,
	            TextureCache& texture_cache, RenderContext* resources = nullptr);
	~BufferCache();
	ARCH_CLASS_NO_COPY(BufferCache);

	void                   InvalidateMemory(uint64_t vaddr, uint64_t size, bool guest_fault = false);
	void                   InvalidateMemoryForWrite(uint64_t vaddr, uint64_t size);
	struct SyncRegionRequest {
		uint64_t address = 0, size = 0, cpu_epoch = 0, registration_epoch = 0;
	};
	void SynchronizeRegionRequest(SyncRegionRequest& request);
	[[nodiscard]] uint64_t RegistrationEpoch() const { return m_registration_epoch.load(std::memory_order_acquire); }
	[[nodiscard]] uint64_t RegionRegistrationEpoch(uint64_t vaddr) const {
		const auto region = vaddr / TRACKER_REGION_SIZE;
		return region < TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE ? m_region_registrations[region].load(std::memory_order_acquire)
		                                                           : 0;
	}
	[[nodiscard]] bool DeferredProtectionPending(uint64_t vaddr) const { return m_memory_tracker.DeferredProtectionPending(vaddr); }
	void CollectMappedRegisteredRanges(const RangeSet& mapped, uint64_t begin, uint64_t end,
	                                   std::vector<std::pair<uint64_t, uint64_t>>& ranges) const;
	[[nodiscard]] bool TakeRegistrationSpans(std::vector<GuestRange>& spans);
	void EnsureBdaReadable(std::span<const GuestRange> ranges);
	void                   InvalidateFaultedPage(uint64_t vaddr);
	// [invalide-16k] levier APS5_INVALIDATE_WIN16 : fenetre de 16 Kio sur faute d'ecriture (portage de
	// ArchGPU gpuResourceManager.cpp:55-84 / memoryTracker.cpp:109). Rend true quand la fenetre a ete
	// invalidee d'un coup (l'appelant a alors fini) et ecrit son debut dans window_begin. Gardes de la
	// reference : fenetre entierement mappee, dans UNE RegionManager, sans octet GPU-modifie et sans
	// image GPU-ecrite qui l'aliaserait. Sinon false : le chemin d'origine s'applique.
	[[nodiscard]] bool     TryInvalidateCpuWriteWindow(uint64_t fault, uint64_t* window_begin);
	uint64_t               DeleteUnmappedBuffers(uint64_t vaddr, uint64_t size);
	using FreeBlocksQuery = bool (*)(uint64_t begin, uint64_t end, std::vector<std::pair<uint64_t, uint64_t>>* blocks);
	struct FreeBlockSplits {
		uint64_t lists = 0, cut = 0;
	};
	uint64_t               SplitUnmappedBuffers(uint64_t vaddr, uint64_t size, FreeBlocksQuery free_blocks = nullptr,
	                                            FreeBlockSplits* splits = nullptr);
	uint64_t               DropFreedRange(uint64_t vaddr, uint64_t size, bool read_back, FreeBlocksQuery free_blocks,
	                                      FreeBlockSplits* splits);
	void                   InvalidateUnlessGpuModified(uint64_t vaddr, uint64_t size) noexcept;
	void                   ReadMemory(uint64_t vaddr, uint64_t size, bool is_write = false,
	                                  bool guest_fault = false);
	[[nodiscard]] Buffer&  GetBuffer(BufferId id) { return m_slot_buffers[id]; }
	[[nodiscard]] BufferId FindBuffer(uint64_t vaddr, uint64_t size);
	void CacheFaultedMemory(uint64_t vaddr, uint64_t size);
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainBuffer(uint64_t vaddr, uint64_t size,
	                                                        bool     is_written,
	                                                        bool     is_texel_buffer = false,
	                                                        BufferId id              = {});
	void PrepareDeviceAddressRead(uint64_t vaddr, uint64_t size);
	[[nodiscard]] StreamBuffer&                GetUtilityBuffer(MemoryUsage usage) noexcept {
		switch (usage) {
			case MemoryUsage::Upload: return m_staging_buffer;
			case MemoryUsage::Stream: return m_stream_buffer;
			case MemoryUsage::Download: return m_download_buffer;
			case MemoryUsage::DeviceLocal: return m_device_buffer;
		}
		EXIT("BufferCache: invalid utility-buffer usage\n");
	}
	[[nodiscard]] const Buffer* GetGdsBuffer() const noexcept { return &m_gds_buffer; }
	void                   AcbNeedRange(uint64_t vaddr, uint64_t size, bool ecrit = false);   // [acb-q]
	[[nodiscard]] bool     AcbPriveVoulu(uint64_t vaddr, uint64_t size);   // [rapide2] la voie lente passerait-elle par AcbPrive ?
	[[nodiscard]] uint64_t AcbTableTick() const noexcept { return m_acb_table_tick; }
	void                   AcbRemarquer();   // file graphique : plages a re-televerser
	[[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept { return &m_bda_pagetable_buffer; }
	[[nodiscard]] Buffer* GetFaultBuffer() noexcept { return m_fault_manager.GetFaultBuffer(); }
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainBufferForImage(uint64_t vaddr, uint64_t size);
	void StreamGuestData(uint8_t* destination, uint64_t vaddr, uint64_t size);
	[[nodiscard]] std::optional<uint64_t> StreamGuestRange(uint64_t vaddr, uint64_t size);
	[[nodiscard]] std::optional<uint64_t> FindStreamCopy(uint64_t vaddr, uint64_t size);
	void NoteStreamCopy(uint64_t vaddr, uint64_t size, uint64_t offset);
	void SetStreamInPlace(bool in_place) noexcept { m_stream_in_place = in_place; }
	[[nodiscard]] uint64_t StreamUpload(const void* data, uint64_t size, uint64_t alignment);
	[[nodiscard]] vk::DeviceAddress TableUpload(const void* data, uint64_t size);
	void FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds);
	[[nodiscard]] bool ReplicateBuffer(uint64_t destination, uint64_t count, uint64_t source,
	                                   uint64_t pattern);
	void CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
	                bool src_gds);
	void ScheduleCopyFeedback(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionRegistered(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool HasGpuDirtyBytes(uint64_t vaddr, uint64_t size);
	// [vis-cpu] a l'octet pres, sans compter les relectures en vol (elles sont par page). Fil d'execution seulement.
	[[nodiscard]] bool HasGpuOwnedBytes(uint64_t vaddr, uint64_t size) const { return m_gpu_modified_ranges.Intersects(vaddr, size); }
	// [decal] la carte vient d'ecrire ces octets, et le processeur a deja la meme valeur dans sa copie : ils ne lui
	// appartiennent plus. Rend 0 si le jeu peut lire sans attendre, 1 si un voisin de la meme page l'en empeche encore,
	// 2 si rien n'a ete change. Fil d'execution seulement.
	[[nodiscard]] int RendreAuProcesseur(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool HasOnlyGpuDirtyBytes(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool WriteAroundGpuWrites(uint64_t vaddr, const void* data, uint64_t size, uint64_t max_bytes = 4096);
	[[nodiscard]] bool WriteThroughClean(uint64_t vaddr, const void* data, uint64_t size);   // [repli-direct]
	[[nodiscard]] bool MayBeGpuModified(uint64_t vaddr, uint64_t size) const {
		return m_memory_tracker.MayBeGpuModified(vaddr, size);
	}
	[[nodiscard]] bool IsRegionCpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionGpuModified(uint64_t vaddr, uint64_t size);
	// [dirty-ring] le drain a besoin de retrouver la RegionManager d'une page (test
	// cpu_dirty) sans passer par une plage : acces direct au proprietaire.
	[[nodiscard]] MemoryTracker& GetMemoryTracker() noexcept { return m_memory_tracker; }
	void               MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys);
	[[nodiscard]] bool IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const;
	[[nodiscard]] Buffer* GetBufferIfLive(BufferId id) {
		return IsBufferInvalid(id) ? nullptr : &m_slot_buffers[id];
	}
	[[nodiscard]] bool TouchLiveBuffer(BufferId id, vk::Buffer handle, uint64_t vaddr, uint64_t size);
	void EnsureBufferContents(uint64_t vaddr, uint64_t size);
	[[nodiscard]] uint64_t BufferSetEpoch() const noexcept { return m_buffer_set_epoch; }
	[[nodiscard]] static uint64_t BdaTableGeneration() noexcept { return 0; }
	[[nodiscard]] StreamBuffer& GetTableUploadBuffer();
	void               PrepareFaultBuffer() { m_fault_manager.PrepareFaultBuffer(); }
	void               ProcessFaultBuffer();
	void               ProcessUseBuffer();
	void ProcessWriteBuffer(FaultManager::PagesHandler&& handler) {
		m_fault_manager.ProcessWriteBuffer(std::move(handler));
	}
	void NoteGpuWrites(uint64_t vaddr, uint64_t size);
	// [s26] levier APS5_S26_TRACE : une faute de lecture invitee sur le fil GPU (site 26).
	void Aps5S26Note(uint64_t vaddr, uint64_t size, uint64_t page);
	// [cp-labels] levier APS5_CP_LABELS (defaut 0) : mots d'etiquette ecrits par le processeur de commandes
	// (ReleaseMem / WriteData <= 8 octets). Un tampon lie en ecriture qui les recouvre ne les marque plus
	// GPU-modifies (marquage prudent d'ObtainBuffer) : la lecture invitee de l'etiquette ne force plus un
	// telechargement de la carte (s26, page 0x248f87000). Fil GPU uniquement.
	void NoteCpLabel(uint64_t vaddr, uint64_t size);
	void Aps5ClearCpLabels(uint64_t vaddr, uint64_t size);
	template <typename Func>
	void ConsumeCpuWrites(CpuWriteConsumer consumer, uint64_t vaddr, uint64_t size, Func&& func) {
		m_memory_tracker.ConsumeCpuWrites(consumer, vaddr, size, std::forward<Func>(func));
	}
	template <typename Func>
	void ConsumeReleasedRanges(Func&& func) {
		m_released_ranges.ForEach(func);
		m_released_ranges.Clear();
		m_record_released = true;
	}
	void               SynchronizeBuffersInRange(uint64_t vaddr, uint64_t size);
	void SynchronizeBuffersInRanges(const RangeSet& ranges, bool all);
	void ForceSynchronization(uint64_t vaddr, uint64_t size);
	void SynchronizeBuffersInSpans(std::span<const std::pair<uint64_t, uint64_t>> spans);
	struct SetRegions {
		std::vector<std::pair<uint64_t, uint64_t>> regions;
		uint32_t                                   pass = 0;
		std::vector<uint64_t>                      covered;
		std::vector<RegionBits>                    covered_pages;
		uint64_t                                   version = UINT64_MAX;
	};
	void SynchronizeBuffersInSet(const RangeSet& set, SetRegions& regions);
	void AddToSet(RangeSet& set, SetRegions& regions, uint64_t address, uint64_t size);
	void FlushUploadBatch();
	bool ScatterUploadBatch(const CommandRecorder& native);
	[[nodiscard]] uint64_t RegisterEpoch() const { return m_register_epoch; }
	[[nodiscard]] bool HasKeptPages() const noexcept { return m_kept_pages; }
	[[nodiscard]] uint64_t GpuWriteGeneration() const noexcept { return m_gpu_write_generation; }
	[[nodiscard]] uint64_t CpuDirtyEpoch(uint64_t vaddr, uint64_t size) const {
		uint64_t epoch = 0;
		for (auto index = vaddr / TRACKER_REGION_SIZE; index * TRACKER_REGION_SIZE < vaddr + size;
		     index++) {
			epoch += m_memory_tracker.RegionCpuDirtyEpoch(index);
		}
		return epoch;
	}
	[[nodiscard]] uint64_t CpuModificationEpoch(uint64_t vaddr, uint64_t size) const {
		if (size == 0 || !GuestRange {vaddr, size}.Valid()) return 0;
		constexpr uint64_t MaxRegions = 64;
		const uint64_t     first      = vaddr / TRACKER_REGION_SIZE;
		const uint64_t     last       = (vaddr + size - 1) / TRACKER_REGION_SIZE;
		if (last - first >= MaxRegions) return 0;
		uint64_t sum = 0;
		for (uint64_t region = first; region <= last; ++region) {
			const uint64_t begin = std::max(vaddr, region * TRACKER_REGION_SIZE);
			const uint64_t end   = std::min(vaddr + size, (region + 1) * TRACKER_REGION_SIZE);
			const uint64_t epoch = m_memory_tracker.CpuModificationEpoch(begin, end - begin);
			if (epoch == 0) return 0;
			sum += epoch;
		}
		return sum;
	}
	void NoteHostWrite(uint64_t vaddr, uint64_t size) { m_memory_tracker.NoteHostWrite(vaddr, size); }
	static inline thread_local bool s_tisse_aide = false;   // [tisse] ce fil est une aide : elle ne lit ici que dans une zone
	// [tisse] 23/12 : pour une aide. Vrai si aucun octet demande n'est tenu par la carte. Ne change rien (HasGpuDirtyBytes remplit un memo).
	[[nodiscard]] bool TisseLisible(uint64_t vaddr, uint64_t size) const {
		return size != 0 && (m_inflight_readbacks.empty() || InFlightReadbackTick(vaddr, vaddr + size) == 0) && !m_gpu_modified_ranges.Intersects(vaddr, size);
	}
	static inline uint64_t s_tresse_ecritures = 0;   // [tresse] fil d'execution seulement : un tampon ecrit par la carte

	// [rb-attrib] levier 45 : proprietaire de la page fautive (s26), imprime UNE fois par page.
	void   Aps5RbOwnerNote(uint64_t page, uint64_t vaddr, uint64_t size);
	void   Aps5RbOwnerTag(uint64_t cpu_address, uint8_t tag) { m_rb_owner_tag[cpu_address] = tag; }
	[[nodiscard]] bool IsRegionCpuDirty(uint64_t vaddr, uint64_t size) { return m_memory_tracker.IsRegionCpuModified(vaddr, size); }
	[[nodiscard]] BufferId RegisteredBuffer(uint64_t vaddr, uint64_t size) const {
		if (vaddr == 0 || !GuestRange {vaddr, size}.Valid()) return {};
		const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
		if (owner == nullptr || !*owner) return {};
		const auto* buffer = m_slot_buffers.try_get(*owner);
		return buffer != nullptr && !buffer->is_deleted && buffer->IsInBounds(vaddr, size) ? *owner : BufferId {};
	}
	void               RunGarbageCollector();
	[[nodiscard]] bool CommitWriteTicks();
	[[nodiscard]] bool TryReadMirroredGpuWrites(uint64_t vaddr, void* data, uint64_t size);
	void RequestFlushForReadbacks() noexcept {
		if ((m_device_address_hot != 0 &&
		     m_readback_count - m_device_address_hot < HotReadbackLifetime) ||
		    m_mirror_uses - m_mirror_flush_use < MirrorFlushLifetime) {
			m_flush_requested = true;
		}
	}
	void NoteDeviceAddressUse() noexcept {
		m_device_address_pending = true;
		if (m_device_address_hot != 0 &&
		    m_readback_count - m_device_address_hot < HotReadbackLifetime) {
			m_flush_requested = true;
		}
	}

private:
	friend struct BufferCacheTestAccess;

	bool IsBufferInvalid(BufferId id) const { return !id || m_slot_buffers[id].is_deleted; }

	using BufferMap = std::map<uint64_t, BufferId>;
	struct OverlapResult {
		BufferMap::iterator first;
		BufferMap::iterator last;
		uint64_t            begin;
		uint64_t            end;
		bool                has_stream_leap;
	};

	using PageTable = MultiLevelPageTable<BufferId, CACHING_PAGEBITS, 44, 20>;
	static_assert(CACHING_PAGESIZE == (uint64_t {1} << PageTable::kPageBits));
	void WriteDataBuffer(Buffer& buffer, uint64_t address, const void* source, uint64_t size);
	void TouchBuffer(const Buffer& buffer);
	[[nodiscard]] OverlapResult ResolveOverlaps(uint64_t vaddr, uint64_t size);
	void JoinOverlap(BufferId new_id, BufferId overlap_id, bool accumulate_stream_score);
	[[nodiscard]] BufferId CreateBuffer(uint64_t vaddr, uint64_t size);
	void                   Register(BufferId id);
	void Unregister(BufferId id);
	template <bool insert>
	void ChangeRegister(BufferId id);
	void DeleteBuffer(BufferId id);
	void DiscardGpuWrites(uint64_t vaddr, uint64_t size);
	void CollectStaleBuffers(uint64_t tick);
	[[nodiscard]] bool NoImageStartsAt(uint64_t vaddr) const noexcept;
	[[nodiscard]] bool SynchronizeBuffer(Buffer& buffer, uint64_t vaddr, uint64_t size,
	                                     bool is_written, bool is_texel_buffer);
	[[nodiscard]] vk::Buffer UploadCopies(Buffer& buffer, std::span<vk::BufferCopy> copies,
	                                      uint64_t total_size);
	void RecordBufferUpload(Buffer& buffer, std::span<const vk::BufferCopy> copies,
	                        vk::Buffer source);
	void               SynchronizeBuffers(std::span<Buffer* const>                       buffers,
	                                      std::span<const std::pair<uint64_t, uint64_t>> ranges);
	[[nodiscard]] bool SynchronizeBufferFromImage(Buffer& buffer, uint64_t vaddr, uint64_t size);
	template <bool async>
	[[nodiscard]] bool DownloadBufferMemory(Buffer& buffer, uint64_t vaddr, uint64_t size,
	                                       uint64_t pages_begin = 0, uint64_t pages_end = 0,
	                                       bool is_write = false);
	void               ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size);
	[[nodiscard]] uint64_t ReadAheadSize(const Buffer& buffer, uint64_t vaddr, uint64_t size) const;
	void ReadMemoryAsync(uint64_t vaddr, uint64_t size, bool is_write, bool guest_fault);
	void Aps5RbTDevant(int chemin, uint64_t tick, uint64_t known);   // [rb-t] v2
	[[nodiscard]] uint64_t InFlightReadbackTick(uint64_t begin, uint64_t end) const;
	void ReleaseReadback(uint64_t vaddr, uint64_t size, uint64_t pages_begin, uint64_t pages_end,
	                     uint64_t tick, bool is_write);
	struct ReadbackPublish;   // defini plus bas, avec les membres de readback
	[[nodiscard]] bool TryRegisterReadbackPublish(Common::UniqueFunction<void>&& publish, uint64_t tick,
	                                              uint64_t pages_begin, uint64_t pages_end,
	                                              bool is_write, uint64_t written_begin,
	                                              uint64_t written_end);
	void               FinishReadbackPublish(uint32_t gen);
	[[nodiscard]] bool ReadbackPublishFinished(uint32_t gen) const;
	[[nodiscard]] bool TryPublishReadbackLocally(uint64_t tick, uint64_t pages_begin,
	                                             uint64_t pages_end);
	struct CopyFeedback;
	std::unique_ptr<CopyFeedback> m_copy_feedback;
	size_t                        m_copy_feedback_entries = 0;
	void                          InvalidateCopyFeedback(uint64_t vaddr, uint64_t size) noexcept;
	[[nodiscard]] bool TryReadCopyFeedback(Buffer& buffer, uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool TryGuestReadFromFeedback(uint64_t vaddr, uint64_t size, bool is_write);
	// [A3 axe3 / fb-local] miroir atomique du contenu des slots de copie feedback, publie par le fil
	// de commande. L'invite s'en sert pour trancher SEULE, sans aller-retour, si une copie miroir peut
	// repondre a sa lecture. Levier 19 (defaut 0 : aucun cout, aucun chemin nouveau).
	// Invariants :
	//   - slot_seq[s] change a CHAQUE changement de contenu du slot s (avant ecrasement, apres
	//     remplissage, a l'effacement) ;
	//   - une entree ne vaut que si son seq vaut slot_seq[slot] AVANT et APRES la copie des octets ;
	//   - l'union des readbacks en vol n'est jamais sous-estimee : elle peut etre trop large, et un
	//     refus n'est jamais une faute, seulement un repli sur le chemin actuel.
	struct CopyFeedbackMirror final {
		static constexpr size_t kSlots   = 512;   // = CopyFeedback::SlotCount
		static constexpr size_t kEntries = 64;    // anneau des dernieres copies publiees
		struct Entry final {
			std::atomic<uint64_t> address {0};
			std::atomic<uint64_t> size {0};
			std::atomic<uint64_t> tick {0};
			std::atomic<uint64_t> epoch {0};
			std::atomic<uint32_t> slot {0};
			std::atomic<uint32_t> seq {0};   // 0 = entree vide
		};
		std::array<Entry, kEntries>               entries {};
		std::array<std::atomic<uint32_t>, kSlots> slot_seq {};
		std::atomic<uint32_t>                     cursor {0};
	};
	CopyFeedbackMirror  m_cf_mirror;
	std::atomic<size_t> m_cf_published {0};              // miroir amorce (au moins une entree publiee)
	std::atomic<CopyFeedback*> m_cf_feedback {nullptr};   // = m_copy_feedback, publie a la creation
	std::atomic<uint32_t> m_cf_inflight {0};              // readbacks en vol (garde rapide)
	std::atomic<uint64_t> m_cf_inflight_begin {UINT64_MAX};   // union, jamais sous-estimee
	std::atomic<uint64_t> m_cf_inflight_end {0};
	void PublishCopyFeedbackSlot(uint32_t slot, uint64_t address, uint64_t size, uint64_t tick,
	                             uint64_t epoch);
	void InvalidateCopyFeedbackSlot(uint32_t slot);
	void NoteInflightReadback(bool add, uint64_t begin, uint64_t end);
	[[nodiscard]] bool InflightReadbackOverlaps(uint64_t begin, uint64_t end) const;
	[[nodiscard]] int  TryGuestReadFromFeedbackLocal(uint64_t vaddr, uint64_t size, bool is_write);
	uint64_t m_protect_jobs = 0;
	[[nodiscard]] bool DownloadOnReadbackQueue(Buffer& buffer, std::span<const vk::BufferCopy> copies,
	                                           uint64_t total_size);
	void CollectDownloadCopies(const Buffer& buffer, uint64_t vaddr, uint64_t size,
	                           std::vector<vk::BufferCopy>& copies, uint64_t& total_size);
	struct ReadbackQueueRead;
	[[nodiscard]] bool StartReadbackQueueRead(const Buffer& buffer, uint64_t vaddr, uint64_t size,
	                                          uint64_t pages_begin, uint64_t pages_end,
	                                          ReadbackQueueRead& read, bool followers);
	struct GuestReadPage {
		uint64_t page = 0;
		uint64_t read = 0;
	};
	static constexpr size_t   MaxGuestReadPages     = 512;
	static constexpr uint64_t GuestReadPageLifetime = 16384;
	std::vector<GuestReadPage> m_guest_read_pages;
	uint64_t                   m_guest_reads = 0;
	void                       NoteGuestReadPages(uint64_t pages_begin, uint64_t pages_end);
	void FinishReadbackQueueRead(ReadbackQueueRead& read);
	struct ReadbackQueueSlot;
	void RecordReadbackCopy(ReadbackQueueSlot* slot, const ReadbackQueueRead& read);   // [nuit]
	struct ReadbackQueue;
	void AcbSubmitCopy(const ReadbackQueue& queue, uint64_t needed, uint64_t needed_c);   // [acb-q]
	void WaitReadbackQueueCopies(vk::Buffer buffer);
	void DrainHostCopies();
	void NoteWrite(uint64_t vaddr, uint64_t size) {
		if (m_copy_feedback_entries != 0) InvalidateCopyFeedback(vaddr, size);
		if (m_pending_writes.empty() || m_pending_writes.back() != std::pair {vaddr, size}) {
			m_pending_writes.emplace_back(vaddr, size);
			for (const auto& hot: m_readback_hot) {
				if (vaddr < hot.end && hot.begin < vaddr + size) {
					m_flush_requested = true;
					break;
				}
			}
		}
	}
	void NoteReadbackWait(uint64_t begin, uint64_t end, bool device_address, bool drained);
	[[nodiscard]] bool TakeFlushRequest();

	class WriteTicks {
	public:
		void Assign(uint64_t begin, uint64_t end, uint64_t tick);
		[[nodiscard]] uint64_t Latest(uint64_t begin, uint64_t end) const;
		[[nodiscard]] uint64_t MaxIgnoringGaps(uint64_t begin, uint64_t end) const;   // [guest-stale v2]
		template <typename F>
		void ForEach(uint64_t begin, uint64_t end, F&& function) const {   // [acb-q]
			for (auto o = m_ranges.Depart(begin); !m_ranges.Fini(o) && m_ranges.Debut(o) < end; m_ranges.Suivant(o)) {   // [nuit]
				if (m_ranges.Fin(o) > begin) {
					if constexpr (std::is_invocable_v<F, uint64_t, uint64_t, uint64_t>) {
						function(m_ranges.Tick(o), std::max(m_ranges.Debut(o), begin), std::min(m_ranges.Fin(o), end));
					} else {
						function(m_ranges.Tick(o));
					}
				}
			}
		}
		// [acb-q] resume par blocs : AcbNewest(adresse) >= tout tick range dans le bloc (les ticks ne font que croitre).
		void AcbBlocks() {
			m_fine.assign(static_cast<size_t>(AcbSpan >> FineShift), 0);
			m_coarse.assign(static_cast<size_t>(AcbSpan >> CoarseShift), 0);
		}
		// Appelle function(tick) pour les ecritures de [begin, end) dont le bloc depasse seuil() ; seuil() est relu a chaque bloc.
		template <typename S, typename F>
		void ForEachAbove(uint64_t begin, uint64_t end, S&& seuil, F&& function) const {
			if (m_fine.empty() || end > AcbSpan) { ForEach(begin, end, function); return; }
			while (begin < end) {
				const uint64_t coarse_end = std::min(end, ((begin >> CoarseShift) + 1) << CoarseShift);
				if (m_coarse[begin >> CoarseShift] <= seuil()) { begin = coarse_end; continue; }
				while (begin < coarse_end) {
					const uint64_t fine_end = std::min(coarse_end, ((begin >> FineShift) + 1) << FineShift);
					if (m_fine[begin >> FineShift] > seuil()) { ForEach(begin, fine_end, function); }
					begin = fine_end;
				}
			}
		}

	private:
		static constexpr uint64_t AcbSpan     = 1ull << 40u;
		static constexpr uint32_t FineShift   = 18;   // 256 Kio
		static constexpr uint32_t CoarseShift = 24;   // 16 Mio
		std::vector<uint64_t> m_fine, m_coarse;       // [acb-q] vides si le levier est a 0
		void AcbMark(uint64_t begin, uint64_t end, uint64_t tick) {
			if (m_fine.empty() || end > AcbSpan) { return; }
			for (uint64_t b = begin >> FineShift; b <= (end - 1) >> FineShift; b++) { m_fine[b] = std::max(m_fine[b], tick); }
			for (uint64_t b = begin >> CoarseShift; b <= (end - 1) >> CoarseShift; b++) { m_coarse[b] = std::max(m_coarse[b], tick); }
		}
		PlagesTicks m_ranges;   // [nuit] blocs contigus au lieu de std::map
		struct Recent {
			uint64_t begin = 0;
			uint64_t end   = 0;
			uint64_t tick  = 0;
		};
		std::array<Recent, 256> m_recent {};
	};
	GraphicContext&                                   m_graphics;
	CommandScheduler&                                 m_scheduler;
	RenderContext*                                    m_resources = nullptr;
	std::atomic<uint64_t>                             m_registration_epoch {1};
	std::unique_ptr<std::atomic<uint64_t>[]> m_region_registrations =
	    std::make_unique<std::atomic<uint64_t>[]>(TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE);
	std::vector<GuestRange> m_registration_spans;
	bool                    m_registration_spans_lost = true;
	FaultManager                                      m_fault_manager;
	Buffer                                            m_gds_buffer;
	Buffer                                            m_bda_pagetable_buffer;
	Common::SlotVector<Buffer>                        m_slot_buffers;
	std::unordered_map<uint64_t, uint8_t>             m_rb_owner_tag;   // [rb-attrib] createur par adresse invite (fil de commande)
	Common::LeastRecentlyUsedCache<BufferId, uint64_t> m_lru_cache;
	BufferMap                                         m_buffers;
	PageTable                                         m_page_table;
	RangeSet                                          m_gpu_modified_ranges;
	RangeSet                                          m_cp_labels;   // [cp-labels]
	uint32_t                                          m_cp_label_count = 0;
	struct DirtyPageMask {
		uint64_t                 page = UINT64_MAX;
		std::array<uint64_t, 64> bits {};
	};
	std::array<DirtyPageMask, 128> m_dirty_masks {};
	void NoteGpuModifiedChange(uint64_t vaddr, uint64_t size, bool dirty);
	std::array<RangeSet, 16>                          m_checked_color_metadata;
	RangeSet                                          m_released_ranges;
	bool                                              m_record_released = false;
	static constexpr size_t                           StaleRingSize = 32;
	std::array<std::atomic<uint64_t>, StaleRingSize * 2> m_stale_ring {};
	std::atomic<uint32_t>                             m_stale_ring_next {0};
	MemoryTracker                                     m_memory_tracker;
	uint64_t                                           m_gpu_write_generation = 0;
	WriteTicks                                        m_write_ticks;
	WriteTicks                                        m_upload_ticks;   // [acb-q] televersements CPU -> tampon
	bool                                              AcbRecopie(std::span<const std::pair<uint64_t, uint64_t>> plages);   // [acb-q]
	std::vector<std::pair<uint64_t, uint64_t>>        m_acb_plages;                // plages a recopier
	std::map<uint64_t, uint64_t>                      m_acb_recopiees;             // deja recopiees dans ce tick
	uint64_t                                          m_acb_recopie_tick = 0;
	std::vector<std::pair<uint64_t, uint64_t>>        m_acb_remarques;
	uint64_t                                          m_acb_table_tick = 0;   // [acb-q] derniere ecriture de la table BDA
	std::vector<std::pair<uint64_t, uint64_t>>        m_pending_writes;
	struct InFlightReadback {
		uint64_t begin = 0;
		uint64_t end   = 0;
		uint64_t tick  = 0;
		std::shared_ptr<std::atomic<bool>> published {};   // [rb-ticket] file de copie seulement (nul sinon)
	};
	std::vector<InFlightReadback>                     m_inflight_readbacks;
	// ---------------------------------------------------------------------------------------
	// [A3 axe1 v2 / rr-local] (levier slot 18) publication du telechargement GPU -> invite.
	//
	// UN SEUL mot atomique 64 bits porte la generation (partie haute) et l'etat (partie basse) :
	//     state = (gen << 32) | phase      phase 0 = libre, 1 = revendique, 2 = publie
	// Le fil de commande ecrit ses champs PUIS publie (gen << 32) | 0 en release : c'est le point
	// de visibilite du descripteur. L'invite et le fil des operations differees tentent alors le
	// CAS EXACT (gen << 32) | 0 -> (gen << 32) | 1 ; le gagnant publie puis ecrit (gen << 32) | 2
	// en release. Aucun drapeau separe : la generation et l'etat vivent dans le meme mot, donc une
	// generation perimee ne peut pas reussir un CAS sur un descripteur neuf (cf. le commentaire
	// detaille dans bufferCache.cpp).
	struct ReadbackPublish {
		Common::UniqueFunction<void> publish;      // invalidation du mapping + WriteBacking
		uint64_t                     tick        = 0;
		uint64_t                     pages_begin = 0;
		uint64_t                     pages_end   = 0;
		bool                         is_write    = false;
		std::atomic<uint64_t>        state {0};   // (gen << 32) | phase ; 0 = aucun descripteur
	};
	// Le stockage est unique et stable (membre) : seul le mot `state` publie le descripteur.
	// L'enregistrement est refuse tant que la generation courante n'a pas atteint la phase 2, ce
	// qui interdit d'ecraser les champs d'un descripteur encore en vol.
	std::unique_ptr<ReadbackPublish> m_rb_publish {std::make_unique<ReadbackPublish>()};
	uint64_t                                          m_device_address_tick    = 0;
	bool                                              m_device_address_pending = false;
	struct HotReadback {
		uint64_t begin    = 0;
		uint64_t end      = 0;
		uint64_t last_hit = 0;
	};
	static constexpr uint64_t HotReadbackLifetime = 4096;
	static constexpr size_t   MaxHotReadbacks     = 32;
	std::vector<HotReadback>  m_readback_hot;
	uint64_t                  m_readback_count = 0;
	uint64_t                  m_device_address_hot = 0;
	bool                      m_flush_requested    = false;
	static constexpr std::chrono::microseconds MinRequestedFlushInterval {1000};
	std::chrono::steady_clock::time_point      m_last_requested_flush {};
	uint64_t                                   m_flush_deferred_tick = 0;
	struct ReadbackQueue {
		vk::CommandPool         pool    = nullptr;
		vk::CommandBuffer       command = nullptr;
		vk::Fence               fence   = nullptr;
		std::unique_ptr<Buffer> staging;
	};
	ReadbackQueue m_readback;
	struct ReadbackQueueSlot {
		ReadbackQueue     queue;
		vk::Buffer        source = nullptr;
		bool              many = false;
		std::atomic<bool> busy {false};
	};
	// rb-fast : 8 slots au lieu de 4 (saturation = cause n5 de bascule vers le flush synchrone)
	// [gpu-pace] 16 slots ; a APS5_GPU_PACE=0 seuls les 8 premiers sont utilises (comportement d'origine).
	std::array<ReadbackQueueSlot, 16> m_readback_slots;
	// [gpu-pace] lecture au rythme de la carte (levier APS5_GPU_PACE, voir aps5GpuPace.h). Une entree = une
	// copie de pages servies sans attente ; publiee (WriteBacking) des que la carte a fini le tick `needed`,
	// toujours avant toute etiquette / EOP / fin de flip d'un tick >= needed (crochet PaceBefore).
	struct PaceEntry {
		ReadbackQueueSlot*                 slot = nullptr;
		std::vector<vk::BufferCopy>        copies;
		uint64_t                           buffer_address = 0;
		uint64_t                           total_size     = 0;
		uint64_t                           needed         = 0;
		uint64_t                           recorded       = 0;
		uint64_t                           pages_begin    = 0;
		uint64_t                           pages_end      = 0;
		uint64_t                           seq            = 0;
		bool                               submitted      = false;
		std::shared_ptr<std::atomic<bool>> published;
	};
	bool        PaceTryServe(const Buffer& buffer, uint64_t pages_begin, uint64_t pages_end);
	void        PaceSubmitEntryLocked(PaceEntry& entry);
	void        PacePublishEntryLocked(PaceEntry& entry);
	void        PacePublishUpTo(uint64_t tick);
	void        PacePublishReady();
	void        PaceSweep();   // fil de commande seulement
	static void PaceHookThunk(void* self, uint64_t tick);
	std::mutex                    m_pace_mutex;
	std::vector<PaceEntry>        m_pace_pending;
	std::vector<InFlightReadback> m_pace_published;   // a retirer de m_inflight_readbacks (fil de commande)
	std::vector<InFlightReadback> m_pace_inflight;    // fil de commande : lectures en vol qui sont des copies pace
	[[nodiscard]] bool            PaceOnlyInflight(uint64_t begin, uint64_t end) const;
	uint64_t                      m_pace_seq = 0;
	struct ReadbackQueueRead {
		ReadbackQueueSlot*                 slot = nullptr;
		std::vector<vk::BufferCopy>        copies;
		uint64_t                           buffer_address = 0;
		uint64_t                           total_size     = 0;
		uint64_t                           needed   = 0;
		uint64_t                           recorded = 0;
		bool                               acb      = false;   // [acb-q] attend un tick de la file async
		uint8_t                            classe   = 0;       // [acb-q-long] travail attendu (voir AcbLong)
		uint64_t                           page     = 0;
		uint64_t                           late_m   = 0;       // [acb-q] copie soumise plus tard (valeurs attendues)
		uint64_t                           late_c   = 0;
		bool                               late     = false;   // copie enregistree, soumise par le fil du jeu
		bool                               defer    = false;   // [nuit] enregistrement et soumission par le fil du jeu
		uint64_t                           prior    = 0;       // [acb-q] ecriture invitee en attente sur ces pages (0 = aucune)
		std::shared_ptr<std::atomic<bool>> published;
		struct Follower {
			uint64_t                    page           = 0;
			uint64_t                    buffer_address = 0;
			vk::Buffer                  source         = nullptr;
			std::vector<vk::BufferCopy> copies;
		};
		std::vector<Follower> followers;
	};
	struct MirrorLine {
		uint32_t slot       = 0;
		uint64_t tick       = 0;
		uint64_t dirty_tick = 0;
		uint64_t last_use   = 0;
	};
	static constexpr uint64_t MirrorLineSize      = 64;
	static constexpr uint64_t MirrorMaxRead       = 256;
	static constexpr uint32_t MaxMirrorLines      = 8192;
	static constexpr uint64_t MirrorFlushLifetime = 4096;
	void                      MarkMirrorLinesWritten(uint64_t vaddr, uint64_t size, uint64_t tick);
	void                      AddMirrorLine(uint64_t line);
	void                      RecordMirrorCopies(CommandBuffer& command);
	std::map<uint64_t, MirrorLine> m_mirror_lines;
	std::vector<uint64_t>          m_mirror_dirty;
	std::vector<uint32_t>          m_mirror_free_slots;
	std::unique_ptr<Buffer>        m_mirror;
	uint64_t                       m_mirror_uses      = 0;
	uint64_t                       m_mirror_flush_use = 0;
	StreamBuffer                                      m_staging_buffer;
	struct UploadBatch;
	bool                                              m_upload_batching   = false;
	uint64_t                                          m_upload_batch_tick = 0;
	struct UploadBatchBuffer {
		vk::Buffer        buffer;
		vk::DeviceAddress address = 0;
		uint32_t          count   = 0;
	};
	std::vector<UploadBatchBuffer>                    m_upload_batch_buffers;
	std::vector<vk::BufferCopy>                       m_upload_batch_copies;
	vk::PipelineLayout                                m_scatter_layout   = nullptr;
	vk::Pipeline                                      m_scatter_pipeline = nullptr;
	StreamBuffer                                      m_stream_buffer;
	StreamBuffer                                      m_download_buffer;
	StreamBuffer                                      m_device_buffer;
	TextureCache&                                     m_texture_cache;
	uint64_t                                          m_total_used_memory  = 0;
	uint64_t                                          m_register_epoch     = 0;
	uint64_t m_buffer_set_epoch = 0;
	std::unique_ptr<StreamBuffer> m_table_upload;
	struct ObtainMemo {
		uint64_t vaddr        = 0;
		uint64_t size         = 0;
		uint64_t buffer_epoch = 0;
		uint64_t cpu_epoch    = 0;
		uint64_t offset       = 0;
		BufferId id;
		bool texel = false;
	};
	struct PageMemo {
		uint64_t page           = UINT64_MAX;
		uint64_t buffer_epoch   = 0;
		uint64_t cpu_epoch      = 0;
		uint64_t buffer_address = 0;
		BufferId id;
		uint32_t clean = 0;
	};
	static constexpr uint32_t AllPageBits = (1u << (CACHING_PAGESIZE / TRACKER_PAGE_SIZE)) - 1u;
	struct WrittenMemo {
		uint64_t vaddr        = 0;
		uint64_t size         = 0;
		uint64_t buffer_epoch = 0;
		uint64_t cpu_epoch    = 0;
		uint64_t gpu_epoch    = 0;
		BufferId id;
	};
	struct StreamMemo {
		uint64_t vaddr            = 0;
		uint64_t size             = 0;
		uint64_t window           = UINT64_MAX;
		uint64_t lap              = 0;
		uint64_t write_generation = 0;
		uint64_t offset           = 0;
	};
	static constexpr size_t                                  StreamMemoSlots = 1024;
	bool                                                     m_stream_in_place = false;
	std::unique_ptr<std::array<StreamMemo, StreamMemoSlots>> m_stream_memo =
	    std::make_unique<std::array<StreamMemo, StreamMemoSlots>>();
	static constexpr size_t                                  ObtainMemoSlots = 4096;
	std::unique_ptr<std::array<ObtainMemo, ObtainMemoSlots>> m_obtain_memo =
	    std::make_unique<std::array<ObtainMemo, ObtainMemoSlots>>();
	static constexpr size_t                              PageMemoSlots = 4096;
	std::unique_ptr<std::array<PageMemo, PageMemoSlots>> m_page_memo =
	    std::make_unique<std::array<PageMemo, PageMemoSlots>>();
	static constexpr size_t                                    WrittenMemoSlots = 1024;
	std::unique_ptr<std::array<WrittenMemo, WrittenMemoSlots>> m_written_memo =
	    std::make_unique<std::array<WrittenMemo, WrittenMemoSlots>>();
	uint64_t m_trigger_gc_memory  = 1ull * 1024 * 1024 * 1024;
	uint64_t m_critical_gc_memory = 2ull * 1024 * 1024 * 1024;
	uint64_t m_gc_tick            = 0;
	void                                       NoteBufferRegions(const Buffer& buffer, bool insert);
	void                                       GrowRegionTables(uint64_t region);
	std::vector<uint32_t>                      m_region_buffer_count;
	std::vector<uint64_t>                      m_buffer_region_bits;
	std::vector<uint64_t>                      m_forced_region_bits;
	std::vector<uint64_t>                      m_region_forces;
	void AcbNoteUpload(uint64_t address, uint64_t bytes) noexcept;   // [acb-q]
	void AcbZoneFin();                                               // [acb-zone]
	WriteTicks            m_acb_lectures;       // [acb-lect] lectures graphiques des pages que la 2e file ecrit
	std::vector<uint64_t> m_acb_ecrites;        // [acb-lect] 1 bit par bloc de 64 Kio deja ecrit par la 2e file (1 Tio)
	void AcbLecteur(uint64_t vaddr, uint64_t size);
	void AcbAttendreLecteurs(uint64_t vaddr, uint64_t size);
	[[nodiscard]] std::optional<uint64_t> AcbPrive(uint64_t vaddr, uint64_t size);   // [acb-prive]
	std::atomic<uint32_t> m_acb_zone_sautes {0};
	void NoteUpload(uint64_t address, uint64_t bytes) noexcept {
		AcbNoteUpload(address, bytes);
		if (m_copy_feedback_entries != 0) InvalidateCopyFeedback(address, bytes);
	}
	std::vector<uint64_t>                      m_synced_region_epochs;
	std::vector<std::pair<uint64_t, uint64_t>> m_sync_regions;
	void CollectSpanBuffers(uint64_t span, uint64_t bytes, std::vector<Buffer*>& buffers,
	                        std::vector<std::pair<uint64_t, uint64_t>>& ranges);
	std::vector<Buffer*>                       m_span_buffers;
	std::vector<std::pair<uint64_t, uint64_t>> m_span_ranges;
	std::vector<std::vector<vk::BufferCopy>>   m_span_copies;
	std::vector<uint64_t>                      m_span_sizes;
	std::vector<std::pair<uint64_t, uint64_t>> m_sync_spans;
	struct SetChunk {
		std::vector<Buffer*>                       buffers;
		std::vector<std::pair<uint64_t, uint64_t>> ranges;
	};
	std::vector<std::pair<uint64_t, size_t>> m_set_visits;
	std::vector<SetChunk>                    m_set_chunks;
	uint32_t m_device_syncs     = 0;
	uint32_t m_device_sync_pass = 0;
	uint32_t m_device_full_pass = 0;
	bool     m_kept_pages       = false;
};


// [a1-trace] levier APS5_A1_TRACE (0 par defaut, 1 = actif) : instrumentation SEULE des
// binds en ecriture sur le tampon 0x248f84000..0x248f88000 et des lecteurs de 0x248f87004.
// Implemente dans bufferCache.cpp ; inerte a 0 (un getenv resolu une fois).
struct Aps5A1StageRef {
	const void* runtime;    // const Libs::Graphics::ShaderStageRuntime*
	const void* bindings;   // const Libs::Graphics::PreparedBindings*
};
__attribute__((visibility("hidden"))) extern "C" int  Aps5A1On(void);
__attribute__((visibility("hidden"))) extern "C" void Aps5A1NoteOp(const char* op, uint32_t indexed, uint32_t mesh, uint64_t count0,
                             uint64_t count1, uint64_t count2, uint64_t offset0,
                             const Aps5A1StageRef* stages, uint32_t stage_count);
__attribute__((visibility("hidden"))) extern "C" void Aps5A1ScanSpirv(uint64_t shader_hash, uint32_t stage, const uint32_t* words,
                                uint64_t word_count, const void* compiled_info);
__attribute__((visibility("hidden"))) extern "C" void Aps5A1NoteReader(uint64_t addr, uint64_t rip, const char* pile);
}

#endif
