// [greffe2] mesure seulement : qui travaille et qui attend, pour TOUS les fils (ARCHSTONE_PROFIL=<fichier>, demarre quand <fichier>.go existe).
#include "local/live-control.h"
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>
namespace {
struct Fil { DWORD id; HANDLE h; std::uint64_t t0, t1; std::string nom; };
std::uint64_t Temps(HANDLE h) { FILETIME a, b, k, u; return GetThreadTimes(h, &a, &b, &k, &u) ? ((std::uint64_t(k.dwHighDateTime) << 32) + k.dwLowDateTime + (std::uint64_t(u.dwHighDateTime) << 32) + u.dwLowDateTime) : 0; }
std::string Ou(std::uint64_t a) {
	HMODULE m = nullptr; char n[MAX_PATH] = "?"; GetModuleHandleExA(6, reinterpret_cast<LPCSTR>(a), &m); if (m != nullptr) GetModuleFileNameA(m, n, sizeof n);
	const char* c = std::strrchr(n, '\\'); char t[160]; std::snprintf(t, sizeof t, "%s+%llx", c != nullptr ? c + 1 : n, static_cast<unsigned long long>(m != nullptr ? a - reinterpret_cast<std::uint64_t>(m) : a)); return t;
}
void Mesure(const std::string& chemin) {
	std::vector<Fil> fils; const DWORD moi = GetCurrentThreadId(), p = GetCurrentProcessId();
	const HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 e {}; e.dwSize = sizeof e;
	for (BOOL k = Thread32First(s, &e); k; k = Thread32Next(s, &e)) {
		if (e.th32OwnerProcessID != p || e.th32ThreadID == moi) continue;
		const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, e.th32ThreadID); if (h == nullptr) continue;
		PWSTR w = nullptr; std::string nom = "?"; if (SUCCEEDED(GetThreadDescription(h, &w)) && w != nullptr) { nom.clear(); for (auto* c = w; *c != 0; ++c) nom += *c < 128 ? char(*c) : '?'; LocalFree(w); }
		fils.push_back({e.th32ThreadID, h, Temps(h), 0, nom});
	}
	CloseHandle(s);
	const auto images0 = LiveControl::g_flips.load(); const auto d0 = GetTickCount64(); Sleep(3000);
	for (auto& f: fils) f.t1 = Temps(f.h);
	const double images = std::max<double>(1.0, double(LiveControl::g_flips.load() - images0)), ms = double(GetTickCount64() - d0);
	std::sort(fils.begin(), fils.end(), [](const Fil& a, const Fil& b) { return a.t1 - a.t0 > b.t1 - b.t0; });
	std::FILE* o = std::fopen(chemin.c_str(), "w"); if (o == nullptr) return;
	double total = 0; for (auto& f: fils) total += double(f.t1 - f.t0) / 1e4;
	std::fprintf(o, "%.0f images en %.0f ms, %zu fils, processeur %.2f ms par image (%.2f coeurs)\n", images, ms, fils.size(), total / images, total / ms);
	for (std::size_t i = 0; i < fils.size() && i < 40; ++i) std::fprintf(o, "  %-34s %6lu %6.2f ms/image %5.1f %%\n", fils[i].nom.c_str(), fils[i].id, double(fils[i].t1 - fils[i].t0) / 1e4 / images, double(fils[i].t1 - fils[i].t0) / 1e4 / ms * 100);
	// echantillons : ou se trouve le fil, et la premiere adresse du jeu sur sa pile
	const auto jeu = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr)), fin = jeu + 0x2600000;
	struct M { std::uint64_t debut, fin; std::string nom; }; std::vector<M> mods;   // le code de nos modules et du jeu
	if (const HANDLE ms = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0); ms != INVALID_HANDLE_VALUE) { MODULEENTRY32W e2 {}; e2.dwSize = sizeof e2; for (BOOL k = Module32FirstW(ms, &e2); k; k = Module32NextW(ms, &e2)) { std::string n2; for (auto* c = e2.szModule; *c != 0; ++c) n2 += char(*c); mods.push_back({reinterpret_cast<std::uint64_t>(e2.modBaseAddr), reinterpret_cast<std::uint64_t>(e2.modBaseAddr) + e2.modBaseSize, n2}); } CloseHandle(ms); }
	const auto tous = mods; std::erase_if(mods, [](const M& m) { return m.nom.find(".prx") == std::string::npos && m.nom != "DSRemake.exe"; });
	const std::size_t nb = std::min<std::size_t>(fils.size(), 14); constexpr int Tours = 2500;
	struct E { std::uint64_t rip, appel, suite[6]; }; std::vector<E> ech(nb * Tours, E {}); static std::uint64_t pile[1024];
	for (int t = 0; t < Tours; ++t) {
		for (std::size_t i = 0; i < nb; ++i) {
			CONTEXT c {}; c.ContextFlags = CONTEXT_CONTROL; SIZE_T lu = 0; auto& x = ech[i * Tours + t];
			if (SuspendThread(fils[i].h) == DWORD(-1)) continue;
			if (GetThreadContext(fils[i].h, &c)) { x.rip = c.Rip; if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c.Rsp), pile, sizeof pile, &lu)) { lu = 0; ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c.Rsp), pile, 512, &lu); } }
			ResumeThread(fils[i].h);
			for (std::size_t q = 0, k = 0; q < lu / 8; ++q) { const auto v = pile[q]; if (x.appel == 0 && v >= jeu + 0x10000 && v < fin) x.appel = v; if (k < 6 && std::any_of(mods.begin(), mods.end(), [&](const M& m) { return v >= m.debut && v < m.fin; })) x.suite[k++] = v; }
		}
		Sleep(1);
	}
	for (std::size_t i = 0; i < nb; ++i) {
		std::map<std::pair<std::uint64_t, std::uint64_t>, int> n; for (int t = 0; t < Tours; ++t) ++n[{ech[i * Tours + t].rip, ech[i * Tours + t].appel}];
		std::vector<std::pair<int, std::pair<std::uint64_t, std::uint64_t>>> v; for (auto& [k, c]: n) v.push_back({c, k}); std::sort(v.rbegin(), v.rend());
		std::fprintf(o, "\n== %s %lu\n", fils[i].nom.c_str(), fils[i].id);
		for (std::size_t k = 0; k < v.size() && k < 14; ++k) std::fprintf(o, "  %5.1f %%  %-40s jeu %s\n", 100.0 * v[k].first / Tours, Ou(v[k].second.first).c_str(), v[k].second.second != 0 ? Ou(v[k].second.second).c_str() : "-");
	}
	if (std::FILE* b = std::fopen((chemin + ".brut").c_str(), "wb"); b != nullptr) { std::fwrite(ech.data(), sizeof(E), ech.size(), b); std::fclose(b); }
	std::fprintf(o, "\n== modules\n"); for (const auto& m: tous) std::fprintf(o, "%llx %llx %s\n", static_cast<unsigned long long>(m.debut), static_cast<unsigned long long>(m.fin), m.nom.c_str());
	std::fclose(o); for (auto& f: fils) CloseHandle(f.h);
	std::fprintf(stderr, "[profil] ecrit %s\n", chemin.c_str()); std::fflush(stderr);
}
struct Lance {
	Lance() {
		const char* c = std::getenv("ARCHSTONE_PROFIL"); if (c == nullptr || *c == 0) return;
		std::thread([chemin = std::string(c)] { for (int fait = 0; fait < 2;) { Sleep(250); const auto go = chemin + ".go"; if (GetFileAttributesA(go.c_str()) == INVALID_FILE_ATTRIBUTES) continue; DeleteFileA(go.c_str()); Mesure(chemin + std::to_string(++fait) + ".txt"); } }).detach();
	}
} g_lance;
}
