// [thread-prof] Profil par thread du processus, levier APS5_THREAD_PROF (liaison\thread-prof.txt).
// 0 (defaut) = completement inerte : aucun fil, aucune lecture d'environnement au-dela du premier appel.
// N > 0 = periode du rapport en secondes (1..60, 1 est interprete comme 10).
//
// Trames : toutes les N s, pour chaque thread du processus : nom (GetThreadDescription) ou adresse de
// depart + module, et % d'un coeur (delta GetThreadTimes sur la periode). Pour le thread le plus charge :
// 2000 echantillons de RIP a ~1 kHz (SuspendThread / GetThreadContext(CONTEXT_CONTROL) / ResumeThread)
// resolus en module+offset, top 40.
//
// GetThreadTimes a une granularite de 15,6 ms : sur une periode de 10 s le % est quantifie a ~0,16 %,
// ce qui suffit pour distinguer 100 % d'un coeur de 50 %. Les 2000 suspensions coutent ~2 s par periode
// au thread cible (suspendu quelques dizaines de us par echantillon) : c'est dit dans le rapport.

#include "../../../../../arch/common/ThreadTag.hpp"
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, int, void*, unsigned long, unsigned long*);

constexpr int kSamples     = 2000;
constexpr int kTopRip      = 40;
constexpr int kMaxThreads  = 96;

int LeverPeriod() {
	const char* value = std::getenv("APS5_THREAD_PROF");
	if (const char* dir = std::getenv("APS5_LEVER_DIR"); dir != nullptr) {
		char path[512] = {};
		std::snprintf(path, sizeof(path), "%s\\thread-prof.txt", dir);
		if (FILE* file = std::fopen(path, "r"); file != nullptr) {
			char         buf[32] = {};
			const size_t n       = std::fread(buf, 1, sizeof(buf) - 1, file);
			std::fclose(file);
			if (n > 0) { return std::atoi(buf); }
		}
	}
	return value != nullptr ? std::atoi(value) : 0;
}

std::string Hex(std::uint64_t v) {
	char buf[32] = {};
	std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
	return buf;
}

std::string BaseName(const wchar_t* path) {
	const wchar_t* name = wcsrchr(path, L'\\');
	name                = name != nullptr ? name + 1 : path;
	char narrow[MAX_PATH * 4] = {};
	WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
	return narrow;
}

// Module + offset, resolu au premier hit depuis l'adresse vivante (jamais apres coup).
std::string AddressLabel(std::uintptr_t address) {
	if (address == 0) { return "-"; }
	HMODULE module = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       reinterpret_cast<LPCWSTR>(address), &module) && module != nullptr) {
		wchar_t path[MAX_PATH] = {};
		if (GetModuleFileNameW(module, path, MAX_PATH) > 0) {
			return BaseName(path) + "+" + Hex(address - reinterpret_cast<std::uintptr_t>(module));
		}
	}
	return Hex(address);
}

struct ThreadRow {
	unsigned long      tid   = 0;
	unsigned long long cpu   = 0;   // 100 ns, noyau + utilisateur
	std::string        name;
	std::string        start;       // adresse de depart + module
};

struct Snapshot {
	std::vector<ThreadRow> rows;
};

ULONGLONG FileTime100ns(const FILETIME& ft) {
	ULARGE_INTEGER v;
	v.LowPart  = ft.dwLowDateTime;
	v.HighPart = ft.dwHighDateTime;
	return v.QuadPart;
}

Snapshot TakeSnapshot(GetThreadDescriptionFn getDescription, NtQueryInformationThreadFn queryStart) {
	Snapshot snap;
	const DWORD self = GetCurrentProcessId();
	HANDLE      list = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (list == INVALID_HANDLE_VALUE) { return snap; }
	THREADENTRY32 entry = {};
	entry.dwSize        = sizeof(entry);
	if (Thread32First(list, &entry) != FALSE) {
		do {
			if (entry.th32OwnerProcessID != self) { continue; }
			if (snap.rows.size() >= kMaxThreads) { break; }
			HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
			if (thread == nullptr) { continue; }
			FILETIME created = {}, exited = {}, kernel = {}, user = {};
			ThreadRow row;
			row.tid = entry.th32ThreadID;
			if (GetThreadTimes(thread, &created, &exited, &kernel, &user) != 0) {
				row.cpu = FileTime100ns(kernel) + FileTime100ns(user);
			}
			if (getDescription != nullptr) {
				PWSTR wide = nullptr;
				if (SUCCEEDED(getDescription(thread, &wide)) && wide != nullptr) {
					char narrow[256] = {};
					WideCharToMultiByte(CP_UTF8, 0, wide, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
					row.name = narrow;
					LocalFree(wide);
				}
			}
			if (queryStart != nullptr) {
				void* start = nullptr;
				if (queryStart(thread, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr) == 0 && start != nullptr) {
					row.start = AddressLabel(reinterpret_cast<std::uintptr_t>(start));
				}
			}
			if (row.name.empty()) { row.name = row.start.empty() ? std::string("-") : row.start; }
			snap.rows.push_back(std::move(row));
			CloseHandle(thread);
		} while (Thread32Next(list, &entry) != FALSE);
	}
	CloseHandle(list);
	return snap;
}

std::uint64_t Now100ns() {
	FILETIME ft = {};
	GetSystemTimeAsFileTime(&ft);
	return FileTime100ns(ft);
}

std::uint64_t ProcessAgeSeconds() {
	FILETIME created = {}, exited = {}, kernel = {}, user = {};
	if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) == 0) { return 0; }
	const std::uint64_t now = Now100ns();
	const std::uint64_t c   = FileTime100ns(created);
	return now > c ? (now - c) / 10'000'000ull : 0;
}

// 2000 lectures de RIP dans le thread le plus charge, a ~1 kHz.
void SampleRips(unsigned long tid, const char* name, int count = kSamples) {
	HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
	if (thread == nullptr) {
		std::fprintf(stderr, "[thread-prof] echantillonnage impossible (tid=%lu, OpenThread err=%lu)\n", tid, GetLastError());
		std::fflush(stderr);
		return;
	}
	std::vector<std::uint64_t> rips;
	rips.reserve(static_cast<std::size_t>(count));
	alignas(16) CONTEXT context = {};
	const std::uint64_t begin = Now100ns();
	for (int i = 0; i < count; ++i) {
		if (SuspendThread(thread) == static_cast<DWORD>(-1)) { break; }
		context.ContextFlags = CONTEXT_CONTROL;
		if (GetThreadContext(thread, &context) != 0) { rips.push_back(static_cast<std::uint64_t>(context.Rip)); }
		ResumeThread(thread);
		Sleep(1);
	}
	const std::uint64_t spent = Now100ns() - begin;
	CloseHandle(thread);
	if (rips.empty()) {
		std::fprintf(stderr, "[thread-prof] cible tid=%lu echantillons=0 (aucune lecture de RIP)\n", tid);
		std::fflush(stderr);
		return;
	}
	std::sort(rips.begin(), rips.end());
	std::vector<std::pair<std::uint64_t, int>> counts;
	for (std::size_t i = 0; i < rips.size();) {
		std::size_t j = i;
		while (j < rips.size() && rips[j] == rips[i]) { ++j; }
		counts.emplace_back(rips[i], static_cast<int>(j - i));
		i = j;
	}
	std::sort(counts.begin(), counts.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
	const double total = static_cast<double>(rips.size());
	const double rate = static_cast<double>(rips.size()) / (static_cast<double>(spent) / 10'000'000.0);
	std::fprintf(stderr, "[thread-prof] cible tid=%lu nom=%s echantillons=%zu distinct=%zu duree=%.2f s taux=%.0f Hz (top %d)\n",
	             tid, name, rips.size(), counts.size(), static_cast<double>(spent) / 10'000'000.0, rate,
	             std::min<int>(kTopRip, static_cast<int>(counts.size())));
	std::fflush(stderr);
	const int shown = std::min<int>(kTopRip, static_cast<int>(counts.size()));
	for (int i = 0; i < shown; ++i) {
		const auto& row = counts[static_cast<std::size_t>(i)];
		std::fprintf(stderr, "[thread-prof] rip %2d n=%4d %5.1f%% %s\n", i + 1, row.second,
		             100.0 * row.second / total, AddressLabel(static_cast<std::uintptr_t>(row.first)).c_str());
	}
	std::fflush(stderr);
}

void Loop(int periodSeconds) {
	GetThreadDescriptionFn       getDescription = nullptr;
	NtQueryInformationThreadFn   queryStart     = nullptr;
	if (HMODULE kernel32 = GetModuleHandleW(L"Kernel32.dll"); kernel32 != nullptr) {
		getDescription = reinterpret_cast<GetThreadDescriptionFn>(reinterpret_cast<void*>(GetProcAddress(kernel32, "GetThreadDescription")));
	}
	if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
		queryStart = reinterpret_cast<NtQueryInformationThreadFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")));
	}

	timeBeginPeriod(1);   // 1 ms : Sleep(1) doit tenir ~1 kHz pour l'echantillonnage
	Snapshot previous = TakeSnapshot(getDescription, queryStart);
	std::uint64_t previousAt = Now100ns();
	const unsigned long self = GetCurrentThreadId();

	while (true) {
		Sleep(static_cast<DWORD>(periodSeconds) * 1000u);
		Snapshot      current    = TakeSnapshot(getDescription, queryStart);
		const std::uint64_t now  = Now100ns();
		const double  interval   = static_cast<double>(now - previousAt) / 10'000'000.0;
		previousAt               = now;
		if (interval <= 0.0) { continue; }

		struct Row {
			unsigned long      tid;
			double             percent;
			std::string        name;
			std::string        start;
		};
		std::vector<Row> rows;
		rows.reserve(current.rows.size());
		double total = 0.0;
		for (const ThreadRow& thread : current.rows) {
			if (thread.tid == self) { continue; }
			const ThreadRow* before = nullptr;
			for (const ThreadRow& old : previous.rows) {
				if (old.tid == thread.tid) { before = &old; break; }
			}
			const std::uint64_t delta = before != nullptr && thread.cpu >= before->cpu ? thread.cpu - before->cpu : 0;
			const double        pct   = 100.0 * (static_cast<double>(delta) / 10'000'000.0) / interval;
			if (pct < 0.01) { continue; }
			rows.push_back(Row {thread.tid, pct, thread.name, thread.start});
			total += pct;
		}
		std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.percent > b.percent; });

		std::fprintf(stderr, "[thread-prof] t=%llu n=%zu periode=%.1f s total=%.1f %% d'un coeur\n",
		             static_cast<unsigned long long>(ProcessAgeSeconds()), rows.size(), interval, total);
		std::fflush(stderr);
		const int shown = std::min<int>(20, static_cast<int>(rows.size()));
		for (int i = 0; i < shown; ++i) {
			const Row& row = rows[static_cast<std::size_t>(i)];
			std::fprintf(stderr, "[thread-prof] %2d tid=%5lu core=%5.1f%% nom=%s\n", i + 1, row.tid, row.percent,
			             row.name.c_str());
		}
		std::fflush(stderr);

		// Pas d'echantillonnage avant 60 s : suspendre un thread d'initialisation a 1 kHz a tue
		// le process au demarrage (run prof570 du 23/11 04:58, mort a t=10 s).
		if (!rows.empty()) {
			if (ProcessAgeSeconds() >= 60) {
				SampleRips(rows[0].tid, rows[0].name.c_str());
				const char* topValue = std::getenv("APS5_THREAD_PROF_TOP");
				const int   topN     = topValue != nullptr ? std::atoi(topValue) : 1;
				for (int r = 1; r < topN && r < static_cast<int>(rows.size()); ++r) {
					SampleRips(rows[static_cast<std::size_t>(r)].tid, rows[static_cast<std::size_t>(r)].name.c_str(), 200);
				}
				// Cible explicite (APS5_THREAD_PROF_TARGET=module+offset) : on echantillonne aussi ce thread.
				if (const char* target = std::getenv("APS5_THREAD_PROF_TARGET"); target != nullptr && *target != 0) {
					for (const Row& row : rows) {
						if (row.tid != rows[0].tid && row.start == target) {
							SampleRips(row.tid, row.name.c_str());
							break;
						}
					}
				}
			} else {
				std::fprintf(stderr, "[thread-prof] echantillonnage differe (t=%llu s < 60 s)\n",
				             static_cast<unsigned long long>(ProcessAgeSeconds()));
				std::fflush(stderr);
			}
		}
		previous = std::move(current);
	}
}

} // namespace

extern "C" void Aps5ThreadProfStart() {
	static std::atomic<int> started {0};
	if (started.exchange(1) != 0) { return; }
	const int value = LeverPeriod();
	if (value == 0) { return; }
	const int period = (value >= 2 && value <= 60) ? value : 10;
	std::fprintf(stderr, "[thread-prof] levier=%d periode=%d s echantillons=%d @ ~1 kHz (top %d)\n", value, period,
	             kSamples, kTopRip);
	std::fflush(stderr);
	std::thread([period] { Arch::NameCurrentThread("thread-prof"); Loop(period); }).detach();
}
