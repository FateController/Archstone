// [greffe2] La copie memoire du jeu (memmove de sa libc) previent le moteur d'avance et ne reecrit pas les pages deja identiques.
// Repris de KytyPS5-DSW v20261221, loader/demonsSoulsCopy.cpp (GPL-2.0). Le corps du jeu est verifie par empreinte ; sinon rien ne change.
// ARCHSTONE_COPIE_JEU=0 : copie d'origine.
#include "common/hostException.h"
#include "kernel/memory.h"
#include "local/live-counters.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <xxhash.h>

namespace {
namespace Memoire = Libs::LibKernel::Memory;

void* MoveBytes(void* destination, const void* source, std::size_t size) {
	const auto to = reinterpret_cast<std::uintptr_t>(destination), from = reinterpret_cast<std::uintptr_t>(source);
	if (size <= 32 || (to < from + size && from < to + size)) return std::memmove(destination, source, size);
	Common::HostException::RepeatAfterException([&] { std::memmove(destination, source, size); });
	return destination;
}
void* CompareMove(std::uint64_t to, std::uint64_t from, std::size_t size) {
	constexpr std::uint64_t Page = 4096;
	(void)Memoire::TryPrepareHostImageWrite(to, size);
	std::uint64_t run = 0, run_end = 0, same = 0, gpu = 0;
	const auto write = [&] {
		if (run_end == run) return;
		(void)Memoire::TryPrepareHostOverwrite(to + run, run_end - run);
		(void)MoveBytes(reinterpret_cast<void*>(to + run), reinterpret_cast<const void*>(from + run), run_end - run);
	};
	for (std::uint64_t at = 0; at < size;) {
		const auto next = std::min<std::uint64_t>(size, ((to + at) / Page + 1) * Page - to), bytes = next - at;
		bool differs = Memoire::ReadFaults(to + at, bytes);
		if (differs) gpu += bytes;
		else differs = std::memcmp(reinterpret_cast<const void*>(to + at), reinterpret_cast<const void*>(from + at), bytes) != 0;
		if (!differs) same += bytes;
		else {
			if (run_end != at) { write(); run = at; }
			run_end = next;
		}
		at = next;
	}
	write();
	LiveCounters::Add(LiveCounters::GuestMoveBytes, size);
	LiveCounters::Add(LiveCounters::GuestMoveSameBytes, same);
	LiveCounters::Add(LiveCounters::GuestMoveGpuBytes, gpu);
	return reinterpret_cast<void*>(to);
}
__attribute__((sysv_abi)) void* CopieDuJeu(void* destination, const void* source, std::size_t size) {
	const auto to = reinterpret_cast<std::uint64_t>(destination), from = reinterpret_cast<std::uint64_t>(source);
	const bool overlap = to < from + size && from < to + size;
	if (!overlap && size >= 256 * 1024) return CompareMove(to, from, size);
	if (size == 0 || destination == source) return destination;
	if (size >= 256 * 1024) {
		LiveCounters::Add(LiveCounters::GuestMoveBytes, size);
		(void)(overlap ? Memoire::TryPrepareHostWrite(to, size) : Memoire::TryPrepareHostOverwrite(to, size));
	}
	return MoveBytes(destination, source, size);
}

constexpr std::size_t   Offset = 0x10000 + 0x3c36, Taille = 2048;   // .elf0 commence a 0x10000
constexpr std::uint64_t Empreinte = 0xe654325b8be848a9ull;          // libc.prx de la 01.007.000
bool g_pose = false;

void Poser(HMODULE module) {
	if (g_pose || module == nullptr) return;
	auto* corps = reinterpret_cast<unsigned char*>(module) + Offset;
	if (XXH3_64bits(corps, Taille) != Empreinte) { std::fprintf(stderr, "[copie-jeu] refuse : code inattendu, copie d'origine gardee\n"); std::fflush(stderr); return; }
	std::array<unsigned char, 13> saut {0x5d, 0x48, 0xb8};   // pop rbp ; mov rax, fonction ; jmp rax
	const auto f = reinterpret_cast<std::uint64_t>(&CopieDuJeu);
	std::memcpy(saut.data() + 3, &f, sizeof f); saut[11] = 0xff; saut[12] = 0xe0;
	DWORD avant = 0, ignore = 0;
	if (!VirtualProtect(corps, saut.size(), PAGE_EXECUTE_READWRITE, &avant)) { std::fprintf(stderr, "[copie-jeu] refuse : protection\n"); return; }
	std::memcpy(corps, saut.data(), saut.size());
	VirtualProtect(corps, saut.size(), avant, &ignore);
	FlushInstructionCache(GetCurrentProcess(), corps, saut.size());
	g_pose = true;
	std::fprintf(stderr, "[copie-jeu] posee : les grandes copies du jeu previennent le moteur\n"); std::fflush(stderr);
}

struct Nom { USHORT longueur, maximum; PWSTR texte; };
struct Donnees { ULONG drapeaux; const Nom* complet; const Nom* base; PVOID adresse; ULONG taille; };
void CALLBACK Charge(ULONG raison, const Donnees* d, PVOID) {   // avant que le module soit execute
	constexpr wchar_t Voulu[] = L"libc.prx.guest.prx";
	if (raison != 1 || d == nullptr || d->base == nullptr || d->base->longueur != sizeof(Voulu) - sizeof(wchar_t) || _wcsnicmp(d->base->texte, Voulu, std::size(Voulu) - 1) != 0) return;
	Poser(static_cast<HMODULE>(d->adresse));
}
}
extern "C" int ArchstoneCopieJeu() { return g_pose ? 1 : 0; }   // jamais posee apres coup : les fils du jeu l'executent sans arret
namespace {
struct Installation {
	Installation() {
		if (const char* v = std::getenv("ARCHSTONE_COPIE_JEU"); v != nullptr && v[0] == '0') return;
		if (auto* deja = GetModuleHandleW(L"libc.prx.guest.prx"); deja != nullptr) { Poser(deja); return; }
		using Inscrire = LONG(NTAPI*)(ULONG, void(CALLBACK*)(ULONG, const Donnees*, PVOID), PVOID, PVOID*);
		static PVOID jeton = nullptr;
		if (const auto f = reinterpret_cast<Inscrire>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"))); f != nullptr) { const auto r = f(0, &Charge, nullptr, &jeton); std::fprintf(stderr, "[copie-jeu] attend la libc du jeu (%lx)\n", static_cast<unsigned long>(r)); }
	}
} g_installation;
}
