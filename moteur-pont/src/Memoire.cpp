// [greffe2] Claude 23/12 : la memoire du jeu vue par le moteur KytyPS5-DSW v20261221 (remplace MemoryGpu.cpp).
// Regles reprises de leur kernel/memory.cpp (GPL-2.0), appliquees a NOTRE table de pages (MemoryBacking.cpp).
#include "kernel/memory.h"

#include "MemoryShim.hpp"
#include "common/guardedCopy.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/speculation.h"
#include "graphics/host_gpu/renderer/cache/gpuResourceManager.h"
#include "local/performance-switches.h"
#include "local/weave.h"
#include "local/fresh-memory.h"
#include <cstdlib>
#include <functional>
#include <vector>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

[[gnu::used]] volatile std::atomic_uint32_t   kyty_local_backing_read_mode {1};
[[gnu::used]] volatile std::atomic<uint32_t> kyty_local_move_compare {0};

namespace Libs::LibKernel::Memory {

thread_local uint64_t g_srt_shader_hash = 0;

namespace {
std::atomic<Graphics::GpuResourceManager*> g_gpu {nullptr};
Graphics::GpuResourceManager* Gpu() noexcept { return g_gpu.load(std::memory_order_acquire); }
// Au dela, leur QuerySpan echoue ; dire oui ici avait fait recopier 545 Go en 20 s (moteur60, run 10).
constexpr uint64_t GuestRangeAccessMax = 64ull << 20u;

bool IsGpuAddressRange(uint64_t vaddr, uint64_t size) { return Graphics::GuestRange {vaddr, size}.Valid(); }
void MapGpuRange(uint64_t vaddr, uint64_t size) { if (auto* g = Gpu(); g != nullptr && IsGpuAddressRange(vaddr, size)) g->MapMemory(vaddr, size); }
void UnmapGpuRange(uint64_t vaddr, uint64_t size) { if (auto* g = Gpu(); g != nullptr && IsGpuAddressRange(vaddr, size)) g->UnmapMemory(vaddr, size); }

bool SpeculationReadsClean(uint64_t vaddr, uint64_t size) {
	auto* spec = Graphics::Spec::Current();
	if (spec == nullptr) return true;
	if (spec->WrittenIntersects(vaddr, size) || spec->JournalIntersects(vaddr, size)) return false;
	spec->NoteCleanRead(vaddr, size);
	return true;
}
bool CopyUnwatched(uint64_t vaddr, void* data, uint64_t size) {
	return Common::GuardedCopy(data, reinterpret_cast<const void*>(vaddr), size) == 0;
}
bool ApplyProtection(uint64_t vaddr, uint64_t size, bool writable_only) {
	using Mode = Common::VirtualMemory::Mode;
	const auto protection = Shim::ProtectionAt(vaddr);
	if (protection < 0 || size == 0 || Shim::ProtectionAt(vaddr + size - 1u) != protection) return false;
	const bool read = (protection & 1) != 0, write = (protection & 2) != 0, exec = (protection & 4) != 0;
	if (writable_only && !write) return false;
	const auto mode = exec ? (write ? Mode::ExecuteReadWrite : read ? Mode::ExecuteRead : Mode::Execute)
	                       : (write ? Mode::ReadWrite : read ? Mode::Read : Mode::NoAccess);
	return ProtectGuestHostMemory(vaddr, size, mode);
}
}   // namespace

// --- ecritures et lectures du fond
namespace {
struct Alias {   // comme leur GuestBackingMutation : une ecriture du fond change l'epoque des preparations
	Graphics::GpuResourceManager* g = Gpu();
	Alias() { if (g != nullptr) g->BeginAliasWrite(); }
	~Alias() { if (g != nullptr) g->EndAliasWrite(); }
};
void Marquer(uint64_t vaddr, uint64_t size) {   // granules ecrits : ne plus les croire a zero
	std::vector<std::pair<const uint8_t*, uint64_t>> parts;
	if (TryGetBackingPieces(vaddr, size, parts)) for (const auto& [fond, n]: parts) FreshMemory::MarkBacking(reinterpret_cast<uint64_t>(fond), n);
}
}   // namespace
bool TryWriteBacking(uint64_t vaddr, const void* data, uint64_t size) {
	if (!Shim::IsBacked(vaddr, size)) return false;
	Alias alias;
	if (!Shim::TryWriteBackedRuns(vaddr, data, size)) return false;
	Marquer(vaddr, size);
	return true;
}
bool TryWriteCpuBacking(uint64_t vaddr, const void* data, uint64_t size) { return TryWriteBacking(vaddr, data, size); }
// Un fil du jeu lit un resultat deja revenu de la carte sans attendre le fil de rendu (59 fois par image au chateau chez eux).
bool TryWriteBackingNoWait(uint64_t vaddr, uint64_t size, const uint8_t* data, const BackingPart* parts, size_t count, bool dry) {
	static const bool permis = [] { const char* v = std::getenv("ARCHSTONE_LECTURE_DIRECTE"); return v == nullptr || v[0] != '0'; }();
	if (!permis || data == nullptr || parts == nullptr || count == 0 || size == 0 || UINT64_MAX - vaddr < size) return false;
	for (size_t i = 0; i < count; ++i) if (parts[i].size == 0 || parts[i].offset >= size || parts[i].size > size - parts[i].offset) return false;
	return Shim::TryWriteUniqueNoWait(vaddr, size, dry, [&](uint8_t* fond) {
		Alias alias;
		for (size_t i = 0; i < count; ++i) {
			std::memcpy(fond + parts[i].offset, data + parts[i].offset, parts[i].size);
			FreshMemory::MarkBacking(reinterpret_cast<uint64_t>(fond + parts[i].offset), parts[i].size);
		}
	});
}
bool TryReadBackingToHost(uint64_t vaddr, void* data, uint64_t size) { return TryReadBacking(vaddr, data, size); }
bool TryReadMappedOrZero(uint64_t vaddr, void* data, uint64_t size) { return TryReadSparseBacking(vaddr, data, size); }
bool TryReadPrtBacking(uint64_t vaddr, void* data, uint64_t size, const char** raison) {
	const bool lu = TryReadSparseBacking(vaddr, data, size);
	if (raison != nullptr) *raison = lu ? nullptr : "sparse-backing-copy-failed";
	return lu;
}
const uint8_t* TryGetBackingPointer(uint64_t vaddr, uint64_t size) { return static_cast<const uint8_t*>(FindBackingPointer(vaddr, size)); }
uint64_t BackingMappingEnd(uint64_t vaddr) { return Shim::BackingRunEnd(vaddr); }
uint64_t MappingEnd(uint64_t vaddr) { return Shim::MappedRunEnd(vaddr); }
bool BackingView(uint64_t* base, uint64_t* size) {
	if (base == nullptr || size == nullptr || !Shim::ViewEnabled()) return false;
	Shim::ViewBounds(base, size);
	return true;
}
void WriteBacking(uint64_t vaddr, const void* data, uint64_t size, const char* source) noexcept {
	if (TryWriteBacking(vaddr, data, size)) return;
	uint64_t ecrits = 0;
	Shim::ForEachMapped(vaddr, size, [&](uint64_t start, uint64_t bytes, bool prive) {
		if (prive) return;
		if (Shim::TryWriteBackedRuns(start, static_cast<const uint8_t*>(data) + (start - vaddr), bytes)) ecrits += bytes;
	});
	static std::atomic<uint32_t> dits {0};
	if (ecrits != size && dits.fetch_add(1, std::memory_order_relaxed) < 64) {
		std::fprintf(stderr, "[greffe2] resultat de la carte perdu : 0x%016" PRIx64 " taille 0x%" PRIx64 " (0x%" PRIx64 " ecrits) %s\n", vaddr, size, ecrits, source);
	}
}

// --- ce que la memoire est
// refus comptes par cause, lus par la ligne [greffe2-compteurs] : 0 demandes, 1 pas de fond d'un seul tenant, 2 fond montre a plusieurs adresses
std::atomic<uint64_t> g_unique[3] {};
uint64_t CompteUnique(int quoi) { return g_unique[quoi].load(std::memory_order_relaxed); }
bool IsUniqueGuestBackingRange(uint64_t vaddr, uint64_t size) {
	g_unique[0].fetch_add(1, std::memory_order_relaxed);
	if (FindBackingPointer(vaddr, size) == nullptr) { g_unique[1].fetch_add(1, std::memory_order_relaxed); return false; }
	if (!Shim::Unique(vaddr, size)) { g_unique[2].fetch_add(1, std::memory_order_relaxed); return false; }
	return true;
}
bool IsUniqueGuestBackingRangeAcrossMappings(uint64_t vaddr, uint64_t size) { return Shim::Unique(vaddr, size); }
bool GuestRangeAccess(uint64_t vaddr, uint64_t size, bool* gpu, bool* cpu_write) {
	if (gpu == nullptr || cpu_write == nullptr || size == 0 || size > GuestRangeAccessMax || !IsFullyMapped(vaddr, size)) return false;
	*gpu = *cpu_write = false;
	for (auto page = vaddr & ~uint64_t {0x3fff}; page < vaddr + size; page += 0x4000) {
		const auto protection = Shim::ProtectionAt(page);
		if (protection < 0) return false;
		*gpu       = *gpu || (protection & 0x30) != 0;
		*cpu_write = *cpu_write || (protection & 2) != 0;
	}
	return true;
}
void MappedParts(uint64_t vaddr, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>* parts) {
	parts->clear();
	Shim::ForEachMapped(vaddr, size, [&](uint64_t start, uint64_t bytes, bool) {
		if (!parts->empty() && parts->back().first + parts->back().second == start) parts->back().second += bytes;
		else parts->emplace_back(start, bytes);
	});
}
bool CommittedGranules(uint64_t* version, std::vector<uint32_t>* out) {
	const auto now = BackingEpoch() + 1u;   // lue AVANT la liste : un changement pendant la lecture fera relire
	if (version == nullptr || out == nullptr || *version == now) return false;
	Shim::Granules2M(out);
	*version = now;
	return true;
}
bool RestoreGuestWritable(uint64_t vaddr, uint64_t size) { return ApplyProtection(vaddr, size, true); }
bool RestoreGuestProtection(uint64_t vaddr, uint64_t size) { return ApplyProtection(vaddr, size, false); }

// --- lectures qui tiennent compte de la carte graphique
bool ReadFaults(uint64_t vaddr, uint64_t size) {
	auto* g = Gpu();
	return g != nullptr && IsGpuAddressRange(vaddr, size) && g->HasReadWatchers(vaddr, size);
}
bool TryReadGpuCleanBackingToHost(uint64_t vaddr, void* data, uint64_t size) {
	if (auto* g = Gpu(); g != nullptr && IsGpuAddressRange(vaddr, size)) {
		if (!(Graphics::GuestGpu::IsTranslatingThread() || Weave::OffGpuThread()) || g->GetBufferCache().HasGpuDirtyBytes(vaddr, size) ||
		    g->GetTextureCache().IsRegionGpuModified(vaddr, size))
			return false;
		if (::kyty_local_speculate_mode.load(std::memory_order_relaxed) != 0 && Graphics::TextureCache::SpecTargetOver(vaddr, size)) return false;
		if (!SpeculationReadsClean(vaddr, size)) return false;
	}
	return TryReadBackingToHost(vaddr, data, size);
}
bool TryReadGpuCleanBackingOnWatchedPage(uint64_t vaddr, void* data, uint64_t size) {
	return Graphics::GuestGpu::IsTranslatingThread() && ReadFaults(vaddr, size) && TryReadGpuCleanBackingToHost(vaddr, data, size);
}
bool TryReadGpuShaderSpan(uint64_t vaddr, void* data, uint64_t size, bool clean) {
	auto* g = Gpu();
	if (data == nullptr || size < 8 || size > (clean ? 4096u : 64u) || size % 4 != 0 || g == nullptr || !Graphics::GuestGpu::IsTranslatingThread() ||
	    !IsGpuAddressRange(vaddr, size))
		return false;
	if (!clean && !g->HasReadWatchers(vaddr, size) && SpeculationReadsClean(vaddr, size)) {
		if (!Graphics::GuestGpu::IsGpuThread()) return CopyUnwatched(vaddr, data, size);
		std::memcpy(data, reinterpret_cast<const void*>(vaddr), size);
		return true;
	}
	return TryReadGpuCleanBackingToHost(vaddr, data, size);
}
bool TryReadGuestNoFault(uint64_t vaddr, void* data, uint64_t size) {
	auto* g = Gpu();
	if (data == nullptr || size == 0 || !Graphics::GuestGpu::IsTranslatingThread() || Graphics::GuestGpu::IsGpuThread()) return false;
	if (g == nullptr || !IsGpuAddressRange(vaddr, size) || (!g->HasReadWatchers(vaddr, size) && SpeculationReadsClean(vaddr, size)))
		return CopyUnwatched(vaddr, data, size);
	return TryReadGpuCleanBackingToHost(vaddr, data, size);   // leur lecture du journal en plus : refusee ici, donc attente normale
}
bool SrtVerifyEligible(uint64_t vaddr, uint64_t size) {
	auto* g = Gpu();
	return g != nullptr && IsGpuAddressRange(vaddr, size) && g->GetBufferCache().HasGpuDirtyBytes(vaddr, size) &&
	       !g->GetTextureCache().IsRegionImageBacked(vaddr, size);
}
bool SyncGpuCleanBacking(uint64_t vaddr, uint64_t size) {
	auto* g = Gpu();
	if (g == nullptr || !IsGpuAddressRange(vaddr, size)) return true;
	if (::kyty_local_speculate_mode.load(std::memory_order_relaxed) != 0 && Graphics::Spec::Current() != nullptr) {
		if (g->GetTextureCache().IsRegionGpuModified(vaddr, size) || g->GetBufferCache().HasGpuDirtyBytes(vaddr, size) ||
		    (!Graphics::GuestGpu::IsGpuThread() && ReadFaults(vaddr, size)) || !SpeculationReadsClean(vaddr, size))
			Graphics::Spec::Refuse("GPU-written guest memory");
		return true;
	}
	if (!Graphics::GuestGpu::IsGpuThread() || g->GetTextureCache().IsRegionGpuModified(vaddr, size)) return false;
	if (g->HasReadWatchers(vaddr, size) && g->GetBufferCache().HasGpuDirtyBytes(vaddr, size)) g->GetBufferCache().ReadMemory(vaddr, size);
	return true;
}

// --- ecritures du jeu et de nos bibliotheques
void InvalidateMemory(uint64_t vaddr, uint64_t size) { (void)TryPrepareHostWrite(vaddr, size); }
bool TryPrepareHostWrite(uint64_t vaddr, uint64_t size) { auto* g = Gpu(); return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && g->InvalidateMemory(vaddr, size); }
bool TryPrepareHostOverwrite(uint64_t vaddr, uint64_t size) { auto* g = Gpu(); return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && g->InvalidateMemoryForWrite(vaddr, size); }
bool TryPrepareHostImageWrite(uint64_t vaddr, uint64_t size) { auto* g = Gpu(); return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && g->InvalidateImages(vaddr, size); }
bool GuestRangeWatched(uint64_t vaddr, uint64_t size) {
	uint64_t first = 0, end = 0;
	auto*    g     = Gpu();
	return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && g->WatchedSpan(vaddr, size, &first, &end);
}
void NoteGameFree(uint64_t vaddr, uint64_t size) { if (GuestRangeWatched(vaddr, size)) Gpu()->FreedByGame(vaddr, size); }

void InstallGpuResources(Graphics::GpuResourceManager* resources) noexcept {
	if (resources != nullptr && Gpu() != nullptr) Shim::Fail("[greffe2] InstallGpuResources appele deux fois\n");
	if (resources == nullptr) Shim::SetGpuRangeHooks(nullptr, nullptr);
	g_gpu.store(resources, std::memory_order_release);
	if (resources != nullptr) Shim::SetGpuRangeHooks(&MapGpuRange, &UnmapGpuRange);
}
bool HandleGpuFault(Graphics::PageFaultAccess access, uint64_t fault_vaddr, uint64_t rip, uint64_t rsp) noexcept {
	auto* g = Gpu();
	if (g == nullptr) return false;
	const bool                          note = ::kyty_local_speculate_mode.load(std::memory_order_relaxed) != 0;
	const Graphics::GuestGpu::FaultSite site {fault_vaddr, rip, rsp};
	const auto*                         outer   = note ? Graphics::GuestGpu::NoteFault(&site) : nullptr;
	const bool                          handled = g->HandleFault(access, fault_vaddr);
	if (note) Graphics::GuestGpu::NoteFault(outer);
	return handled;
}

void NoteEmulatorWrite(uint64_t, uint64_t) {}   // l'ecriture passe par l'adresse du jeu : leur suivi des pages la voit
namespace { [[maybe_unused]] const bool g_vue_ouverte = (Shim::EnableView(), true); }   // faisait partie de MemoryView.cpp

// --- reglages propres a leur gestion de la memoire : la notre n'en a pas besoin
bool BatchBusySuspend() { return false; }
void BatchBusyResume() {}
void CoolHotReads() {}
void DropHotReadsBacking(uint64_t, uint64_t) {}
bool ReadGuardsOn() { return false; }
bool InRemapWindow(uint64_t) noexcept { return false; }
bool GuestPlacement(uint64_t, uint64_t*, uint64_t*) { return false; }
bool GuestPlacementsKept() { return false; }
void ReleaseFrameGenAddressHole() {}
void TrimGuestRange(uint64_t, uint64_t) {}
bool WriteGuestRanges(const char*) { return false; }

}   // namespace Libs::LibKernel::Memory
