// [greffe2] fautes de page : seulement ce que le moteur demande (les diagnostics de l'ancien moteur sont restes a part).
#include "prx/libSceAgcDriver/ArchstoneBridge/src/Faults.hpp"
#include "common/guardedCopy.h"
#include "common/hostException.h"
#include "graphics/host_gpu/pageManager.h"
#include "kernel/memory.h"
#include "local/texture-offload.h"
#include "prx/libc/include/GuestArena.hpp"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include <intrin.h>
#include <atomic>
#include <cstdint>

namespace Libs::LibKernel::Memory {   // Memoire.cpp
bool RearmerGarde(uint64_t adresse) noexcept;
bool ReglerGarde(uint64_t adresse, bool servie) noexcept;
void NoteHotRead(uint64_t adresse);
}
namespace KytyShim {
namespace { std::atomic<std::uint64_t> g_fautes {0}, g_perdues {0}; }
extern "C" std::uint64_t ArchstoneGreffe2Fautes(int quoi) { return (quoi == 0 ? g_fautes : g_perdues).load(std::memory_order_relaxed); }

// Qui provoque les fautes : adresse de l'instruction, nombre, temps passe a les traiter (ligne [greffe2-origines], toutes les 5 s).
namespace {
struct Site { std::atomic<std::uint64_t> rip {0}, n {0}, ecritures {0}, tics {0}; };
Site g_sites[512];
void Origine(std::uint64_t rip, bool ecriture, std::uint64_t tics) {
	for (std::uint64_t i = 0, h = rip * 0x9e3779b97f4a7c15ull >> 55u; i < 16; ++i) {
		auto& s = g_sites[(h + i) & 511u];
		auto  r = s.rip.load(std::memory_order_relaxed);
		if (r == 0 && s.rip.compare_exchange_strong(r, rip)) r = rip;
		if (r != rip) continue;
		s.n.fetch_add(1, std::memory_order_relaxed); s.ecritures.fetch_add(ecriture ? 1 : 0, std::memory_order_relaxed); s.tics.fetch_add(tics, std::memory_order_relaxed);
		return;
	}
}
}
extern "C" void ArchstoneGreffe2Origines(unsigned images) {
	struct L { std::uint64_t rip, n, e, t; };
	std::vector<L> v; std::uint64_t n = 0, t = 0;
	for (auto& s: g_sites) { L l {s.rip.load(), s.n.exchange(0), s.ecritures.exchange(0), s.tics.exchange(0)}; if (l.n != 0) { v.push_back(l); n += l.n; t += l.t; } }
	if (images == 0) return;
	std::sort(v.begin(), v.end(), [](const L& a, const L& b) { return a.n > b.n; });
	std::fprintf(stderr, "[greffe2-origines] par image : %.0f fautes, %.0f kilotics", double(n) / images, double(t) / images / 1000);
	for (std::size_t i = 0; i < v.size() && i < 14; ++i) {
		HMODULE m = nullptr; char nom[MAX_PATH] = "?";
		GetModuleHandleExA(6, reinterpret_cast<LPCSTR>(v[i].rip), &m); if (m != nullptr) GetModuleFileNameA(m, nom, sizeof nom);
		const char* c = std::strrchr(nom, '\\');
		std::fprintf(stderr, " | %s+%llx %.1f (ecr %.0f%%, %.0f kt)", c != nullptr ? c + 1 : nom, static_cast<unsigned long long>(v[i].rip - reinterpret_cast<std::uint64_t>(m)), double(v[i].n) / images, 100.0 * v[i].e / v[i].n, double(v[i].t) / images / 1000);
	}
	std::fprintf(stderr, "\n"); std::fflush(stderr);
}

static bool PrepareHostWrite(std::uintptr_t address, std::size_t bytes) { return Libs::LibKernel::Memory::TryPrepareHostWrite(address, bytes); }

// [boucle-2312] Gel de Boletaria : le fil graphique refaisait SANS FIN la meme faute d'ecriture (dite traitee, page
// toujours fermee). A la 64e d'affilee au meme endroit : etat exact dans le journal, puis la page est rendue au jeu.
static void Boucle(std::uint64_t rip, std::uint64_t adresse, bool ecrit) {
	thread_local std::uint64_t d_rip = 0, d_adr = 0;
	thread_local unsigned      n     = 0;
	if (rip != d_rip || adresse != d_adr) { d_rip = rip; d_adr = adresse; n = 1; return; }
	if (++n % 64 != 0) return;
	MEMORY_BASIC_INFORMATION m {};
	auto* page = reinterpret_cast<void*>(static_cast<std::uintptr_t>(adresse & ~std::uint64_t {0xfff}));
	const bool lu = VirtualQuery(page, &m, sizeof m) == sizeof m;
	const DWORD p = m.Protect & 0xffu;
	const bool ouverte = p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE || (!ecrit && (p == PAGE_READONLY || p == PAGE_EXECUTE_READ));
	int   fait = 0;
	DWORD avant = 0;
	if (lu && m.State == MEM_COMMIT && !ouverte) fait = VirtualProtect(page, 0x1000, PAGE_READWRITE, &avant) != 0 ? 1 : -static_cast<int>(GetLastError());
	static std::atomic<unsigned> lignes {0};
	if (lignes.fetch_add(1, std::memory_order_relaxed) < 200) {
		std::fprintf(stderr, "[boucle] %s %llx rip=%llx fois=%u etat=%lx prot=%lx type=%lx base=%p taille=%llx rendue=%d\n", ecrit ? "ecriture" : "lecture",
		             static_cast<unsigned long long>(adresse), static_cast<unsigned long long>(rip), n, m.State, m.Protect, m.Type, m.AllocationBase,
		             static_cast<unsigned long long>(m.RegionSize), fait);
		std::fflush(stderr);
	}
	if (fait != 1) Sleep(1);
}

bool HandleHostFault(void* pointeurs) {
	auto* e = static_cast<EXCEPTION_POINTERS*>(pointeurs);
	if (e == nullptr || e->ExceptionRecord == nullptr || e->ContextRecord == nullptr) return false;
	Common::HostException::NoteThreadException();
	const auto& r = *e->ExceptionRecord;
	if (r.NumberParameters < 2) return false;
	const auto adresse = static_cast<std::uint64_t>(r.ExceptionInformation[1]);
	// Only the optional texture offload owns backing-view faults.
	if (Libs::LibKernel::Memory::ReadGuardsOn() && TextureOffload::AnyEnabled() && (r.ExceptionCode==STATUS_GUARD_PAGE_VIOLATION ||
	    r.ExceptionCode==EXCEPTION_ACCESS_VIOLATION)) {
		uint64_t base=0,size=0;
		const bool backing=Libs::LibKernel::Memory::BackingView(&base,&size) && adresse>=base && adresse-base<size;
		if (backing && r.ExceptionCode==STATUS_GUARD_PAGE_VIOLATION)
			TextureOffload::RearmBackingGuard(adresse);
		if (backing && TextureOffload::OnFault(adresse,e->ContextRecord->Rip,e->ContextRecord,r.ExceptionInformation[0]==1))
			return true;
	}
	const bool garde = r.ExceptionCode == STATUS_GUARD_PAGE_VIOLATION && Libs::LibKernel::Memory::RearmerGarde(adresse);
	if (r.ExceptionCode == STATUS_GUARD_PAGE_VIOLATION && !garde) return Common::ResumeGuardedCopyAtGuard(e->ContextRecord, adresse);
	if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION && !garde) return false;
	if (Common::ResumeGuardedCopy(e->ContextRecord)) return true;
	if (Libs::LibKernel::Memory::ReadGuardsOn() && TextureOffload::AnyEnabled() && TextureOffload::MayOverlap(adresse,1) &&
	    TextureOffload::OnFault(adresse,e->ContextRecord->Rip,e->ContextRecord,r.ExceptionInformation[0]==1)) {
		if (garde) (void)Libs::LibKernel::Memory::ReglerGarde(adresse,true);
		return true;
	}
	using Acces = Libs::Graphics::PageFaultAccess;
	const auto acces = r.ExceptionInformation[0] == 8 ? Acces::Execute : r.ExceptionInformation[0] == 1 ? Acces::Write : Acces::Read;
	static const bool tracer_origines = [] {
		const char* v = std::getenv("ARCHSTONE_FAULT_ORIGINS");
		return v != nullptr && v[0] == '1';
	}();
	const DWORD erreur = GetLastError();
	const std::uint64_t t0 = tracer_origines ? __rdtsc() : 0;
	const bool  traite = Libs::LibKernel::Memory::HandleGpuFault(acces, adresse, e->ContextRecord->Rip, e->ContextRecord->Rsp);
	(traite ? g_fautes : g_perdues).fetch_add(1, std::memory_order_relaxed);
	if (tracer_origines) [[unlikely]] Origine(e->ContextRecord->Rip, acces == Acces::Write, __rdtsc() - t0);
	if (traite && acces == Acces::Read) Libs::LibKernel::Memory::NoteHotRead(adresse);
	const bool reglee = garde && Libs::LibKernel::Memory::ReglerGarde(adresse, traite);
	if (traite || garde) Boucle(e->ContextRecord->Rip, adresse, acces == Acces::Write);
	SetLastError(erreur);
	return traite || reglee;
}
void InstallFaultChain() {
	GuestArena::GuestArenaSetHostWritePreparer_nid_no_patch(&PrepareHostWrite);
	GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(&HandleHostFault);
}
void RemoveFaultChain() {
	GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(nullptr);
	GuestArena::GuestArenaSetHostWritePreparer_nid_no_patch(nullptr);
}
}   // namespace KytyShim
