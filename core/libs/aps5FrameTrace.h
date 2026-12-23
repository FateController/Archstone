// [frame-trace] (Claude 14/12) Traceur du chemin critique d'une image. Levier APS5_FRAME_TRACE=1 (absent/0 =
// un test de booleen statique par point, rien d'autre). Arme apres APS5_FRAME_TRACE_DELAY_S (200 s par defaut),
// enregistre 2 s d'evenements horodates (QPC) de tous les fils dans un anneau unique, puis ecrit
// APS5_FRAME_TRACE_FILE (defaut frame-trace.bin) + .noms.txt (nom de chaque fil). Analyse : liaison\ft_analyse.py.
#pragma once
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <set>

namespace Aps5FrameTrace {
struct Ev { std::int64_t t; std::uint32_t tid; std::uint16_t id; std::uint16_t pad; std::uint64_t arg; };
inline constexpr std::uint32_t kCap = 1u << 21;
struct Conf { bool on = false; std::int64_t freq = 0, t_arm = 0, t_stop = 0; Ev* buf = nullptr; };
inline Conf& C() {
	static Conf c = [] {
		Conf r;
		const char* v = std::getenv("APS5_FRAME_TRACE");
		if (v == nullptr || v[0] != '1') return r;
		LARGE_INTEGER f, n; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&n);
		const char* d = std::getenv("APS5_FRAME_TRACE_DELAY_S");
		const long long delay = d != nullptr ? std::atoll(d) : 200;
		r.freq = f.QuadPart; r.t_arm = n.QuadPart + delay * f.QuadPart; r.t_stop = r.t_arm + 2 * f.QuadPart;
		r.buf = static_cast<Ev*>(VirtualAlloc(nullptr, sizeof(Ev) * kCap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		r.on = r.buf != nullptr;
		std::fprintf(stderr, "[frame-trace] actif : capture de 2 s dans %lld s\n", delay); std::fflush(stderr);
		return r;
	}();
	return c;
}
inline std::atomic<std::uint32_t>& Count() { static std::atomic<std::uint32_t> n{0}; return n; }
inline std::atomic<int>& Dumped() { static std::atomic<int> d{0}; return d; }
inline std::atomic<int>& Numero() { static std::atomic<int> n{0}; return n; }
inline void Relancer(int numero) {   // nouvelle capture de 2 s, fichier frame-trace-N.bin
	Conf& c = C();
	if (!c.on) return;
	LARGE_INTEGER n; QueryPerformanceCounter(&n);
	c.t_arm = n.QuadPart + 100 * c.freq;
	Numero().store(numero); Count().store(0);
	c.t_stop = n.QuadPart + c.freq / 5 + 2 * c.freq;
	Dumped().store(0);
	c.t_arm = n.QuadPart + c.freq / 5;
}
inline void Dump() {
	Conf& c = C();
	::Sleep(30);
	std::uint32_t n = Count().load(); if (n > kCap) n = kCap;
	const char* p = std::getenv("APS5_FRAME_TRACE_FILE");
	char auto_nom[64]; std::snprintf(auto_nom, sizeof(auto_nom), "frame-trace-%d.bin", Numero().load());
	const char* path = p != nullptr ? p : (Numero().load() > 0 ? auto_nom : "frame-trace.bin");
	if (FILE* f = std::fopen(path, "wb")) {
		std::int64_t hdr[2] = {c.freq, static_cast<std::int64_t>(n)};
		std::fwrite(hdr, 8, 2, f); std::fwrite(c.buf, sizeof(Ev), n, f); std::fclose(f);
	}
	char np[600]; std::snprintf(np, sizeof(np), "%s.noms.txt", path);
	if (FILE* f = std::fopen(np, "w")) {
		std::set<std::uint32_t> tids; for (std::uint32_t i = 0; i < n; ++i) tids.insert(c.buf[i].tid);
		for (auto tid: tids) {
			char name[256] = "";
			if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid)) {
				PWSTR w = nullptr;
				if (SUCCEEDED(GetThreadDescription(h, &w)) && w != nullptr) { WideCharToMultiByte(CP_UTF8, 0, w, -1, name, 255, nullptr, nullptr); LocalFree(w); }
				CloseHandle(h);
			}
			std::fprintf(f, "%u\t%s\n", tid, name);
		}
		std::fclose(f);
	}
	std::fprintf(stderr, "[frame-trace] %u evenements ecrits dans %s\n", n, path); std::fflush(stderr);
}
inline void E(std::uint16_t id, std::uint64_t arg = 0) {
	Conf& c = C();
	if (!c.on) return;
	LARGE_INTEGER now; QueryPerformanceCounter(&now);
	if (now.QuadPart < c.t_arm) return;
	if (now.QuadPart >= c.t_stop) { if (Dumped().exchange(1) == 0) Dump(); return; }
	const std::uint32_t i = Count().fetch_add(1, std::memory_order_relaxed);
	if (i >= kCap) return;
	c.buf[i] = Ev{now.QuadPart, GetCurrentThreadId(), id, 0, arg};
}
inline bool EnCapture() {
	Conf& c = C();
	if (!c.on) return false;
	LARGE_INTEGER now; QueryPerformanceCounter(&now);
	return now.QuadPart >= c.t_arm && now.QuadPart < c.t_stop;
}
inline void Pile() {   // appelant : 8 adresses de retour, decalees de la base du module
	if (!EnCapture()) return;
	void* p[8] = {};
	const USHORT n = RtlCaptureStackBackTrace(1, 8, p, nullptr);
	for (USHORT i = 0; i < n; ++i) {
		HMODULE m = nullptr;
		(void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(p[i]), &m);
		E(static_cast<std::uint16_t>(60 + i), static_cast<std::uint64_t>(static_cast<char*>(p[i]) - reinterpret_cast<char*>(m)));
	}
}
struct Scope {
	std::uint16_t end; std::uint64_t arg;
	Scope(std::uint16_t b, std::uint16_t e, std::uint64_t a = 0) : end(e), arg(a) { E(b, a); }
	Scope() : end(0), arg(0) {}
	~Scope() { if (end) E(end, arg); }
};
}   // namespace Aps5FrameTrace
#define APS5_FT_E(id, arg) ::Aps5FrameTrace::E((id), (arg))
#define APS5_FT_LAZY_SCOPE(b, e, arg) auto aps5_ft_scope_ = ::Aps5FrameTrace::C().on ? ::Aps5FrameTrace::Scope((b), (e), (arg)) : ::Aps5FrameTrace::Scope()
#define APS5_FT_SCOPE(b, e, arg) ::Aps5FrameTrace::Scope aps5_ft_scope_((b), (e), (arg))
#define APS5_FT_PILE() ::Aps5FrameTrace::Pile()
#else
#define APS5_FT_E(id, arg) ((void)0)
#define APS5_FT_SCOPE(b, e, arg) ((void)0)
#define APS5_FT_LAZY_SCOPE(b, e, arg) ((void)0)
#define APS5_FT_PILE() ((void)0)
#endif
