#include "loader/demonsSoulsTitle.h"
#include "common/waitSite.h"   // [wait-site] levier 44
#include "common/threadLocalStorage.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "phaseProf.h"   // [boucle-perf v2] phase gc-pass

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/emulatorConfig.h"
#include "common/hackNotice.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/scout.h"
#include "graphics/host_gpu/bdaDirtyRegions.h"
#include "graphics/host_gpu/dirtyRing.h"   // [dirty-ring]
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/shader/recompiler/frontend/decode/RecordReach.h"
#include "graphics/shader/shaderBindings.h"
#include "kernel/memory.h"
#include "libs/errno.h"
#include "loader/demonsSoulsPageFree.h"

#include <atomic>
#include <span>
#include <bit>
#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>

extern "C" void Aps5ThreadProfStart();
extern "C" void Aps5FrameLatStart();
extern "C" void Aps5TuneStart();
extern "C" void Aps5AttentesStart();                     // [wait-prof]/[vp-prof], inerte a 0
extern "C" void Aps5SubmitWhyStart();                     // [submit-why], inerte a 0
extern "C" void Aps5WaitNoteFault();                     // [wait-prof], inerte a 0
extern "C" uint64_t Aps5WaitFaultBegin();                // [wait-prof], inerte a 0 (rend 0)
extern "C" void Aps5WaitFaultEnd(uint64_t t0, int kind); // 0 = pas d attente, 1 = fil GPU, 2 = fil invite
extern "C" void Aps5RbFbRefault(uint64_t page);           // [fb-local] meme page refautee < 1 ms
extern "C" void Aps5WaitFrame(uint64_t frame);           // fin d image, fil GPU
extern "C" uint64_t Aps5HfBegin();                          // [wait-prof], inerte a 0 (rend 0)
extern "C" void Aps5HfEnd(uint64_t t0);                      // [wait-prof], inerte a 0
extern "C" int Aps5FaultProfOn();
extern "C" void Aps5FpNotePage(uint64_t page);          // [fault-prof] pages distinctes par image
extern "C" void Aps5FpNoteOrphan(int watched);         // [fault-prof] fautes orphelines
extern "C" int  Aps5TuneGet(int slot);                // [orphan-restore] levier 28
extern "C" uint64_t Aps5FpNow();                           // [fault-prof]
extern "C" void Aps5FpTally(int step, uint64_t t0);        // [fault-prof]

namespace {
uint32_t BdaSwitch(const char* name, uint32_t fallback) {
	const char* value = std::getenv(name);
	return value != nullptr && value[0] != 0 ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : fallback;
}
uint32_t BdaRegionsMode() {
	static const uint32_t mode = BdaSwitch("ARCH_BDA_REGIONS", Loader::DemonsSoulsTitle::IsSupportedGame() ? 1u : 0u);
	return mode;
}
uint32_t BdaDirtyRegionsMode() {
	static const uint32_t mode = BdaSwitch("ARCH_BDA_DIRTY_REGIONS", 1);
	return mode;
}
}

namespace Libs::Graphics {
namespace {
// Levier APS5_FAULT_FAM2 (liaison\fault-fam2.txt), 0 par defaut : inerte.
constexpr int kFam2Slots = 8192;
constexpr int kFam2Rips  = 512;
struct Fam2Slot {
	std::atomic<uint64_t> page {0};
	std::atomic<uint64_t> count {0};
	std::atomic<uint32_t> mask {0};   // 1 buffer, 2 texture, 4 image
};
struct Fam2Rip {
	std::atomic<uint64_t> rip {0};
	std::atomic<uint32_t> is_game {0};
};
Fam2Slot              g_fam2[kFam2Slots];
Fam2Rip               g_fam2_rips[kFam2Rips];
std::atomic<uint64_t> g_fam2_game {0};
} // namespace

int Fam2On() {
	static const int on = [] {
		const char* dir = std::getenv("APS5_LEVER_DIR");
		if (dir != nullptr) {
			char path[512] = {};
			std::snprintf(path, sizeof(path), "%s\\fault-fam2.txt", dir);
			if (FILE* file = std::fopen(path, "r")) {
				char         buf[16] = {};
				const size_t n       = std::fread(buf, 1, sizeof(buf) - 1, file);
				std::fclose(file);
				if (n > 0) { return std::atoi(buf); }
			}
		}
		const char* v = std::getenv("APS5_FAULT_FAM2");
		return v != nullptr ? std::atoi(v) : 0;
	}();
	return on;
}

Fam2Slot* Fam2Find(uint64_t page, bool insert) {
	const uint64_t start = ((page >> 12) * 0x9E3779B97F4A7C15ull >> 51) & (kFam2Slots - 1);
	for (int i = 0; i < 32; ++i) {
		Fam2Slot&      s   = g_fam2[(start + i) & (kFam2Slots - 1)];
		const uint64_t cur = s.page.load(std::memory_order_relaxed);
		if (cur == page) { return &s; }
		if (cur == 0 && insert) {
			uint64_t expected = 0;
			if (s.page.compare_exchange_strong(expected, page, std::memory_order_relaxed)) { return &s; }
			if (expected == page) { return &s; }
		}
	}
	return nullptr;
}

bool Fam2RipIsGame(uint64_t rip) {
	const uint64_t start = ((rip >> 2) * 0x9E3779B97F4A7C15ull >> 55) & (kFam2Rips - 1);
	for (int i = 0; i < 16; ++i) {
		Fam2Rip&       r   = g_fam2_rips[(start + i) & (kFam2Rips - 1)];
		const uint64_t cur = r.rip.load(std::memory_order_relaxed);
		if (cur == rip) { return r.is_game.load(std::memory_order_relaxed) != 0; }
		if (cur == 0) {
			uint64_t expected = 0;
			if (!r.rip.compare_exchange_strong(expected, rip, std::memory_order_relaxed)) { continue; }
			bool    game   = false;
			HMODULE module = nullptr;
			if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			                       reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(rip)), &module) && module != nullptr) {
				wchar_t path[MAX_PATH] = {};
				if (GetModuleFileNameW(module, path, MAX_PATH) > 0) {
					const wchar_t* name = wcsrchr(path, L'\\');
					name                = name != nullptr ? name + 1 : path;
					game                = _wcsicmp(name, L"DSRemake.exe") == 0;
				}
			}
			r.is_game.store(game ? 1u : 2u, std::memory_order_relaxed);
			return game;
		}
	}
	return false;
}

void NoteFam2Fault(uint64_t rip, uint64_t address, bool write) {
	if (!write || !Fam2On()) { return; }
	if (!Fam2RipIsGame(rip)) { return; }
	g_fam2_game.fetch_add(1, std::memory_order_relaxed);
	if (Fam2Slot* s = Fam2Find(address & ~static_cast<uint64_t>(0xFFF), true)) { s->count.fetch_add(1, std::memory_order_relaxed); }
}

void NoteFam2Mask(uint64_t vaddr, unsigned mask) {
	if (!Fam2On() || mask == 0) { return; }
	if (Fam2Slot* s = Fam2Find(vaddr & ~static_cast<uint64_t>(0xFFF), true)) { s->mask.fetch_or(mask, std::memory_order_relaxed); }
}

void DumpFam2Pages(int top) {
	if (!Fam2On()) { return; }
	static std::atomic<int> calls {0};
	if ((calls.fetch_add(1, std::memory_order_relaxed) % 20) != 0) { return; }   // ~1 dump toutes les 100 s
	struct Row { uint64_t page; uint64_t count; unsigned mask; };
	std::vector<Row> rows;
	rows.reserve(kFam2Slots);
	for (int i = 0; i < kFam2Slots; ++i) {
		const uint64_t page  = g_fam2[i].page.load(std::memory_order_relaxed);
		const uint64_t count = g_fam2[i].count.load(std::memory_order_relaxed);
		if (page != 0 && count != 0) { rows.push_back(Row {page, count, g_fam2[i].mask.load(std::memory_order_relaxed)}); }
	}
	std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.count > b.count; });
	std::fprintf(stderr, "[fautes-fam2] total=%llu pages=%zu (ecritures dont le rip est dans DSRemake.exe)\n",
	             static_cast<unsigned long long>(g_fam2_game.load(std::memory_order_relaxed)), rows.size());
	const int n = top > 0 && top < static_cast<int>(rows.size()) ? top : static_cast<int>(rows.size());
	for (int i = 0; i < n; ++i) {
		const Row& r = rows[static_cast<size_t>(i)];
		std::fprintf(stderr, "[fautes-fam2] %2d page=0x%012llx n=%llu cache=%s%s%s\n", i + 1,
		             static_cast<unsigned long long>(r.page), static_cast<unsigned long long>(r.count),
		             (r.mask & 1u) != 0 ? "buffer" : "-", (r.mask & 2u) != 0 ? "+texture" : "",
		             (r.mask & 4u) != 0 ? "+image" : "");
	}
}

namespace {

constexpr uint64_t VsharpBaseReach = uint64_t {32} << 20u;

}

RenderContext::RenderContext(GraphicContext& graphics, const std::filesystem::path& shader_store)
    : m_graphics(graphics), m_render_executor(*this),
      m_command_scheduler(*this, graphics,
                          (Config::GpuPipelineStages() & Config::GPU_PIPELINE_RECORDING) != 0),
      m_descriptor_heap(graphics, m_command_scheduler.GetMasterSemaphore()),
      m_sampler_cache(graphics),
      m_buffer_cache(graphics, m_command_scheduler, m_page_manager, m_texture_cache, this),
      m_texture_cache(graphics, m_command_scheduler, m_page_manager, m_buffer_cache),
      m_image_heap(*this, m_page_manager), m_pipeline_cache(graphics, &m_image_heap, shader_store) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_ray_tracing = std::make_unique<RayTracing>(*this);
}

RenderContext::~RenderContext() {
	ShutdownGpu();
	m_command_scheduler.Shutdown();
}

void RenderContext::InitializeGpu(VideoOut::VideoOutDriver* video_out) {
	EXIT_IF(m_gpu != nullptr);
	Aps5ThreadProfStart();   // [thread-prof] levier APS5_THREAD_PROF, inerte a 0
	Aps5FrameLatStart();      // [frame-lat] levier APS5_FRAME_LAT, inerte a 0
	Aps5TuneStart();          // [tune] leviers en direct, inerte sans APS5_TUNE_FILE
	Aps5AttentesStart();      // [wait-prof]/[vp-prof] APS5_WAIT_PROF / APS5_VP_PROF, inertes a 0
	Aps5SubmitWhyStart();     // [submit-why] etiquetage des soumissions, inerte a 0
	m_video_out = video_out;
	m_gpu       = std::make_unique<GuestGpu>(*this);
}

void RenderContext::ShutdownGpu() {
	if (m_gpu != nullptr) {
		m_gpu->Shutdown();
		m_gpu.reset();
	}
	if (m_video_out != nullptr) {
		if (m_command_scheduler.Active()) {
			m_command_scheduler.Finish();
		}
		m_command_scheduler.DrainPriorityOperations();
		m_video_out = nullptr;
	}
}

GuestGpu& RenderContext::GetGpu() const {
	EXIT_IF(m_gpu == nullptr);
	return *m_gpu;
}

VideoOut::VideoOutDriver& RenderContext::GetVideoOut() const {
	EXIT_IF(m_video_out == nullptr);
	return *m_video_out;
}

extern "C" void Aps5ReadFaultStackNote(uint64_t fault_vaddr);   // ArchShim ThreadDump.cpp, levier 44

bool RenderContext::HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept {
	// [dirty-ring] compteur fautes/image (une addition relaxee). Toujours actif : c'est la
	// reference des deux bras du levier, il ne doit pas dependre du levier.
	Aps5DirtyRingNoteFault();
	// [A3 axe3 / fb-local] signature de la boucle "faute -> fb-local repond -> faute" : la meme
	// page refautee en moins de 1 ms. Deux atomiques par faute, inerte tant que le levier est a 0.
	Aps5RbFbRefault(fault_vaddr >> 12);
	const uint64_t hf_t0 = Aps5HfBegin();   // [wait-prof] duree du handler, inerte a 0
	struct HfScope {
		uint64_t t0;
		~HfScope() { Aps5HfEnd(t0); }
	} hf_scope {hf_t0};
	struct LockProfFault {   // [lock-prof] les attentes de verrou de ce fil comptent "en faute" ; inerte a 0
		LockProfFault() noexcept { ::Libs::Graphics::Aps5LockProf::t_in_fault++; }
		~LockProfFault() { ::Libs::Graphics::Aps5LockProf::t_in_fault--; }
	} lock_prof_fault;
	Aps5WaitNoteFault();   // [wait-prof] 1 fetch_add relaxe, inerte a 0
	Aps5FpNotePage(fault_vaddr >> 12);   // [fault-prof] pages distinctes par image
	// [fault-prof] chronometre par etape : 0 resolve, 1 wait, 2 cache, 3 tex, 4 img, 5 strict, 6 read
	const bool fp    = Aps5FaultProfOn() != 0;
	uint64_t   fp_t0 = fp ? Aps5FpNow() : 0;
	constexpr uint64_t fault_size = 1;
	if (access == PageFaultAccess::Execute && LibKernel::Memory::IsGuestExecutable(fault_vaddr) &&
	    m_page_manager.AllowExecute(fault_vaddr)) {
		return true;
	}
	if (!IsMapped(fault_vaddr, fault_size)) {
		if (!GuestRange {fault_vaddr, fault_size}.Valid() || !m_page_manager.IsWatched(fault_vaddr)) {
			return false;
		}
	}
	if (fp) { Aps5FpTally(0, fp_t0); fp_t0 = Aps5FpNow(); }
	const bool written_back = WaitWriteBacks(fault_vaddr, fault_size);
	if (fp) { Aps5FpTally(1, fp_t0); fp_t0 = Aps5FpNow(); }
	if (written_back) {
		return true;
	}
	if (access == PageFaultAccess::Write && GuestGpu::IsGpuThread()) {
		m_bda_generation++;
	}
	if (access == PageFaultAccess::Write) {
		if (Fam2On()) {
			const unsigned mask = (m_buffer_cache.IsRegionRegistered(fault_vaddr, fault_size) ? 1u : 0u) |
			                      (m_texture_cache.HasGpuWrittenImages(fault_vaddr, fault_size) ? 2u : 0u) |
			                      (m_texture_cache.HasImageStartingAt(fault_vaddr) ? 4u : 0u);
			NoteFam2Mask(fault_vaddr, mask);
		}
		// [orphan-restore] levier 28 : portage de PageManager::RestoreIfUnwatched de ArchGPU
		// (pageManager.cpp:552, code GPL-2 d'InoriRus, credit en tete de fichier). Une faute sur
		// une page encore protegee alors qu'AUCUN cache ne la surveille : on rend les droits
		// invites et on sort, au lieu de payer le handler complet a chaque ecriture.
		const bool watched = m_page_manager.IsWatched(fault_vaddr);
		Aps5FpNoteOrphan(watched ? 1 : 0);
		Libs::Graphics::ProtOrigin::NoteFault(fault_vaddr / TRACKER_PAGE_SIZE);   // [prot-origin]
		Libs::Graphics::ProtOrigin::NoteFaultProtection(fault_vaddr);            // [vp-wrap-fault]
		// [invalide-16k] levier APS5_INVALIDATE_WIN16 (slot 39) : portage de
		// GpuResourceManager::TryInvalidateCpuWriteWindow (ArchGPU gpuResourceManager.cpp:55-84). Une faute
		// d'ecriture invalide la fenetre de 16 Kio qui la contient d'un seul coup (un ChangeState, une
		// protection pour 4 pages) au lieu de la seule page fautive. Les gardes (plage mappee, region
		// unique, rien de GPU-modifie, aucune image GPU-ecrite qui aliaserait la fenetre) sont celles de
		// la reference ; hors de ces gardes le chemin d'origine reprend, inchange.
		if (Aps5TuneGet(39) != 0) {
			uint64_t fenetre = 0;
			if (m_buffer_cache.TryInvalidateCpuWriteWindow(fault_vaddr, &fenetre)) {
				m_texture_cache.InvalidateMemory(fenetre, 4 * TRACKER_PAGE_SIZE);
				m_image_heap.InvalidateMemory(fenetre, 4 * TRACKER_PAGE_SIZE);
				m_strict_watch.InvalidateMemory(fenetre, 4 * TRACKER_PAGE_SIZE);
				return true;
			}
		}
		// [restore-unwatched] levier APS5_RESTORE_UNWATCHED (slot 38) : nom propre du chemin du levier 28
		// (portage de PageManager::RestoreIfUnwatched, ArchGPU pageManager.cpp:552). Aucun changement de
		// comportement : les deux slots commandent le meme test.
		if (!watched && (Aps5TuneGet(28) != 0 || Aps5TuneGet(38) != 0)) {
			m_page_manager.ReapplyProtection(Common::AlignDown(fault_vaddr, TRACKER_PAGE_SIZE), TRACKER_PAGE_SIZE);
			return true;
		}
		m_buffer_cache.InvalidateFaultedPage(fault_vaddr);
		if (fp) { Aps5FpTally(2, fp_t0); fp_t0 = Aps5FpNow(); }
		m_texture_cache.InvalidateMemory(fault_vaddr, fault_size);
		if (fp) { Aps5FpTally(3, fp_t0); fp_t0 = Aps5FpNow(); }
		m_image_heap.InvalidateMemory(fault_vaddr, fault_size);
		if (fp) { Aps5FpTally(4, fp_t0); fp_t0 = Aps5FpNow(); }
		m_strict_watch.InvalidateMemory(fault_vaddr, fault_size);
		if (fp) { Aps5FpTally(5, fp_t0); fp_t0 = Aps5FpNow(); }
	} else {
		Aps5ReadbackCaller(26);
		if (GuestGpu::IsGpuThread()) { Aps5ReadFaultStackNote(fault_vaddr); }   // [faute-pile] levier 44
		m_buffer_cache.ReadMemory(fault_vaddr, fault_size, false, true);
		Aps5ReadbackCaller(0);
		m_texture_cache.FlushLazyReadback(fault_vaddr, fault_size);
		if (fp) { Aps5FpTally(6, fp_t0); fp_t0 = Aps5FpNow(); }
	}
	return true;
}
namespace {
std::atomic<std::uint64_t> g_aps5_hw_calls {0};
std::atomic<std::uint64_t> g_aps5_hw_pages {0};
}

bool RenderContext::PreResolveHostWrite(uint64_t begin, uint64_t end) noexcept {
	if (begin >= end) return false;
	constexpr uint64_t page_size = 4096;
	const uint64_t     first     = begin - (begin % page_size);
	const uint64_t     last      = end % page_size == 0 ? end : end - (end % page_size) + page_size;
	std::uint64_t      pages     = 0;
	bool               any       = false;
	for (uint64_t page = first; page < last; page += page_size) {
		if (!m_page_manager.IsWatched(page)) continue;
		++pages;
		HandleFault(PageFaultAccess::Write, page);
		any = true;
	}
	if (any) {
		g_aps5_hw_calls.fetch_add(1, std::memory_order_relaxed);
		g_aps5_hw_pages.fetch_add(pages, std::memory_order_relaxed);
	}
	return any;
}
std::uint64_t Aps5HostWriteCalls() noexcept { return g_aps5_hw_calls.load(std::memory_order_relaxed); }
std::uint64_t Aps5HostWritePages() noexcept { return g_aps5_hw_pages.load(std::memory_order_relaxed); }


bool RenderContext::WaitWriteBacks(uint64_t vaddr, uint64_t size) {
	const auto tick = m_texture_cache.WriteBackTick(vaddr, size);
	if (tick == 0) {
		return false;
	}
	// [wait-prof] kind : 0 = aucun blocage, 1 = fil GPU (Wait direct), 2 = fil invite
	// (SendCommandSync : le fil bloque sur done.acquire() le temps que le fil GPU execute Wait).
	const bool     gpu_thread = GuestGpu::IsGpuThread();
	const bool     will_wait  = gpu_thread || tick == m_command_scheduler.CurrentTick();
	const uint64_t wait_t0    = Aps5WaitFaultBegin();
	if (gpu_thread) {
		{
			Common::WaitSiteScope wait_site(15);   // [wait-site] levier 44
			m_command_scheduler.Wait(tick);
		}
	} else if (will_wait) {
		{
			Common::WaitSiteScope wait_site(16);   // [wait-site] levier 44
			GetGpu().SendCommandSync([this, tick] { m_command_scheduler.Wait(tick); });
		}
	}
	m_command_scheduler.WaitPriorityOperations(tick);
	Aps5WaitFaultEnd(wait_t0, will_wait ? (gpu_thread ? 1 : 2) : 0);
	return true;
}

void RenderContext::WriteFromCompletion(void* destination, const void* data,
                                        uint64_t size) noexcept {
	const auto vaddr = reinterpret_cast<uint64_t>(destination);
	if (GuestRange {vaddr, size}.Valid() && LibKernel::Memory::TryWriteBacking(vaddr, data, size)) {
		const auto page_size = TRACKER_PAGE_SIZE;
		for (auto page = vaddr & ~(page_size - 1); page < vaddr + size; page += page_size) {
			if (m_page_manager.IsWatched(page)) {
				m_buffer_cache.InvalidateUnlessGpuModified(vaddr, size);
				m_texture_cache.InvalidateMemory(vaddr, size);
				m_image_heap.InvalidateMemory(vaddr, size);
				break;
			}
		}
		return;
	}
	if (size == sizeof(uint32_t)) {
		uint32_t value = 0;
		std::memcpy(&value, data, sizeof(value));
		*static_cast<volatile uint32_t*>(destination) = value;
	} else if (size == sizeof(uint64_t)) {
		uint64_t value = 0;
		std::memcpy(&value, data, sizeof(value));
		*static_cast<volatile uint64_t*>(destination) = value;
	} else {
		std::memcpy(destination, data, size);
	}
	LibKernel::Memory::NoteEmulatorWrite(vaddr, size);
}

void RenderContext::WriteQwordsFromCompletion(void* destination, const uint64_t* values,
                                              uint32_t count, uint64_t stride) noexcept {
	const auto vaddr = reinterpret_cast<uint64_t>(destination);
	if (count == 0) {
		return;
	}
	const auto size = uint64_t {count - 1u} * stride + sizeof(uint64_t);
	if (GuestRange {vaddr, size}.Valid() &&
	    LibKernel::Memory::TryWriteBackingQwords(vaddr, values, count, stride)) {
		for (uint32_t i = 0; i < count; i++) {
			const auto address = vaddr + i * stride;
			if (m_page_manager.IsWatched(address & ~(TRACKER_PAGE_SIZE - 1))) {
				m_buffer_cache.InvalidateUnlessGpuModified(address, sizeof(uint64_t));
				m_texture_cache.InvalidateMemory(address, sizeof(uint64_t));
				m_image_heap.InvalidateMemory(address, sizeof(uint64_t));
			}
		}
		return;
	}
	for (uint32_t i = count; i-- > 0;) {
		WriteFromCompletion(static_cast<uint8_t*>(destination) + i * stride, &values[i],
		                    sizeof(uint64_t));
	}
}

void RenderContext::PrepareGpuWrite(const void* destination, uint64_t size) noexcept {
	const auto vaddr     = reinterpret_cast<uint64_t>(destination);
	const auto page_size = TRACKER_PAGE_SIZE;
	if (size == 0 || !GuestRange {vaddr, size}.Valid()) {
		return;
	}
	for (auto page = vaddr & ~(page_size - 1); page < vaddr + size; page += page_size) {
		if (m_page_manager.IsWatched(page)) {
			(void)HandleFault(PageFaultAccess::Write, std::max(page, vaddr));
		}
	}
}

bool RenderContext::WriteAroundGpuWrites(void* destination, const void* data, uint64_t size) {
	const auto vaddr = reinterpret_cast<uint64_t>(destination);
	if (size == 0 || !GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	if (m_texture_cache.IsRegionGpuModified(vaddr, size)) {
		if (!m_buffer_cache.WriteAroundGpuWrites(vaddr, data, size)) {
			return false;
		}
		m_texture_cache.InvalidateMemory(vaddr, size);
		return true;
	}
	return m_buffer_cache.WriteAroundGpuWrites(vaddr, data, size);
}

bool RenderContext::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	(void)WaitWriteBacks(vaddr, size);
	if (!IsMapped(vaddr, size)) {
		return false;
	}
	m_buffer_cache.InvalidateMemory(vaddr, size);
	m_texture_cache.InvalidateMemory(vaddr, size);
	m_image_heap.InvalidateMemory(vaddr, size);
	m_strict_watch.InvalidateMemory(vaddr, size);
	return true;
}

bool RenderContext::InvalidateMemoryForWrite(uint64_t vaddr, uint64_t size) {
	(void)WaitWriteBacks(vaddr, size);
	if (!IsMapped(vaddr, size)) {
		return false;
	}
	m_buffer_cache.InvalidateMemoryForWrite(vaddr, size);
	m_texture_cache.InvalidateMemory(vaddr, size);
	m_image_heap.InvalidateMemory(vaddr, size);
	m_strict_watch.InvalidateMemory(vaddr, size);
	return true;
}

void RenderContext::MappedRanges(uint64_t vaddr, uint64_t size, RangeSet& out) const {
	std::shared_lock lock(m_mapped_ranges_mutex);
	m_mapped_ranges.ForEachInRange(vaddr, size, [&](uint64_t begin, uint64_t end) { out.Add(begin, end - begin); });
}

void RenderContext::FreedByGame(uint64_t vaddr, uint64_t size) {
	static const uint32_t mode = [] {
		const char* value = std::getenv("ARCH_ENGINE_FREE_BUFFERS");
		return value != nullptr && (value[0] == '0' || value[0] == '2') ? static_cast<uint32_t>(value[0] - '0') : 1u;
	}();
	if (mode == 0 || m_gpu == nullptr || m_gpu->IsStopping() || !GuestRange {vaddr, size}.Valid()) return;
	m_gpu->SendCommand([this, vaddr, size] {
		if (!IsMapped(vaddr, size)) return;
		const auto start = std::chrono::steady_clock::now();
		static BufferCache::FreeBlockSplits splits;
		static uint64_t                     blocks = 0, bytes = 0, let_go = 0, ns = 0, max_ns = 0;
		static auto                         next = start + std::chrono::seconds(30);
		const auto                          lists = splits.lists;
		const auto freed = m_buffer_cache.DropFreedRange(vaddr, size, mode != 2, &Loader::DemonsSoulsPageFree::FreeBlocksIn, &splits);
		const auto took  = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
		ns += took;
		max_ns = std::max(max_ns, took);
		if (freed != 0) {
			blocks++;
			bytes += size;
			let_go += freed;
		}
		if ((freed == 0 && splits.lists == lists) || start < next) return;
		std::printf("Engine frees: %llu freed blocks (%.0f MiB) had buffers over them: %.0f MiB of buffers let go (%.0f MiB cut off "
		            "buffers over other free blocks too, the allocator's lists read %llu times), %.1f ms on the GPU thread (at most "
		            "%.2f ms a block) (ARCH_ENGINE_FREE_BUFFERS)\n",
		            static_cast<unsigned long long>(blocks), static_cast<double>(bytes) / 1048576.0,
		            static_cast<double>(let_go) / 1048576.0, static_cast<double>(splits.cut) / 1048576.0,
		            static_cast<unsigned long long>(splits.lists), static_cast<double>(ns) / 1e6,
		            static_cast<double>(max_ns) / 1e6);
		std::fflush(stdout);
		blocks = bytes = let_go = ns = max_ns = 0;
		splits = {};
		next   = start + std::chrono::seconds(30);
	});
}

bool RenderContext::IsMapped(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Contains(vaddr, size);
}

uint64_t RenderContext::MappedRangesVersion() const noexcept {
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges_version;
}

bool RenderContext::UnmappedSince(uint64_t version, uint64_t vaddr, uint64_t size) const {
	std::shared_lock lock(m_mapped_ranges_mutex);
	if (version == m_mapped_ranges_version) {
		return false;
	}
	if (version < m_unmap_log_floor) {
		return true;
	}
	for (auto it = m_unmap_log.rbegin(); it != m_unmap_log.rend() && it->version > version; ++it) {
		if (vaddr < it->vaddr + it->size && it->vaddr < vaddr + size) {
			return true;
		}
	}
	return false;
}

void RenderContext::MapMemory(uint64_t vaddr, uint64_t size) {
	{
		std::lock_guard lock(m_mapped_ranges_mutex);
		m_mapped_ranges.Add(vaddr, size);
		if (size != 0 && m_buffer_cache.IsRegionRegistered(vaddr, size)) NoteBdaSpan(vaddr, size);
		m_mapped_ranges_version++;
		m_mapping_epoch.store(m_mapped_ranges_version, std::memory_order_release);
		m_bda_mapped_since_sync.emplace_back(vaddr, size);
	}
	if (m_texture_cache.HasPartialCandidates() ||
	    (TextureCache::RefreshMappedTextures() && size != 0 && m_texture_cache.IsRegionRegistered(vaddr, size))) {   // [map-tex]
		const auto map = [this, vaddr, size] { m_texture_cache.MapMemory(vaddr, size); };
		if (m_gpu == nullptr || m_gpu->IsStopping()) {
			map();
		} else {
			m_gpu->SendUrgentCommandSync(map);
		}
	}
}

void RenderContext::UnmapMemory(uint64_t vaddr, uint64_t size) {
	if (CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported memory unmap from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	const auto unmap = [this, vaddr, size] {
		// [vp-arch] adapte de ArchGPU (GPL-2.0-only), commit 30f04f7b. La plage est demappee juste
		// apres : les protections RW de ses pages n'ont pas besoin d'etre reposees une plage a la
		// fois (PageManager::SetUnmappingRange). Le levier (slot 15, bit 2) et la garde "aucun
		// watcher de lecture sur la plage" sont dans SetUnmappingRange : a 0, rien n'est arme.
		const uint64_t vp_arch_end = (size == 0 || vaddr > UINT64_MAX - size) ? 0 : vaddr + size;
		struct VpArchUnmapping {
			VpArchUnmapping(uint64_t begin, uint64_t end, PageManager& pages) noexcept:
			    m_pages(pages), m_begin(begin), m_end(end) {
				m_pages.SetUnmappingRange(m_begin, m_end);
			}
			~VpArchUnmapping() { m_pages.SetUnmappingRange(0, 0); }
			VpArchUnmapping(const VpArchUnmapping&)            = delete;
			VpArchUnmapping& operator=(const VpArchUnmapping&) = delete;
			PageManager& m_pages;
			uint64_t     m_begin = 0;
			uint64_t     m_end   = 0;
		} vp_arch_unmapping {vaddr, vp_arch_end, m_page_manager};
		if (m_command_scheduler.Active()) {
			m_command_scheduler.PopPendingOperations();
		}
		const bool drain = m_command_scheduler.Active() &&
		                   (m_buffer_cache.IsRegionGpuModified(vaddr, size) ||
		                    m_texture_cache.HasGpuWrittenImages(vaddr, size) ||
		                    m_command_scheduler.HasPendingGuestOperations(vaddr, size));
		if (drain) {
			const auto tick = m_command_scheduler.CurrentTick();
			m_command_scheduler.Finish();
			m_command_scheduler.WaitPriorityOperations(tick);
		}
		const bool registered = size != 0 && m_buffer_cache.IsRegionRegistered(vaddr, size);
		m_buffer_cache.InvalidateMemory(vaddr, size);
		if (registered) {
			m_buffer_cache.DeleteUnmappedBuffers(vaddr, size);
			m_buffer_cache.SplitUnmappedBuffers(vaddr, size);
		}
		m_texture_cache.UnmapMemory(vaddr, size);
		m_image_heap.UnmapMemory(vaddr, size);
		m_strict_watch.UnmapMemory(vaddr, size);
		m_occlusion_queries.OnUnmap(vaddr, size);
		if (size != 0 && vaddr <= UINT64_MAX - size) {
			m_guest_bvh_memory.erase(m_guest_bvh_memory.lower_bound(vaddr), m_guest_bvh_memory.lower_bound(vaddr + size));
			std::erase_if(m_hle_tlases, [&](const HleTlas& tlas) { return tlas.header >= vaddr && tlas.header - vaddr < size; });
		}
		std::lock_guard lock(m_mapped_ranges_mutex);
		m_mapped_ranges.Subtract(vaddr, size);
		if (registered) NoteBdaSpan(vaddr, size);
		m_mapped_ranges_version++;
		m_mapping_epoch.store(m_mapped_ranges_version, std::memory_order_release);
		if (m_unmap_log.size() >= 4096) {
			m_unmap_log_floor = m_unmap_log.front().version;
			m_unmap_log.pop_front();
		}
		m_unmap_log.push_back({m_mapped_ranges_version, vaddr, size});
	};
	if (m_gpu == nullptr || m_gpu->IsStopping()) {
		unmap();
		return;
	}
	m_gpu->SendUrgentCommandSync(unmap);
}

void RenderContext::CacheDmaBases(const ShaderStageRuntime& runtime) {
	const auto&      program   = runtime.module->info;
	const auto&      user_data = runtime.resources->user_data;
	std::shared_lock lock(m_mapped_ranges_mutex);

	const auto cache_after = [&](const std::array<uint32_t, 2>& pair, uint64_t window,
	                             bool contiguous) {
		const auto [low_reg, high_reg] = pair;
		const auto low  = static_cast<uint64_t>(low_reg) - program.user_data_base;
		const auto high = static_cast<uint64_t>(high_reg) - program.user_data_base;
		if (low_reg < program.user_data_base || high_reg < program.user_data_base ||
		    low >= user_data.size() || high >= user_data.size()) {
			return;
		}
		const auto base =
		    user_data[low] | (static_cast<uint64_t>(user_data[high] & 0xffffu) << 32u);
		if (base > UINT64_MAX - window) {
			return;
		}
		m_mapped_ranges.ForEachInRange(base, window, [&](uint64_t start, uint64_t end) {
			if (!contiguous || start == base) {
				(void)m_buffer_cache.FindBuffer(start, end - start);
			}
		});
	};
	for (const auto& pair: program.info.dma_base_registers) {
		cache_after(pair, BufferCache::CACHING_PAGESIZE, false);
	}
	for (const auto& pair: program.info.vsharp_base_registers) {
		cache_after(pair, VsharpBaseReach, true);
	}
	CacheTlasMemory(runtime);
}

bool RenderContext::CacheSelfSizedBuffers(const ShaderStageRuntime& runtime) {
	constexpr uint64_t CachedBytes = 4 * BufferCache::CACHING_PAGESIZE;
	const auto&        program     = runtime.module->info;
	const auto&        user_data   = runtime.resources->user_data;
	const auto         value       = [&](uint32_t reg, uint32_t& result) {
		const auto index = static_cast<uint64_t>(reg) - program.user_data_base;
		if (reg < program.user_data_base || index >= user_data.size()) {
			return false;
		}
		result = user_data[index];
		return true;
	};
	bool             written = false;
	std::shared_lock lock(m_mapped_ranges_mutex);
	for (const auto& buffer: program.info.self_sized_buffers) {
		uint32_t low  = 0;
		uint32_t high = 0;
		if (!value(buffer.base_low_register, low) || !value(buffer.base_high_register, high)) {
			continue;
		}
		written |= buffer.written;
		const auto base = low | (uint64_t {high & 0xffffu} << 32u);
		if (base == 0) {
			continue;
		}
		m_mapped_ranges.ForEachInRange(base, CachedBytes, [this](uint64_t start, uint64_t end) {
			if (const auto id = m_buffer_cache.FindBuffer(start, end - start)) {
				m_buffer_cache.GetBuffer(id).device_address_pinned = true;
			}
		});
	}
	return written;
}

void RenderContext::CacheTlasMemory(const ShaderStageRuntime& runtime) {
	const auto&                  program = runtime.module->info;
	RayTracing::TlasSource source;
	if (!RayTracing::FindGuestTlasSource(program.info, source)) {
		return;
	}
	const auto& resources = *runtime.resources;
	const auto readable = [this](uint64_t address, uint64_t size) {
		return GuestRange {address, size}.Valid() && m_mapped_ranges.Contains(address, size) &&
		       !(m_buffer_cache.MayBeGpuModified(address, size) &&
		         m_buffer_cache.IsRegionGpuModified(address, size));
	};
	uint64_t    header = 0;
	const auto& srt    = resources.flattened_srt;
	const auto  in_srt = [&](uint32_t slot) {
		return slot != ShaderRecompiler::IR::ShaderInfo::NoRayQuerySlot && slot < srt.size();
	};
	if (in_srt(source.header_slots[0]) && in_srt(source.header_slots[1])) {
		header = srt[source.header_slots[0]] | (uint64_t {srt[source.header_slots[1]]} << 32u);
	} else {
		const auto& user_data = resources.user_data;
		const auto  index     = uint64_t {source.user_sgpr} - program.user_data_base;
		if (source.user_sgpr < program.user_data_base || index + 1u >= user_data.size()) {
			return;
		}
		const auto pointer = RayTracing::UserPointer(
		    source, user_data[index] | (uint64_t {user_data[index + 1u]} << 32u), readable);
		if (RayTracing::HeaderInUserData(source)) {
			header = RayTracing::UserDataHeader(pointer);
		} else if (pointer == 0 || pointer > UINT64_MAX - source.header_offset ||
		           !readable(pointer + source.header_offset, sizeof(header))) {
			return;
		} else {
			std::memcpy(&header, reinterpret_cast<const void*>(pointer + source.header_offset), sizeof(header));
		}
	}
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	const auto tlas = m_ray_tracing->ReadGuestTlas(header, source, readable, ranges);
	if (tlas.end != 0) {
		ranges.emplace_back(header, tlas.end);
	}
	for (const auto& [first, last]: ranges) {
		m_mapped_ranges.ForEachInRange(first, last - first, [this](uint64_t start, uint64_t stop) {
			if (const auto id = m_buffer_cache.FindBuffer(start, stop - start)) {
				m_buffer_cache.GetBuffer(id).device_address_pinned = true;
			}
		});
	}
	if (program.info.ray_query && m_ray_tracing->Enabled()) {
		m_ray_tracing->NoteTlasInstances(tlas.instances);
	}
}

bool RenderContext::SynchronizeDmaFootprint(std::span<const ShaderStageRuntime* const> stages) {
	constexpr int JoinedRuns = 6;
	for (const auto* stage: stages) {
		const auto& program = stage->module->info;
		if (!program.info.uses_dma || program.info.dma_bounded || program.info.ray_query_reach.empty()) {
			continue;
		}
		auto& traced  = m_traced_programs[program.shader_hash];
		traced.recent = static_cast<uint8_t>((traced.recent << 1u) |
		                                     (traced.unbounded_ops != m_bda_unbounded_ops ? 1u : 0u));
		traced.unbounded_ops = m_bda_unbounded_ops;
		if (std::popcount(traced.recent) >= JoinedRuns) {
			return false;
		}
	}
	if (!SynchronizeDmaReach(stages)) {
		m_bda_unbounded_ops++;
		return false;
	}
	return true;
}

bool RenderContext::SynchronizeDmaReach(std::span<const ShaderStageRuntime* const> stages) {
	constexpr uint64_t MaxBufferBytes = uint64_t {256} * 1024 * 1024;
	constexpr uint64_t WaveRecords = 64;
	const bool unbounded_stage = std::ranges::any_of(stages, [](const auto* stage) {
		return stage->module->info.info.uses_dma && !stage->module->info.info.dma_bounded;
	});
	if (unbounded_stage && BdaRegionsMode() != 0) {
		struct SecondRangesTls {};
		struct AllRangesTls {};
		auto& second_ranges = Host::ThreadLocalLeak<SecondRangesTls, std::vector<GuestRange>>();
		auto& all_ranges    = Host::ThreadLocalLeak<AllRangesTls, std::vector<GuestRange>>();
		all_ranges.clear();
		bool bounded = true;
		for (const auto* stage: stages) {
			if (!stage->module->info.info.uses_dma) continue;
			second_ranges.clear();
			if (!ShaderRecompiler::IR::EvaluateBdaReadPlan(stage->module->info.bda_read_plan, *stage->resources, second_ranges)) {
				bounded = false;
				break;
			}
			all_ranges.insert(all_ranges.end(), second_ranges.begin(), second_ranges.end());
		}
		if (bounded && PrepareBdaReadRanges(all_ranges)) {
			if (m_command_scheduler.AcbOpen()) {   // [acb-q]
				for (const auto& range: all_ranges) m_buffer_cache.AcbNeedRange(range.address, range.size);
			}
			return true;
		}
	}
	m_dma_spans.clear();
	m_dma_sets.clear();
	std::shared_lock lock(m_mapped_ranges_mutex);
	const auto add = [&](uint64_t address, uint64_t size) {
		if (size != 0 && address <= UINT64_MAX - size) {
			m_mapped_ranges.ForEachInRange(address, size, [&](uint64_t start, uint64_t end) {
				m_dma_spans.emplace_back(start, end);
			});
		}
	};
	for (const auto* stage: stages) {
		const auto& program = stage->module->info;
		if (!program.info.uses_dma) {
			continue;
		}
		if (!program.info.dma_bounded && program.info.ray_query_reach.empty()) {
			if (!AddRecordReach(*stage)) {
				return false;
			}
			continue;
		}
		if (!program.info.dma_bounded) {
			if (!AddRayTracingReach(*stage)) {
				return false;
			}
		}
		const auto& user_data = stage->resources->user_data;
		const auto  base_of   = [&](uint32_t reg, uint64_t& base) {
			const auto index = static_cast<uint64_t>(reg) - program.user_data_base;
			if (reg < program.user_data_base || index + 1u >= user_data.size()) {
				return false;
			}
			base = user_data[index] | (static_cast<uint64_t>(user_data[index + 1u]) << 32u);
			return true;
		};
		for (const auto& window: program.info.dma_windows) {
			uint64_t base = 0;
			if (!base_of(window.base_register, base)) {
				return false;
			}
			const auto before = static_cast<uint64_t>(-window.first) + 4u;
			const auto start  = base > before ? base - before : 0;
			add(start, std::min(base, UINT64_MAX - window.last) + window.last - start);
		}
		for (const auto& table: program.info.dma_tables) {
			uint64_t base = 0;
			if (!base_of(table.base_register, base)) {
				return false;
			}
			const auto entries = (base & ~uint64_t {3}) + static_cast<uint64_t>(table.immediate);
			Common::HackNotice::Report("DMA upload assumes V# indices stay within 64 records",
			                           "RenderContext::SynchronizeDmaFootprint",
			                           program.shader_hash, table.base_register);
			for (uint32_t offset = table.offset_bits;; offset = (offset - 1u) & table.offset_bits) {
				const auto address = entries + offset;
				if (!m_mapped_ranges.Contains(address, 12) ||
				    m_buffer_cache.IsRegionGpuModified(address, 12)) {
					return false;
				}
				ShaderBufferResource descriptor;
				std::memcpy(descriptor.fields, reinterpret_cast<const void*>(address), 12);
				const auto stride = uint64_t {descriptor.Stride()};
				if (descriptor.Base48() != 0 && descriptor.NumRecords() != 0) {
					const auto wanted =
					    descriptor.GetSize() + std::max<uint64_t>(stride, 4u) * WaveRecords;
					if (wanted > MaxBufferBytes) {
						Common::HackNotice::Report("DMA upload of a V# range clipped to 256 MiB",
						                           "RenderContext::SynchronizeDmaFootprint",
						                           program.shader_hash, table.base_register);
					}
					add(descriptor.Base48(), std::min(wanted, MaxBufferBytes));
				}
				if (offset == 0) {
					break;
				}
			}
		}
		for (const auto& buffer: program.info.self_sized_buffers) {
			uint64_t low  = 0;
			uint64_t high = 0;
			if (!base_of(buffer.base_low_register, low) || !base_of(buffer.base_high_register, high)) {
				return false;
			}
			const auto base = (low & 0xffffffffu) | ((high & 0xffffu) << 32u);
			if (base == 0) {
				continue;
			}
			auto memory = m_guest_bvh_memory.upper_bound(base);
			if (memory == m_guest_bvh_memory.begin() || base - (--memory)->first >= memory->second) {
				return false;
			}
			add(base, memory->first + memory->second - base);
		}
		for (const auto& table: program.info.dma_record_tables) {
			const auto& buffers = stage->resources->buffers;
			if (table.buffer >= buffers.size()) {
				return false;
			}
			const auto records = DecodeNativeDescriptor<ShaderBufferResource>(buffers[table.buffer]);
			const auto first   = records.Base48();
			const auto bytes   = records.GetSize();
			if (first == 0 || bytes == 0) {
				continue;
			}
			if (table.stride == sizeof(records.fields) && table.offset == 0) {
				if (!AddBufferTable(records)) {
					return false;
				}
				continue;
			}
			if (bytes > MaxBufferBytes || !m_mapped_ranges.Contains(first, bytes) ||
			    m_buffer_cache.IsRegionGpuModified(first, bytes)) {
				return false;
			}
			for (uint64_t offset = table.offset; offset + 12u <= bytes; offset += table.stride) {
				ShaderBufferResource descriptor {};
				std::memcpy(descriptor.fields, reinterpret_cast<const void*>(first + offset), 12);
				if (descriptor.Base48() == 0 || descriptor.NumRecords() == 0) {
					continue;
				}
				if (descriptor.GetSize() > MaxBufferBytes) {
					return false;
				}
				add(descriptor.Base48(), descriptor.GetSize());
			}
		}
	}
	const auto reach_layout = ReachLayout();
	lock.unlock();
	if (m_command_scheduler.AcbOpen()) {   // [acb-q]
		for (const auto& [begin, end]: m_dma_spans) m_buffer_cache.AcbNeedRange(begin, end - begin);
		if (!m_dma_sets.empty()) m_command_scheduler.AcbNeedAll(CommandScheduler::AcbWhy::Dma);
	}
	m_buffer_cache.SynchronizeBuffersInSpans(m_dma_spans);
	for (auto* table: m_dma_sets) {
		if (table->synced_in == reach_layout) {
			continue;
		}
		table->synced_in = reach_layout;
		m_buffer_cache.SynchronizeBuffersInSet(table->ranges, table->regions);
	}
	return true;
}

bool RenderContext::AddRecordReach(const ShaderStageRuntime& runtime) {
	using Reach = ShaderRecompiler::Decoder::RecordReach;
	constexpr uint64_t MaxRecords = 4096;
	constexpr uint32_t MaxIndex   = 1u << 20u;
	constexpr uint32_t MaxOffset  = 1u << 28u;
	const auto&        program    = runtime.module->info;
	Reach              reach;
	if (program.info.dma_record_reach.empty() || !Reach::Unpack(program.info.dma_record_reach, reach)) {
		return false;
	}
	const auto readable = [this](uint64_t address, uint64_t size) {
		return GuestRange {address, size}.Valid() && m_mapped_ranges.Contains(address, size) &&
		       !(m_buffer_cache.MayBeGpuModified(address, size) &&
		         m_buffer_cache.IsRegionGpuModified(address, size));
	};
	const auto& user_data  = runtime.resources->user_data;
	const auto  descriptor = [&](const Reach::Descriptor& source, ShaderBufferResource& result) {
		const auto index = uint64_t {source.user_sgpr} - program.user_data_base;
		if (source.user_sgpr < program.user_data_base || index + 1u >= user_data.size()) {
			return false;
		}
		const auto pointer = user_data[index] | (uint64_t {user_data[index + 1u]} << 32u);
		if (pointer > UINT64_MAX - source.offset || !readable(pointer + source.offset, sizeof(result.fields))) {
			return false;
		}
		std::memcpy(result.fields, reinterpret_cast<const void*>(pointer + source.offset), sizeof(result.fields));
		return true;
	};
	const auto load = [&](const ShaderBufferResource& buffer, uint64_t offset, void* data, uint64_t size) {
		std::memset(data, 0, size);
		const auto bytes = buffer.GetSize();
		if (buffer.Base48() == 0 || offset > bytes || size > bytes - offset) {
			return true;
		}
		if (!readable(buffer.Base48() + offset, size)) {
			return false;
		}
		std::memcpy(data, reinterpret_cast<const void*>(buffer.Base48() + offset), size);
		return true;
	};
	const auto first_span = m_dma_spans.size();
	const auto add        = [&](uint64_t address, uint64_t size) {
		if (size != 0 && address <= UINT64_MAX - size) {
			m_mapped_ranges.ForEachInRange(address, size, [&](uint64_t start, uint64_t end) {
				const std::pair span {start, end};
				if (std::find(m_dma_spans.begin() + static_cast<ptrdiff_t>(first_span),
				              m_dma_spans.end(), span) == m_dma_spans.end()) {
					m_dma_spans.push_back(span);
				}
			});
		}
	};
	ShaderBufferResource    header;
	ShaderBufferResource    records;
	ShaderBufferResource    pointers;
	std::array<uint32_t, 2> range {};
	if (!descriptor(reach.header, header) || !descriptor(reach.records, records) ||
	    !descriptor(reach.pointers, pointers) || records.Stride() != reach.record_size ||
	    pointers.Stride() != sizeof(pointers.fields) || reach.record_size > 0x1000u ||
	    !load(header, reach.header_offset, range.data(), sizeof(range)) || range[1] > MaxRecords ||
	    range[0] > MaxIndex) {
		return false;
	}
	std::array<uint8_t, 0x1000> record {};
	const auto                  field = [&](uint32_t offset) {
        uint32_t value = 0;
        std::memcpy(&value, record.data() + offset, sizeof(value));
        return value;
	};
	for (uint64_t index = range[0]; index < uint64_t {range[0]} + range[1]; index++) {
		if (!load(records, index * reach.record_size, record.data(), reach.record_size)) {
			return false;
		}
		const auto threads = field(reach.threads_field);
		const auto first   = field(reach.first_field);
		if (static_cast<uint32_t>(first + threads) <= first) {
			continue;
		}
		const auto stride = (field(reach.stride_field) >> (reach.stride_byte * 8u)) & 0xffu;
		const auto last   = uint64_t {threads - 1u} * stride;
		const auto entry  = field(reach.pointer_field);
		std::array<uint32_t, 2> pointer {};
		if (last > MaxOffset || entry > MaxIndex ||
		    !load(pointers, uint64_t {entry} * sizeof(pointers.fields), pointer.data(), sizeof(pointer))) {
			return false;
		}
		const auto high = static_cast<int16_t>(pointer[1]);
		uint64_t   low_offset  = UINT64_MAX;
		uint64_t   high_offset = 0;
		for (const auto& attribute: reach.attributes) {
			uint32_t value = 0;
			if (attribute.field != Reach::None) {
				value = field(attribute.field);
				if (attribute.byte < 4u) {
					value = (value >> (attribute.byte * 8u)) & 0xffu;
				}
			}
			if (value > MaxOffset) {
				return false;
			}
			low_offset  = std::min(low_offset, uint64_t {value} & ~uint64_t {3});
			high_offset = std::max(high_offset, ((value + last) & ~uint64_t {3}) + attribute.end);
		}
		if (high >= 0 && low_offset < high_offset) {
			add((uint64_t {static_cast<uint16_t>(high)} << 32u | pointer[0]) + low_offset,
			    high_offset - low_offset);
		}
		for (const auto store: reach.store_fields) {
			const auto           target_entry = field(store);
			ShaderBufferResource target;
			if (target_entry > MaxIndex ||
			    !load(pointers, uint64_t {target_entry} * sizeof(target.fields), target.fields, sizeof(target.fields))) {
				return false;
			}
			const auto written = IndirectWriteTables::TargetRange(target);
			add(written.address, written.size);
		}
	}
	return true;
}

void RenderContext::NoteHleTlas(uint64_t header, uint64_t size, std::vector<uint64_t> blases) {
	constexpr size_t MaxTlases = 16;
	for (auto& tlas: m_hle_tlases) {
		if (tlas.header == header) {
			tlas.size   = size;
			tlas.blases = std::move(blases);
			return;
		}
	}
	if (m_hle_tlases.size() >= MaxTlases) {
		m_hle_tlases.erase(m_hle_tlases.begin());
	}
	m_hle_tlases.push_back({header, size, std::move(blases)});
}

void RenderContext::ForgetHleTlas(uint64_t header) {
	std::erase_if(m_hle_tlases, [&](const HleTlas& tlas) { return header == 0 || tlas.header == header; });
}

void RenderContext::NoteGuestBvhMemory(uint64_t address, uint64_t size) {
	constexpr size_t MaxCaptures = 65536;
	if (m_guest_bvh_memory.size() >= MaxCaptures) {
		m_guest_bvh_memory.clear();
	}
	m_guest_bvh_memory[address] = size;
}

bool RenderContext::GuestTlasHeader(const ShaderStageRuntime& runtime, const RayTracing::TlasSource& source,
                                    uint64_t& header, uint64_t& header_at) {
	const auto& program   = runtime.module->info;
	const auto& resources = *runtime.resources;
	const auto readable = [this](uint64_t address, uint64_t size) {
		return GuestRange {address, size}.Valid() && m_mapped_ranges.Contains(address, size) &&
		       !(m_buffer_cache.MayBeGpuModified(address, size) &&
		         m_buffer_cache.IsRegionGpuModified(address, size));
	};
	header_at             = 0;
	const auto& user_data = resources.user_data;
	const auto  index     = uint64_t {source.user_sgpr} - program.user_data_base;
	uint64_t    pointer   = 0;
	if (source.user_sgpr >= program.user_data_base && index + 1u < user_data.size()) {
		pointer = RayTracing::UserPointer(
		    source, user_data[index] | (uint64_t {user_data[index + 1u]} << 32u), readable);
	}
	if (RayTracing::HeaderInUserData(source)) {
		header = RayTracing::UserDataHeader(pointer);
		return header != 0;
	}
	if (pointer != 0 && pointer <= UINT64_MAX - source.header_offset) {
		header_at = pointer + source.header_offset;
	}
	const auto& srt    = resources.flattened_srt;
	const auto  in_srt = [&](uint32_t slot) {
		return slot != ShaderRecompiler::IR::ShaderInfo::NoRayQuerySlot && slot < srt.size();
	};
	if (in_srt(source.header_slots[0]) && in_srt(source.header_slots[1])) {
		header = srt[source.header_slots[0]] | (uint64_t {srt[source.header_slots[1]]} << 32u);
		return true;
	}
	if (header_at == 0 || !readable(header_at, sizeof(header))) {
		return false;
	}
	std::memcpy(&header, reinterpret_cast<const void*>(header_at), sizeof(header));
	return true;
}

bool RenderContext::GuestBlasMemory(uint64_t blas, uint64_t& size) {
	constexpr uint64_t HeaderSize = 256;
	constexpr uint64_t SizeField  = 16;
	constexpr uint64_t MaxSize    = uint64_t {256} * 1024 * 1024;
	size                          = 0;
	if (!m_mapped_ranges.Contains(blas, HeaderSize)) {
		return true;
	}
	std::array<uint32_t, 2> magic {};
	uint32_t                field = 0;
	if (!(m_buffer_cache.MayBeGpuModified(blas, HeaderSize) && m_buffer_cache.IsRegionGpuModified(blas, HeaderSize))) {
		std::memcpy(magic.data(), reinterpret_cast<const void*>(blas), sizeof(magic));
		std::memcpy(&field, reinterpret_cast<const void*>(blas + SizeField), sizeof(field));
		if (magic[0] != 0x5f525350u || magic[1] != 0x4c485642u) {
			return false;
		}
	} else if (const auto captured = m_guest_bvh_memory.find(blas); captured != m_guest_bvh_memory.end()) {
		field = static_cast<uint32_t>(std::min<uint64_t>(captured->second, UINT32_MAX));
	} else if (!Libs::LibKernel::Memory::TryReadAroundGpuWrites(blas + SizeField, &field, sizeof(field))) {
		return false;
	}
	size = field;
	return field >= HeaderSize && field <= MaxSize;
}

bool RenderContext::AddBufferTable(const ShaderBufferResource& table) {
	constexpr uint64_t MaxTableBytes  = uint64_t {16} * 1024 * 1024;
	constexpr size_t   MaxTables      = 4;
	constexpr uint64_t EntryBytes     = sizeof(table.fields);
	const auto         address        = table.Base48();
	const auto         size           = table.GetSize() / EntryBytes * EntryBytes;
	if (address == 0 || size == 0) {
		return true;
	}
	if (table.Stride() != EntryBytes || size > MaxTableBytes || !m_mapped_ranges.Contains(address, size) ||
	    (m_buffer_cache.MayBeGpuModified(address, size) && m_buffer_cache.IsRegionGpuModified(address, size))) {
		return false;
	}
	auto cached = std::ranges::find_if(m_buffer_tables, [&](const auto& known) { return known->address == address; });
	if (cached == m_buffer_tables.end()) {
		if (m_buffer_tables.size() >= MaxTables) {
			m_buffer_tables.erase(m_buffer_tables.begin());
		}
		m_buffer_tables.push_back(std::make_unique<BufferTable>());
		cached            = std::prev(m_buffer_tables.end());
		(*cached)->address = address;
	}
	auto&       entries = **cached;
	const auto* memory  = reinterpret_cast<const uint8_t*>(address);
	const auto layout = ReachLayout();
	bool       same   = entries.copy.size() == size;
	m_table_runs.clear();
	if (entries.compared_in != layout || !same) {
		entries.compared_in = layout;
		const auto compare  = [&](uint64_t run, uint64_t bytes) {
			const auto begin = std::max(run, address);
			const auto end   = std::min(run + bytes, address + size);
			if (entries.copy.size() == size && begin < end &&
			    std::memcmp(entries.copy.data() + (begin - address), memory + (begin - address), end - begin) != 0) {
				same = false;
				m_table_runs.emplace_back(begin - address, end - begin);
			}
		};
		m_buffer_cache.ConsumeCpuWrites(CpuWriteConsumer::BufferTables, address, size, [&](uint64_t run, uint64_t bytes) {
			compare(run, bytes);
			const auto first = run & ~(TRACKER_PAGE_SIZE - 1);
			const auto last  = (run + bytes + TRACKER_PAGE_SIZE - 1) & ~(TRACKER_PAGE_SIZE - 1);
			for (const auto& other: m_buffer_tables) {
				if (other.get() != &entries && other->address < last &&
				    first < other->address + other->copy.size()) {
					other->written.emplace_back(first, last - first);
				}
			}
		});
		for (const auto& [run, bytes]: entries.written) {
			compare(run, bytes);
		}
		entries.written.clear();
	}
	if (!same) {
		const auto range_of = [](const uint8_t* entry) {
			ShaderBufferResource buffer;
			std::memcpy(buffer.fields, entry, EntryBytes);
			auto       bytes = buffer.GetSize();
			const auto base  = buffer.Base48();
			if (base < LOWER_ADDRESS_SIZE) {
				bytes = std::min(bytes, LOWER_ADDRESS_SIZE - base);
			} else if (base >= Libs::LibKernel::Memory::kExtendedMemoryBase &&
			           base - Libs::LibKernel::Memory::kExtendedMemoryBase < Libs::LibKernel::Memory::kExtendedMemorySize) {
				bytes = std::min(bytes, Libs::LibKernel::Memory::kExtendedMemorySize -
				                            (base - Libs::LibKernel::Memory::kExtendedMemoryBase));
			} else {
				bytes = 0;
			}
			return std::pair {base, base != 0 ? bytes : 0};
		};
		const auto count = static_cast<uint32_t>(size / EntryBytes);
		if (entries.copy.size() == size && entries.replaced <= count / 8) {
			for (const auto& [offset, bytes]: m_table_runs) {
				for (auto at = offset / EntryBytes * EntryBytes; at < offset + bytes; at += EntryBytes) {
					if (std::memcmp(entries.copy.data() + at, memory + at, EntryBytes) == 0) {
						continue;
					}
					std::memcpy(entries.copy.data() + at, memory + at, EntryBytes);
					entries.replaced++;
					if (const auto [base, length] = range_of(entries.copy.data() + at); length != 0) {
						m_buffer_cache.AddToSet(entries.ranges, entries.regions, base, length);
					}
				}
			}
		} else {
			entries.copy.assign(memory, memory + size);
			entries.ranges.Clear();
			entries.regions  = {};
			entries.replaced = 0;
			for (uint64_t offset = 0; offset < size; offset += EntryBytes) {
				if (const auto [base, length] = range_of(entries.copy.data() + offset); length != 0) {
					entries.ranges.Add(base, length);
				}
			}
		}
		entries.synced_in = {};
	}
	m_mapped_ranges.ForEachInRange(address, size, [&](uint64_t start, uint64_t end) { m_dma_spans.emplace_back(start, end); });
	if (std::ranges::find(m_dma_sets, &entries) == m_dma_sets.end()) {
		m_dma_sets.push_back(&entries);
	}
	return true;
}

bool RenderContext::RayQueryTableVsharp(const ShaderStageRuntime& runtime, uint32_t table, ShaderBufferResource& vsharp) {
	const auto& buffers = runtime.resources->buffers;
	if ((table & ShaderRecompiler::IR::ShaderInfo::RayQuerySrtVsharp) == 0) {
		if (table >= buffers.size()) {
			return false;
		}
		vsharp = DecodeNativeDescriptor<ShaderBufferResource>(buffers[table]);
		return true;
	}
	const auto& srt   = runtime.resources->flattened_srt;
	const auto  first = table & ~ShaderRecompiler::IR::ShaderInfo::RayQuerySrtVsharp;
	if (uint64_t {first} + 4u > srt.size()) {
		return false;
	}
	for (uint32_t dword = 0; dword < 4u; dword++) {
		vsharp.fields[dword] = srt[first + dword];
	}
	return true;
}

bool RenderContext::AddRayTracingReach(const ShaderStageRuntime& runtime) {
	const auto&                  program = runtime.module->info;
	const auto&                  reach   = program.info.ray_query_reach;
	RayTracing::TlasSource source;
	uint64_t                     header    = 0;
	uint64_t                     header_at = 0;
	if (reach.empty() || reach.size() != 1u + uint64_t {reach[0]} * 2u || !m_ray_tracing->Enabled() ||
	    !RayTracing::FindGuestTlasSource(program.info, source) ||
	    !GuestTlasHeader(runtime, source, header, header_at)) {
		return false;
	}
	const auto tlas = std::ranges::find_if(m_hle_tlases, [&](const HleTlas& known) { return known.header == header; });
	if (tlas == m_hle_tlases.end()) {
		return false;
	}
	const auto add = [&](uint64_t address, uint64_t size) {
		if (size != 0 && address <= UINT64_MAX - size) {
			m_mapped_ranges.ForEachInRange(address, size,
			                               [&](uint64_t start, uint64_t end) { m_dma_spans.emplace_back(start, end); });
		}
	};
	if (header_at != 0) {
		add(header_at, sizeof(header));
	}
	add(header, tlas->size);
	m_walk_blases.clear();
	m_ray_tracing->PendingWalks(m_walk_blases);
	for (const auto* list: {&tlas->blases, &m_walk_blases}) {
		for (const auto blas: *list) {
			uint64_t size = 0;
			if (!GuestBlasMemory(blas, size)) {
				return false;
			}
			add(blas, size);
		}
	}
	const auto& buffers = runtime.resources->buffers;
	for (uint32_t test = 0; test < reach[0]; test++) {
		const auto material = reach[1u + test * 2u];
		const auto table    = reach[2u + test * 2u];
		ShaderBufferResource table_vsharp;
		if (material >= buffers.size() || !RayQueryTableVsharp(runtime, table, table_vsharp)) {
			return false;
		}
		const auto records = DecodeNativeDescriptor<ShaderBufferResource>(buffers[material]);
		add(records.Base48(), records.GetSize());
		if (!AddBufferTable(table_vsharp)) {
			return false;
		}
	}
	m_ray_tracing->AnnounceWalks(m_walk_blases);
	return true;
}

void RenderContext::NoteBdaSpan(uint64_t vaddr, uint64_t size) {
	if (m_bda_spans.size() < 256) {
		m_bda_spans.push_back({vaddr, size});
	} else {
		m_bda_rebuild = true;
	}
}

void RenderContext::RefreshBdaRanges() {
	if (!m_buffer_cache.TakeRegistrationSpans(m_bda_spans) || m_bda_spans.size() > 256) m_bda_rebuild = true;
	if (!m_bda_rebuild && m_bda_spans.empty()) return;
	std::vector<std::pair<uint64_t, uint64_t>> windows;
	if (m_bda_rebuild) {
		windows.emplace_back(0, UINT64_MAX);
	} else {
		std::ranges::sort(m_bda_spans, {}, &GuestRange::address);
		for (const auto& span: m_bda_spans) {
			const auto begin = span.address / TRACKER_REGION_SIZE * TRACKER_REGION_SIZE;
			const auto end   = (span.End() + TRACKER_REGION_SIZE - 1) / TRACKER_REGION_SIZE * TRACKER_REGION_SIZE;
			if (!windows.empty() && begin <= windows.back().second) {
				windows.back().second = std::max(windows.back().second, end);
			} else {
				windows.emplace_back(begin, end);
			}
		}
	}
	m_bda_spans.clear();
	m_bda_rebuild = false;
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	for (const auto& [window_begin, window_end]: windows) {
		m_buffer_cache.CollectMappedRegisteredRanges(m_mapped_ranges, window_begin, window_end, ranges);
		auto& fresh = m_fresh_bda_region_requests;
		fresh.clear();
		for (const auto& [address, size]: ranges) {
			const auto end = address + size;
			for (auto start = address; start < end;) {
				const auto finish = std::min(end, (start / TRACKER_REGION_SIZE + 1) * TRACKER_REGION_SIZE);
				fresh.push_back({start, finish - start});
				start = finish;
			}
		}
		const auto before = [](const BufferCache::SyncRegionRequest& request, uint64_t address) {
			return request.address < address;
		};
		const auto first = std::lower_bound(m_bda_region_requests.begin(), m_bda_region_requests.end(), window_begin, before);
		const auto last  = std::lower_bound(first, m_bda_region_requests.end(), window_end, before);
		auto       old   = first;
		for (auto& request: fresh) {
			while (old != last && old->address < request.address) ++old;
			if (old != last && old->address == request.address && old->size == request.size) {
				request = *old;
			} else if (request.address / TRACKER_REGION_SIZE < BdaDirtyRegions::Regions) {
				BdaDirtyRegions::Mark(request.address / TRACKER_REGION_SIZE);
			}
		}
		m_bda_region_requests.insert(m_bda_region_requests.erase(first, last), fresh.begin(), fresh.end());
	}
}

bool RenderContext::PrepareBdaReadRanges(std::span<const GuestRange> ranges) {
	if (BdaRegionsMode() == 0) return false;
	if (ranges.empty() || ranges.size() > 128 ||
	    std::ranges::any_of(ranges, [](const auto& range) { return !range.Valid(); }))
		return false;
	m_buffer_cache.EnsureBdaReadable(ranges);
	m_buffer_cache.PrepareFaultBuffer();
	std::shared_lock lock(m_mapped_ranges_mutex);
	RefreshBdaRanges();
	if (BdaDirtyRegionsMode() != 0) {
		for (const auto range: ranges) SynchronizeDirtyBdaRegions(range);
	} else {
		for (const auto range: ranges) {
			auto it = std::lower_bound(m_bda_region_requests.begin(), m_bda_region_requests.end(), range.address,
			                           [](const auto& request, uint64_t begin) { return request.address + request.size <= begin; });
			for (; it != m_bda_region_requests.end() && it->address < range.End(); ++it)
				m_buffer_cache.SynchronizeRegionRequest(*it);
		}
	}
	m_fault_process_pending = true;
	m_use_scan_pending      = true;
	return true;
}

void RenderContext::SynchronizeDirtyBdaRegions(GuestRange range) {
	const auto first = range.address / TRACKER_REGION_SIZE;
	if (first >= BdaDirtyRegions::Regions) return;
	const auto last = std::min((range.End() - 1) / TRACKER_REGION_SIZE, BdaDirtyRegions::Regions - 1);
	for (auto word = first / 64; word <= last / 64; ++word) {
		auto mask = ~uint64_t {0};
		if (word == first / 64) mask &= ~uint64_t {0} << (first % 64);
		if (word == last / 64) mask &= ~uint64_t {0} >> (63 - last % 64);
		auto& bits = BdaDirtyRegions::g_bits[word];
		for (auto pending = bits.load(std::memory_order_acquire) & mask; pending != 0; pending &= pending - 1) {
			const auto bit = uint64_t {1} << std::countr_zero(pending);
			if ((bits.fetch_and(~bit, std::memory_order_acq_rel) & bit) == 0) continue;
			const auto region_begin = (word * 64 + static_cast<uint64_t>(std::countr_zero(pending))) * TRACKER_REGION_SIZE;
			auto it = std::lower_bound(m_bda_region_requests.begin(), m_bda_region_requests.end(), region_begin,
			                           [](const auto& request, uint64_t begin) { return request.address + request.size <= begin; });
			bool unproven = false;
			for (; it != m_bda_region_requests.end() && it->address < region_begin + TRACKER_REGION_SIZE; ++it) {
				m_buffer_cache.SynchronizeRegionRequest(*it);
				unproven |= it->cpu_epoch == 0;
			}
			if (unproven && !m_buffer_cache.DeferredProtectionPending(region_begin))
				BdaDirtyRegions::Mark(region_begin / TRACKER_REGION_SIZE);
		}
	}
}

void RenderContext::PrepareBda(bool may_write, bool full_sync) {
	if (may_write) ++BufferCache::s_tresse_ecritures;   // [tresse]
	[[maybe_unused]] static const bool logged = [] {
		Log::WriteToConsoleAndLog("GPU: using buffer device address (BDA) shader memory access.\n");
		return true;
	}();
	if (full_sync) {   // [acb-q] portee inconnue : tout le rendu anterieur ; sinon plages deja declarees (SynchronizeDmaReach)
		m_command_scheduler.AcbNeedAll(CommandScheduler::AcbWhy::Dma);
	} else {
		m_command_scheduler.AcbNeed(m_buffer_cache.AcbTableTick(), CommandScheduler::AcbWhy::Dma);
	}
	m_buffer_cache.PrepareFaultBuffer();
	if (may_write) {
		m_buffer_cache.NoteDeviceAddressUse();
	}
	if (BdaRegionsMode() != 0 && full_sync) {
		std::shared_lock regions_lock(m_mapped_ranges_mutex);
		RefreshBdaRanges();
		m_bda_mapped_since_sync.clear();
		for (auto& request: m_bda_region_requests) m_buffer_cache.SynchronizeRegionRequest(request);
		m_fault_process_pending = true;
		m_use_scan_pending      = true;
		return;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	const std::array<uint64_t, 3> epochs {RegionManager::CpuDirtyEpoch(),
	                                      m_buffer_cache.RegisterEpoch(), m_mapped_ranges_version};
	const bool same_layout = epochs[1] == m_bda_sync_epochs[1] && epochs[2] == m_bda_sync_epochs[2];
	if (full_sync && (epochs != m_bda_sync_epochs || m_buffer_cache.HasKeptPages()) &&
	    (!same_layout || m_bda_synced_generation != m_bda_generation)) {
		m_bda_synced_generation = m_bda_generation;
		for (const auto& [vaddr, size]: m_bda_mapped_since_sync) {
			m_buffer_cache.ForceSynchronization(vaddr, size);
		}
		m_bda_mapped_since_sync.clear();
		m_buffer_cache.SynchronizeBuffersInRanges(m_mapped_ranges, false);
		m_bda_sync_epochs = epochs;
	}
	m_fault_process_pending = true;
	m_use_scan_pending      = true;
}

// [dirty-ring] Drain en tete de lot GPU (appele par GuestGpu::ProcessCommands, donc avant
// toute commande du lot). Les demandes d'armement accumulees depuis le lot precedent sont
// regroupees par region et par plage contigue : un VirtualProtect par plage et par region au
// lieu d'un VirtualProtect par upload.
//
// Correction 1 : TrackingSpinLock est NON recursif. On ne garde donc jamais le verrou de la
// RegionManager pendant UpdatePageWatchersForRegion ; le test cpu_dirty/gpu_dirty se fait sous un
// verrou court, relache avant l'armement (qui prend le verrou de la PageManager, un autre objet).
// Correction 3 : seules des pages deja suivies sont armees -- une entree dont l'adresse sort de
// l'arene ou dont la region n'existe plus est comptee "perimee" et laissee telle quelle.
// Correction v2 (bloquant B1) : chaque groupe est draine en DEUX TEMPS.
//   (a) VirtualProtect RO d'abord -- plus aucune ecriture CPU ne passe sans faute a partir d'ici ;
//   (b) PUIS re-hachage de chaque page armee, par la VUE HOTE (jamais la vue invitee : incident
//       ab107e5, faute dans le fil de rendu = gel) ;
//   (c) hash different de celui publie -> la page a ete ecrite pendant la fenetre -> marquage
//       sale par le CHEMIN NORMAL (ChangeState<Cpu,true>, sous le verrou de la RegionManager,
//       comme MemoryTracker::MarkRegionAsCpuModified), ce qui la rouvre en RW et la fera
//       re-televerser. Compteur "fenetre_ecrites".
// Correction v3 (bloquant B2) : une page passee gpu_dirty entre la publication et le drain EST
// armee en lecture seule comme les autres, dans le MEME groupe et le MEME appel
// UpdatePageWatchersForRegion<true,false> (aucun second passage), PUIS re-hachee comme les autres.
// Ne pas l'armer la rendait invisible au CPU apres son readback (UpdateProtection<false,true>
// retire le read-watch, write_watchers retombe a 0, page RW) : les ecritures suivantes ne
// fautaient plus et ne posaient aucun bit -- B1 par un autre chemin.
// Armer RO ne pose aucun bit, donc ne peut pas mener a l'EXIT ; et une ecriture sur une page
// gpu_dirty passe de toute facon par le readback avant ChangeState. Si le re-hachage trouve un
// ecart sur une telle page, ChangeState<Cpu,true> n'est JAMAIS appele : la page est laissee telle
// quelle (armee RO, elle fautera a la prochaine ecriture CPU, comportement correct) et le cas est
// compte par "conflit_gpu".
void RenderContext::DrainDirtyRing() noexcept {
	// A 0 depuis le demarrage, le latch est faux : on sort sans meme toucher l'anneau (aucune
	// allocation statique, aucun cout). S'il a deja servi, le latch reste vrai a chaud : les
	// entrees en attente doivent encore etre drainees.
	if (!Aps5DirtyRingPairing()) {
		return;
	}
	const auto          drain_t0   = std::chrono::steady_clock::now();
	MemoryTracker&      tracker    = m_buffer_cache.GetMemoryTracker();
	const uint32_t      now        = Aps5DirtyRingBeginDrain();
	constexpr size_t    BatchMax   = 1024;
	constexpr size_t    MaxGroups  = 8;   // un lot touche quelques regions, pas des centaines
	constexpr uint32_t  MaxRounds  = 8;   // borne le travail par lot (8192 entrees au plus)
	struct Group {
		uint64_t       base    = 0;
		RegionManager* manager = nullptr;
		RegionBits     mask;
	};
	DirtyRingEntry      batch[BatchMax];
	Group               groups[MaxGroups] {};
	size_t              used = 0;
	DirtyRingDrainStats stats;
	// `entries`/`count` : le lot d'entrees a l'origine des masques accumules dans `groups`. Le
	// re-hachage doit retrouver le hash publie de chaque page : il relit `batch` (balayage
	// inverse, donc la DERNIERE publication d'une page gagne) au lieu de tenir une table de hash
	// par groupe (8 Kio x 8 groupes sur la pile). Les groupes sont donc vides a la fin de chaque
	// tour, ce qui interdit de fusionner deux tours : un lot de plus de 1024 publications paie au
	// plus un balayage de VirtualProtect par tour, ce qui reste tres en dessous d'un par upload.
	const auto flush_groups = [&](const DirtyRingEntry* entries, uint32_t count) noexcept {
		for (size_t slot = 0; slot < used; slot++) {
			Group& group = groups[slot];
			if (group.mask.None()) {
				continue;
			}
			{
				// Verrou court, sans appel sortant. Une page redevenue sale ("chaude") n'est PAS
				// armee : elle est sale, donc le chemin sale existant la re-televersera avant
				// tout usage GPU, et la consommation de ce nouveau bit creera une nouvelle
				// entree. L'armement serait ici un VirtualProtect inutile.
				// Une page gpu_dirty (v3, bloquant B2) est COMPTEE mais PLUS ecartee : elle
				// reste dans le masque et sera armee en lecture seule avec les autres, dans
				// l'appel (a) ci-dessous. La laisser non armee la rendait invisible au CPU
				// apres son readback (le read-watch est retire par
				// UpdateProtection<false,true>, write_watchers retombe a 0, page RW) : les
				// ecritures suivantes n'etaient plus vues. Armer RO ne pose aucun bit (aucun
				// etat CPU sale) : l'EXIT reste hors d'atteinte par construction.
				const RegionBits snapshot(group.mask);
				std::lock_guard  guard(group.manager->lock);
				for (const auto [first, last]: snapshot) {
					for (auto page = first; page < last; page++) {
						if (group.manager->IsCpuDirtyPage(page)) {
							group.mask.Unset(page);
							stats.hot++;
						} else if (group.manager->IsGpuDirtyPage(page)) {
							// v3 : compte seulement -- la page RESTE dans le masque et sera
							// armee en lecture seule comme les autres (voir plus haut).
							stats.became_gpu++;
						}
					}
				}
			}
			if (group.mask.None()) {
				continue;
			}
			// Comptage APRES le filtrage : armees + chaudes + perimees + doublons partitionne
			// exactement les entrees lues (invariant I8). Depuis v3, devenue_gpu n'est plus une
			// classe disjointe : ces pages sont armees, donc deja comptees dans "armees".
			for (const auto [first, last]: group.mask) {
				stats.armed += last - first;
			}
			stats.groups++;
			// (a) RO d'abord : a partir d'ici, toute ecriture CPU faute (chemin existant).
			m_page_manager.UpdatePageWatchersForRegion<true, false>(group.base, group.mask);
			// (b) puis verification du contenu par la vue hote.
			const auto hash_t0 = std::chrono::steady_clock::now();
			RegionBits todo(group.mask);
			for (uint32_t index = count; index-- > 0;) {
				if (todo.None()) {
					break;
				}
				const DirtyRingEntry& entry = entries[index];
				if ((entry.page & ~(TRACKER_REGION_SIZE - 1)) != group.base) {
					continue;
				}
				const auto page = static_cast<size_t>((entry.page - group.base) / TRACKER_PAGE_SIZE);
				if (!todo.Get(page)) {
					continue;   // deja traitee : doublon, ou page filtree
				}
				todo.Unset(page);
				if (entry.hash == 0) {
					continue;   // non verifiable a la publication : on laisse l'armement tel quel
				}
				const uint64_t current = Aps5DirtyRingHashPage(entry.page);
				if (current == 0) {
					continue;   // backing perdu depuis la publication : on ne peut pas conclure
				}
				stats.verified++;
				if (current == entry.hash) {
					continue;
				}
				// (c) ecriture dans la fenetre [publication, armement]. Chemin normal : le meme
				// appel que MemoryTracker::MarkRegionAsCpuModified, sous le meme verrou.
				std::lock_guard guard(group.manager->lock);
				if (group.manager->IsGpuDirtyPage(page)) {
					// v3 (bloquant B2) : ChangeState<Cpu,true> sur une page gpu_dirty ferait
					// EXIT "CPU dirty state conflicts with GPU dirty state"
					// (regionManager.h:305-307 de l'arbre d'origine). On ne l'appelle donc
					// JAMAIS ici : la page a deja ete armee en lecture seule par le temps (a),
					// elle fautera a la prochaine ecriture CPU, ce qui est le comportement
					// correct. On la laisse telle quelle et on compte le conflit.
					// "devenue_gpu_late" garde son sens v2 (devenue GPU entre l'armement et
					// la verification) ; "conflit_gpu" nomme le cas que la revue rend bloquant.
					stats.became_gpu_late++;
					stats.gpu_conflict++;
					continue;
				}
				if (group.manager->IsCpuDirtyPage(page)) {
					// Deja sale : une faute a eu lieu apres l'armement et a deja fait le
					// travail (marquage + ouverture). Ne rien faire, et ne pas compter : le
					// compteur ne doit compter que les ecritures que SEUL le hash peut voir.
					continue;
				}
				group.manager->ChangeState<DirtySource::Cpu, true>(
				    entry.page - group.base, TRACKER_PAGE_SIZE);
				stats.window_writes++;
			}
			stats.ns_hash += static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
			                                                        hash_t0)
			        .count());
			group.mask.Clear();
		}
		used = 0;
	};
	for (uint32_t round = 0; round < MaxRounds; round++) {
		const uint32_t count = Aps5DirtyRingPop(batch, static_cast<uint32_t>(BatchMax));
		if (count == 0) {
			break;
		}
		stats.popped += count;
		for (uint32_t index = 0; index < count; index++) {
			const DirtyRingEntry& entry = batch[index];
			const uint32_t        age   = now - entry.epoch;
			stats.age_sum += age;
			if (age > stats.max_age) {
				stats.max_age = age;
			}
			if (entry.page == 0 || (entry.page & (TRACKER_PAGE_SIZE - 1)) != 0 ||
			    !GuestRange {entry.page, TRACKER_PAGE_SIZE}.Valid()) {
				stats.stale++;   // invariant I7 : entree perimee, ignoree
				continue;
			}
			auto* const manager = tracker.FindRegionByAddress(entry.page);
			if (manager == nullptr) {
				stats.stale++;
				continue;
			}
			const uint64_t base  = entry.page & ~(TRACKER_REGION_SIZE - 1);
			Group*         group = nullptr;
			for (size_t slot = 0; slot < used; slot++) {
				if (groups[slot].base == base) {
					group = &groups[slot];
					break;
				}
			}
			if (group == nullptr) {
				if (used == MaxGroups) {
					flush_groups(batch, count);
				}
				group          = &groups[used++];
				group->base    = base;
				group->manager = manager;
			}
			const auto page_index = static_cast<size_t>((entry.page - base) / TRACKER_PAGE_SIZE);
			if (group->mask.Get(page_index)) {
				stats.dup++;   // invariant I6 : deux entrees pour la meme page dans le lot
				continue;
			}
			group->mask.Set(page_index);
		}
		// Fin de tour : on vide, sinon le re-hachage du tour precedent ne retrouverait plus les
		// hashes dans `batch`.
		flush_groups(batch, count);
	}
	Aps5DirtyRingNoteDrain(
	    stats, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                     std::chrono::steady_clock::now() - drain_t0)
	                                     .count()));
}

void RenderContext::RunGarbageCollector() {
	m_frame_number++;
	Aps5WaitFrame(m_frame_number);   // [wait-prof] ancre d image
	// [boucle-perf v2] la passe de GC est un poste par image : mesuree apres l'ancre, donc dans la
	// fenetre de l'image courante. Le self exclut ce qui est deja compte (bufferCache, textures).
	APS5_PHASE_SCOPE(kGcPass);
	Libs::Graphics::RegionManager::NoteFlip();   // [rearm-hash] compteurs + epoch CPU par image
	if (m_fault_process_pending) {
		m_fault_process_pending = false;
		m_buffer_cache.ProcessFaultBuffer();
	}
	m_image_heap.RunGarbageCollector();
	constexpr uint32_t UseScanPeriod = 256;
	if (m_use_scan_countdown != 0) {
		m_use_scan_countdown--;
	} else if (m_use_scan_pending) {
		m_use_scan_pending   = false;
		m_use_scan_countdown = UseScanPeriod;
		m_buffer_cache.ProcessUseBuffer();
	}
	if (m_indirect_write_tables.TakePendingWrites()) {
		m_buffer_cache.ProcessWriteBuffer([this](std::span<const uint64_t> pages) {
			m_indirect_write_tables.NoteWrites(pages);
		});
	}
	m_texture_cache.ProcessDownloadImages();
	m_texture_cache.RunGarbageCollector();
	m_buffer_cache.RunGarbageCollector();
	m_ray_tracing->RunGarbageCollector();
}

void RenderContext::AddInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it != m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.push_back({eq, event_id});
}

void RenderContext::DeleteInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it == m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.erase(it);
}

void RenderContext::TriggerInterrupt(int event_id, uint32_t context_id) {
	std::vector<InterruptEqRegistration> registrations;
	{
		Common::LockGuard lock(m_interrupt_mutex);
		for (const auto& registration: m_interrupt_eqs) {
			if (registration.event_id == event_id) {
				registrations.push_back(registration);
			}
		}
	}

	for (const auto& registration: registrations) {
		const auto result = LibKernel::EventQueue::KernelTriggerEvent(
		    registration.eq, static_cast<uintptr_t>(registration.event_id),
		    LibKernel::EventQueue::KERNEL_EVFILT_GRAPHICS,
		    reinterpret_cast<void*>(static_cast<uintptr_t>(context_id)));
		if (result == LibKernel::KERNEL_ERROR_EBADF || result == LibKernel::KERNEL_ERROR_ENOENT) {
			DeleteInterruptEq(registration.eq, registration.event_id);
			continue;
		}
		EXIT_NOT_IMPLEMENTED(result != OK);
	}
}

}
