#pragma once
// [lent-0110] Tests only (ARCHSTONE_LENT=1, off for every player): names each memory operation of ours that keeps a thread
// more than 4 ms, so a frame that waited 25 ms for the upload thread has a culprit. Off: one test of a constant.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <windows.h>

namespace Lent {
inline bool On() {
	static const bool on = [] { const char* v = std::getenv("ARCHSTONE_LENT"); return v != nullptr && *v == '1'; }();
	return on;
}
inline int64_t Ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
inline thread_local int64_t t_noyau = 0;   // time inside VirtualProtect during the current operation (the rest: waiting for a lock)

// One operation, from its creation to the end of its scope.
struct Operation {
	const char* nom; uint64_t adresse, taille; int64_t debut;
	Operation(const char* n, uint64_t a, uint64_t t): nom(n), adresse(a), taille(t), debut(On() ? Ns() : 0) { if (debut != 0) t_noyau = 0; }
	~Operation() { Fin(); }
	void Fin() {
		if (debut == 0) return;
		const int64_t duree = Ns() - debut;
		debut = 0;
		if (duree < 4'000'000) return;
		static std::atomic<unsigned> lignes {0};
		if (lignes.fetch_add(1, std::memory_order_relaxed) >= 4000) return;
		wchar_t* w = nullptr; char fil[40] = "?";
		if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &w)) && w != nullptr) {
			(void)WideCharToMultiByte(CP_UTF8, 0, w, -1, fil, sizeof(fil), nullptr, nullptr); fil[sizeof(fil) - 1] = 0; LocalFree(w);
		}
		const auto fin = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
		std::fprintf(stderr, "[lent] %s %.1f ms dont noyau %.1f, fil %lu %s, %llx+%llx, unix_ms=%lld\n", nom, static_cast<double>(duree) / 1e6, static_cast<double>(t_noyau) / 1e6,
		             GetCurrentThreadId(), fil, static_cast<unsigned long long>(adresse), static_cast<unsigned long long>(taille), static_cast<long long>(fin));
	}
	Operation(const Operation&) = delete;
	Operation& operator=(const Operation&) = delete;
};
} // namespace Lent
