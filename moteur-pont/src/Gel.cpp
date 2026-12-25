// [gel] (Claude, 23/12) Le jeu s'est fige a la cinematique de Boletaria, et le journal ne disait pas qui attendait qui. Si plus aucune image n'est rendue
// pendant 8 s, ce fil garde deux photos legeres des fils du jeu (quelques Mo, gel-1.dmp et gel-2.dmp) a cote du jeu. Une fois par partie. Rien d'autre.
#include <windows.h>
#include <dbghelp.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace LiveControl { extern std::atomic_uint64_t g_flips; }

namespace {
void Photo(int n) {
	using Ecrire = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
	const HMODULE m = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	const auto    f = m != nullptr ? reinterpret_cast<Ecrire>(reinterpret_cast<void*>(GetProcAddress(m, "MiniDumpWriteDump"))) : nullptr;
	if (f == nullptr) return;
	const std::string nom = "gel-" + std::to_string(n) + ".dmp";
	const HANDLE h = CreateFileA(nom.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	const BOOL ok = f(GetCurrentProcess(), GetCurrentProcessId(), h, MiniDumpWithThreadInfo, nullptr, nullptr, nullptr);
	CloseHandle(h);
	std::fprintf(stderr, "[gel] photo %s : %s\n", nom.c_str(), ok ? "faite" : "echec"); std::fflush(stderr);
}
const bool g_pose = [] {
	const char* v = std::getenv("ARCHSTONE_GEL"); if (v != nullptr && v[0] == '0') return false;
	std::thread([] {
		uint64_t vu = 0; ULONGLONG depuis = GetTickCount64();
		for (;;) {
			Sleep(500);
			const uint64_t n = LiveControl::g_flips.load(std::memory_order_relaxed);
			if (n != vu) { vu = n; depuis = GetTickCount64(); continue; }
			if (n < 600 || GetTickCount64() - depuis < 8000) continue;
			std::fprintf(stderr, "[gel] plus d'image depuis 8 s, apres %llu images\n", static_cast<unsigned long long>(n)); std::fflush(stderr);
			Photo(1); Sleep(1500); Photo(2);
			return;
		}
	}).detach();
	return true;
}();
} // namespace
