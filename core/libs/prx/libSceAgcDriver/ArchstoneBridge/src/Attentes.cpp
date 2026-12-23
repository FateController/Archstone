
// Attentes.cpp - leviers APS5_WAIT_PROF / APS5_VP_PROF (liaison\wait-prof.txt, vp-prof.txt).
// 0 (defaut) = inerte : un seul test de booleen statique par evenement, aucune lecture d'horloge.
//
// [wait-prof] par image : combien de fautes entrent dans HandleFault, combien attendent un
//   write-back GPU, duree murale de l'attente (p50/p95/max) et QUI attend (tid + point d'entree),
//   separement fil GPU (Wait direct) et fil invite (SendCommandSync + done.acquire()).
//   Mesure aussi le vkWaitSemaphores lui-meme (MasterSemaphore::Wait) pour distinguer l'attente
//   GPU pure de la mise en file.
// [vp-prof] chaque VirtualProtect : arme (protection non inscriptible) / ouvert (retour
//   inscriptible), appels/s, pages/s, duree moyenne/max.

#include <windows.h>
#include <tlhelp32.h>

#include "../../../../phaseProf.h"   // [phase-prof] levier 35
#include "../../../../pipeFast.h"    // [pipe-fast] levier 37

extern "C" int Aps5TuneGet(int slot);   // Tune.cpp (meme PRX), levier 43 = wait-dump

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// ---------------------------------------------------------------- horloge

double g_ticks_per_ns = 0.0;

void InitClock() {
	if (g_ticks_per_ns > 0.0) { return; }
	LARGE_INTEGER frequency = {};
	QueryPerformanceFrequency(&frequency);
	g_ticks_per_ns = static_cast<double>(frequency.QuadPart) / 1000000000.0;
	if (g_ticks_per_ns <= 0.0) { g_ticks_per_ns = 1.0; }
}

uint64_t NowNsRaw() {
	InitClock();
	LARGE_INTEGER counter = {};
	QueryPerformanceCounter(&counter);
	return static_cast<uint64_t>(static_cast<double>(counter.QuadPart) / g_ticks_per_ns);
}

uint64_t Now100ns() {
	FILETIME ft = {};
	GetSystemTimeAsFileTime(&ft);
	ULARGE_INTEGER v;
	v.LowPart  = ft.dwLowDateTime;
	v.HighPart = ft.dwHighDateTime;
	return v.QuadPart;
}

// Meme horodatage que [thread-prof] : age du processus, pour recouper les deux journaux.
uint64_t ProcessAgeSeconds() {
	FILETIME created = {}, exited = {}, kernel = {}, user = {};
	if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) == 0) { return 0; }
	ULARGE_INTEGER c;
	c.LowPart  = created.dwLowDateTime;
	c.HighPart = created.dwHighDateTime;
	const uint64_t now = Now100ns();
	return now > c.QuadPart ? (now - c.QuadPart) / 10000000ull : 0;
}

// ---------------------------------------------------------------- leviers

int LeverInt(const char* name, const char* file) {
	if (const char* dir = std::getenv("APS5_LEVER_DIR"); dir != nullptr) {
		char path[512] = {};
		std::snprintf(path, sizeof(path), "%s\\%s", dir, file);
		if (FILE* f = std::fopen(path, "r"); f != nullptr) {
			char         buf[32] = {};
			const size_t n       = std::fread(buf, 1, sizeof(buf) - 1, f);
			std::fclose(f);
			if (n > 0) { return std::atoi(buf); }
		}
	}
	const char* value = std::getenv(name);
	return value != nullptr ? std::atoi(value) : 0;
}

bool g_wait_on = false;
bool g_vp_on   = false;

// [fault-prof] decomposition du temps d une faute (levier Tune slot 9, defaut 0).
// Index : 0 resolve, 1 wait, 2 cache, 3 tex, 4 img, 5 strict, 6 read.
constexpr int         kFpSteps = 15;   // 20/12 Claude : +11 inv_suivi, 12 inv_lecture, 13 inv1_lent, 14 suivi_lent
std::atomic<uint64_t> g_fp_ns[kFpSteps] {};
std::atomic<uint64_t> g_fp_calls[kFpSteps] {};
extern "C" int        Aps5TuneGet(int index);
static inline bool    FpOn() { return Aps5TuneGet(9) != 0; }

// ---------------------------------------------------------------- identite des fils

using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, int, void*, unsigned long, unsigned long*);

std::string Hex(uint64_t v) {
	char buf[32] = {};
	std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
	return buf;
}

std::string AddressLabel(uintptr_t address) {
	if (address == 0) { return "-"; }
	HMODULE module = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       reinterpret_cast<LPCWSTR>(address), &module) && module != nullptr) {
		wchar_t path[MAX_PATH] = {};
		if (GetModuleFileNameW(module, path, MAX_PATH) > 0) {
			const wchar_t* base = wcsrchr(path, L'\\');
			base                = base != nullptr ? base + 1 : path;
			char narrow[MAX_PATH * 4] = {};
			WideCharToMultiByte(CP_UTF8, 0, base, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
			return std::string(narrow) + "+" + Hex(address - reinterpret_cast<uintptr_t>(module));
		}
	}
	return Hex(address);
}

// Nom (si le port en pose un) + adresse de depart, resolus une seule fois par tid.
void DescribeThread(uint32_t tid, char* out, size_t cap) {
	char   name[160] = {};
	HANDLE thread    = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid);
	if (thread != nullptr) {
		using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
		if (HMODULE k32 = GetModuleHandleW(L"Kernel32.dll"); k32 != nullptr) {
			auto getDescription = reinterpret_cast<GetThreadDescriptionFn>(
			    reinterpret_cast<void*>(GetProcAddress(k32, "GetThreadDescription")));
			if (getDescription != nullptr) {
				PWSTR wide = nullptr;
				if (SUCCEEDED(getDescription(thread, &wide)) && wide != nullptr) {
					WideCharToMultiByte(CP_UTF8, 0, wide, -1, name, sizeof(name) - 1, nullptr, nullptr);
					LocalFree(wide);
				}
			}
		}
		void* start = nullptr;
		if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
			auto queryStart = reinterpret_cast<NtQueryInformationThreadFn>(
			    reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")));
			if (queryStart != nullptr &&
			    queryStart(thread, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr) == 0 &&
			    start != nullptr) {
				const std::string label = AddressLabel(reinterpret_cast<uintptr_t>(start));
				if (name[0] == 0) {
					std::snprintf(name, sizeof(name), "%s", label.c_str());
				} else {
					const size_t used = std::strlen(name);
					std::snprintf(name + used, sizeof(name) - used, " (%s)", label.c_str());
				}
			}
		}
		CloseHandle(thread);
	}
	if (name[0] == 0) { std::snprintf(name, sizeof(name), "tid=%u", tid); }
	std::snprintf(out, cap, "%s", name);
}

// ---------------------------------------------------------------- echantillons (p50/p95)

constexpr uint32_t kRing = 16384;

uint32_t              g_hf_ring[kRing] = {};   // duree du handler de faute (ns)
std::atomic<uint32_t> g_hf_ring_at {0};

uint32_t              g_wait_ring[kRing] = {};   // ecriture non atomique assumee (valeur perimee au pire)
std::atomic<uint32_t> g_wait_ring_at {0};

void RingPush(uint32_t ns_value) {
	const uint32_t at = g_wait_ring_at.fetch_add(1, std::memory_order_relaxed);
	g_wait_ring[at % kRing] = ns_value;
}

void Percentiles(std::vector<uint32_t>& values, uint32_t* p50, uint32_t* p95, uint32_t* max) {
	*p50 = 0;
	*p95 = 0;
	*max = 0;
	if (values.empty()) { return; }
	std::sort(values.begin(), values.end());
	*max = values.back();
	*p50 = values[(values.size() - 1) * 50 / 100];
	*p95 = values[(values.size() - 1) * 95 / 100];
}

// ---------------------------------------------------------------- compte par fil

constexpr int kTidSlots = 64;

struct TidSlot {
	std::atomic<uint32_t> tid {0};
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> total_ns {0};
	std::atomic<uint64_t> max_ns {0};
	std::atomic<int>      described {0};
	char                  label[192] = {};
};

TidSlot g_tids[kTidSlots];

TidSlot* TidFor(uint32_t tid) {
	for (;;) {
		TidSlot* free_slot = nullptr;
		for (int i = 0; i < kTidSlots; ++i) {
			const uint32_t owner = g_tids[i].tid.load(std::memory_order_acquire);
			if (owner == tid) { return &g_tids[i]; }
			if (owner == 0 && free_slot == nullptr) { free_slot = &g_tids[i]; }
		}
		if (free_slot == nullptr) { return &g_tids[0]; }   // >64 fils : on retombe sur le premier
		uint32_t expected = 0;
		if (free_slot->tid.compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) { return free_slot; }
	}
}

// ---------------------------------------------------------------- compte par image

constexpr uint32_t kFrames = 1024;
constexpr uint32_t kWindow = 1024;

std::atomic<uint64_t> g_faults_slot[kFrames]  {};
std::atomic<uint64_t> g_waits_slot[kFrames]   {};   // fautes qui ont reellement attendu
std::atomic<uint64_t> g_wait_ns_slot[kFrames] {};
std::atomic<uint64_t> g_cur_frame {0};

// Fenetre courante : ecrite par le fil GPU (dump) et par les fils qui attendent (compteurs bruts).
struct Window {
	uint32_t frames                  = 0;
	uint32_t waits_per_frame[kWindow]   = {};
	uint32_t wait_us_per_frame[kWindow] = {};
	uint64_t faults            = 0;
	uint64_t waits             = 0;
	uint64_t wait_ns           = 0;
	uint64_t gpu_thread_waits  = 0;
	uint64_t guest_sync_waits  = 0;
	uint64_t no_wait           = 0;
	uint64_t sem_calls         = 0;
	uint64_t sem_ns            = 0;
	uint64_t sem_from_fault    = 0;
	uint64_t sem_max_ns        = 0;
	uint64_t vp_arm            = 0;
	uint64_t vp_open           = 0;
	uint64_t vp_ns             = 0;
	uint64_t vp_max_ns         = 0;
	uint64_t vp_pages          = 0;
	uint64_t vp_func           = 0;
	uint64_t vp_func_ns        = 0;
	uint64_t vp_func_max_ns    = 0;
	uint64_t handler_calls     = 0;   // [wait-prof] duree de RenderContext::HandleFault
	uint64_t handler_ns        = 0;
	uint64_t handler_max_ns    = 0;
};

Window                g_window;
std::atomic<uint64_t> g_next_report_ns {0};
uint64_t              g_window_start_ns = 0;

thread_local int tls_in_fault = 0;

// ---------------------------------------------------------------- corps

// ---------------------------------------------------------------- fault-prof : pages distinctes
// Table ouverte 64 K entrees, sans allocation, pour compter les PAGES distinctes fautives par
// image. Generation par image : une entree d'une generation precedente est reutilisable.
// Instrumentation seule : rien n'est appele quand fault-prof est a 0.
namespace {
constexpr int          kPageTableBits = 16;
constexpr int          kPageTableSize = 1 << kPageTableBits;
std::atomic<uint64_t>  g_page_key[kPageTableSize];
std::atomic<uint32_t>  g_page_gen[kPageTableSize];
std::atomic<uint32_t>  g_page_cur_gen {1};
std::atomic<uint64_t>  g_fp_faults_total {0};
std::atomic<uint64_t>  g_fp_pages_distinct {0};

unsigned PageSlot(uint64_t page) {
	return static_cast<unsigned>((page * 0x9E3779B97F4A7C15ull) >> (64 - kPageTableBits));
}
}   // namespace

extern "C" void Aps5FpNotePage(uint64_t page) {
	if (!FpOn()) { return; }
	g_fp_faults_total.fetch_add(1, std::memory_order_relaxed);
	const uint32_t gen  = g_page_cur_gen.load(std::memory_order_relaxed);
	unsigned       slot = PageSlot(page);
	for (int probe = 0; probe < 8; ++probe) {
		const unsigned index = (slot + static_cast<unsigned>(probe)) & (kPageTableSize - 1);
		const uint32_t seen  = g_page_gen[index].load(std::memory_order_relaxed);
		if (seen == gen) {
			if (g_page_key[index].load(std::memory_order_relaxed) == page) { return; }
			continue;
		}
		uint32_t old_gen = seen;
		if (!g_page_gen[index].compare_exchange_strong(old_gen, gen, std::memory_order_relaxed)) {
			continue;
		}
		g_page_key[index].store(page, std::memory_order_relaxed);
		g_fp_pages_distinct.fetch_add(1, std::memory_order_relaxed);
		return;
	}
}

std::atomic<uint64_t> g_fp_orphans {0};

extern "C" void Aps5FpNoteOrphan(int watched) {
	if (!FpOn() || watched != 0) { return; }
	g_fp_orphans.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Aps5FpNewFrame() { g_page_cur_gen.fetch_add(1, std::memory_order_relaxed); }

std::atomic<uint64_t> g_hot_frame_ctr {0};

extern "C" uint64_t Aps5CurrentFrame() { return g_hot_frame_ctr.load(std::memory_order_relaxed); }
extern "C" void Aps5ResidentAdvanceFrame();   // [resident-keep]
extern "C" unsigned long long Aps5HotPagesSkippedTotal();
extern "C" unsigned long long Aps5HotPagesCount();

extern "C" unsigned long long Aps5InvCoalesceRuns();
extern "C" unsigned long long Aps5InvCoalescePages();

void WaitReporterDump(uint64_t now) {
	// [K1] levier 43 « wait-dump » : 1 = comportement d'origine (rapport toutes les 5 s),
	// 0 = rapport coupe ; la fenetre repart de maintenant pour ne pas deborder au retour.
	if (Aps5TuneGet(43) <= 0) {
		g_window_start_ns = now;
		return;
	}
	const double seconds = static_cast<double>(now - g_window_start_ns) / 1e9;
	g_window_start_ns    = now;
	if (seconds <= 0.0) { return; }

	std::vector<uint32_t> waits_per_frame(g_window.waits_per_frame,
	                                      g_window.waits_per_frame + g_window.frames);
	std::vector<uint32_t> wait_us_per_frame(g_window.wait_us_per_frame,
	                                        g_window.wait_us_per_frame + g_window.frames);
	std::vector<uint32_t> samples;
	{
		const uint32_t used = std::min<uint32_t>(g_wait_ring_at.load(std::memory_order_relaxed), kRing);
		samples.assign(g_wait_ring, g_wait_ring + used);
	}
	uint32_t p50 = 0, p95 = 0, max = 0;
	Percentiles(samples, &p50, &p95, &max);
	uint32_t f_p50 = 0, f_p95 = 0, f_max = 0;
	Percentiles(waits_per_frame, &f_p50, &f_p95, &f_max);
	uint32_t m_p50 = 0, m_p95 = 0, m_max = 0;
	Percentiles(wait_us_per_frame, &m_p50, &m_p95, &m_max);

	if (g_wait_on) {
	std::fprintf(stderr,
	             "[wait-prof] t=%llu fenetre=%.2f s images=%u (%.1f img/s) fautes/img=%.1f "
	             "attente/img=%.1f p50=%.0f p95=%.0f max=%u | attente_ms/img=%.2f p50=%.2f p95=%.2f "
	             "max=%u | attente_us p50=%u p95=%u max=%u | fil_gpu=%llu invite=%llu "
	             "sans_blocage=%llu\n",
	             static_cast<unsigned long long>(ProcessAgeSeconds()), seconds, g_window.frames,
	             g_window.frames / seconds,
	             g_window.frames != 0 ? static_cast<double>(g_window.faults) / g_window.frames : 0.0,
	             g_window.frames != 0 ? static_cast<double>(g_window.waits) / g_window.frames : 0.0,
	             static_cast<double>(f_p50), static_cast<double>(f_p95), f_max,
	             g_window.frames != 0 ? static_cast<double>(g_window.wait_ns) / 1e6 / g_window.frames : 0.0,
	             static_cast<double>(m_p50) / 1000.0, static_cast<double>(m_p95) / 1000.0, m_max,
	             p50 / 1000, p95 / 1000, max / 1000,
	             static_cast<unsigned long long>(g_window.gpu_thread_waits),
	             static_cast<unsigned long long>(g_window.guest_sync_waits),
	             static_cast<unsigned long long>(g_window.no_wait));
	}
	{
		const uint32_t used_hf = std::min<uint32_t>(g_hf_ring_at.load(std::memory_order_relaxed), kRing);
		std::vector<uint32_t> hf(g_hf_ring, g_hf_ring + used_hf);
		uint32_t h50 = 0, h95 = 0, hmax = 0;
		Percentiles(hf, &h50, &h95, &hmax);
		std::fprintf(stderr,
		             "[wait-prof] handler n/s=%.0f moy=%llu us p50=%u p95=%u max=%u us | total=%.2f s "
		             "sur la fenetre (%.0f %% d un coeur), image=%.1f ms\n",
		             seconds > 0.0 ? static_cast<double>(g_window.handler_calls) / seconds : 0.0,
		             static_cast<unsigned long long>(g_window.handler_calls != 0
		                                                 ? g_window.handler_ns / g_window.handler_calls / 1000
		                                                 : 0),
		             h50 / 1000, h95 / 1000, hmax / 1000,
		             static_cast<double>(g_window.handler_ns) / 1e9,
		             static_cast<double>(g_window.handler_ns) / 1e9 / seconds * 100.0,
		             g_window.frames != 0 ? static_cast<double>(seconds) * 1000.0 / g_window.frames : 0.0);
		g_hf_ring_at.store(0, std::memory_order_relaxed);
		g_window.handler_calls  = 0;
		g_window.handler_ns     = 0;
		g_window.handler_max_ns = 0;
	}
	if (FpOn()) {
		static const char* const kNames[kFpSteps] = {"resolve", "wait", "cache", "tex", "img", "strict", "read",
                                                    "note_faute", "tests_bloc", "inv_64k", "inv_1",
                                                    "inv_suivi", "inv_lecture", "inv1_lent", "suivi_lent"};
		uint64_t n = 0;
		for (int i = 0; i < kFpSteps; ++i) { n = std::max(n, g_fp_calls[i].load(std::memory_order_relaxed)); }
		double total_us = 0.0;
		char   corps[512];
		int    at = 0;
		for (int i = 0; i < kFpSteps; ++i) {
			const uint64_t calls = g_fp_calls[i].load(std::memory_order_relaxed);
			const uint64_t ns    = g_fp_ns[i].load(std::memory_order_relaxed);
			const double   us    = n != 0 ? static_cast<double>(ns) / 1e3 / static_cast<double>(n) : 0.0;
			total_us += us;
			at += std::snprintf(corps + at, sizeof(corps) - at, "%s=%.1f us (%llu) ", kNames[i], us,
			                    static_cast<unsigned long long>(calls));
			if (at < 0) { at = 0; break; }
		}
		if (FpOn()) {
			static uint64_t last_faults = 0;
			static uint64_t last_pages  = 0;
			const uint64_t  faults      = g_fp_faults_total.load(std::memory_order_relaxed);
			const uint64_t  pages       = g_fp_pages_distinct.load(std::memory_order_relaxed);
			if (faults > last_faults) {
				const uint64_t delta_f = faults - last_faults;
				const uint64_t delta_p = pages - last_pages;
				std::fprintf(stderr,
				             "[fault-prof] pages_distinctes=%llu fautes=%llu taux_refaute=%.2f %% "
				             "(pages par faute=%.2f) orphelines=%llu (%.1f %%)\n",
				             static_cast<unsigned long long>(delta_p),
				             static_cast<unsigned long long>(delta_f),
				             delta_f != 0 ? 100.0 * static_cast<double>(delta_f - delta_p) / static_cast<double>(delta_f) : 0.0,
				             delta_p != 0 ? static_cast<double>(delta_f) / static_cast<double>(delta_p) : 0.0,
				             static_cast<unsigned long long>(g_fp_orphans.load(std::memory_order_relaxed)),
				             delta_f != 0 ? 100.0 * static_cast<double>(g_fp_orphans.load(std::memory_order_relaxed)) / static_cast<double>(delta_f) : 0.0);

				const unsigned long long runs  = Aps5InvCoalesceRuns();
				const unsigned long long pages_c = Aps5InvCoalescePages();
				if (runs != 0) {
					std::fprintf(stderr,
					             "[inv-coalesce] runs=%llu pages=%llu pages_par_run=%.2f\n", runs, pages_c,
					             static_cast<double>(pages_c) / static_cast<double>(runs));
				}
				static unsigned long long last_skipped = 0;
				const unsigned long long  skipped      = Aps5HotPagesSkippedTotal();
				const unsigned long long  chaudes      = Aps5HotPagesCount();
				if (skipped > last_skipped) {
					const unsigned long long delta = skipped - last_skipped;
					std::fprintf(stderr,
					             "[hot-pages] chaudes=%llu consommations_sans_rearm/s=%llu fautes/s=%llu\n",
					             chaudes, delta, faults);
					last_skipped = skipped;
				}
				std::fflush(stderr);
				last_faults = faults;
				last_pages  = pages;
			}
		}
		std::fprintf(stderr, "[fault-prof] fautes=%llu | %s| total_etapes=%.1f us/faute\n",
		             static_cast<unsigned long long>(n), corps, total_us);
		for (int i = 0; i < kFpSteps; ++i) {
			g_fp_ns[i].store(0, std::memory_order_relaxed);
			g_fp_calls[i].store(0, std::memory_order_relaxed);
		}
	}
	std::fprintf(stderr,
	             "[wait-prof] semaphore n=%llu moy=%llu us max=%llu us dont_depuis_faute=%llu "
	             "(une faute d un fil invite attend done.acquire(), pas ce semaphore)\n",
	             static_cast<unsigned long long>(g_window.sem_calls),
	             static_cast<unsigned long long>(g_window.sem_calls != 0 ? g_window.sem_ns / g_window.sem_calls / 1000 : 0),
	             static_cast<unsigned long long>(g_window.sem_max_ns / 1000),
	             static_cast<unsigned long long>(g_window.sem_from_fault));
	for (int i = 0; i < kTidSlots; ++i) {
		TidSlot&       slot  = g_tids[i];
		const uint64_t n     = slot.n.exchange(0, std::memory_order_relaxed);
		const uint64_t total = slot.total_ns.exchange(0, std::memory_order_relaxed);
		const uint64_t mx    = slot.max_ns.exchange(0, std::memory_order_relaxed);
		const uint32_t tid   = slot.tid.load(std::memory_order_relaxed);
		if (n == 0 || tid == 0) { continue; }
		if (slot.described.exchange(1, std::memory_order_acq_rel) == 0) {
			DescribeThread(tid, slot.label, sizeof(slot.label));
		}
		std::fprintf(stderr, "[wait-prof]   tid=%u n=%llu moyenne=%llu us max=%llu us total=%.2f s nom=%s\n",
		             tid, static_cast<unsigned long long>(n),
		             static_cast<unsigned long long>(total / n / 1000),
		             static_cast<unsigned long long>(mx / 1000),
		             static_cast<double>(total) / 1e9, slot.label);
	}
	if (g_vp_on) {
		std::fprintf(stderr,
		             "[vp-prof] t=%llu fenetre=%.2f s vp=%llu/s arme=%llu/s ouvert=%llu/s "
		             "pages=%llu/s duree_moy=%llu ns max=%llu us | fonction=%llu/s moy=%llu ns\n",
		             static_cast<unsigned long long>(ProcessAgeSeconds()), seconds,
		             static_cast<unsigned long long>(static_cast<double>(g_window.vp_arm + g_window.vp_open) / seconds),
		             static_cast<unsigned long long>(static_cast<double>(g_window.vp_arm) / seconds),
		             static_cast<unsigned long long>(static_cast<double>(g_window.vp_open) / seconds),
		             static_cast<unsigned long long>(static_cast<double>(g_window.vp_pages) / seconds),
		             static_cast<unsigned long long>((g_window.vp_arm + g_window.vp_open) != 0
		                                                 ? g_window.vp_ns / (g_window.vp_arm + g_window.vp_open)
		                                                 : 0),
		             static_cast<unsigned long long>(g_window.vp_max_ns / 1000),
		             static_cast<unsigned long long>(static_cast<double>(g_window.vp_func) / seconds),
		             static_cast<unsigned long long>(g_window.vp_func != 0 ? g_window.vp_func_ns / g_window.vp_func : 0));
	}
	std::fflush(stderr);
	g_window = Window {};
}

} // namespace

extern "C" {

void Aps5AttentesStart() {
	static std::atomic<int> started {0};
	if (started.exchange(1) != 0) { return; }
	g_wait_on = LeverInt("APS5_WAIT_PROF", "wait-prof.txt") != 0;
	g_vp_on   = LeverInt("APS5_VP_PROF", "vp-prof.txt") != 0;
	if (!g_wait_on && !g_vp_on && !FpOn()) { return; }
	InitClock();
	g_window_start_ns = NowNsRaw();
	std::fprintf(stderr, "[wait-prof] levier wait=%d vp=%d (rapport 5 s sur stderr)\n", g_wait_on ? 1 : 0,
	             g_vp_on ? 1 : 0);
	std::fflush(stderr);
}

int Aps5WaitProfOn() { return g_wait_on ? 1 : 0; }
int Aps5FaultProfOn() { return FpOn() ? 1 : 0; }
uint64_t Aps5FpNow() { return NowNsRaw(); }
void Aps5FpTally(int step, uint64_t t0) {
	if (t0 == 0 || step < 0 || step >= kFpSteps) { return; }
	if (!FpOn()) { return; }
	g_fp_ns[step].fetch_add(NowNsRaw() - t0, std::memory_order_relaxed);
	g_fp_calls[step].fetch_add(1, std::memory_order_relaxed);
}
int Aps5VpProfOn() { return g_vp_on ? 1 : 0; }

void Aps5WaitNoteFault() {
	if (!g_wait_on) { return; }
	const uint64_t frame = g_cur_frame.load(std::memory_order_relaxed);
	g_faults_slot[frame % kFrames].fetch_add(1, std::memory_order_relaxed);
}

uint64_t Aps5WaitFaultBegin() {
	if (!g_wait_on) { return 0; }
	tls_in_fault = 1;
	return NowNsRaw();
}

void Aps5WaitFaultEnd(uint64_t t0, int kind) {
	if (!g_wait_on || t0 == 0) {
		tls_in_fault = 0;
		return;
	}
	const uint64_t ns = NowNsRaw() - t0;
	tls_in_fault      = 0;
	if (kind == 0) {   // write-back en attente mais aucun blocage effectif
		g_window.no_wait++;
		return;
	}
	const uint64_t frame = g_cur_frame.load(std::memory_order_relaxed);
	g_waits_slot[frame % kFrames].fetch_add(1, std::memory_order_relaxed);
	g_wait_ns_slot[frame % kFrames].fetch_add(ns, std::memory_order_relaxed);
	RingPush(static_cast<uint32_t>(ns > 0xffffffffull ? 0xffffffffu : ns));
	if (kind == 1) {
		g_window.gpu_thread_waits++;
	} else {
		g_window.guest_sync_waits++;
	}
	TidSlot* slot = TidFor(GetCurrentThreadId());
	slot->n.fetch_add(1, std::memory_order_relaxed);
	slot->total_ns.fetch_add(ns, std::memory_order_relaxed);
	uint64_t previous = slot->max_ns.load(std::memory_order_relaxed);
	while (ns > previous && !slot->max_ns.compare_exchange_weak(previous, ns, std::memory_order_relaxed)) {
	}
}

// Fin d'image, fil GPU : ferme l'image precedente, alimente la fenetre, dump toutes les 5 s.
void Aps5WaitFrame(uint64_t frame) {
	// [hot-pages] compteur d'images INDEPENDANT des profils : il avance meme quand fault-prof,
	// wait-prof et vp-prof sont a 0 (config reelle de Fate).
	{
		static uint64_t hot_last_frame = ~0ull;
		if (frame != hot_last_frame) {
			hot_last_frame = frame;
			g_hot_frame_ctr.fetch_add(1, std::memory_order_relaxed);
			Aps5ResidentAdvanceFrame();   // [resident-keep] horloge de l hysteresis
			Aps5PhaseProf::MarkFrame();  // [boucle-perf v2] compteur d'images + fenetre de l'image
			Aps5PipeFast::Frame();        // [pipe-fast] levier 37, compteur d'images du rapport 10 s
		}
	}
	if (!g_wait_on && !g_vp_on && !FpOn()) { return; }
	const uint64_t previous = g_cur_frame.exchange(frame, std::memory_order_acq_rel);
	if (previous == frame) { return; }
	Aps5FpNewFrame();   // [fault-prof] nouvelle image : compteur de pages distinctes remis a zero
	if (g_wait_on && previous != 0) {
		const uint32_t slot   = static_cast<uint32_t>(previous % kFrames);
		const uint64_t faults = g_faults_slot[slot].exchange(0, std::memory_order_relaxed);
		const uint64_t waits  = g_waits_slot[slot].exchange(0, std::memory_order_relaxed);
		const uint64_t ns     = g_wait_ns_slot[slot].exchange(0, std::memory_order_relaxed);
		if (g_window.frames < kWindow) {
			g_window.waits_per_frame[g_window.frames]   = static_cast<uint32_t>(waits);
			g_window.wait_us_per_frame[g_window.frames] = static_cast<uint32_t>(ns / 1000);
			g_window.frames++;
		}
		g_window.faults += faults;
		g_window.waits += waits;
		g_window.wait_ns += ns;
	}
	// Le slot de la nouvelle image peut contenir les restes de l'image frame-kFrames.
	g_faults_slot[frame % kFrames].store(0, std::memory_order_relaxed);
	g_waits_slot[frame % kFrames].store(0, std::memory_order_relaxed);
	g_wait_ns_slot[frame % kFrames].store(0, std::memory_order_relaxed);

	const uint64_t now = NowNsRaw();
	uint64_t       due = g_next_report_ns.load(std::memory_order_relaxed);
	if (due == 0) {
		g_next_report_ns.store(now + 5000000000ull, std::memory_order_relaxed);
		return;
	}
	if (now < due) { return; }
	if (!g_next_report_ns.compare_exchange_strong(due, now + 5000000000ull, std::memory_order_relaxed)) { return; }
	WaitReporterDump(now);
}

uint64_t Aps5HfBegin() {
	if (!g_wait_on) { return 0; }
	return NowNsRaw();
}

void Aps5HfEnd(uint64_t t0) {
	if (t0 == 0) { return; }
	const uint64_t ns = NowNsRaw() - t0;
	g_window.handler_calls++;
	g_window.handler_ns += ns;
	if (ns > g_window.handler_max_ns) { g_window.handler_max_ns = ns; }
	const uint32_t at = g_hf_ring_at.fetch_add(1, std::memory_order_relaxed);
	g_hf_ring[at % kRing] = static_cast<uint32_t>(ns);
}

uint64_t Aps5SemWaitBegin() {
	if (!g_wait_on) { return 0; }
	return NowNsRaw();
}

void Aps5SemWaitEnd(uint64_t t0) {
	if (!g_wait_on || t0 == 0) { return; }
	const uint64_t ns = NowNsRaw() - t0;
	g_window.sem_calls++;
	g_window.sem_ns += ns;
	g_window.sem_max_ns = ns > g_window.sem_max_ns ? ns : g_window.sem_max_ns;
	if (tls_in_fault != 0) { g_window.sem_from_fault++; }
}

// --- VirtualProtect : t0 = 0 quand le levier est a 0, les deux appels sont alors sautes.
uint64_t Aps5VpBegin() {
	if (!g_vp_on) { return 0; }
	return NowNsRaw();
}

void Aps5VpEnd(uint64_t t0, int writable) {
	if (t0 == 0) { return; }
	const uint64_t ns = NowNsRaw() - t0;
	if (writable != 0) {
		g_window.vp_open++;
	} else {
		g_window.vp_arm++;
	}
	g_window.vp_ns += ns;
	g_window.vp_max_ns = ns > g_window.vp_max_ns ? ns : g_window.vp_max_ns;
	g_window.vp_pages++;
}

uint64_t Aps5VpFuncBegin() {
	if (!g_vp_on) { return 0; }
	return NowNsRaw();
}

void Aps5VpFuncEnd(uint64_t t0) {
	if (t0 == 0) { return; }
	const uint64_t ns = NowNsRaw() - t0;
	g_window.vp_func++;
	g_window.vp_func_ns += ns;
	g_window.vp_func_max_ns = ns > g_window.vp_func_max_ns ? ns : g_window.vp_func_max_ns;
}

// --- [wait-site] levier 44 : compteur par site d attente GPU (0 = inerte).
// Un site = un point d appel instrumente (cf. liaison\WAIT-SITES.md). Compteurs par fenetre de
// 10 s remis a zero a chaque ligne, plus le cumul depuis le demarrage. Aucun autre effet.
constexpr int kWaitSiteCount = 32;

struct WaitSiteSlot {
	std::atomic<uint64_t> window_count {0};
	std::atomic<uint64_t> window_ns {0};
	std::atomic<uint64_t> total_count {0};
	std::atomic<uint64_t> total_ns {0};
};

WaitSiteSlot          g_wait_site[kWaitSiteCount];
std::atomic<uint64_t> g_wait_site_next_ns {0};
std::atomic<int>      g_wait_site_on {-1};

bool WaitSiteOn() {
	int value = g_wait_site_on.load(std::memory_order_relaxed);
	if (value < 0) {
		value = Aps5TuneGet(44) != 0 ? 1 : 0;
		if (value != 0) {
			std::fprintf(stderr, "[wait-site] levier 44=1 : compteur par site, une ligne toutes les 10 s\n");
			std::fflush(stderr);
		}
		g_wait_site_on.store(value, std::memory_order_relaxed);
	}
	return value != 0;
}

void WaitSiteDump() {
	char line[2048];
	int  n = std::snprintf(line, sizeof(line), "[wait-site] 10.0s");
	for (int i = 0; i < kWaitSiteCount && n > 0 && n < static_cast<int>(sizeof(line)) - 80; i++) {
		const uint64_t count = g_wait_site[i].window_count.exchange(0, std::memory_order_relaxed);
		const uint64_t ns    = g_wait_site[i].window_ns.exchange(0, std::memory_order_relaxed);
		if (count == 0) { continue; }
		const uint64_t tot_count = g_wait_site[i].total_count.load(std::memory_order_relaxed);
		const uint64_t tot_ns    = g_wait_site[i].total_ns.load(std::memory_order_relaxed);
		n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n),
		                   " s%d=%llux/%lluus(%llux/%lluus)", i, static_cast<unsigned long long>(count),
		                   static_cast<unsigned long long>(ns / 1000),
		                   static_cast<unsigned long long>(tot_count),
		                   static_cast<unsigned long long>(tot_ns / 1000));
	}
	if (n > 0) {
		std::fprintf(stderr, "%s\n", line);
		std::fflush(stderr);
	}
}

uint64_t Aps5WaitSiteBegin(int site) {
	if (site < 0 || site >= kWaitSiteCount || !WaitSiteOn()) { return 0; }
	return NowNsRaw();
}

void Aps5WaitSiteEnd(int site, uint64_t t0) {
	if (t0 == 0) { return; }
	const uint64_t now = NowNsRaw();
	const uint64_t ns  = now - t0;
	g_wait_site[site].window_count.fetch_add(1, std::memory_order_relaxed);
	g_wait_site[site].window_ns.fetch_add(ns, std::memory_order_relaxed);
	g_wait_site[site].total_count.fetch_add(1, std::memory_order_relaxed);
	g_wait_site[site].total_ns.fetch_add(ns, std::memory_order_relaxed);
	uint64_t due = g_wait_site_next_ns.load(std::memory_order_relaxed);
	if (due == 0) {
		g_wait_site_next_ns.store(now + 10000000000ull, std::memory_order_relaxed);
		return;
	}
	if (now < due) { return; }
	if (!g_wait_site_next_ns.compare_exchange_strong(due, now + 10000000000ull, std::memory_order_relaxed)) {
		return;
	}
	WaitSiteDump();
}

} // extern "C"

