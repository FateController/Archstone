// FrameLat.cpp - levier APS5_FRAME_LAT (liaison\frame-lat.txt), 0 par defaut = totalement inerte.
//
// v3 : la case est clee par le tick maitre (celui que NextTick() rend et que le flip transporte
// dans flip.submitted_tick), et le fil de veille surveille LE MasterSemaphore du CommandScheduler.
// La ligne FL porte en plus le temps GPU mesure par requetes timestamp (debut/fin de chaque
// command buffer) et le nombre de soumissions depuis l'image precedente.

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

constexpr int      kSlots = 8192;
constexpr uint64_t kNone  = 0;

struct Frame {
	uint64_t t1 {kNone};
	uint64_t t2 {kNone};
	uint64_t t3 {kNone};
	uint64_t t4 {kNone};
	uint64_t gpu_ns {kNone};
	uint64_t gpu_img_ns {kNone};
};

Frame                 g_frames[kSlots];
std::atomic<uint64_t> g_gpu_tick {0};
std::atomic<uint64_t> g_submits {0};
std::atomic<uint64_t> g_last_submit {0};
std::atomic<uint64_t> g_gpu_ns_total {0};
std::atomic<uint64_t> g_gpu_ns_at_label {0};
std::atomic<uint64_t> g_submits_at_label {0};
std::atomic<bool>     g_on {false};

thread_local uint64_t tls_begin = 0;

double g_ticks_per_ns = 0.0;

void InitClock() {
	if (g_ticks_per_ns > 0.0) { return; }
	LARGE_INTEGER frequency = {};
	QueryPerformanceFrequency(&frequency);
	g_ticks_per_ns = static_cast<double>(frequency.QuadPart) / 1000000000.0;
	if (g_ticks_per_ns <= 0.0) { g_ticks_per_ns = 1.0; }
}

uint64_t NowRaw() {
	InitClock();
	LARGE_INTEGER counter = {};
	QueryPerformanceCounter(&counter);
	return static_cast<uint64_t>(static_cast<double>(counter.QuadPart) / g_ticks_per_ns);
}

uint64_t NowNs() {
	if (!g_on.load(std::memory_order_relaxed)) { return 0; }
	return NowRaw();
}

void* g_master = nullptr;

} // namespace

extern "C" {
void     Aps5FrameLatMaybeWatch();
void     Aps5MasterSemaphoreRefresh(void* self);
uint64_t Aps5MasterSemaphoreTick(void* self);
}

namespace {

void WatchLoop() {
	uint64_t seen = 0;
	while (true) {
		Aps5MasterSemaphoreRefresh(g_master);
		const uint64_t now_tick = Aps5MasterSemaphoreTick(g_master);
		if (now_tick > seen) {
			const uint64_t ts = NowNs();
			for (uint64_t t = seen + 1; t <= now_tick; ++t) { g_frames[t % kSlots].t4 = ts; }
			seen = now_tick;
			g_gpu_tick.store(seen, std::memory_order_release);
		}
		Sleep(1);
	}
}

} // namespace

extern "C" {

bool Aps5FrameLatOn() {
	return g_on.load(std::memory_order_relaxed);
}

void Aps5FrameLatBegin() {
	if (!Aps5FrameLatOn()) { return; }
	tls_begin = NowNs();
}

void Aps5FrameLatSubmit(uint64_t tick) {
	if (!Aps5FrameLatOn()) { return; }
	const uint64_t now = NowNs();
	Frame&         f   = g_frames[tick % kSlots];
	f.t1               = tls_begin == 0 ? now : tls_begin;
	f.t2               = now;
	f.t3               = kNone;
	f.t4               = kNone;
	f.gpu_ns           = kNone;
	f.gpu_img_ns       = kNone;
	g_submits.fetch_add(1, std::memory_order_relaxed);
	g_last_submit.store(tick, std::memory_order_release);
}

void Aps5FrameLatQueue(uint64_t tick) {
	if (!Aps5FrameLatOn()) { return; }
	g_frames[tick % kSlots].t3 = NowNs();
}

void Aps5FrameLatGpu(uint64_t counter) {
	(void)counter;   // la veille 1 kHz s en charge
}

void Aps5FrameLatGpuObserved(uint64_t done_tick) {
	if (!Aps5FrameLatOn()) { return; }
	const uint64_t now = NowNs();
	const uint64_t hi  = g_gpu_tick.load(std::memory_order_relaxed);
	for (uint64_t k = hi + 1; k <= done_tick; ++k) {
		g_frames[k % kSlots].t4 = now;
	}
	if (done_tick > hi) { g_gpu_tick.store(done_tick, std::memory_order_release); }
	if (done_tick != 0) {
		std::fprintf(stderr, "FLX tick=%llu t4=%llu\n", static_cast<unsigned long long>(done_tick),
		             static_cast<unsigned long long>(now));
	}
}

uint64_t Aps5FrameLatNow() {
	return NowRaw();
}

void Aps5FrameLatWait(uint64_t ns) {
	(void)ns;
}

// [rb-t] levier APS5_RB_T (Claude 15/12) : horloge commune (QPC en ns) des sondes [rb-t].
extern "C" bool Aps5RbTOn() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_RB_T");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}
extern "C" uint64_t Aps5RbTQpcToNs(uint64_t qpc) {
	static const double k = [] {
		LARGE_INTEGER f = {};
		QueryPerformanceFrequency(&f);
		return 1e9 / static_cast<double>(f.QuadPart);
	}();
	return static_cast<uint64_t>(static_cast<double>(qpc) * k);
}
extern "C" uint64_t Aps5RbTNowNs() {
	LARGE_INTEGER c = {};
	QueryPerformanceCounter(&c);
	return Aps5RbTQpcToNs(static_cast<uint64_t>(c.QuadPart));
}

void Aps5FrameLatGpuImage(uint64_t tick, uint64_t ns_total) {
	if (!Aps5FrameLatOn()) { return; }
	g_frames[tick % kSlots].gpu_img_ns = ns_total;
}

void Aps5FrameLatGpuNs(uint64_t tick, uint64_t ns) {
	if (!Aps5FrameLatOn()) { return; }
	g_frames[tick % kSlots].gpu_ns = ns;
	g_gpu_ns_total.fetch_add(ns, std::memory_order_relaxed);
}

void Aps5FrameLatLabel(uint64_t tick) {
	if (!Aps5FrameLatOn()) { return; }
	const uint64_t now   = NowNs();
	Frame&         f     = g_frames[tick % kSlots];
	const uint64_t ready = g_gpu_tick.load(std::memory_order_acquire);
	const uint64_t deja  = ready > tick ? ready - tick : 0;
	const uint64_t subs  = g_submits.load(std::memory_order_relaxed);
	const uint64_t since = subs - g_submits_at_label.exchange(subs, std::memory_order_relaxed);
	const uint64_t gn    = g_gpu_ns_total.load(std::memory_order_relaxed);
	const uint64_t gsum  = gn - g_gpu_ns_at_label.exchange(gn, std::memory_order_relaxed);
	std::fprintf(stderr,
	             "FL tick=%llu gpu=%llu t1=%llu t2=%llu t3=%llu t4=%llu t5=%llu gpu_ns=%llu "
	             "subs=%llu gpu_sum=%llu gpu_img=%llu deja=%llu\n",
	             static_cast<unsigned long long>(tick), static_cast<unsigned long long>(ready),
	             static_cast<unsigned long long>(f.t1), static_cast<unsigned long long>(f.t2),
	             static_cast<unsigned long long>(f.t3), static_cast<unsigned long long>(f.t4),
	             static_cast<unsigned long long>(now), static_cast<unsigned long long>(f.gpu_ns),
	             static_cast<unsigned long long>(since), static_cast<unsigned long long>(gsum),
	             static_cast<unsigned long long>(f.gpu_img_ns),
	             static_cast<unsigned long long>(deja));
}

void Aps5FrameLatMaybeWatch() {
	static std::atomic<int> started {0};
	if (!g_on.load(std::memory_order_relaxed) || g_master == nullptr) { return; }
	if (started.exchange(1) != 0) { return; }
	std::fprintf(stderr, "[frame-lat] t4 = observation du wait (pas de fil de veille)\n");
	std::fflush(stderr);
}

void Aps5FrameLatWatch(void* master) {
	g_master = master;
	Aps5FrameLatMaybeWatch();
}

void Aps5FrameLatStart() {
	static std::atomic<int> started {0};
	if (started.exchange(1) != 0) { return; }
	const char* value = getenv("APS5_FRAME_LAT");
	const int   lever = value != nullptr ? std::atoi(value) : 0;
	if (lever <= 0) { return; }
	InitClock();
	g_on.store(true, std::memory_order_release);
	std::fprintf(stderr, "[frame-lat] levier=%d (FL par tick, t4 = veille 1 kHz, gpu_ns = timestamps)\n", lever);
	std::fflush(stderr);
	Aps5FrameLatMaybeWatch();
}

} // extern "C"
