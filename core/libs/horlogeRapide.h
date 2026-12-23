#pragma once
// [horloge] Meme heure que QueryPerformanceCounter, lue directement dans le compteur du processeur.
// Le passage par Windows et la conversion de steady_clock coutaient environ 5 % du fil d'execution.
// Etalonnage sur la premiere demi-seconde ; avant, ou si le compteur n'est pas constant, on garde QPC.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <x86intrin.h>

namespace HorlogeRapide {
struct Etat {
	std::atomic<uint64_t> rapport {0};   // tops QPC par top processeur, en 2^-64 ; 0 = pas etalonne
	uint64_t              tsc0 = 0;
	uint64_t              qpc0 = 0;
	std::atomic<int>      phase {0};     // 0 rien, 1 en cours, 2 depart pris, 3 etalonne ou refuse
};
inline constinit Etat g_etat {};

inline uint64_t Qpc() noexcept {
	LARGE_INTEGER v;
	QueryPerformanceCounter(&v);
	return static_cast<uint64_t>(v.QuadPart);
}
inline uint64_t Frequence() noexcept {
	static const uint64_t f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return static_cast<uint64_t>(v.QuadPart); }();
	return f;
}
inline uint64_t Tsc() noexcept { return __rdtsc(); }
// Couple (processeur, QPC) pris dans l'intervalle le plus court de 16 essais.
inline void Couple(uint64_t& tsc, uint64_t& qpc) noexcept {
	uint64_t mieux = ~0ull;
	for (int i = 0; i < 16; i++) {
		const uint64_t a = Tsc(), q = Qpc(), b = Tsc();
		if (b - a < mieux) { mieux = b - a; tsc = a + (b - a) / 2; qpc = q; }
	}
}
[[gnu::noinline, gnu::cold]] inline uint64_t Lent() noexcept {
	const uint64_t q = Qpc();
	int p = g_etat.phase.load(std::memory_order_acquire);
	if (p == 0 && g_etat.phase.compare_exchange_strong(p, 1)) {
		unsigned int a = 0x80000000u, b = 0, c = 0, d = 0;
		__asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
		bool constant = a >= 0x80000007u;
		if (constant) {
			a = 0x80000007u;
			__asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
			constant = (d & 0x100u) != 0;   // compteur constant entre coeurs et frequences
		}
		if (constant) Couple(g_etat.tsc0, g_etat.qpc0);
		g_etat.phase.store(constant ? 2 : 3, std::memory_order_release);
	} else if (p == 2 && q - g_etat.qpc0 > Frequence() / 2 && g_etat.phase.compare_exchange_strong(p, 1)) {
		uint64_t t = 0, f = 0;
		Couple(t, f);
		const auto r = (static_cast<unsigned __int128>(f - g_etat.qpc0) << 64) / (t - g_etat.tsc0);
		if (t > g_etat.tsc0 && (r >> 64) == 0) g_etat.rapport.store(static_cast<uint64_t>(r), std::memory_order_release);
		g_etat.phase.store(3, std::memory_order_release);
	}
	return q;
}
inline uint64_t Tops() noexcept {
	const uint64_t r = g_etat.rapport.load(std::memory_order_acquire);
	if (r == 0) [[unlikely]] return Lent();
	return g_etat.qpc0 + static_cast<uint64_t>((static_cast<unsigned __int128>(Tsc() - g_etat.tsc0) * r) >> 64);
}
// Heure comparee entre fils : la barriere empeche le processeur de la lire en avance.
inline uint64_t TopsOrdonnes() noexcept { _mm_lfence(); return Tops(); }
inline uint64_t Micros() noexcept {
	const uint64_t f = Frequence(), t = TopsOrdonnes();
	return f == 10000000u ? t / 10u : t / f * 1000000u + t % f * 1000000u / f;
}
}
#endif
