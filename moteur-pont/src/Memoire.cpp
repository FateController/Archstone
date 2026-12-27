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
#include "local/live-switch.h"
#include <cstdlib>
#include <functional>
#include <mutex>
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

// --- [garde-memoire] ecran bleu Windows 0x1A/0x41202
// Une page SANS ACCES d'une vue de section que Windows sort de la RAM arrete le PC. KytyPS5-DSW (kernel/memory.cpp,
// kyty_local_read_guard, demandes #5 et #50) met une page de garde a la place. Une garde est a usage unique : un autre fil
// peut lire la page avant qu'elle soit remise (lumieres eteintes une image, demandes #158 et #159). Ici elle ne sert donc
// que lorsque la RAM libre passe sous 900 Mio, et s'arrete 2 s apres le retour au dessus de 1300 ; sinon rien ne change.
// (26/12 : l'ecran bleu est venu entre 460 et 600 Mio. Un seuil a 1536 la laissait allumee chez Fate, 1,7 a 2,5 Gio libres.)
// ARCHSTONE_GARDE_MEMOIRE : 0 jamais, 1 toujours, absent ou autre : selon la RAM. ARCHSTONE_GARDE_MIO : le seuil en Mio.
namespace Garde {
std::atomic<bool> g_active {false};
#ifdef _WIN32
std::mutex            g_verrou;   // un seul balayage ; pas pendant que le moteur s'en va
HANDLE                g_fin = nullptr, g_fil = nullptr;
std::atomic<uint64_t> g_fautes {0};
// [garde-froide] (Fate, 26/12 22h41 : textures abimees) une garde saute pour TOUS les fils a la premiere lecture : un second fil peut lire la page
// avant qu'elle soit remise, donc des octets perimes. Seules les pages froides (ni faute, ni fermeture depuis kFroide secondes) en recoivent une ;
// une page servie reprend l'absence d'acces habituelle. Une seconde (1 a 255) par page ; deux pages a 16 Gio l'une de l'autre se partagent la case.
constexpr uint64_t   kCases  = 1u << 22u;
constexpr uint8_t    kFroide = 5;
std::atomic<uint8_t> g_vue[kCases];
std::atomic<uint8_t> g_heure {10};
bool Froide(uint64_t page) {
	const auto vue = g_vue[(page >> 12u) & (kCases - 1u)].load(std::memory_order_relaxed);
	return vue == 0 || static_cast<uint8_t>(g_heure.load(std::memory_order_relaxed) - vue) >= kFroide;
}

bool SansDroitDuJeu(uint64_t page) { const int p = Shim::ProtectionAt(page); return p >= 0 && (p & 7) == 0; }   // ni lecture, ni ecriture, ni execution

uint64_t Balayer(bool garde) {
	std::lock_guard verrou(g_verrou);
	auto*           g = Gpu();
	if (g == nullptr) return 0;
	std::vector<uint32_t> granules;
	Shim::Granules2M(&granules);
	// D'abord la liste des suites de pages a changer, lue une seule fois sans aucun verrou (VirtualQuery parcourt une suite
	// jusqu'au bout : une lecture par granule relisait des centaines de Mio, 2,5 s et des images de 300 ms le 26/12).
	const DWORD cherche = garde ? PAGE_NOACCESS : (PAGE_GUARD | PAGE_READONLY);
	std::vector<std::pair<uint64_t, uint64_t>> suites;
	for (size_t i = 0; i < granules.size();) {
		size_t j = i + 1;
		while (j < granules.size() && granules[j] == granules[j - 1] + 1u) ++j;
		const uint64_t fin = (uint64_t {granules[j - 1]} + 1u) << 21u;
		for (uint64_t a = uint64_t {granules[i]} << 21u; a < fin;) {
			MEMORY_BASIC_INFORMATION info {};
			if (VirtualQuery(reinterpret_cast<const void*>(a), &info, sizeof(info)) != sizeof(info) || info.RegionSize == 0) break;
			const uint64_t b = std::min<uint64_t>(fin, reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize);
			if (info.State == MEM_COMMIT && info.Type == MEM_MAPPED && info.Protect == cherche) suites.emplace_back(a, b);
			a = std::max(b, a + 0x1000u);
		}
		i = j;
	}
	uint64_t pages = 0;
	for (const auto& [a, b]: suites) {
		if (!garde) { pages += g->SwapNoAccess(a, b, false, &SansDroitDuJeu); continue; }
		for (uint64_t x = a; x < b;) {
			while (x < b && !Froide(x)) x += 0x1000u;
			uint64_t y = x;
			while (y < b && Froide(y)) y += 0x1000u;
			if (x < y) pages += g->SwapNoAccess(x, y, true, &SansDroitDuJeu);
			x = y;
		}
	}
	return pages;
}
uint64_t LibreMio() {
	MEMORYSTATUSEX etat {sizeof(etat)};
	return GlobalMemoryStatusEx(&etat) != 0 ? etat.ullAvailPhys >> 20u : UINT64_MAX;
}
DWORD WINAPI Surveiller(void* mode) {
	const bool  impose = mode != nullptr;
	static auto& vif   = LiveSwitch::Find("garde_memoire", 0);   // essais : `set garde_memoire 1` l'allume en direct, 2 la coupe, 0 selon la RAM
	const uint64_t seuil = [] {
		const char* v = std::getenv("ARCHSTONE_GARDE_MIO");
		const auto  n = v != nullptr ? std::strtoull(v, nullptr, 10) : 0ull;
		return n >= 256 && n <= 65536 ? uint64_t {n} : uint64_t {900};
	}();
	unsigned tour = 0, calme = 0, lignes = 0, dixieme = 0;
	while (WaitForSingleObject(g_fin, 100) == WAIT_TIMEOUT) {
		if (++dixieme % 10u == 0) {
			const auto h = static_cast<uint8_t>(g_heure.load(std::memory_order_relaxed) + 1u);
			g_heure.store(h == 0 ? uint8_t {1} : h, std::memory_order_relaxed);
		}
		const auto libre    = LibreMio();
		const auto ordre    = vif.load(std::memory_order_relaxed);
		const bool toujours = ordre == 1 || (impose && ordre != 2);
		const bool active = g_active.load(std::memory_order_relaxed);
		calme             = libre >= seuil + 400u ? calme + 1u : 0u;
		if (!active && (toujours || (ordre != 2 && libre < seuil))) {
			g_active.store(true, std::memory_order_seq_cst);
			const auto t0 = GetTickCount64();
			const auto n  = Balayer(true);
			tour          = 0;
			if (lignes++ < 40) std::fprintf(stderr, "[garde-memoire] ACTIVE : %llu Mio de RAM libre, %llu pages passees en garde en %llu ms\n", static_cast<unsigned long long>(libre), static_cast<unsigned long long>(n), static_cast<unsigned long long>(GetTickCount64() - t0));
		} else if (active && !toujours && (ordre == 2 || calme >= 20u)) {   // 2 s de RAM revenue
			g_active.store(false, std::memory_order_seq_cst);
			const auto n = Balayer(false);
			if (lignes++ < 40) std::fprintf(stderr, "[garde-memoire] coupee : %llu Mio de RAM libre, %llu pages rendues, %llu fautes de garde servies\n", static_cast<unsigned long long>(libre), static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_fautes.load(std::memory_order_relaxed)));
		} else if (active && ++tour % 20u == 0) {
			(void)Balayer(true);   // celles posees sans acces par libkernel, ou par un fil qui avait lu l'ancien mode
		}
	}
	return 0;
}
void Demarrer() {
	const char* v = std::getenv("ARCHSTONE_GARDE_MEMOIRE");
	// (26/12 23h30 : eteinte sauf demande, 1 toujours, 2 selon la RAM. Trop de risques pour l'image, pas encore prouvee sur un PC de 16 Go.)
	if (g_fil != nullptr || v == nullptr || (v[0] != '1' && v[0] != '2')) return;
	g_fin = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	g_fil = g_fin != nullptr ? CreateThread(nullptr, 0, &Surveiller, reinterpret_cast<void*>(static_cast<uintptr_t>(v != nullptr && v[0] == '1' ? 1 : 0)), 0, nullptr) : nullptr;
	std::fprintf(stderr, "[garde-memoire] surveillance %s, %llu Mio de RAM libre\n", g_fil != nullptr ? "en route" : "REFUSEE", static_cast<unsigned long long>(LibreMio()));
}
void Arreter() {
	if (g_fil == nullptr) return;
	SetEvent(g_fin);
	WaitForSingleObject(g_fil, 5000);
}
#endif
}   // namespace Garde

// [garde-froide] ces pages viennent de servir ou d'etre fermees : pas de garde avant kFroide secondes.
void NoterPages(uint64_t adresse, uint64_t taille) noexcept {
#ifdef _WIN32
	const auto h = Garde::g_heure.load(std::memory_order_relaxed);
	for (uint64_t p = adresse >> 12u, fin = (adresse + taille + 0xfffu) >> 12u; p < fin; ++p) Garde::g_vue[p & (Garde::kCases - 1u)].store(h, std::memory_order_relaxed);
#else
	(void)adresse, (void)taille;
#endif
}
// Une garde vient de sauter : remise tout de suite. Faux si ce n'est pas une page du jeu (pile, autre bibliotheque).
bool RearmerGarde(uint64_t adresse) noexcept {
#ifdef _WIN32
	const uint64_t           page = adresse & ~uint64_t {0xfff};
	MEMORY_BASIC_INFORMATION info {};
	DWORD                    avant = 0;
	if (Gpu() == nullptr || !IsGpuAddressRange(page, 1) || Shim::ProtectionAt(page) < 0 ||
	    VirtualQuery(reinterpret_cast<const void*>(page), &info, sizeof(info)) != sizeof(info) || info.Type != MEM_MAPPED || info.State != MEM_COMMIT)
		return false;
	if (VirtualProtect(reinterpret_cast<void*>(page), 0x1000, PAGE_GUARD | PAGE_READONLY, &avant) == 0) return false;
	Garde::g_fautes.fetch_add(1, std::memory_order_relaxed);
	return true;
#else
	(void)adresse;
	return false;
#endif
}
// La faute est servie : la page reprend la protection de ses surveillants si la garde y est encore. Une page que le jeu
// lui meme garde fermee redevient SANS ACCES : l'acces recommence et suit le chemin habituel d'une faute.
void ReglerGarde(uint64_t adresse, bool servie) noexcept {
#ifdef _WIN32
	const uint64_t           page = adresse & ~uint64_t {0xfff};
	MEMORY_BASIC_INFORMATION info {};
	DWORD                    avant = 0;
	auto*                    g     = Gpu();
	const auto garde = [&] { return VirtualQuery(reinterpret_cast<const void*>(page), &info, sizeof(info)) == sizeof(info) && (info.Protect & PAGE_GUARD) != 0; };
	if (g == nullptr || !garde()) return;
	g->SettleProtection(page);
	if (!servie && garde()) (void)VirtualProtect(reinterpret_cast<void*>(page), 0x1000, PAGE_NOACCESS, &avant);
#else
	(void)adresse, (void)servie;
#endif
}

void InstallGpuResources(Graphics::GpuResourceManager* resources) noexcept {
	if (resources != nullptr && Gpu() != nullptr) Shim::Fail("[greffe2] InstallGpuResources appele deux fois\n");
	if (resources == nullptr) Shim::SetGpuRangeHooks(nullptr, nullptr);
#ifdef _WIN32
	if (resources == nullptr) Garde::Arreter();
	{
		std::lock_guard verrou(Garde::g_verrou);
		g_gpu.store(resources, std::memory_order_release);
	}
	if (resources != nullptr) Garde::Demarrer();
#else
	g_gpu.store(resources, std::memory_order_release);
#endif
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
bool ReadGuardsOn() { return false; }   // [garde-froide] seul le balayage de Garde pose des gardes ; la vue du moteur (texture-offload.h) n'en recoit plus
bool InRemapWindow(uint64_t) noexcept { return false; }
bool GuestPlacement(uint64_t, uint64_t*, uint64_t*) { return false; }
bool GuestPlacementsKept() { return false; }
void ReleaseFrameGenAddressHole() {}
void TrimGuestRange(uint64_t, uint64_t) {}
bool WriteGuestRanges(const char*) { return false; }

}   // namespace Libs::LibKernel::Memory
