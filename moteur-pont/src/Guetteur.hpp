#pragma once
// [guet-0110] Tests only (ARCHSTONE_GUET=<seconds after the start>, off for every player). A frame that takes 17 ms where the others take 11:
// at 17 and at 24 ms the state of every active thread of ours is taken (running, ready without a CPU, or waiting and where in the code),
// with what runs on the PC's CPUs at that moment. Windows' own tracing needs an administrator; this does not.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <windows.h>

namespace LiveControl { extern std::atomic_uint64_t g_flips; }
namespace LocalPlatform { void PrepareSampling(); bool SampleThread(uint64_t handle, uint64_t stack_low, uint64_t stack_high, uint64_t* out, size_t words); }

namespace Guetteur {
struct Fil { DWORD tid; unsigned etat, raison, ctx; int prio; int64_t cpu; };
struct Photo { std::vector<Fil> nous; std::map<std::string, int> tournent; int ms = 0; };
struct Pile { DWORD tid; uint64_t mots[14]; };
inline int64_t Us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

inline bool Prendre(Photo& p) {
	using Q = LONG(NTAPI*)(ULONG, void*, ULONG, ULONG*);
	static const Q q = reinterpret_cast<Q>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
	static std::vector<char> b(8u << 20u);
	ULONG lu = 0;
	if (q == nullptr || q(5, b.data(), static_cast<ULONG>(b.size()), &lu) < 0) return false;
	const DWORD moi = GetCurrentProcessId();
	const auto  l32 = [](const char* x) { uint32_t v; std::memcpy(&v, x, 4); return v; };
	const auto  l64 = [](const char* x) { uint64_t v; std::memcpy(&v, x, 8); return v; };
	p.nous.clear(); p.tournent.clear();
	for (const char* s = b.data();; s += l32(s)) {
		const uint64_t pid = l64(s + 0x50);
		const uint32_t n   = l32(s + 4);
		char nom[24] = "inactif";
		if (const auto* w = reinterpret_cast<const wchar_t*>(l64(s + 0x40)); w != nullptr && pid != 0) { int i = 0; for (; i < 23 && i * 2 < static_cast<int>(l32(s + 0x38) & 0xffffu); ++i) nom[i] = static_cast<char>(w[i]); nom[i] = 0; }
		for (uint32_t i = 0; i < n; ++i) {
			const char* t = s + 0x100 + i * 0x50;
			const Fil f {static_cast<DWORD>(l64(t + 0x30)), l32(t + 0x44), l32(t + 0x48), l32(t + 0x40), static_cast<int>(l32(t + 0x38)), static_cast<int64_t>(l64(t) + l64(t + 8))};
			if (f.etat == 2 && pid != 0) p.tournent[pid == moi ? "JEU" : nom]++;
			if (pid == moi) p.nous.push_back(f);
		}
		if (l32(s) == 0) break;
	}
	return true;
}
inline std::string Etat(const Fil& f) {
	static const char* const raisons[] = {"objet-noyau", "page-libre", "page-du-disque", "memoire-noyau", "dort", "suspendu", "objet", "objet-noyau", "page-libre", "page-du-disque", "memoire-noyau", "dort", "suspendu",
	    "objet", "paire", "file", "lpc", "lpc", "memoire-virtuelle", "page-sortie", "rendez-vous", "evenement-cle", "fini", "processus-dehors", "quota", "pile", "noyau", "ressource", "verrou-noyau", "mutex-noyau",
	    "fin-de-tranche", "interruption", "chasse", "cede", "mutex-rapide", "mutex-garde", "fermeture", "adresse", "chasse-differee"};
	const std::string r = f.raison < std::size(raisons) ? raisons[f.raison] : std::to_string(f.raison);
	switch (f.etat) {
		case 1: case 7: return "PRET-SANS-COEUR(" + r + ")";
		case 2: return "tourne";
		case 3: return "va-tourner";
		case 5: return "attend(" + r + ")";
		default: return "etat" + std::to_string(f.etat);
	}
}
inline std::string Nom(DWORD tid) {
	char r[48] = "?";
	if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid); h != nullptr) {
		wchar_t* w = nullptr;
		if (SUCCEEDED(GetThreadDescription(h, &w)) && w != nullptr) { (void)WideCharToMultiByte(CP_UTF8, 0, w, -1, r, sizeof(r) - 1, nullptr, nullptr); LocalFree(w); }
		CloseHandle(h);
	}
	return r[0] != 0 ? r : "?";
}
inline std::string Ou(uint64_t a) {
	HMODULE m = nullptr;
	char    c[260] = "", r[90];
	if (a == 0) return {};
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const char*>(a), &m) == 0) return " ?";
	(void)GetModuleFileNameA(m, c, sizeof(c));
	const char* n = std::strrchr(c, '\\');
	std::snprintf(r, sizeof(r), " %.24s+%llx", n != nullptr ? n + 1 : c, static_cast<unsigned long long>(a - reinterpret_cast<uint64_t>(m)));
	return r;
}
inline DWORD WINAPI Boucle(void* depart) {
	(void)SetThreadDescription(GetCurrentThread(), L"Archstone.Guet");
	(void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	Sleep(static_cast<DWORD>(reinterpret_cast<uintptr_t>(depart)) * 1000u);
	LocalPlatform::PrepareSampling();
	std::fprintf(stderr, "[guet] en route\n");
	Photo avant, ph[2];
	std::vector<Pile> piles[2];
	piles[0].reserve(96); piles[1].reserve(96);
	(void)Prendre(avant);
	uint64_t image = LiveControl::g_flips.load();
	int64_t  depuis = Us(), repos = 0;
	int      prises = 0, notees = 0;
	for (;;) {
		Sleep(1);
		const uint64_t i = LiveControl::g_flips.load();
		const int64_t  t = Us();
		if (i != image) {
			if (prises != 0) {
				std::fprintf(stderr, "[guet] IMAGE %llu : %.1f ms, unix_ms=%lld\n", static_cast<unsigned long long>(image), static_cast<double>(t - depuis) / 1000.0,
				             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
				for (int k = 0; k < prises; ++k) {
					std::string qui;
					for (const auto& [n, c]: ph[k].tournent) qui += " " + n + "x" + std::to_string(c);
					std::fprintf(stderr, "[guet]  a %d ms, sur les coeurs :%s\n", ph[k].ms, qui.c_str());
					for (const auto& f: ph[k].nous) {
						const auto pi = std::find_if(piles[k].begin(), piles[k].end(), [&](const Pile& x) { return x.tid == f.tid; });
						if (pi == piles[k].end()) continue;
						std::string ou;
						for (const uint64_t m: pi->mots) ou += Ou(m);
						std::fprintf(stderr, "[guet]   %lu %s prio %d : %s |%s\n", f.tid, Nom(f.tid).c_str(), f.prio, Etat(f).c_str(), ou.c_str());
					}
				}
				std::fflush(stderr);
				prises = 0;
				repos  = Us() + 1'500'000;
				(void)Prendre(avant);
				if (++notees >= 60) { std::fprintf(stderr, "[guet] fini\n"); return 0; }
			}
			image  = i;
			depuis = Us();
			continue;
		}
		const int64_t age = t - depuis;
		if (t < repos || age > 400'000 || prises >= 2 || age < (prises == 0 ? 17'000 : 24'000)) continue;
		if (!Prendre(ph[prises])) continue;
		ph[prises].ms = static_cast<int>(age / 1000);
		piles[prises].clear();
		for (const auto& f: ph[prises].nous) {   // the threads that worked since the last look (or that want a CPU now)
			const auto a = std::find_if(avant.nous.begin(), avant.nous.end(), [&](const Fil& x) { return x.tid == f.tid; });
			const bool actif = f.etat != 5 || a == avant.nous.end() || f.ctx - a->ctx > 60;
			if (!actif || f.tid == GetCurrentThreadId() || piles[prises].size() >= 90) continue;
			Pile p {f.tid, {}};
			if (HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, f.tid); h != nullptr) {
				(void)LocalPlatform::SampleThread(reinterpret_cast<uint64_t>(h), 0, 0, p.mots, std::size(p.mots));
				CloseHandle(h);
			}
			piles[prises].push_back(p);
		}
		++prises;
	}
}
inline void Demarrer() {
	static std::atomic<bool> fait {false};
	const char* v = std::getenv("ARCHSTONE_GUET");
	if (v == nullptr || std::atoi(v) <= 0 || fait.exchange(true)) return;
	if (HANDLE h = CreateThread(nullptr, 0, &Boucle, reinterpret_cast<void*>(static_cast<uintptr_t>(std::atoi(v))), 0, nullptr); h != nullptr) CloseHandle(h);
}
} // namespace Guetteur
