// [greffe2] Claude 23/12 : la memoire du jeu vue par le moteur KytyPS5-DSW v20261221 (remplace MemoryGpu.cpp).
// Regles reprises de leur kernel/memory.cpp (GPL-2.0), appliquees a NOTRE table de pages (MemoryBacking.cpp).
#include "kernel/memory.h"

#include "MemoryShim.hpp"
#include "ArretMemoire.hpp"
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif
#include "RamEssai.hpp"
#include "Rendre.hpp"
#ifdef _WIN32
#include "Guetteur.hpp"
#endif
#include "common/guardedCopy.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/speculation.h"
#include "graphics/host_gpu/renderer/cache/gpuResourceManager.h"
#include "local/performance-switches.h"
#include "local/weave.h"
#include "local/fresh-memory.h"
#include "local/live-switch.h"
#include "loader/demonsSoulsPageFree.h"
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
#include "FinMoteur.hpp"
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

}   // namespace
bool IsGpuAddressRange(uint64_t vaddr, uint64_t size) { return Graphics::GuestRange {vaddr, size}.Valid(); }   // aussi pour MemoryBacking.cpp [read-guard]
namespace {
void MapGpuRange(uint64_t vaddr, uint64_t size) { if (auto* g = Gpu(); g != nullptr && IsGpuAddressRange(vaddr, size)) g->MapMemory(vaddr, size); }
void ProtectGpuRange(uint64_t vaddr, uint64_t size, int protection) {   // [fresh-0110]
	if (auto* g = Gpu(); g != nullptr && IsGpuAddressRange(vaddr, size)) g->GuestProtectionChanged(vaddr, size, (protection & 0x30) != 0, (protection & 2) != 0);
}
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
	Marquer(vaddr, size);   // [fresh-0110] ce qui a ete ecrit n'est plus a zero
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
static bool ReadFaultsDans(Graphics::GpuResourceManager* g, uint64_t vaddr, uint64_t size) {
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
// [arret-0110] Un fil du jeu encore dans le moteur quand il s'arretait trouvait la carte deja partie : fermeture en erreur 321
// (partie12, partie13). Chaque entree est comptee ; l'arret coupe d'abord l'acces, puis attend que les entrees finissent.
static std::atomic<int>  g_entres {0};
static std::atomic<bool> g_arrete {false};
struct Passage {
	Graphics::GpuResourceManager* g;
	Passage(): g((g_entres.fetch_add(1), g_gpu.load())) {}
	~Passage() { g_entres.fetch_sub(1); }
	Passage(const Passage&) = delete;
};
static bool NonSuivi(uint64_t vaddr, uint64_t size) { FreshMemory::MarkGuestRange(vaddr, size); return false; }   // [fresh-0110] plage en partie inconnue du moteur : l'ecriture vient quand meme
void InvalidateMemory(uint64_t vaddr, uint64_t size) { (void)TryPrepareHostWrite(vaddr, size); }
bool TryPrepareHostWrite(uint64_t vaddr, uint64_t size) { const Passage passage; auto* g = passage.g; return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && (g->InvalidateMemory(vaddr, size) || NonSuivi(vaddr, size)); }
bool TryPrepareHostOverwrite(uint64_t vaddr, uint64_t size) { const Passage passage; auto* g = passage.g; return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && (g->InvalidateMemoryForWrite(vaddr, size) || NonSuivi(vaddr, size)); }
bool TryPrepareHostImageWrite(uint64_t vaddr, uint64_t size) { const Passage passage; auto* g = passage.g; return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && g->InvalidateImages(vaddr, size); }
bool GuestRangeWatched(uint64_t vaddr, uint64_t size) {
	uint64_t first = 0, end = 0;
	const Passage passage;   // [rendre-0112] comptee comme les autres entrees
	auto*         g = passage.g;
	return g != nullptr && size != 0 && IsGpuAddressRange(vaddr, size) && g->WatchedSpan(vaddr, size, &first, &end);
}
bool SurFilCarte(void (*travail)(void*), void* donnees) {   // [rendre-0112] Rendre.hpp
	const Passage passage;
	auto* const   carte = passage.g != nullptr ? passage.g->Gpu() : nullptr;
	if (carte == nullptr) return false;
	carte->SendCommandSync([travail, donnees] { travail(donnees); });
	return true;
}
bool OublierBlocLibre(uint64_t vaddr, uint64_t size) {
	auto* g = Gpu();
	if (g == nullptr || !Graphics::GuestGpu::IsGpuThread() || size == 0 || !IsGpuAddressRange(vaddr, size)) return false;
	if (!g->IsMapped(vaddr, size) || g->GetBufferCache().GuestReadbackOver(vaddr, size)) return false;
	return g->InvalidateMemoryForWrite(vaddr, size);
}
// [relecture-0114] le moteur ne part pas tant qu'un appel est dedans (InstallGpuResources, FinMoteur::Vider)
bool ReadFaults(uint64_t vaddr, uint64_t size) { const Passage passage; return ReadFaultsDans(passage.g, vaddr, size); }
void NoteGameFree(uint64_t vaddr, uint64_t size) { const Passage passage; if (passage.g != nullptr && GuestRangeWatched(vaddr, size)) passage.g->FreedByGame(vaddr, size); }

// [read-guard] Protection synchronous with the GPU trap in MemoryBacking.cpp.
// Keep the independent emergency shutdown even when read guards are off.
#ifdef _WIN32
void StartReadGuards();
void StopReadGuards();
#endif
namespace Garde {
#ifdef _WIN32
std::mutex g_verrou;
HANDLE g_fin = nullptr, g_fil = nullptr;
// [arret-secours] (Fate, 27/12 : ecran bleu chez un joueur de 16 Go) le jeu recoit une demande de fermeture normale, une seule fois ; il
// n'est jamais tue d'ici. Quand : ArretMemoire.hpp. ARCHSTONE_ARRET_MIO : le seuil de RAM en Mio, 0 pour l'eteindre.
BOOL CALLBACK FermerFenetre(HWND fenetre, LPARAM compte) {
	DWORD qui = 0;
	GetWindowThreadProcessId(fenetre, &qui);
	if (qui == GetCurrentProcessId() && IsWindowVisible(fenetre) && GetWindow(fenetre, GW_OWNER) == nullptr && PostMessageW(fenetre, WM_CLOSE, 0, 0)) ++*reinterpret_cast<unsigned*>(compte);
	return TRUE;
}
void ArretSecours() {
	static ArretMemoire juge(std::getenv("ARCHSTONE_ARRET_MIO"));
	static bool         fait = false;
	MEMORYSTATUSEX      etat {sizeof(etat)};
	if (fait || GlobalMemoryStatusEx(&etat) == 0) return;
	const uint64_t ram = RamEssai(etat.ullAvailPhys >> 20u, 'u'), engagee = RamEssai(etat.ullAvailPageFile >> 20u, 'e');
	const int      pourquoi = juge.Juger(ReadGuardsOn(), ram, engagee);
	if (pourquoi == 0) return;
	unsigned fenetres = 0;
	EnumWindows(&FermerFenetre, reinterpret_cast<LPARAM>(&fenetres));
	fait = fenetres != 0;
	if (fait) {
		PROCESS_MEMORY_COUNTERS_EX pmc {}; pmc.cb = sizeof(pmc);
		const uint64_t prive  = GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)) ? (pmc.PrivateUsage >> 20u) : 0;
		const uint64_t limite = etat.ullTotalPageFile >> 20u;
		std::fprintf(stderr, "[arret-secours] %llu Mio de RAM libre, %llu Mio avant la limite de Windows (limite=%llu Mio, prive=%llu Mio) : fermeture du jeu, %s\n",
		             static_cast<unsigned long long>(ram), static_cast<unsigned long long>(engagee),
		             static_cast<unsigned long long>(limite), static_cast<unsigned long long>(prive),
		             pourquoi == 2 ? "Windows n'a plus de memoire a donner" : "RAM presque pleine");
		std::fflush(stderr);
	}
}
DWORD WINAPI Surveiller(void* secours) {
	while (WaitForSingleObject(g_fin,100)==WAIT_TIMEOUT) {
		if (secours) ArretSecours();
		CoolHotReads();
	}
	return 0;
}
void Demarrer() {
	StartReadGuards();
	const char* v = std::getenv("ARCHSTONE_GARDE_MEMOIRE");
	if (g_fil || (!ReadGuardsOn() && (!v || (*v!='1' && *v!='2')))) return;
	const bool secours=v && (*v=='1' || *v=='2');
	g_fin=CreateEventW(nullptr,TRUE,FALSE,nullptr);
	g_fil=g_fin ? CreateThread(nullptr,0,&Surveiller,secours ? g_fin : nullptr,0,nullptr) : nullptr;
	if (!g_fil) std::fprintf(stderr,"[garde-memoire] surveillance REFUSEE\n");
}
void Arreter() {
	if (g_fil) {
		SetEvent(g_fin);
		FinMoteur::Attendre(g_fil,5000);
		CloseHandle(g_fil); g_fil=nullptr;
		CloseHandle(g_fin); g_fin=nullptr;
	} else if (g_fin) { CloseHandle(g_fin); g_fin=nullptr; }
	StopReadGuards();
}
#endif
} // namespace Garde
bool ReglerGarde(uint64_t adresse, bool servie) noexcept {
#ifdef _WIN32
	const uint64_t           page = adresse & ~uint64_t {0xfff};
	MEMORY_BASIC_INFORMATION info {};
	const Passage            passage;
	auto*                    g     = passage.g;
	const auto garde = [&] { return VirtualQuery(reinterpret_cast<const void*>(page), &info, sizeof(info)) == sizeof(info) && (info.Protect & PAGE_GUARD) != 0; };
	if (!garde()) return true;
	if (g == nullptr) return false;
	g->SettleProtection(page);
	return servie || !garde();
#else
	(void)adresse; return servie;
#endif
}

// [fresh-0110] Memoire montree au jeu avant le moteur : ses ecritures n'ont pas ete vues, meme si plus rien ne la montre.
// (Reservee mais jamais montree, elle ne peut pas etre ecrite : partie12 comptait ainsi 11 008 Mio pour rien.)
static void MarquerAvantMoteur() {
	if (!Shim::ViewEnabled() || FreshMemory::Get() == nullptr) return;
	uint64_t octets = 0;
	Shim::ForEachSeenBefore([&](uint64_t fond, uint64_t bytes) { FreshMemory::MarkBacking(fond, bytes); octets += bytes; });
	std::fprintf(stderr, "[memoire-neuve] suivi branche ; %llu Mio montres au jeu avant le moteur, comptes comme ecrits\n", static_cast<unsigned long long>(octets >> 20u));
	std::fflush(stderr);
}
void InstallGpuResources(Graphics::GpuResourceManager* resources) noexcept {
	if (resources != nullptr && Gpu() != nullptr) Shim::Fail("[greffe2] InstallGpuResources appele deux fois\n");
	if (resources == nullptr) Shim::SetGpuRangeHooks(nullptr, nullptr);
#ifdef _WIN32
	if (resources == nullptr) { Loader::DemonsSoulsPageFree::Clear(); Garde::Arreter(); }   // [rendre] ces fils parlent au moteur : finis avant lui
	{
		std::lock_guard verrou(Garde::g_verrou);
		g_arrete.store(resources == nullptr);
		g_gpu.store(resources);
	}
	if (resources == nullptr) {
		FinMoteur::Vider(g_entres);
		std::fprintf(stderr, "[arret] moteur ferme, entrees terminees\n");
		std::fflush(stderr);
	}
	if (resources != nullptr) { Garde::Demarrer(); Loader::DemonsSoulsPageFree::Install(nullptr); Guetteur::Demarrer(); }
#else
	g_gpu.store(resources, std::memory_order_release);
#endif
	if (resources != nullptr) { MarquerAvantMoteur(); Shim::SetGpuRangeHooks(&MapGpuRange, &UnmapGpuRange, &ProtectGpuRange); }
}
bool ProtectionFollows() noexcept { return Shim::ProtectionSuit(); }
bool HandleGpuFault(Graphics::PageFaultAccess access, uint64_t fault_vaddr, uint64_t rip, uint64_t rsp) noexcept {
	const Passage passage;
	auto*         g = passage.g;
	if (g == nullptr) return g_arrete.load(std::memory_order_acquire) && ApplyProtection(fault_vaddr & ~uint64_t {0x3fff}, 0x4000, false);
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
bool InRemapWindow(uint64_t) noexcept { return false; }
bool GuestPlacement(uint64_t, uint64_t*, uint64_t*) { return false; }
bool GuestPlacementsKept() { return false; }
void ReleaseFrameGenAddressHole() {}
void TrimGuestRange(uint64_t, uint64_t) {}
bool WriteGuestRanges(const char*) { return false; }

}   // namespace Libs::LibKernel::Memory
