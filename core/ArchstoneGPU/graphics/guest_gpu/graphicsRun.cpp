#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/renderDiagnostics.h"
#include "batchPolicy.h"
#include "aps5GpuPace.h"   // [gpu-pace] levier APS5_GPU_PACE
#include "common/waitSite.h"   // [wait-site] levier 44

#include "common/assert.h"
#include "common/debugCounters.h"
#if defined(ARCHPC_ARCH)
#include "common/fallback.h"
#endif
#include "common/hackNotice.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#if defined(_MSC_VER) || defined(__clang__)
#  include <intrin.h>   // [rb-false-dep v3] _ReturnAddress
#endif
#include "graphics/guest_gpu/aps5Speculate.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/scout.h"
#include "graphics/guest_gpu/psrShaders.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/rayTracing.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/upscaler/frameGen.h"   // [gen-images]
#include "graphics/host_gpu/renderer/renderContext.h"

#include "phaseProf.h"   // [phase-prof] levier 35
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"
#include "libs/errno.h"

#include <chrono>
#include <cstdlib>

#include <xxhash.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <cstdio>
#include <cstring>
#include <string>
#include <deque>
#include <memory>
#include "aps5FrameTrace.h"   // [frame-trace]
#include "visibiliteLien.h"   // [vis-cpu] visibilite calculee sur le processeur, inerte a 0
#include "trianglesLien.h"   // [triangles] reglage du jeu doIndexBufferCulling en direct
#include "graphics/host_gpu/renderer/positionsAvant.h"   // [avant]
#include "graphics/host_gpu/renderer/photoRecon.h"   // [photo-recon]
#include "compteTuiles.h"   // [compte] aller-retour evite
#include "decalquesLien.h"   // [decal] masques des decalques faits par le processeur
#include "reglagesLien.h"   // [reglages] autres reglages du jeu en direct (mesures)

// [wait-watch] Registre des attentes bloquantes + chien de garde.
// Constat du 27/11 (deux gels, deux signatures differentes) : chaque gel est une attente sans
// borne dont le proprietaire est lui-meme bloque. Une photo de piles par gel ne suffit pas : il
// faut la liste ORDONNEE des attentes en cours. Chaque site bloquant enregistre son nom et son
// heure dans un tableau thread-local ; un fil de surveillance, quand la progression est figee,
// imprime tous les sites ouverts avec leur duree.
namespace {
struct WaitWatchTable {
	static constexpr int kSlots = 192;
	struct alignas(64) Slot {
		std::atomic<const char*> site{nullptr};
		std::atomic<uint64_t> since{0};
	};
	Slot slots[kSlots];
	std::atomic<uint32_t>    next {0};
};
WaitWatchTable g_ww;
thread_local int t_ww_slot = -1;
constexpr char kExecutionSite[] = "ex: op";
std::atomic<uint64_t> g_ww_progress {0};
std::atomic<int>      g_ww_dumping {0};

// [gel-diag] Etat de l executeeur, pour le chien de garde du 05/12 (passif : quelques
// ecritures atomiques par operation, aucune synchronisation ajoutee). Le gel de 23 min
// montrait emis/execute figes avec un ecart de 1220 sans qu aucun fil n en parle.
// One cache line per writer. Only the watchdog needs queue depths.
std::atomic<bool> g_exe_staged {false};
alignas(64) std::atomic<uint64_t> g_exe_emitted {0};
alignas(64) std::atomic<uint64_t> g_exe_taken {0};
std::atomic<uint64_t> g_exe_resolved {0};
alignas(64) std::atomic<uint64_t> g_exe_executed {0};
std::atomic<int>      g_exe_op_kind {-1};
std::atomic<uint64_t> g_exe_op_seq {0};
std::atomic<int>      g_exe_op_queue {-1};
std::atomic<int>      g_exe_in_op {0};
std::atomic<int>      g_exe_thread_alive {0};
// [pause-menu] instance GPU, non thread-local, pour le fil de surveillance.
std::atomic<Libs::Graphics::GuestGpu*> g_pause_gpu {nullptr};

bool ExecWakeEnabled() {
	static const bool on = [] {
		const char* text = std::getenv("APS5_EXEC_WAKE");
		return text != nullptr && std::atoi(text) != 0;
	}();
	return on;
}

// [pause-menu] Lit %LOCALAPPDATA%\Archstone\pause.txt et retient les soumissions tant que le
// menu du port est ouvert. Inerte tant que APS5_PAUSE_LEVER n'est pas arme : sans ce levier, le
// fichier est ignore et rien ne change.
void PauseWatch() {
	static const bool actif = [] {
		const char* text = std::getenv("APS5_PAUSE_LEVER");
		return text != nullptr && std::atoi(text) != 0;
	}();
	if (!actif) {
		return;
	}
	const char* lad = std::getenv("LOCALAPPDATA");
	if (lad == nullptr || lad[0] == '\0') {
		return;
	}
	static int dernier = -1;
	char chemin[520];
	std::snprintf(chemin, sizeof(chemin), "%s\\Archstone\\pause.txt", lad);
	FILE* f = std::fopen(chemin, "r");
	if (f == nullptr) {
		return;
	}
	int valeur = 0;
	if (std::fscanf(f, "%d", &valeur) != 1) {
		valeur = 0;
	}
	std::fclose(f);
	if (valeur == dernier) {
		return;
	}
	dernier = valeur;
	Libs::Graphics::GuestGpu* gpu = g_pause_gpu.load(std::memory_order_relaxed);
	if (gpu == nullptr) {
		return;
	}
	if (valeur != 0) {
		const bool retenu = gpu->HoldSubmissions(2000);
		std::fprintf(stderr, "[pause-menu] menu ouvert : soumissions retenues (%s)\n", retenu ? "ok" : "timeout");
	} else {
		gpu->ReleaseSubmissions();
		std::fprintf(stderr, "[pause-menu] menu ferme : soumissions relancees\n");
	}
	std::fflush(stderr);
}

// [thread-dump] (Claude, 05/12) photo de tous les fils au premier gel : ArchShim/src/ThreadDump.cpp.
extern "C" void Aps5DumpAllThreads(const char* why);

void ExeGelWatch(uint64_t now) {
	static uint64_t last_exec   = 0;
	static uint64_t last_change = 0;
	static uint64_t last_dump   = 0;
	const uint64_t exec    = g_exe_executed.load(std::memory_order_relaxed);
	const auto emitted = g_exe_emitted.load(std::memory_order_relaxed);
	const auto pending = ArchCommands::Backlog::Read(emitted, g_exe_taken.load(std::memory_order_relaxed),
	    g_exe_resolved.load(std::memory_order_relaxed), g_exe_op_seq.load(std::memory_order_relaxed),
	    g_exe_staged.load(std::memory_order_relaxed));
	if (exec != last_exec || (!pending.input && !pending.ready)) {
		last_exec   = exec;
		last_change = now;
		last_dump   = 0;
		return;
	}
	if (last_change == 0 || now - last_change < 5'000'000ULL) {
		return;
	}
	if (last_dump != 0 && now - last_dump < 5'000'000ULL) {
		return;
	}
	const bool first_dump = last_dump == 0;
	last_dump = now;
	std::fprintf(stderr,
	             "[exec-gel] %.1f s sans execution : emis=%llu execute=%llu ops=%llu resolues=%llu "
	             "op=%d seq=%llu queue=%d dans_op=%d fil_executeur=%d\n",
	             static_cast<double>(now - last_change) / 1e6,
	             static_cast<unsigned long long>(emitted),
	             static_cast<unsigned long long>(exec),
	             static_cast<unsigned long long>(pending.input),
	             static_cast<unsigned long long>(pending.ready),
	             g_exe_op_kind.load(std::memory_order_relaxed),
	             static_cast<unsigned long long>(g_exe_op_seq.load(std::memory_order_relaxed)),
	             g_exe_op_queue.load(std::memory_order_relaxed),
	             g_exe_in_op.load(std::memory_order_relaxed),
	             g_exe_thread_alive.load(std::memory_order_relaxed));
	std::fflush(stderr);
	if (first_dump) {
		Aps5DumpAllThreads("exec-gel : premier gel de l'execution");   // une seule photo par processus
	}
}

uint64_t WwNowUs() {
#if defined(_WIN32)
	return static_cast<uint64_t>(GetTickCount64()) * 1000u;   // [nuit] seuils en secondes : une lecture memoire suffit
#endif
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
	    std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct WaitWatch {
	const char* name;
	explicit WaitWatch(const char* n): name(n) {
		if (t_ww_slot < 0) {
			const uint32_t slot = g_ww.next.fetch_add(1);
			t_ww_slot           = slot < uint32_t(WaitWatchTable::kSlots) ? int(slot) : WaitWatchTable::kSlots - 1;
		}
		g_ww.slots[t_ww_slot].site.store(n, std::memory_order_relaxed);
		g_ww.slots[t_ww_slot].since.store(WwNowUs(), std::memory_order_relaxed);
	}
	~WaitWatch() {
		g_ww.slots[t_ww_slot].site.store(nullptr, std::memory_order_relaxed);
	}
};

bool WaitWatchDump(uint64_t stalled_us) {
	if (g_ww_dumping.exchange(1) != 0) {
		return false;
	}
	const uint64_t now = WwNowUs();
	int            open = 0;
	for (int i = 0; i < WaitWatchTable::kSlots; i++) {
		if (g_ww.slots[i].site.load(std::memory_order_relaxed) != nullptr) {
			open++;
		}
	}
	if (open == 0) {
		g_ww_dumping.store(0);
		return false;
	}
	char           line[240];
	std::snprintf(line, sizeof(line), "[wait-watch] progression figee depuis %.1f s : attentes ouvertes\n",
	              static_cast<double>(stalled_us) / 1e6);
	fputs(line, stderr);
	for (int i = 0; i < WaitWatchTable::kSlots; i++) {
		const char* site = g_ww.slots[i].site.load(std::memory_order_relaxed);
		if (site == nullptr) {
			continue;
		}
		const uint64_t since = g_ww.slots[i].since.load(std::memory_order_relaxed);
		// Format operation details only on a stall, never in the execution loop.
		char operation[96];
		if (site == kExecutionSite) {
			std::snprintf(operation, sizeof(operation), "ex: op kind=%d seq=%llu queue=%d",
			              g_exe_op_kind.load(std::memory_order_relaxed),
			              static_cast<unsigned long long>(g_exe_op_seq.load(std::memory_order_relaxed)),
			              g_exe_op_queue.load(std::memory_order_relaxed));
			site = operation;
		}
		std::snprintf(line, sizeof(line), "[wait-watch]   fil %d : %s depuis %.1f s\n", i, site,
		              now >= since ? static_cast<double>(now - since) / 1e6 : 0.0);
		fputs(line, stderr);
	}
	fflush(stderr);
	g_ww_dumping.store(0);
	return true;
}

void WaitWatchLoop() {
	uint64_t last     = g_ww_progress.load();
	uint64_t last_now = WwNowUs();
	for (;;) {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		const uint64_t now = WwNowUs();
		ExeGelWatch(now);
		PauseWatch();
		const uint64_t cur = g_ww_progress.load();
		if (cur != last) {
			last     = cur;
			last_now = now;
			continue;
		}
		if (now - last_now >= 8'000'000ULL) {
			if (WaitWatchDump(now - last_now)) {
				last_now = now;
			}
		}
	}
}
}   // namespace


// [op-hist] ou partent les 1,86 M operations GPU par fenetre : compteur par genre, et temps
// echantillonne (1 operation sur 64) pour ne pas payer deux lectures d'horloge par operation.
// Sortie toutes les 262 144 operations sous la forme [op-hist] ... sur stderr (log du jeu).
namespace {
// Only ExecutionThread consumes and prints these samples.
thread_local uint64_t g_ohist_n[8]{};
thread_local uint64_t g_ohist_us[8]{};
thread_local uint64_t g_ohist_tick{};
const char* const     kOHistNames[8] = {"draw-index", "draw-auto", "draw-indirect", "dispatch",
                                        "dispatch-indirect", "callback", "?", "?"};
inline void OHistCount(int k) { ++g_ohist_n[k & 7]; }
inline void OHistTime(int k, uint64_t us) { g_ohist_us[k & 7] += us; }
void OHistMaybePrint() {
	uint64_t tot_n = 0;
	uint64_t tot_us = 0;
	for (int i = 0; i < 8; ++i) {
		tot_n += g_ohist_n[i];
		tot_us += g_ohist_us[i];
	}
	std::fprintf(stderr, "[op-hist] total=%llu ops (temps echantillonne 1/64 : %llu us)\n",
	             static_cast<unsigned long long>(tot_n), static_cast<unsigned long long>(tot_us));
	for (int i = 0; i < 8; ++i) {
		const uint64_t c = g_ohist_n[i];
		if (c == 0) {
			continue;
		}
		const uint64_t u   = g_ohist_us[i];
		const double   pct = tot_n ? (100.0 * static_cast<double>(c) / static_cast<double>(tot_n)) : 0.0;
		std::fprintf(stderr, "[op-hist]   %-16s n=%llu (%5.1f %%) temps=%llu us moy=%.3f us\n",
		             kOHistNames[i], static_cast<unsigned long long>(c), pct,
		             static_cast<unsigned long long>(u),
		             c ? (static_cast<double>(u) / (static_cast<double>(c) / 64.0)) : 0.0);
	}
	std::fflush(stderr);
}
}  // namespace

// [op-chain prof] APS5_OPCHAIN_PROF=1 : comptage par genre d'operation (compteurs non echantillonnes)
// et temps echantillonne, plus un compteur des grilles de dispatch carrees (z=1) — les candidates
// downsample, prealable a la reduction de mips. Instrumentation seule, aucun effet sur l'execution.
// Defaut 0 (levier absent = rien ne change).
namespace {
std::atomic<uint64_t> g_ocp_n[8];
std::atomic<uint64_t> g_ocp_us[8];
std::atomic<uint64_t> g_ocp_disp {0};
std::atomic<uint64_t> g_ocp_square {0};
std::atomic<uint64_t> g_ocp_tick {0};
bool OpChainProfOn() {
	static const bool on = [] {
		const char* text = std::getenv("APS5_OPCHAIN_PROF");
		return text != nullptr && std::atoi(text) != 0;
	}();
	return on;
}
// APS5_MIPS_PROF=1 : comptage seul des dispatches candidats a une reduction de mips (grille carree,
// z=1). Partage les compteurs de la chaine d'operations mais publie sa propre ligne. Defaut 0.
bool MipsProfOn() {
	static const bool on = [] {
		const char* text = std::getenv("APS5_MIPS_PROF");
		return text != nullptr && std::atoi(text) != 0;
	}();
	return on;
}
void OpChainCount(const Libs::Graphics::GpuOperation& op) {
	g_ocp_n[static_cast<int>(op.kind) & 7].fetch_add(1, std::memory_order_relaxed);
	if (op.kind == Libs::Graphics::GpuOperationKind::DispatchDirect) {
		g_ocp_disp.fetch_add(1, std::memory_order_relaxed);
		const uint32_t x = op.dispatch.thread_group_x;
		const uint32_t y = op.dispatch.thread_group_y;
		const uint32_t z = op.dispatch.thread_group_z;
		if (z == 1 && x > 1 && x == y) {
			g_ocp_square.fetch_add(1, std::memory_order_relaxed);
		}
	}
}
void OpChainTime(int k, uint64_t us) { g_ocp_us[k & 7].fetch_add(us, std::memory_order_relaxed); }
void OpChainMaybePrint() {
	if (!OpChainProfOn() && !MipsProfOn()) {
		return;
	}
	if ((g_ocp_tick.fetch_add(1, std::memory_order_relaxed) & 262143) != 0) {
		return;
	}
	if (MipsProfOn()) {
		std::fprintf(stderr, "[mips-prof] dispatch=%llu carres(z=1)=%llu\n",
		             static_cast<unsigned long long>(g_ocp_disp.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(g_ocp_square.load(std::memory_order_relaxed)));
		std::fflush(stderr);
		if (!OpChainProfOn()) {
			return;
		}
	}
	uint64_t tot = 0;
	for (int i = 0; i < 8; ++i) {
		tot += g_ocp_n[i].load(std::memory_order_relaxed);
	}
	std::fprintf(stderr, "[op-chain] total=%llu dispatch=%llu carres(z=1)=%llu\n",
	             static_cast<unsigned long long>(tot),
	             static_cast<unsigned long long>(g_ocp_disp.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_ocp_square.load(std::memory_order_relaxed)));
	for (int i = 0; i < 8; ++i) {
		const uint64_t c = g_ocp_n[i].load(std::memory_order_relaxed);
		if (c == 0) {
			continue;
		}
		const uint64_t u   = g_ocp_us[i].load(std::memory_order_relaxed);
		const double   pct = tot ? (100.0 * static_cast<double>(c) / static_cast<double>(tot)) : 0.0;
		std::fprintf(stderr, "[op-chain]   %-16s n=%llu (%5.1f %%) moy=%llu us (echantillon 1/64)\n",
		             kOHistNames[i], static_cast<unsigned long long>(c), pct,
		             static_cast<unsigned long long>(c ? (u * 64 / c) : 0));
	}
	std::fflush(stderr);
}
}  // namespace
#include <mutex>
#include <unordered_map>
#include <semaphore>
#include "urgentCompletion.h"
#include <string_view>
#include <thread>
#include <utility>
#include <type_traits>
#include <utility>
#include <vector>
extern "C" void Aps5OmbresLampes_nid_no_patch(int n);   // [ombres-moyen] RenderSizeAtLoad.cpp

extern "C" {
thread_local int g_archpc_srt_stage = 0;
}

extern "C" {
void Aps5SrtCauseCounters(uint64_t* counts, uint64_t* ns);
int  Aps5ResolveFixLine(char* buf, int cap);
void Aps5ResolveFixNoteIn(uint32_t kind, uint32_t is_null);
extern "C" {
extern std::atomic<uint64_t> g_aps5_rgp_calls;
extern std::atomic<uint64_t> g_aps5_rgp_ret[16];
extern std::atomic<uint64_t> g_aps5_ind[4];
extern std::atomic<uint64_t> g_aps5_ahead[6];
extern std::atomic<uint64_t> g_aps5_mat_ret[32];
extern "C" int Aps5SrtTraceDump(char* out, int cap);
extern "C" int Aps5TileTraceDump(char* out, int cap);
extern "C" int Aps5TileTraceFlag(void);
extern "C" int      Aps5GpuOpProfOn(void);
extern "C" uint64_t Aps5SrtExecFaults(void);
extern "C" uint64_t Aps5FaultStat(int what);
}
void Aps5ResolveFixNoteHint1(void);
extern thread_local uint32_t g_archpc_walk_cause;
}

namespace Libs::Graphics {

// Ordinal monotone des draws, utilise par le journal de tiling (tile.cpp). Incremente seulement
// quand APS5_TILE_TRACE est actif : cout nul en temps normal.
std::atomic<uint64_t> g_aps5_draw_seq {0};

static thread_local CommandProcessor* g_current_processor = nullptr;
static thread_local Pm4Execution*     g_current_execution = nullptr;
static thread_local bool              g_gpu_thread        = false;
static thread_local GuestGpu*         g_executing_gpu     = nullptr;
static thread_local bool              g_cp_thread         = false;
static thread_local GuestGpu*         g_gpu_state         = nullptr;

constexpr size_t OperationQueueSize = 16384;   // [anneau] 4096 -> 16384 (~3 images)
constexpr size_t ResolvedQueueSize = 256;
constexpr auto BlockedRetryInterval = std::chrono::microseconds(20);

// ---------------------------------------------------------------- resolve-all
// Levier APS5_RESOLVE_ALL (liaison\resolve-all.txt, 0 par defaut) :
//   0 = comportement actuel : les draws table_hint == 1 ou NativeXprLikely ne sont PAS resolus en
//       avance, le fil Execute fait GetProgram + MaterializeResources lui-meme ;
//   1 = ils sont resolus en avance comme les autres et Execute consomme le resultat ;
//   2 = verification : resolus en avance, Execute refait son propre travail et compare l'empreinte
//       d'entree (adresses de registres shader, user_sgpr, ids de contexte et de config) a celle
//       enregistree au moment de la resolution. Les ecarts sont comptes, Execute utilise son resultat.
// La mesure des causes tourne dans tous les modes : une ligne [resolve-all] toutes les 5 s.
namespace {

enum Aps5DrawCause : uint32_t {
	kCauseResolved = 0,
	kCauseTable    = 1,
	kCauseNative   = 2,
	kCauseBoth     = 3,
	kCauseOther    = 4,
};

// resolve-fix : 0 = comportement actuel (un dispatch dont la table Scout rend 1 n'est pas resolu en
// avance), 1 = le resoudre en avance comme les autres. Lu une seule fois par process.
int Aps5ResolveFixMode() {
	static const int mode = [] {
		const char* value = std::getenv("APS5_RESOLVE_FIX");
		return value != nullptr && value[0] == '1' ? 1 : 0;
	}();
	return mode;
}

int Aps5ResolveAllMode() {
	static const int mode = [] {
		const char* value = std::getenv("APS5_RESOLVE_ALL");
		if (value == nullptr) return 0;
		if (value[0] == '1') return 1;
		if (value[0] == '2') return 2;
		return 0;
	}();
	return mode;
}

uint32_t Aps5CauseOfKind(GpuOperationKind kind) {
	switch (kind) {
		case GpuOperationKind::DrawIndex: return 1;
		case GpuOperationKind::DrawAuto: return 2;
		case GpuOperationKind::DrawIndirect: return 3;
		case GpuOperationKind::DispatchDirect:
		case GpuOperationKind::DispatchIndirect: return 4;
		case GpuOperationKind::Callback: return 5;
		default: return 6;
	}
}

const char* Aps5CauseName(uint32_t cause) {
	switch (cause) {
		case kCauseTable: return "table";
		case kCauseNative: return "native";
		case kCauseBoth: return "both";
		case kCauseOther: return "other";
		default: return "?";
	}
}

struct Aps5ResolveStats {
	std::atomic<uint64_t> draws[5] {};
	std::atomic<uint64_t> ns[5] {};
	std::atomic<uint64_t> checked {0};
	std::atomic<uint64_t> mismatch {0};
	std::atomic<int64_t>  next_report {0};
};
Aps5ResolveStats g_aps5_resolve;

uint64_t Aps5NowUs() {
#if defined(_WIN32)
	return HorlogeRapide::Micros();   // [horloge]
#endif
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}
static bool TraceFrameStalls() {
	static const bool active = [] {
		const auto* s = std::getenv("ARCHSTONE_FRAME_TIMES");
		return s && s[0] == '1';
	}();
	return active;
}
// Keep frame and blocking-wait measurements independent of per-packet clocks.
static bool TraceIndividualCommands() {
	static const bool active = [] {
		if (!TraceFrameStalls()) return false;
		const auto* v = std::getenv("ARCHSTONE_FINE_TIMING");
		const bool fine = !(v && v[0] == '0' && !v[1]);
		std::fprintf(stderr, "[command-timing] individual=%d\n", int(fine));
		return fine;
	}();
	return active;
}
static void NoteFrameStall(const char* stage, unsigned kind, uint64_t start) {
	const auto end = Aps5NowUs();
	if (end - start >= 50000)
		std::fprintf(stderr, "[frame-stall] stage=%s kind=%u start_us=%llu end_us=%llu\n",
		             stage, kind, static_cast<unsigned long long>(start), static_cast<unsigned long long>(end));
}
// ---------------------------------------------------------------- gpu-op-prof
// Levier APS5_GPU_OP_PROF (liaison\gpu-op-prof.txt, 0 par defaut) : cout CPU par classe
// d'operation GPU, mesure sur le fil Execute (operation->processor->Execute) et sur le fil
// Resolve (m_operations -> m_resolved). A 0, Aps5GpuOpProfOn() est faux : aucune lecture
// d'horloge, aucun compteur touche sur le chemin chaud.
enum Aps5GpuOpClass : uint32_t {
	kAps5GpuOpDraw = 0,
	kAps5GpuOpDispatch,
	kAps5GpuOpCopy,
	kAps5GpuOpClear,
	kAps5GpuOpSync,
	kAps5GpuOpOther,
	// [perf-lot2] callback de soumission (BufferFlush / BufferFlushIfBatchReady) : sans cette
	// classe, un flush compte comme un draw (prof_class 0) et son cout (vkQueueSubmit) est
	// noye dans la moyenne des 26 draws de l'image.
	kAps5GpuOpFlush,
	kAps5GpuOpClasses,
};

struct Aps5GpuOpStats {
	std::atomic<uint64_t> count {0};
	std::atomic<uint64_t> exec_us {0};
	std::atomic<uint64_t> exec_max_us {0};
	std::atomic<uint64_t> resolve_us {0};
	std::atomic<uint64_t> resolve_max_us {0};
};

Aps5GpuOpStats    g_aps5_gpu_op[kAps5GpuOpClasses];
const char* const kAps5GpuOpNames[kAps5GpuOpClasses] = {"draw", "dispatch", "copy-blit", "clear",
                                                        "sync-fence", "other", "flush"};

// [perf-lot2] Bloc fixe d'Execute : tout ce qui est paye AVANT le travail de l'operation
// (BindState, NoteOperation, UseContextId, BeginGuestOperation, invalidations, Drain).
// Mesure a part pour trancher la piste 2 par un chiffre et non par une intuition :
// si fixe << op-exec, les gardes d'etat ne peuvent pas rendre les 2-3 ms annoncees.
std::atomic<uint64_t> g_aps5_fixe_us {0};
std::atomic<uint64_t> g_aps5_fixe_count {0};
std::atomic<uint64_t> g_aps5_fixe_max_us {0};

// Un Callback porte sa classe dans GpuOperation::prof_class (2 = copy/blit, 3 = clear,
// 4 = sync/fence, pose par DmaData / ReleaseMem) ; 0 = deduit de kind.
uint32_t Aps5GpuOpClassOf(const GpuOperation& operation) {
	switch (operation.kind) {
		case GpuOperationKind::DrawIndex:
		case GpuOperationKind::DrawAuto:
		case GpuOperationKind::DrawIndirect: return kAps5GpuOpDraw;
		case GpuOperationKind::DispatchDirect:
		case GpuOperationKind::DispatchIndirect: return kAps5GpuOpDispatch;
		case GpuOperationKind::Callback:
			if (operation.prof_class < kAps5GpuOpClasses) return operation.prof_class;
			return kAps5GpuOpOther;
	}
	return kAps5GpuOpOther;
}

void Aps5GpuOpNoteMax(std::atomic<uint64_t>& slot, uint64_t value) {
	uint64_t seen = slot.load(std::memory_order_relaxed);
	while (value > seen && !slot.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
	}
}

uint64_t Aps5DrawFingerprint(const GpuOperation& operation);

// --- ops lentes (gpu-op-prof) : les 20 plus lentes au-dela de 50 ms ----------
// Le but est de savoir ce qui provoque les pics de frametime : une premiere utilisation de
// pipeline (compilation) ou une attente de ressource. « premiere » veut dire : cette empreinte
// n'apparaissait pas dans les 8192 dernieres ops instrumentees (anneau a adressage direct) ;
// ce n'est donc pas la premiere utilisation d'un pipeline au sens du cache, c'est un indice.
constexpr uint64_t kAps5SlowOpUs   = 50'000;
constexpr int      kAps5SlowOpsMax = 20;
constexpr uint32_t kAps5FpSlots    = 1u << 13;

struct Aps5SlowOp {
	uint64_t us {0};
	uint64_t at {0};
	uint64_t fingerprint {0};
	uint32_t cls {0};
	uint32_t first {0};
};

Aps5SlowOp             g_aps5_slow[kAps5SlowOpsMax];
uint32_t               g_aps5_slow_n {0};
std::atomic<bool>      g_aps5_slow_dirty {false};
std::atomic<uint64_t>  g_aps5_fp_ring[kAps5FpSlots];

uint32_t Aps5SlowFingerprintFirst(uint64_t fingerprint) {
	const uint32_t slot = static_cast<uint32_t>((fingerprint ^ (fingerprint >> 29)) & (kAps5FpSlots - 1u));
	const uint64_t prev = g_aps5_fp_ring[slot].exchange(fingerprint, std::memory_order_relaxed);
	return prev == fingerprint ? 0u : 1u;
}

void Aps5GpuOpRecordSlow(const GpuOperation& operation, uint32_t cls, uint64_t us) {
	const uint64_t fingerprint =
	    (cls == kAps5GpuOpDraw || cls == kAps5GpuOpDispatch) ? Aps5DrawFingerprint(operation) : 0;
	const uint32_t first = Aps5SlowFingerprintFirst(fingerprint);
	// top 20 par duree : on remplace l'entree la plus courte si la nouvelle est plus longue
	uint32_t worst = 0;
	for (uint32_t i = 0; i < g_aps5_slow_n; ++i) {
		if (g_aps5_slow[i].us < g_aps5_slow[worst].us) { worst = i; }
	}
	if (g_aps5_slow_n < kAps5SlowOpsMax) {
		worst = g_aps5_slow_n++;
	} else if (us <= g_aps5_slow[worst].us) {
		return;
	}
	g_aps5_slow[worst] =
	    Aps5SlowOp {us, Aps5NowUs(), fingerprint, cls, first};
	g_aps5_slow_dirty.store(true, std::memory_order_relaxed);
}

int Aps5GpuOpSlowLine(char* buf, int cap) {
	int r = 0;
	for (uint32_t i = 0; i < g_aps5_slow_n && r < cap; ++i) {
		const Aps5SlowOp& s = g_aps5_slow[i];
		r += std::snprintf(buf + r, static_cast<size_t>(cap - r),
		                   " op%d=%s/%llu us/t=%llu/fp=0x%016llx/premiere=%u", i,
		                   kAps5GpuOpNames[s.cls], static_cast<unsigned long long>(s.us),
		                   static_cast<unsigned long long>(s.at),
		                   static_cast<unsigned long long>(s.fingerprint), s.first);
	}
	return r;
}

void Aps5GpuOpProfNoteExecute(const GpuOperation& operation, uint64_t us) {
	const uint32_t   cls = Aps5GpuOpClassOf(operation);
	Aps5GpuOpStats& row = g_aps5_gpu_op[cls];
	row.count.fetch_add(1, std::memory_order_relaxed);
	row.exec_us.fetch_add(us, std::memory_order_relaxed);
	Aps5GpuOpNoteMax(row.exec_max_us, us);
	if (us >= kAps5SlowOpUs) {
		Aps5GpuOpRecordSlow(operation, cls, us);
	}
}

void Aps5GpuOpProfNoteResolve(const GpuOperation& operation, uint64_t us) {
	Aps5GpuOpStats& row = g_aps5_gpu_op[Aps5GpuOpClassOf(operation)];
	row.resolve_us.fetch_add(us, std::memory_order_relaxed);
	Aps5GpuOpNoteMax(row.resolve_max_us, us);
}

// <classe>=<count>/<moyenne us>.<dixieme>/<max us>, une classe par champ.
int Aps5GpuOpProfLine(char* buf, int cap) {
	int n = 0;
	for (uint32_t cls = 0; cls < kAps5GpuOpClasses && n + 64 < cap; ++cls) {
		const uint64_t count  = g_aps5_gpu_op[cls].count.load(std::memory_order_relaxed);
		const uint64_t total  = g_aps5_gpu_op[cls].exec_us.load(std::memory_order_relaxed);
		const uint64_t max_us = g_aps5_gpu_op[cls].exec_max_us.load(std::memory_order_relaxed);
		const uint64_t mean10 = count != 0 ? total * 10u / count : 0;
		n += std::snprintf(buf + n, static_cast<size_t>(cap - n), " %s=%llu/%llu.%llu/%llu",
		                   kAps5GpuOpNames[cls], static_cast<unsigned long long>(count),
		                   static_cast<unsigned long long>(mean10 / 10u),
		                   static_cast<unsigned long long>(mean10 % 10u),
		                   static_cast<unsigned long long>(max_us));
	}
	// [perf-lot2] cout du bloc fixe : total / moyenne / max, en microsecondes.
	const uint64_t fixe_n  = g_aps5_fixe_count.load(std::memory_order_relaxed);
	const uint64_t fixe_us = g_aps5_fixe_us.load(std::memory_order_relaxed);
	const uint64_t fixe_mx = g_aps5_fixe_max_us.load(std::memory_order_relaxed);
	const uint64_t fixe_mean10 = fixe_n != 0 ? fixe_us * 10u / fixe_n : 0;
	if (n + 96 < cap) {
		n += std::snprintf(buf + n, static_cast<size_t>(cap - n), " fixe=%llu/%llu.%llu/%llu",
		                   static_cast<unsigned long long>(fixe_us),
		                   static_cast<unsigned long long>(fixe_mean10 / 10u),
		                   static_cast<unsigned long long>(fixe_mean10 % 10u),
		                   static_cast<unsigned long long>(fixe_mx));
	}
	return n;
}

// Tableau complet, ecrit une fois a l'arret du GPU (GuestGpu::Shutdown).
void Aps5GpuOpProfDump() {
	std::fprintf(stderr,
	             "[gpu-op-prof-dump] class count total_us mean_us max_us resolve_total_us "
	             "resolve_mean_us resolve_max_us\n");
	for (uint32_t cls = 0; cls < kAps5GpuOpClasses; ++cls) {
		const uint64_t count    = g_aps5_gpu_op[cls].count.load(std::memory_order_relaxed);
		const uint64_t total    = g_aps5_gpu_op[cls].exec_us.load(std::memory_order_relaxed);
		const uint64_t max_us   = g_aps5_gpu_op[cls].exec_max_us.load(std::memory_order_relaxed);
		const uint64_t res      = g_aps5_gpu_op[cls].resolve_us.load(std::memory_order_relaxed);
		const uint64_t res_max  = g_aps5_gpu_op[cls].resolve_max_us.load(std::memory_order_relaxed);
		const uint64_t mean10   = count != 0 ? total * 10u / count : 0;
		const uint64_t resmean10 = count != 0 ? res * 10u / count : 0;
		std::fprintf(stderr, "[gpu-op-prof-dump] %s %llu %llu %llu.%llu %llu %llu %llu.%llu %llu\n",
		             kAps5GpuOpNames[cls], static_cast<unsigned long long>(count),
		             static_cast<unsigned long long>(total),
		             static_cast<unsigned long long>(mean10 / 10u),
		             static_cast<unsigned long long>(mean10 % 10u),
		             static_cast<unsigned long long>(max_us),
		             static_cast<unsigned long long>(res),
		             static_cast<unsigned long long>(resmean10 / 10u),
		             static_cast<unsigned long long>(resmean10 % 10u),
		             static_cast<unsigned long long>(res_max));
	}
	{
		const uint64_t fixe_n  = g_aps5_fixe_count.load(std::memory_order_relaxed);
		const uint64_t fixe_us = g_aps5_fixe_us.load(std::memory_order_relaxed);
		const uint64_t fixe_mx = g_aps5_fixe_max_us.load(std::memory_order_relaxed);
		std::fprintf(stderr, "[gpu-op-prof-dump] fixe_bloc total_us=%llu n=%llu mean_us=%llu max_us=%llu\n",
		             static_cast<unsigned long long>(fixe_us),
		             static_cast<unsigned long long>(fixe_n),
		             static_cast<unsigned long long>(fixe_n != 0 ? fixe_us / fixe_n : 0),
		             static_cast<unsigned long long>(fixe_mx));
	}
	std::fprintf(stderr, "[gpu-op-prof-dump] exec_exc=%llu (exceptions du walker SRT cote Execute)\n",
	             static_cast<unsigned long long>(Aps5SrtExecFaults()));
	std::fflush(stderr);
}


// Empreinte d'entree d'un draw : ce qui determine le programme et les ressources materialisees.
uint64_t Aps5DrawFingerprint(const GpuOperation& operation) {
	const auto&                   shaders = *operation.state.shaders;
	const std::array<uint64_t, 4> key {shaders.GetVs().es_regs.data_addr,
	                                  shaders.GetPs().ps_regs.data_addr,
	                                  operation.state.context_id,
	                                  operation.state.user_config_id};
	uint64_t hash = XXH3_64bits(key.data(), sizeof(key));
	hash          = XXH3_64bits_withSeed(shaders.GetVs().gs_user_sgpr.value,
	                                     sizeof(shaders.GetVs().gs_user_sgpr.value), hash);
	hash          = XXH3_64bits_withSeed(shaders.GetPs().ps_user_sgpr.value,
	                                     sizeof(shaders.GetPs().ps_user_sgpr.value), hash);
	return hash;
}

std::mutex                                g_aps5_fingerprint_mutex;
std::unordered_map<const void*, uint64_t> g_aps5_fingerprints;

void Aps5NoteResolved(const void* resolved, uint64_t fingerprint) {
	std::lock_guard<std::mutex> guard(g_aps5_fingerprint_mutex);
	g_aps5_fingerprints[resolved] = fingerprint;
}

uint64_t Aps5TakeResolved(const void* resolved) {
	std::lock_guard<std::mutex> guard(g_aps5_fingerprint_mutex);
	const auto                  it = g_aps5_fingerprints.find(resolved);
	if (it == g_aps5_fingerprints.end()) return 0;
	const uint64_t fingerprint = it->second;
	g_aps5_fingerprints.erase(it);
	return fingerprint;
}

void Aps5ReportResolve() {
	const int64_t now = static_cast<int64_t>(WwNowUs());   // [nuit] une ligne toutes les 5 s
	int64_t       due = g_aps5_resolve.next_report.load(std::memory_order_relaxed);
	if (due == 0) {
		g_aps5_resolve.next_report.store(now + 5000000, std::memory_order_relaxed);
		return;
	}
	if (now < due) return;
	if (!g_aps5_resolve.next_report.compare_exchange_strong(due, now + 5000000,
	                                                         std::memory_order_relaxed))
		return;
	char line[512];
	int  n = std::snprintf(line, sizeof(line), "[resolve-all] t=%lld mode=%d",
	                      static_cast<long long>(now / 1000), Aps5ResolveAllMode());
	for (uint32_t cause = 1; cause <= 4 && n > 0 && n < static_cast<int>(sizeof(line)); ++cause) {
		n += std::snprintf(line + n, sizeof(line) - n, " %s=%llu/%llu", Aps5CauseName(cause),
		                   static_cast<unsigned long long>(
		                       g_aps5_resolve.draws[cause].load(std::memory_order_relaxed)),
		                   static_cast<unsigned long long>(
		                       g_aps5_resolve.ns[cause].load(std::memory_order_relaxed) / 1000000ull));
	}
	if (n > 0 && n < static_cast<int>(sizeof(line))) {
		uint64_t counts[8] = {};
		uint64_t ns[8]     = {};
		Aps5SrtCauseCounters(counts, ns);
		static const char* names[8] = {"x", "idx", "auto", "indir", "disp", "cb", "autre", "r7"};
		for (int cause = 1; cause < 7 && n > 0 && n < static_cast<int>(sizeof(line)); ++cause) {
			n += std::snprintf(line + n, sizeof(line) - n, " w_%s=%llu/%llu", names[cause],
			                   static_cast<unsigned long long>(counts[cause]),
			                   static_cast<unsigned long long>(ns[cause] / 1000ull));
		}
	}
	if (n > 0 && n < static_cast<int>(sizeof(line))) {
		n += std::snprintf(line + n, sizeof(line) - n,
		              " rgp(c=%llu 1=%llu 2=%llu 3=%llu 4=%llu 5=%llu 6=%llu 7=%llu 8=%llu 9=%llu 10=%llu 11=%llu)"
		              " ind(c=%llu a=%llu m=%llu ok=%llu)"
		              " ah(1=%llu 2=%llu 3=%llu 4=%llu 5=%llu)",
		              (unsigned long long)g_aps5_rgp_calls.load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[1].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[2].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[3].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[4].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[5].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[6].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[7].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[8].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[9].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[10].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_rgp_ret[11].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ind[0].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ind[1].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ind[2].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ind[3].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ahead[1].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ahead[2].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ahead[3].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ahead[4].load(std::memory_order_relaxed),
		              (unsigned long long)g_aps5_ahead[5].load(std::memory_order_relaxed));
		std::snprintf(line + n, sizeof(line) - n, " fix=%d checked=%llu mismatch=%llu\n", Aps5ResolveFixMode(),
		              static_cast<unsigned long long>(
		                  g_aps5_resolve.checked.load(std::memory_order_relaxed)),
		              static_cast<unsigned long long>(
		                  g_aps5_resolve.mismatch.load(std::memory_order_relaxed)));
	}
	std::fprintf(stderr, "%s", line);
	{
		char fx[512] = {};
		if (Aps5ResolveFixLine(fx, static_cast<int>(sizeof(fx))) > 0) {
			std::fprintf(stderr, "%s\n", fx);
		}
	}
	{
		{
			const char* st = std::getenv("APS5_SRT_TRACE");
			if (st != nullptr && st[0] == '1') {
				char buf[1024];
				int  n2 = std::snprintf(buf, sizeof(buf), "[srt-trace] t=%lld",
				                        static_cast<long long>(now / 1000));
				n2 += Aps5SrtTraceDump(buf + n2, static_cast<int>(sizeof(buf)) - n2);
				if (n2 > 0 && n2 < static_cast<int>(sizeof(buf))) {
					std::snprintf(buf + n2, sizeof(buf) - n2, "\n");
					std::fprintf(stderr, "%s", buf);
				}
			}
		}
		const char* mt = std::getenv("APS5_MAT_TRACE");
		if (mt != nullptr && mt[0] == '1') {
			char buf[512];
			int  r = std::snprintf(buf, sizeof(buf), "[mat-trace] t=%lld", static_cast<long long>(now / 1000));
			for (int id = 1; id <= 17 && r > 0 && r < static_cast<int>(sizeof(buf)); ++id) {
				r += std::snprintf(buf + r, sizeof(buf) - r, " %d=%llu", id,
				                   static_cast<unsigned long long>(
				                       g_aps5_mat_ret[id].load(std::memory_order_relaxed)));
			}
			if (r > 0 && r < static_cast<int>(sizeof(buf))) { std::snprintf(buf + r, sizeof(buf) - r, "\n"); }
			std::fprintf(stderr, "%s", buf);
		}
		const char* tt = std::getenv("APS5_TILE_TRACE");
		if (tt != nullptr && tt[0] == '1') {
			char buf[768];
			int  r = std::snprintf(buf, sizeof(buf), "[tile-trace] t=%lld",
			                        static_cast<long long>(now / 1000));
			r += Aps5TileTraceDump(buf + r, static_cast<int>(sizeof(buf)) - r);
			if (r > 0 && r < static_cast<int>(sizeof(buf))) {
				std::snprintf(buf + r, sizeof(buf) - r, "\n");
				std::fprintf(stderr, "%s", buf);
			}
		}
		if (Aps5GpuOpProfOn() != 0) {
			char buf[768];
			int  r = std::snprintf(buf, sizeof(buf), "[gpu-op-prof] t=%lld",
			                       static_cast<long long>(now / 1000));
			r += Aps5GpuOpProfLine(buf + r, static_cast<int>(sizeof(buf)) - r);
			if (r > 0 && r < static_cast<int>(sizeof(buf))) {
				std::snprintf(buf + r, sizeof(buf) - r,
				              " exec_exc=%llu fault(av=%llu guard=%llu non_traite=%llu handler_us=%llu) host-write(calls=%llu pages=%llu)\n",
				              static_cast<unsigned long long>(Aps5SrtExecFaults()),
				              static_cast<unsigned long long>(Aps5FaultStat(0)),
				              static_cast<unsigned long long>(Aps5FaultStat(1)),
				              static_cast<unsigned long long>(Aps5FaultStat(2)),
				              static_cast<unsigned long long>(Aps5FaultStat(3)),
				              static_cast<unsigned long long>(Aps5HostWriteCalls()),
				              static_cast<unsigned long long>(Aps5HostWritePages()));
				std::fprintf(stderr, "%s", buf);
			}
			Libs::Graphics::DumpFam2Pages(30);   // levier fault-fam2, inerte a 0
			if (g_aps5_slow_dirty.exchange(false, std::memory_order_relaxed)) {
				char slow[1024];
				const int sr = Aps5GpuOpSlowLine(slow, static_cast<int>(sizeof(slow)));
				if (sr > 0 && sr < static_cast<int>(sizeof(slow))) {
					std::fprintf(stderr, "[gpu-op-prof-slow] ops>50 ms (%u) :%s\n", g_aps5_slow_n, slow);
				}
			}
		}
	}
	std::fflush(stderr);
}

} // namespace

static bool TableContinueEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("ARCH_TABLE_XPR");
		return value == nullptr || value[0] == 0 || value[0] == '2';
	}();
	return enabled;
}

static bool IsDrawOperation(GpuOperationKind kind) {
	return kind == GpuOperationKind::DrawIndex || kind == GpuOperationKind::DrawAuto ||
	       kind == GpuOperationKind::DrawIndirect;
}

static void CopyFromGuest(void* destination, const volatile void* source, size_t size) {
	auto*      out     = static_cast<uint8_t*>(destination);
	const auto address = reinterpret_cast<uint64_t>(source);
	if ((address & 7u) == 0 && (size & 7u) == 0) {
		const auto* words = static_cast<const volatile uint64_t*>(source);
		for (size_t i = 0; i < size / 8u; i++) {
			const uint64_t word = words[i];
			std::memcpy(out + i * 8u, &word, 8u);
		}
		return;
	}
	if ((address & 3u) == 0 && (size & 3u) == 0) {
		const auto* words = static_cast<const volatile uint32_t*>(source);
		for (size_t i = 0; i < size / 4u; i++) {
			const uint32_t word = words[i];
			std::memcpy(out + i * 4u, &word, 4u);
		}
		return;
	}
	const auto* bytes = static_cast<const volatile uint8_t*>(source);
	for (size_t i = 0; i < size; i++) {
		out[i] = bytes[i];
	}
}

GuestGpu::GuestGpu(RenderContext& renderer)
    : m_renderer(renderer),
      m_pipelined((Config::GpuPipelineStages() & Config::GPU_PIPELINE_COMMAND_PROCESSOR) != 0),
      m_resolving(m_pipelined && (Config::GpuPipelineStages() & Config::GPU_PIPELINE_RESOLVE) != 0),
      m_operations(OperationQueueSize), m_resolved(ResolvedQueueSize),
      m_neutral_state {&m_neutral_context, &m_neutral_user_config, &m_neutral_shaders} {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_gfx_cp = std::make_unique<CommandProcessor>(renderer, 0);
	m_gfx_cp->Reset();
	if (m_pipelined) {
		g_exe_staged.store(m_resolving, std::memory_order_relaxed);
		g_exe_emitted.store(0, std::memory_order_relaxed);
		g_exe_taken.store(0, std::memory_order_relaxed);
		g_exe_resolved.store(0, std::memory_order_relaxed);
		g_exe_op_seq.store(0, std::memory_order_relaxed);
		g_exe_executed.store(0, std::memory_order_relaxed);
		m_pending_writes = std::make_unique<GuestWrite[]>(PendingWriteCapacity);
		m_gfx_cp->AttachPipeline(this);
		m_executor = std::jthread([this] { ExecutionThread(); });
		if (m_resolving) {
			m_resolver = std::jthread([this] { ResolveThread(); });
		}
	}
	// [aps5-spec] etape 1 : lit le levier et rien d'autre (0 par defaut : inchange).
	Aps5Spec::Init();
	Scout::Start(renderer);
	m_thread = std::jthread(ThreadRun, this);
}

GuestGpu::~GuestGpu() {
	Shutdown();
}

void GuestGpu::Shutdown() {
	std::lock_guard shutdown_lock(m_shutdown_mutex);
	if (m_shutdown_complete) {
		return;
	}
	{
		Common::LockGuard lock(m_queue_mutex);
		m_accepting = false;
		m_stopping  = true;
		m_work_epoch.fetch_add(1, std::memory_order_release);
		m_work_available.SignalAll();
	}
	if (m_thread.joinable()) {
		m_thread.join();
	}
	Scout::Stop();
	if (Aps5GpuOpProfOn() != 0) {
		Aps5GpuOpProfDump();
	}
	Aps5Spec::Report(m_renderer.FrameNumber());
	m_shutdown_complete = true;
}

bool GuestGpu::IsStopping() {
	Common::LockGuard lock(m_queue_mutex);
	return m_stopping;
}

void GuestGpu::SendCommand(Common::UniqueFunction<void>&& command) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	if (g_cp_thread) {
		m_gfx_cp->EmitHostCommand(std::move(command));
		return;
	}
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	m_commands.push_back(std::move(command));
	m_pending_commands.fetch_add(1, std::memory_order_release);
	m_work_epoch.fetch_add(1, std::memory_order_release);
	m_work_available.Signal();
}

namespace {
// [vp-arch] adapte de ArchGPU (GPL-2.0-only), commit 30f04f7b. Seuls l'etat, les draws et les
// dispatches gardent la protection de lecture differee en attente : avant un label, une
// ecriture memoire, une attente ou autre chose que du travail GPU, les pages que ce travail
// ecrit sont protegees (PageManager::DeferReadProtection). Un bit par opcode : le switch qu'il
// remplace coutait 0,3 % du fil GPU, une fois par paquet.
constexpr auto KeepsDeferredProtectionBits = [] {
	std::array<uint64_t, 4> bits {};
	for (const uint32_t opcode:
	     {Pm4::IT_DISPATCH_DIRECT, Pm4::IT_DISPATCH_INDIRECT, Pm4::IT_DRAW_INDIRECT, Pm4::IT_DRAW_INDEX_INDIRECT,
	      Pm4::IT_DRAW_INDEX_2, Pm4::IT_DRAW_INDIRECT_MULTI, Pm4::IT_DRAW_INDEX_AUTO, Pm4::IT_DRAW_INDEX_OFFSET_2,
	      Pm4::IT_DRAW_INDEX_INDIRECT_MULTI, Pm4::IT_INDEX_BASE, Pm4::IT_INDEX_TYPE, Pm4::IT_INDEX_BUFFER_SIZE,
	      Pm4::IT_NUM_INSTANCES, Pm4::IT_SET_BASE, Pm4::IT_SET_SH_REG, Pm4::IT_SET_CONTEXT_REG, Pm4::IT_SET_UCONFIG_REG,
	      Pm4::IT_SET_UCONFIG_REG_INDEX, Pm4::IT_SET_SH_REG_INDIRECT, Pm4::IT_SET_CONTEXT_REG_INDIRECT,
	      Pm4::IT_SET_UCONFIG_REG_INDIRECT}) {
		bits[opcode / 64u] |= uint64_t {1} << (opcode % 64u);
	}
	return bits;
}();

bool KeepsDeferredProtection(uint32_t opcode) {
	return ((KeepsDeferredProtectionBits[(opcode >> 6u) & 3u] >> (opcode & 63u)) & 1u) != 0;
}
} // namespace

void GuestGpu::ProcessCommands() {
	EXIT_IF(!IsGpuThread() && !g_cp_thread);
	// [dirty-ring] invariant I3 : le drain passe AVANT la premiere commande du lot, donc
	// avant tout acces GPU a une page qui vient d'etre rendue propre par un upload.
	m_renderer.DrainDirtyRing();
	while (m_pending_commands.load(std::memory_order_acquire) != 0) {
		Common::UniqueFunction<void> command;
		{
			Common::LockGuard lock(m_queue_mutex);
			EXIT_IF(m_commands.empty());
			command = std::move(m_commands.front());
			m_commands.pop_front();
			EXIT_IF(m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
		}
		// [vp-arch] une commande invitee: la faute, le readback et le mapping qu'elle porte ne
		// doivent pas doubler un draw en attente, donc rien ne reste differe (inerte a 0).
		PageManager::FlushDeferredProtection();
		if (m_pipelined) {
			m_gfx_cp->EmitHostCommand(std::move(command));
		} else {
			command();
		}
	}
}

// [J1] portage de ArchGPU 2face264 (« GPU thread: the guest commands queued for it run while it
// waits for a flip ») : les commandes invitees en attente (unmap, map, commit de pool, faute de
// readback) tournent pendant que ce fil attend un flip, au lieu d'attendre derriere lui.
// ProcessCommands() est deja appele avant chaque paquet PM4 ; on l'appelle ici depuis l'attente
// de flip. Garde-fou thread_local : une commande servie ne peut pas se re-servir elle-meme.
// Levier 35 (tune "serve-flip-waits") : 0 = inerte, 1 = compteur seul, 2 = compteur + service.
void Aps5ServeFlipWaitCommands() {
	static thread_local int inside = 0;
	if (inside != 0 || g_gpu_state == nullptr || !GuestGpu::IsGpuThread()) { return; }
	inside = 1;
	g_gpu_state->ProcessCommands();
	inside = 0;
}

void GuestGpu::SendCommandSync(Common::UniqueFunction<void>&& command) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	if (g_cp_thread) {
		ExecuteSync(std::move(command));
		return;
	}
	std::binary_semaphore done {0};
	SendCommand([operation = std::move(command), &done]() mutable {
		operation();
		done.release();
	});
	done.acquire();
}

extern "C" int      Aps5UrgentOn();          // [rb-false-dep]
extern "C" void     Aps5UrgentNote(int cause, uint64_t us);   // [rb-false-dep]
extern "C" void     Aps5UrgentNoteRet(int cause, uint64_t us, const void* ret);   // [rb-false-dep v3]
extern "C" uint64_t Aps5RbFdNowUs();         // [rb-false-dep]

void GuestGpu::SendUrgentCommandSync(Common::UniqueFunction<void>&& command, bool drain_copies, int cause) {
	EXIT_IF(!command);
	// [rb-false-dep] duree de l'aller-retour avec le fil de commande, TOUTES origines confondues
	// (readback, secours, file de readback, autre). Sans levier : deux tests, rien d'autre.
	const bool     urg_on = Aps5UrgentOn() != 0;
	const uint64_t urg_t0 = urg_on ? Aps5RbFdNowUs() : 0;
	// [rb-false-dep v3] adresse de retour de l'appelant, prise ICI (dans la fonction, pas dans la
	// lambda) : elle nomme le site qui emet l'aller-retour. Seule la cause 0 (AUTRE) est pistee :
	// les causes 1/2/3 ont deja un proprietaire connu (readback, secours, file de readback).
	// Inerte a 0 : ni capture, ni appel.
#if defined(_MSC_VER)
	const void* urg_ret = (urg_on && cause == 0) ? _ReturnAddress() : nullptr;
#else
	// GCC/MinGW : _ReturnAddress n existe pas (intrin.h absent), l equivalent est ce builtin.
	const void* urg_ret = (urg_on && cause == 0) ? __builtin_return_address(0) : nullptr;
#endif
	auto urgent_done = [urg_on, urg_t0, cause, urg_ret]() {
		if (urg_on) {
			Aps5UrgentNoteRet(cause, Aps5RbFdNowUs() - urg_t0, urg_ret);
		}
	};
	if (!m_pipelined || IsGpuThread() || g_cp_thread) {
		SendCommandSync(std::move(command));
		urgent_done();
		return;
	}
	Common::UrgentCompletion completion;
	{
		std::lock_guard lock(m_urgent_mutex);
		m_urgent_commands.push_back(completion.Bind(std::move(command)));
		m_urgent_drains += drain_copies ? 1 : 0;
		m_urgent_pending.fetch_add(1, std::memory_order_release);
	}
	auto& queue = m_resolving ? m_resolved : m_operations;
	queue.Interrupt();
	unsigned retries = 0;
	completion.Wait([&] {
		const auto pending = m_urgent_pending.load(std::memory_order_acquire);
		if (pending) queue.Interrupt();
		if (++retries == 63 || retries % 250 == 0) {
			std::fprintf(stderr, "[urgent-wait] cause=%d pending=%llu retries=%u\n",
			             cause, static_cast<unsigned long long>(pending), retries);
			std::fflush(stderr);
		}
	});
	urgent_done();
}

extern "C" int Aps5TuneGet(int slot);      // [rb-lazy]
// [rb-eager] levier APS5_RB_EAGER (0 par defaut) : un fil invite attend la soumission (rb-lazy, wait-site s6/s9,
// ~1,6 s par 10 s au Nexus) ; on soumet des la fin de l operation en cours au lieu d attendre que la file soit vide.
static bool Aps5RbEager() {
	static const bool on = [] { const char* v = std::getenv("APS5_RB_EAGER"); return v != nullptr && std::atoi(v) != 0; }();
	return on;
}
extern "C" void Aps5LazyNoteFlushInactif();// [rb-lazy]
extern "C" void Aps5LazyNoteFlushVideEvite();// [rb-lazy]

static void TisseFermerZone();   // [tisse]
void GuestGpu::RunUrgentCommands() {
	if (m_urgent_pending.load(std::memory_order_acquire) == 0) {
		return;
	}
	const ArchDiagnostics::LongWait urgentBusy("cp_urgent");   // [pause-ring]
	m_renderer.GetRenderExecutor().TressePause();
	TisseFermerZone();   // [tisse]
	m_renderer.GetRenderExecutor().InvalidateRenderTargetMemo();
	m_renderer.GetRenderExecutor().FlushDeferredDispatchBarrier();
	std::vector<Common::UniqueFunction<void>> commands;
	bool                                      drain = false;
	{
		std::lock_guard lock(m_urgent_mutex);
		commands.swap(m_urgent_commands);
		drain = std::exchange(m_urgent_drains, 0) != 0;
		m_urgent_pending.store(0, std::memory_order_relaxed);
	}
	if (drain) {
		if (auto* copies = m_renderer.GetCommandScheduler().HostCopies(); copies != nullptr) {
			copies->Drain();
		}
	}
	for (auto& command: commands) {
		command();
	}
}

void GuestGpu::Submit(std::span<const uint32_t> commands) {
	if (commands.empty()) {
		return;
	}
	VisLien::Soumission(m_renderer, commands);   // [vis-cpu]
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 0;
	submission.commands = commands;
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitCompute(uint32_t queue, std::span<const uint32_t> commands) {
	EXIT_IF(commands.empty());

	EXIT_NOT_IMPLEMENTED(queue < ComputeQueueBase || queue >= ComputeQueueBase + ComputeQueueCount);

	const auto compute_queue = queue - ComputeQueueBase;
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 1 + compute_queue;
	submission.commands = commands;
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitFlipPreparation(uint64_t request_id) {
	APS5_FT_E(4, request_id);   // [frame-trace] flip du jeu
	Submission submission;
	submission.type            = SubmissionType::FlipPreparation;
	submission.queue_id        = 0;
	submission.flip_request_id = request_id;
	Enqueue(std::move(submission));
#if defined(ARCHPC_ARCH)
	NoteFrameSubmitted();
#endif
}

#if defined(ARCHPC_ARCH)
ptrdiff_t GuestGpu::SuspendPointDepth() {
	static const ptrdiff_t depth = [] {
		constexpr ptrdiff_t DefaultDepth = 8;
		const char*         value        = std::getenv("ARCH_SUSPEND_POINT_DEPTH");
		if (value == nullptr || value[0] == '\0') {
			return DefaultDepth;
		}
		char*      end    = nullptr;
		const auto parsed = std::strtol(value, &end, 10);
		if (end == value || *end != '\0' || parsed < 1 || parsed > SuspendPointDepthMax) {
			EXIT("invalid ARCH_SUSPEND_POINT_DEPTH: %s (1 to %td)\n", value, SuspendPointDepthMax);
		}
		return static_cast<ptrdiff_t>(parsed);
	}();
	return depth;
}
#endif

#if defined(ARCHPC_ARCH)
ptrdiff_t GuestGpu::FramesInFlight() {   // [frames-en-vol] (Claude 07/12)
	static const ptrdiff_t depth = [] {
		const char* value = std::getenv("APS5_FRAMES_EN_VOL");
		if (value == nullptr || value[0] == '\0') {
			return ptrdiff_t {1};
		}
		const long parsed = std::strtol(value, nullptr, 10);
		return static_cast<ptrdiff_t>(parsed < 1 ? 1 : (parsed > FramesInFlightMax ? FramesInFlightMax : parsed));
	}();
	return depth;
}

void GuestGpu::NoteFrameSubmitted() {
	m_frame_submitted.store(true, std::memory_order_release);
}
#endif

void GuestGpu::SuspendPoint() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	const uint64_t fw_t0 = Aps5NowUs();   // [frame-wait] (Claude 07/12)
	m_suspend_point_ready->acquire();
	const uint64_t fw_t1 = Aps5NowUs();
	Submission submission;
	submission.type = SubmissionType::SuspendPoint;
#if defined(ARCHPC_ARCH)
	submission.frame_end = m_frame_submitted.exchange(false, std::memory_order_acq_rel);
	if (submission.frame_end) {
		m_frame_ready->acquire();
	}
	{   // [frame-wait] temps du fil invite bloque aux points de suspension / fin d'image, par image
		static std::atomic<uint64_t> s_sp_us {0}, s_fr_us {0}, s_frames {0};
		const uint64_t fw_t2 = Aps5NowUs();
		s_sp_us.fetch_add(fw_t1 - fw_t0, std::memory_order_relaxed);
		s_fr_us.fetch_add(fw_t2 - fw_t1, std::memory_order_relaxed);
		if (submission.frame_end) {
			const auto frames = s_frames.fetch_add(1, std::memory_order_relaxed) + 1;
			if ((frames % 300) == 0) {
				const auto sp = s_sp_us.exchange(0, std::memory_order_relaxed);
				const auto fr = s_fr_us.exchange(0, std::memory_order_relaxed);
				std::fprintf(stderr, "[frame-wait] images=300 suspend_ms_img=%.2f fin_image_ms_img=%.2f en_vol=%td\n",
				             static_cast<double>(sp) / 300000.0, static_cast<double>(fr) / 300000.0, FramesInFlight());
				std::fflush(stderr);
			}
		}
	}
#endif
	Enqueue(std::move(submission));
	m_done_num++;
}

int GuestGpu::GetFrameNum() const {
	return m_done_num;
}

CommandProcessor& GuestGpu::GetProcessor(uint32_t queue_id) {
	if (queue_id == 0) {
		return *m_gfx_cp;
	}
	auto& processor = m_compute_cp[queue_id - 1];
	if (processor == nullptr) {
		processor = std::make_unique<CommandProcessor>(m_renderer, ComputeQueueBase + queue_id - 1);
		if (m_pipelined) {
			processor->AttachPipeline(this);
		}
	}
	return *processor;
}

// --- Latence par signal GPU (instrumentation seule, desactivee par defaut) ----------------
// Chaine : invite -> m_operations -> Resolve -> m_resolved -> Execute -> Vulkan.
// Quatre segments mesures : attente file Resolve, Resolve, attente file Execute, Execute.
// Sans ces chiffres, "CPU0 attend la chaine GPU" reste une hypothese.
bool LatencyEnabled() {
	static const bool enabled = [] {
		const char* raw = std::getenv("APS5_LATENCE");
		return raw != nullptr && raw[0] == '1';
	}();
	return enabled;
}

uint64_t LatencyNowUs() {
	using clock = std::chrono::steady_clock;
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::microseconds>(clock::now().time_since_epoch()).count());
}

struct LatencySums {
	std::atomic<uint64_t> ops {0};
	std::atomic<uint64_t> wait_resolve {0};
	std::atomic<uint64_t> resolve {0};
	std::atomic<uint64_t> wait_execute {0};
	std::atomic<uint64_t> execute {0};
	std::atomic<uint64_t> last_print_ms {0};
	std::atomic<uint64_t> kind_us[6] {};
	std::atomic<uint64_t> kind_ops[6] {};
};
LatencySums g_latency;

void LatencyNoteResolve(uint64_t enqueue, uint64_t start, uint64_t resolved) {
	if (!LatencyEnabled()) {
		return;
	}
	if (enqueue != 0 && start >= enqueue) {
		g_latency.wait_resolve.fetch_add(start - enqueue, std::memory_order_relaxed);
	}
	g_latency.resolve.fetch_add(resolved - start, std::memory_order_relaxed);
}

void LatencyNoteExecute(uint64_t resolved, uint64_t start, uint64_t end, int kind) {
	if (!LatencyEnabled()) {
		return;
	}
	if (kind >= 0 && kind < 6) {
		g_latency.kind_us[kind].fetch_add(end - start, std::memory_order_relaxed);
		g_latency.kind_ops[kind].fetch_add(1, std::memory_order_relaxed);
	}
	if (resolved != 0 && start >= resolved) {
		g_latency.wait_execute.fetch_add(start - resolved, std::memory_order_relaxed);
	}
	g_latency.execute.fetch_add(end - start, std::memory_order_relaxed);
	const uint64_t ops = g_latency.ops.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((ops % 512u) == 0) {
		// Moyenne de FENETRE (delta depuis l'impression precedente), pas cumulee : sans ca,
		// une phase immobile et une phase en mouvement se noient l'une dans l'autre.
		static uint64_t prev_w1 = 0, prev_w2 = 0, prev_w3 = 0, prev_w4 = 0, prev_ops = 0;
		const uint64_t  n1 = g_latency.wait_resolve.load(std::memory_order_relaxed);
		const uint64_t  n2 = g_latency.resolve.load(std::memory_order_relaxed);
		const uint64_t  n3 = g_latency.wait_execute.load(std::memory_order_relaxed);
		const uint64_t  n4 = g_latency.execute.load(std::memory_order_relaxed);
		const double    dn = static_cast<double>(ops - prev_ops);
		std::fprintf(stderr,
		             "[latence] ops=%llu attente-resolve=%.1f resolve=%.1f attente-exec=%.1f exec=%.1f us\n",
		             static_cast<unsigned long long>(ops),
		             static_cast<double>(n1 - prev_w1) / dn, static_cast<double>(n2 - prev_w2) / dn,
		             static_cast<double>(n3 - prev_w3) / dn, static_cast<double>(n4 - prev_w4) / dn);
		std::fflush(stderr);
		prev_w1 = n1; prev_w2 = n2; prev_w3 = n3; prev_w4 = n4; prev_ops = ops;
		// Repartition du travail Execute par type d'op, en DELTA de fenetre (pas en cumule).
		static const char* names[6] = {"draw-index", "draw-auto", "draw-indirect",
		                               "dispatch", "dispatch-indirect", "callback"};
		static uint64_t prev_kind_us[6]  = {};
		static uint64_t prev_kind_ops[6] = {};
		uint64_t        d_us[6]          = {};
		uint64_t        d_ops[6]         = {};
		uint64_t        d_total          = 0;
		for (int k = 0; k < 6; ++k) {
			const uint64_t us = g_latency.kind_us[k].load(std::memory_order_relaxed);
			const uint64_t n  = g_latency.kind_ops[k].load(std::memory_order_relaxed);
			d_us[k]           = us - prev_kind_us[k];
			d_ops[k]          = n - prev_kind_ops[k];
			prev_kind_us[k]   = us;
			prev_kind_ops[k]  = n;
			d_total += d_us[k];
		}
		char line[640];
		int  off = 0;
		off += std::snprintf(line + off, sizeof(line) - off, "[latence-types]");
		for (int k = 0; k < 6; ++k) {
			if (d_ops[k] == 0) continue;
			off += std::snprintf(line + off, sizeof(line) - off, " %s=%.2fus/%lluops/%2.0f%%",
			                     names[k], static_cast<double>(d_us[k]) / static_cast<double>(d_ops[k]),
			                     static_cast<unsigned long long>(d_ops[k]),
			                     d_total != 0 ? 100.0 * static_cast<double>(d_us[k]) /
			                                        static_cast<double>(d_total)
			                                  : 0.0);
		}
		std::fprintf(stderr, "%s\n", line);
		std::fflush(stderr);
	}
}

// ---------------------------------------------------------------- gpuop-prof (levier 25)
// Instrumentation seule. A 0 : aucune lecture d'horloge, aucun compteur touche, code inchange.
// Par classe d'operation : nombre d'ops, latence de file (Push -> Pop), duree d'execution
// (p50/p95 par histogramme log2 : la valeur rapportee est la borne superieure du seau), et
// part des operations qui ecrivent en memoire invitee (guest_write non vide, ou classe
// sync-fence : EOP / ReleaseMem / WriteData / interruptions).
bool Aps5GpuOpQProfOn() {
	static const bool on = [] {
		if (const char* value = std::getenv("APS5_GPUOP_PROF"); value != nullptr) {
			return std::atoi(value) != 0;
		}
		if (std::FILE* file = std::fopen("gpuop-prof.txt", "r"); file != nullptr) {
			int value = 0;
			const int got = std::fscanf(file, "%d", &value);
			std::fclose(file);
			return got == 1 && value != 0;
		}
		return false;
	}();
	return on;
}

constexpr int kAps5QBuckets = 32;

struct Aps5GpuOpQStats {
	std::atomic<uint64_t> count {0};
	std::atomic<uint64_t> guest_writes {0};
	std::atomic<uint64_t> lat_hist[kAps5QBuckets] {};
	std::atomic<uint64_t> exec_hist[kAps5QBuckets] {};
};

Aps5GpuOpQStats g_aps5_q[kAps5GpuOpClasses];
uint64_t        g_aps5_q_last_print_us = 0;   // ecrit et lu par le seul fil Execute

int Aps5QBucket(uint64_t us) {
	int bucket = 0;
	while (us > 1ULL && bucket < kAps5QBuckets - 1) {
		us >>= 1u;
		++bucket;
	}
	return bucket;
}

uint64_t Aps5QBucketBound(int bucket) { return 1ULL << bucket; }

void Aps5GpuOpQNotePush(GpuOperation& operation) {
	if (!Aps5GpuOpQProfOn()) { return; }
	operation.t_enqueue = Aps5NowUs();
}

void Aps5GpuOpQNotePop(const GpuOperation& operation) {
	if (!Aps5GpuOpQProfOn() || operation.t_enqueue == 0) { return; }
	const uint32_t cls = Aps5GpuOpClassOf(operation);
	const uint64_t us  = Aps5NowUs() - operation.t_enqueue;
	g_aps5_q[cls].lat_hist[Aps5QBucket(us)].fetch_add(1, std::memory_order_relaxed);
}

void Aps5GpuOpQNoteExec(const GpuOperation& operation, uint64_t us) {
	if (!Aps5GpuOpQProfOn()) { return; }
	const uint32_t cls = Aps5GpuOpClassOf(operation);
	auto&          st  = g_aps5_q[cls];
	st.count.fetch_add(1, std::memory_order_relaxed);
	if (operation.guest_write.dwords != 0 || cls == kAps5GpuOpSync) {
		st.guest_writes.fetch_add(1, std::memory_order_relaxed);
	}
	st.exec_hist[Aps5QBucket(us)].fetch_add(1, std::memory_order_relaxed);
}

uint64_t Aps5QPercentile(std::atomic<uint64_t>* hist, uint64_t total, double pct) {
	const uint64_t want = static_cast<uint64_t>(pct * static_cast<double>(total) / 100.0);
	uint64_t       seen = 0;
	for (int i = 0; i < kAps5QBuckets; ++i) {
		seen += hist[i].load(std::memory_order_relaxed);
		if (seen >= want && seen != 0) { return Aps5QBucketBound(i); }
	}
	return Aps5QBucketBound(kAps5QBuckets - 1);
}

void Aps5GpuOpQMaybePrint() {
	if (!Aps5GpuOpQProfOn()) { return; }
	const uint64_t now = Aps5NowUs();
	if (g_aps5_q_last_print_us != 0 && now - g_aps5_q_last_print_us < 10'000'000ULL) { return; }
	g_aps5_q_last_print_us = now;
	for (int i = 0; i < kAps5GpuOpClasses; ++i) {
		auto&          st    = g_aps5_q[i];
		const uint64_t count = st.count.load(std::memory_order_relaxed);
		if (count == 0) { continue; }
		const uint64_t lat50 = Aps5QPercentile(st.lat_hist, count, 50.0);
		const uint64_t lat95 = Aps5QPercentile(st.lat_hist, count, 95.0);
		const uint64_t ex50  = Aps5QPercentile(st.exec_hist, count, 50.0);
		const uint64_t ex95  = Aps5QPercentile(st.exec_hist, count, 95.0);
		const uint64_t gw    = st.guest_writes.load(std::memory_order_relaxed);
		std::fprintf(stderr,
		             "[gpuop-prof] t=%llu cls=%s ops=%llu lat_p50=%llu us lat_p95=%llu us "
		             "exec_p50=%llu us exec_p95=%llu us guest_writes=%llu (%.1f %%)%s\n",
		             static_cast<unsigned long long>(now / 1'000'000ULL), kAps5GpuOpNames[i],
		             static_cast<unsigned long long>(count),
		             static_cast<unsigned long long>(lat50), static_cast<unsigned long long>(lat95),
		             static_cast<unsigned long long>(ex50), static_cast<unsigned long long>(ex95),
		             static_cast<unsigned long long>(gw),
		             count != 0 ? 100.0 * static_cast<double>(gw) / static_cast<double>(count) : 0.0,
		             " (bornes de seau log2)");
		std::fflush(stderr);
		st.count.store(0, std::memory_order_relaxed);
		st.guest_writes.store(0, std::memory_order_relaxed);
		for (int b = 0; b < kAps5QBuckets; ++b) {
			st.lat_hist[b].store(0, std::memory_order_relaxed);
			st.exec_hist[b].store(0, std::memory_order_relaxed);
		}
	}
}

uint64_t GuestGpu::EmitOperation(GpuOperation&& operation) {
	const auto sequence = ++m_emitted;
	operation.sequence  = sequence;
	if (LatencyEnabled()) {
		operation.t_enqueue = LatencyNowUs();
	}
	Aps5GpuOpQNotePush(operation);
	g_exe_emitted.store(sequence, std::memory_order_relaxed);
	// [gel-diag] (4) derriere APS5_EXEC_WAKE : sans cela, une operation poussee alors que
	// le fil de commande dort ne le reveille pas (il ne regarde que ses soumissions).
	if (ExecWakeEnabled()) {
		m_work_available.Signal();
	}
	m_operations.Push(std::move(operation));
	return sequence;
}

void GuestGpu::ForgetExecutedWrites() {
	const auto executed = m_executed.Load();
	while (m_pending_count != 0 && m_pending_writes[m_pending_first].sequence <= executed) {
		m_pending_first = (m_pending_first + 1) % PendingWriteCapacity;
		m_pending_count--;
	}
}

void GuestGpu::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size,
                              const void* value) {
	ForgetExecutedWrites();
	if (sequence <= m_executed.Load()) {
		return;
	}
	if (m_pending_count == PendingWriteCapacity) {
		WaitForExecution(m_pending_writes[m_pending_first].sequence);
		ForgetExecutedWrites();
	}
	auto& write = m_pending_writes[(m_pending_first + m_pending_count) % PendingWriteCapacity];
	write       = {.sequence = sequence, .address = address, .size = size};
	if (value != nullptr && size <= sizeof(write.value)) {
		write.known = true;
		std::memcpy(write.value, value, size);
	}
	m_pending_count++;
}

void GuestGpu::ReadDecisionMemory(const volatile void* address, void* value, size_t size) {
	ForgetExecutedWrites();
	const auto begin = reinterpret_cast<uint64_t>(address);
	const auto end   = begin + size;
	for (size_t i = m_pending_count; i-- > 0;) {
		const auto* write = &m_pending_writes[(m_pending_first + i) % PendingWriteCapacity];
		if (write->address >= end || write->address + write->size <= begin) {
			continue;
		}
		if (write->known && write->address <= begin && end <= write->address + write->size) {
			std::memcpy(value, write->value + (begin - write->address), size);
			return;
		}
		WaitForExecution(write->sequence);
		break;
	}
	CopyFromGuest(value, address, size);
}

void GuestGpu::ExecuteSync(Common::UniqueFunction<void>&& command) {
	m_gfx_cp->EmitHostCommand(std::move(command));
	WaitForExecution();
}

// [tresse] Une longue suite de dessins est preparee par plusieurs fils ; le fil d'execution garde l'ordre et enregistre.
static bool IndirectDrawOffsets(IndirectDrawRegisters registers, ShaderIndirectOffsets& offsets);
static bool TresseDecrire(const GpuOperation& op, RenderExecutor::TresseDessin& d) {
	int32_t decalages = -1;
	if (op.kind == GpuOperationKind::DrawIndirect) {
		const auto& i = op.draw_indirect;
		ShaderIndirectOffsets offsets;
		if (!i.indexed || i.count_addr != nullptr || i.max_count == 0 || i.max_count > 64 || i.index_type > 1 || i.index_buffer_size == 0 ||
		    i.index_base == 0 || (i.stride & 3u) != 0 || i.stride < sizeof(vk::DrawIndexedIndirectCommand) ||
		    !IndirectDrawOffsets(i.registers, offsets))
			return false;
		if (offsets.vertex != ShaderIndirectOffsets::None || offsets.instance != ShaderIndirectOffsets::None)
			decalages = static_cast<int32_t>(uint32_t {offsets.instance} << 8u | offsets.vertex);
	} else if (op.kind == GpuOperationKind::DrawIndex) {
		const auto& a = op.draw_index;
		if (a.indirect.address != 0 || a.offset_source != DrawOffsetSource::DrawState || a.index_addr == nullptr || a.index_count == 0 ||
		    a.first_instance != 0 || a.index_type_and_size > 1)
			return false;
	} else {
		return false;
	}
	if (op.state.shaders == nullptr) return false;
	d = {op.state.context, op.state.user_config, op.state.shaders, op.table_ticket, op.state.context_id, op.state.user_config_id, decalages};
	return true;
}
}   // [tisse] hors de Libs::Graphics le temps de l'inclusion
#include "graphics/guest_gpu/tisseLien.h"
#include "graphics/host_gpu/renderer/voies.h"   // [voies]
#include "passes.h"   // [passes] [prepasse]
#include "graphics/guest_gpu/denombreLien.h"   // [denombre]
namespace Libs::Graphics {
static void TisseFermerZone() { TisseLien::Fermer(); }
template <typename File>
static void TresseAvant(RenderExecutor& executor, const GpuOperation& op, File& file) {
	static uint32_t sauter = 0;
	if (executor.TresseOuverte()) {
		executor.TresseSuivant();
		if (executor.TresseOuverte()) return;
	}
	if (sauter != 0) { --sauter; return; }
	static std::array<RenderExecutor::TresseDessin, RenderExecutor::TresseMax> d;
	if (!TresseDecrire(op, d[0])) return;
	size_t n = 1;
	for (const GpuOperation* s = nullptr; n < d.size() && (s = file.PeekAt(n - 1)) != nullptr && s->processor == op.processor && TresseDecrire(*s, d[n]);) ++n;
	if (n < 24) { sauter = static_cast<uint32_t>(n - 1); return; }
	executor.TresseOuvrir(std::span(d.data(), n));
	executor.TresseSuivant();
}

void GuestGpu::ExecutionThread() {
	ARCH_PROFILER_THREAD("Thread_GpuExecute");
	// [wait-watch] demarrage du fil de surveillance (sinon WaitWatchLoop est elimine au link
	// et les chaines de diagnostic n'existent pas dans le binaire).
	{
		static std::once_flag ww_once;
		std::call_once(ww_once, [] { std::thread([] { WaitWatchLoop(); }).detach(); });
	}
	Config::ConfigureGpuStageThread(Config::GpuStageThread::Execution);
	g_gpu_thread    = true;
	g_executing_gpu = this;
#if defined(ARCHPC_ARCH)
	PipelineCache::BeginExecuteThread();
#endif
	g_exe_thread_alive.store(1, std::memory_order_relaxed);
	BdaDirtyRegions::g_translating = true;
	constexpr uint32_t NotifyInterval = 16;
	uint32_t           unnotified     = 0;
	if (const char* v = std::getenv("APS5_EXEC_LEGER"); v != nullptr) { Common::g_aps5_exec_leger.store(std::atoi(v)); }   // [exec-leger]
	auto&              operations     = m_resolving ? m_resolved : m_operations;
	for (;;) {
		if (m_urgent_pending.load(std::memory_order_acquire) != 0) {
			RunUrgentCommands();
		}
		if (Aps5RbEager() && m_renderer.GetCommandScheduler().NeedsReadbackSubmit() && Aps5TuneGet(10) != 0) {
			auto& scheduler = m_renderer.GetCommandScheduler();
			if (scheduler.HasOpenCommands()) {
				TisseLien::Fermer();   // [tisse]
				scheduler.Flush();
				Aps5LazyNoteFlushInactif();
			}
		}
		auto operation = operations.TryPop();
		if (!operation) {
			TisseLien::Fermer();   // [tisse] rien a faire : les caches et le verrou du rendu sont rendus
			m_executed.Notify();
			unnotified = 0;
			// [rb-lazy] plus rien a traiter : si un fil attend une soumission, on la fait ici.
			if (m_renderer.GetCommandScheduler().NeedsReadbackSubmit() && Aps5TuneGet(10) != 0) {
				auto& scheduler = m_renderer.GetCommandScheduler();
				if (scheduler.HasOpenCommands()) {
					scheduler.Flush();
					Aps5LazyNoteFlushInactif();
				} else {
					Aps5LazyNoteFlushVideEvite();   // CB ouvert mais vide : rien a soumettre
				}
			}
			{
				// [boucle-perf v2] fil GPU a vide : temps passe a attendre une operation.
				const ArchDiagnostics::LongWait inputWait("executor_input");
				APS5_PHASE_SCOPE(kGpuIdle);
				APS5_FT_SCOPE(30, 31, 0);   // [frame-trace] execution sans operation
				operation = operations.Pop();
			}
			if (!operation) {
				if (operations.IsStopped()) {
					break;
				}
				continue;
			}
		}
		if (!m_resolving && operation->kind != GpuOperationKind::Callback) {
			const auto* next = operations.TryPeek();
			operation->stream_in_place = next != nullptr && !IsDrawOperation(next->kind);
		}
		Aps5GpuOpQNotePop(*operation);
		const uint64_t qprof_t0      = Aps5GpuOpQProfOn() ? Aps5NowUs() : 0;
		const uint64_t lat_exec_start = LatencyEnabled() ? LatencyNowUs() : 0;
		const int      lat_kind       = static_cast<int>(operation->kind);
		const bool     gpu_op_prof    = Aps5GpuOpProfOn() != 0;
		const uint64_t gpu_op_prof_t0 = gpu_op_prof ? Aps5NowUs() : 0;
		g_archpc_srt_stage = 2;
		{
			// [boucle-perf v2] execution d'une operation GPU, toutes sortes. Le self exclut les
			// phases fines du chemin de draw (pipe-state, res-bind, gpu-exec, srt-read).
			APS5_PHASE_SCOPE(kOpExec);
			const int      ohist_k  = static_cast<int>(operation->kind);
			const bool hist = ArchDiagnostics::Detailed() || OpChainProfOn() || MipsProfOn();
			const uint64_t ohist_n = hist ? g_ohist_tick++ : 1;
			const uint64_t ohist_t0 = ((ohist_n & 63) == 0) ? Aps5NowUs() : 0;
			if (hist) OHistCount(ohist_k);
			if (OpChainProfOn() || MipsProfOn()) {
				OpChainCount(*operation);
			}
			// [gel-diag] nommer l operation en cours : le chien de garde la citera si elle ne rend pas la main.
			g_exe_op_kind.store(static_cast<int>(operation->kind), std::memory_order_relaxed);
			g_exe_op_seq.store(operation->sequence, std::memory_order_relaxed);
			g_exe_op_queue.store(static_cast<int>(m_current_queue), std::memory_order_relaxed);
			g_exe_in_op.store(1, std::memory_order_relaxed);
			// [exec-leger] a 1 : nom fixe par nature (numero et file restent lisibles dans g_exe_op_seq / g_exe_op_queue)
			static const char* const ww_noms[8] = {"ex: drawIndex", "ex: drawAuto", "ex: drawIndirect", "ex: dispatch",
			                                       "ex: dispatchIndirect", "ex: callback", "ex: ?", "ex: ?"};
			const bool leger = Common::g_aps5_exec_leger.load(std::memory_order_relaxed) != 0;
			WaitWatch ww_op(leger ? ww_noms[static_cast<int>(operation->kind) & 7] : kExecutionSite);
			// [pause-ring] nomme l'operation du fil de commande qui dure (cp_busy) : 20/12 pauses de 262 ms.
			const ArchDiagnostics::LongWait cpBusy(ww_noms[static_cast<int>(operation->kind) & 7]);
			// [aps5-spec] Etape 5 : l'operation porte une photo de l'etat ; on compte seulement si l'etat
			// vivant lui ressemble encore. Actif uniquement derriere APS5_SPECULATE (defaut 0).
			if (Aps5Spec::Enabled() && operation->kind != GpuOperationKind::Callback &&
			    operation->processor != nullptr) {
				auto& compte = Aps5Spec::CountersRef();
				// La photo que l'operation porte reellement (celle que BindState a liee), pas une nouvelle.
				if (operation->processor->MatchesState(operation->state)) {
					compte.state_matched.fetch_add(1, std::memory_order_relaxed);
				} else {
					compte.state_diverged.fetch_add(1, std::memory_order_relaxed);
				}
			}
			const auto start_op = TraceIndividualCommands() ? Aps5NowUs() : 0;
			if (RenderExecutor::TresseMode() != 0 || m_renderer.GetRenderExecutor().TresseOuverte()) TresseAvant(m_renderer.GetRenderExecutor(), *operation, operations);
			const bool tisse = TisseLien::g_mode.load(std::memory_order_relaxed) != 0 || TisseLien::g_moteur.load(std::memory_order_relaxed) != nullptr;   // [tisse]
			if (!tisse || !TisseLien::Avant(m_renderer, *operation)) {
				operation->processor->Execute(*operation);
				if (tisse) m_renderer.GetRenderExecutor().TisseOublier();
			}
			if (start_op) NoteFrameStall("execute", static_cast<unsigned>(ohist_k), start_op);
			g_exe_in_op.store(0, std::memory_order_relaxed);
			if (ohist_t0 != 0) {
				OHistTime(ohist_k, Aps5NowUs() - ohist_t0);
				if (OpChainProfOn()) {
					OpChainTime(ohist_k, Aps5NowUs() - ohist_t0);
				}
			}
			if ((ohist_n & 262143) == 0) {
				OHistMaybePrint();
				OpChainMaybePrint();
			}
		}
		if (gpu_op_prof) {
			Aps5GpuOpProfNoteExecute(*operation, Aps5NowUs() - gpu_op_prof_t0);
		}
		if (qprof_t0 != 0) {
			Aps5GpuOpQNoteExec(*operation, Aps5NowUs() - qprof_t0);
			Aps5GpuOpQMaybePrint();
		}
		if (LatencyEnabled()) {
			LatencyNoteExecute(operation->t_resolved, lat_exec_start, LatencyNowUs(), lat_kind);
		}
		const auto sequence = operation->sequence;
		operation.reset();
		m_executed.Publish(sequence);
		g_exe_executed.store(sequence, std::memory_order_relaxed);
		// [aps5-spec] Etape 6 : profondeur de la traduction anticipee (0 cout quand le levier est a 0).
		if (Aps5Spec::Enabled()) {
			Aps5Spec::NoteWindow(g_exe_emitted.load(std::memory_order_relaxed), sequence);
		}
		if (++unnotified >= NotifyInterval) {
			m_executed.Notify();
			unnotified = 0;
		}
	}
	m_executed.Notify();
	TisseLien::Finir();   // [tisse]
	g_exe_thread_alive.store(0, std::memory_order_relaxed);
	g_gpu_thread    = false;
	g_executing_gpu = nullptr;
}

static bool IndirectDrawOffsets(IndirectDrawRegisters registers, ShaderIndirectOffsets& offsets);

namespace {

class ResolveHelper {
public:
	struct Job {
		RenderExecutor::ResolvedDraw* draw           = nullptr;
		const HW::Context*            context        = nullptr;
		const HW::UserConfig*         user_config    = nullptr;
		const HW::Shader*             shaders        = nullptr;
		ShaderIndirectOffsets         offsets        = {};
		bool                          indirect_draw  = false;
		uint64_t                      context_id     = 0;
		uint64_t                      user_config_id = 0;
		uint64_t                      ahead_writes   = 0;
	};

	explicit ResolveHelper(RenderExecutor& executor): m_executor(executor) {
		m_thread = std::jthread([this] { Run(); });
	}
	~ResolveHelper() {
		m_jobs.Stop();
		m_thread.join();
	}
	ARCH_CLASS_NO_COPY(ResolveHelper);

	[[nodiscard]] bool Takes(const HW::Shader& shaders) const {
		return m_pending.load(std::memory_order_acquire) < MaxPending &&
		       m_programs[Slot(shaders)] == ProgramsKey(shaders) && !PipelineCache::AheadGuestWritesPending();
	}
	void Learn(const HW::Shader& shaders, const RenderExecutor::ResolvedDraw* resolved) {
		if (resolved != nullptr) {
			m_programs[Slot(shaders)] = RenderExecutor::ResolvedDrawWritesBuffers(*resolved) ? 0 : ProgramsKey(shaders);
		}
	}
	RenderExecutor::ResolvedDraw* Resolve(const GpuRegisterState& state, const ShaderIndirectOffsets& offsets,
	                                      bool indirect_draw) {
		auto* draw = m_executor.ReserveResolvedDraw(*state.shaders);
		if (draw != nullptr) {
			m_pending.fetch_add(1, std::memory_order_relaxed);
			m_jobs.Push({draw, state.context, state.user_config, state.shaders, offsets, indirect_draw,
			             state.context_id, state.user_config_id, PipelineCache::AheadWritesSequence()});
		}
		return draw;
	}

private:
	static constexpr uint32_t MaxPending = 2;
	static constexpr size_t   ProgramSlots = 4096;

	static uint64_t ProgramsKey(const HW::Shader& shaders) {
		const auto&                   vs = shaders.GetVs();
		const std::array<uint64_t, 5> programs {vs.es_regs.data_addr, vs.ls_regs.data_addr, vs.hs_regs.data_addr,
		                                        vs.gs_regs.data_addr, shaders.GetPs().ps_regs.data_addr};
		return XXH3_64bits(programs.data(), sizeof(programs)) | 1u;
	}
	static size_t Slot(const HW::Shader& shaders) {
		return static_cast<size_t>(ProgramsKey(shaders) >> 20u) & (ProgramSlots - 1);
	}

	void Run() {
		ARCH_PROFILER_THREAD("Thread_GpuResolveHelper");
		Config::ConfigureGpuStageThread(Config::GpuStageThread::ResolveHelper);
		PipelineCache::BeginAheadThread(1);
		for (;;) {
			auto job = m_jobs.TryPop();
			if (!job) {
				job = m_jobs.Pop();
				if (!job) {
					if (m_jobs.IsStopped()) {
						break;
					}
					continue;
				}
			}
			PipelineCache::SyncAheadWrites(job->ahead_writes);
			m_executor.ResolveDrawInto(*job->draw, *job->context, *job->user_config, *job->shaders, job->offsets,
			                           job->indirect_draw, job->context_id, job->user_config_id);
			m_pending.fetch_sub(1, std::memory_order_release);
		}
	}

	RenderExecutor&             m_executor;
	Common::SpscQueue<Job>      m_jobs {64};
	std::atomic<uint32_t>       m_pending {0};
	std::vector<uint64_t>       m_programs = std::vector<uint64_t>(ProgramSlots);
	std::jthread                m_thread;
};

}

void GuestGpu::ResolveThread() {
	ARCH_PROFILER_THREAD("Thread_GpuResolve");
	Config::ConfigureGpuStageThread(Config::GpuStageThread::Resolve);
	auto& executor = m_renderer.GetRenderExecutor();
	std::optional<ResolveHelper> helper;
#if defined(ARCHPC_ARCH)
	if (Config::ResolveHelperEnabled() || PipelineCache::NarrowProgramLock()) {
		PipelineCache::BeginAheadThread(0);
	}
	if (Config::ResolveHelperEnabled()) {
		helper.emplace(executor);
	}
#else
	if (Config::ResolveHelperEnabled()) {
		PipelineCache::BeginAheadThread(0);
		helper.emplace(executor);
	}
#endif
	for (;;) {
		auto operation = m_operations.TryPop();
		if (!operation) {
			const ArchDiagnostics::LongWait inputWait("resolver_input");
			APS5_FT_SCOPE(34, 35, 0);   // [frame-trace] resolution sans operation (CP en amont)
			TisseLien::PlusRien();   // [tisse]
			operation = m_operations.Pop();
			if (!operation) {
				break;
			}
		}
		g_exe_taken.store(operation->sequence, std::memory_order_relaxed);
		const uint64_t lat_start      = LatencyEnabled() ? LatencyNowUs() : 0;
		const bool     gpu_op_prof    = Aps5GpuOpProfOn() != 0;
		const uint64_t gpu_op_prof_t0 = gpu_op_prof ? Aps5NowUs() : 0;
		if (operation->kind == GpuOperationKind::Callback) {
			const auto& write = operation->guest_write;
			if (write.dwords != 0 && write.data != nullptr) {
				PipelineCache::NoteAheadGuestWrite(operation->sequence, write.address,
				                                   std::span(write.data, write.dwords),
				                                   write.one_address);
			}
		} else {
			PipelineCache::RetireAheadGuestWrites(m_executed.Load());
		}
		uint32_t table_hint = 0;
		if (operation->kind == GpuOperationKind::DrawIndex || operation->kind == GpuOperationKind::DrawIndirect) {
			table_hint = executor.TableHint(*operation->state.shaders);
			if ((table_hint & 1u) != 0 && Scout::Mode() == 3 && Scout::Running()) {
				const auto& shaders = *operation->state.shaders;
				const auto& vs      = shaders.GetVs();
				const auto& ps      = shaders.GetPs();
				int32_t     start   = -1;
				if (operation->kind == GpuOperationKind::DrawIndirect) {
					ShaderIndirectOffsets offsets;
					if (IndirectDrawOffsets(operation->draw_indirect.registers, offsets) &&
					    (offsets.vertex != ShaderIndirectOffsets::None || offsets.instance != ShaderIndirectOffsets::None))
						start = static_cast<int32_t>(uint32_t {offsets.instance} << 8u | offsets.vertex);
				}
				const std::array<uint64_t, 3> key {vs.es_regs.data_addr, ps.ps_regs.data_addr, static_cast<uint32_t>(start)};
				auto& ticket = m_table_tickets[m_table_ticket_next & (TableTicketRing - 1)];
				if (Scout::EvaluateAhead(
				        key, XXH3_64bits(key.data(), sizeof(key)),
				        {vs.gs_user_sgpr.value, std::min<uint32_t>(vs.gs_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX)},
				        {ps.ps_user_sgpr.value, std::min<uint32_t>(ps.ps_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX)},
				        ticket)) {
					operation->table_ticket = &ticket;
					m_table_ticket_next++;
				}
			}
		}
		const bool aps5_native_likely =
		    (operation->kind == GpuOperationKind::DrawIndex ||
		     operation->kind == GpuOperationKind::DrawIndirect) &&
		    executor.NativeXprLikely(*operation->state.shaders);
		if ((operation->kind == GpuOperationKind::DrawIndex ||
		     operation->kind == GpuOperationKind::DrawIndirect) &&
		    (table_hint == 1u || aps5_native_likely) && Aps5ResolveAllMode() == 0) {
			operation->resolve_cause = table_hint == 1u && aps5_native_likely ? kCauseBoth
			                           : table_hint == 1u                   ? kCauseTable
			                                                                : kCauseNative;
		} else if (operation->kind == GpuOperationKind::DrawIndex ||
		           operation->kind == GpuOperationKind::DrawAuto) {
			if (helper && helper->Takes(*operation->state.shaders)) {
				g_archpc_srt_stage = 1;
				operation->resolved = helper->Resolve(operation->state, {}, false);
			} else {
				operation->resolved =
				    executor.ResolveDrawAhead(*operation->state.context, *operation->state.user_config,
				                              *operation->state.shaders, {}, false, operation->state.context_id,
				                              operation->state.user_config_id);
				if (helper) {
					helper->Learn(*operation->state.shaders, operation->resolved);
				}
			}
		} else if (operation->kind == GpuOperationKind::DrawIndirect) {
			ShaderIndirectOffsets offsets;
			if (IndirectDrawOffsets(operation->draw_indirect.registers, offsets)) {
				if (helper && helper->Takes(*operation->state.shaders)) {
					g_archpc_srt_stage = 1;
					operation->resolved = helper->Resolve(operation->state, offsets, true);
				} else {
					operation->resolved = executor.ResolveDrawAhead(
					    *operation->state.context, *operation->state.user_config,
					    *operation->state.shaders, offsets, true, operation->state.context_id,
					    operation->state.user_config_id);
					if (helper) {
						helper->Learn(*operation->state.shaders, operation->resolved);
					}
				}
			}
		}
		if (operation->resolved == nullptr) {
			if (operation->resolve_cause == kCauseResolved) operation->resolve_cause = kCauseOther;
		} else if (Aps5ResolveAllMode() == 2) {
			Aps5NoteResolved(operation->resolved, Aps5DrawFingerprint(*operation));
		}
		if (operation->kind == GpuOperationKind::DispatchDirect ||
		           operation->kind == GpuOperationKind::DispatchIndirect) {
			const auto&    cs   = operation->state.shaders->GetCs();
			const uint32_t hint = (operation->kind == GpuOperationKind::DispatchDirect ||
			                       (operation->dispatch.mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) == 0) &&
			                              Scout::Mode() == 3 && Scout::Running()
			                          ? executor.TableDispatchHint(cs)
			                          : 0u;
			if ((hint & 1u) != 0) {
				const std::array<uint64_t, 3> key {cs.cs_regs.data_addr, 0, 0xffffffffu};
				auto& ticket = m_table_tickets[m_table_ticket_next & (TableTicketRing - 1)];
				if (Scout::EvaluateAhead(key, XXH3_64bits(key.data(), sizeof(key)),
				                         {cs.cs_user_sgpr.value, std::min<uint32_t>(cs.cs_regs.user_sgpr, HW::UserSgprInfo::SGPRS_MAX)},
				                         {}, ticket)) {
					operation->table_ticket = &ticket;
					m_table_ticket_next++;
				}
			}
			if (hint == 1u && Aps5ResolveFixMode() == 0) {
				Aps5ResolveFixNoteHint1();
			} else if (operation->kind == GpuOperationKind::DispatchDirect) {
				const uint32_t groups[] = {operation->dispatch.thread_group_x,
				                           operation->dispatch.thread_group_y,
				                           operation->dispatch.thread_group_z};
				operation->resolved = executor.ResolveDispatchAhead(
				    *operation->state.context, *operation->state.shaders, groups,
				    operation->dispatch.mode, operation->processor->IsAsyncComputeQueue());
			} else {
				operation->resolved = executor.ResolveIndirectDispatchAhead(
				    *operation->state.context, *operation->state.shaders, operation->dispatch.mode,
				    operation->dispatch.args_addr,
				    operation->processor->IsAsyncComputeQueue());
			}
		}
		if (operation->kind != GpuOperationKind::Callback) {
			const auto* next = m_operations.TryPeek();
			operation->stream_in_place = next != nullptr && !IsDrawOperation(next->kind);
		}
		if (LatencyEnabled()) {
			const uint64_t lat_resolved = LatencyNowUs();
			LatencyNoteResolve(operation->t_enqueue, lat_start, lat_resolved);
			operation->t_resolved = lat_resolved;
		}
		if (gpu_op_prof) {
			Aps5GpuOpProfNoteResolve(*operation, Aps5NowUs() - gpu_op_prof_t0);
		}
		g_exe_resolved.store(operation->sequence, std::memory_order_relaxed);
		if (ExecWakeEnabled()) {
			m_work_available.Signal();
		}
		DenombreLien::Lire(*operation);   // [denombre] comptage seul
		TisseLien::Lire(*operation);   // [tisse] avant la file : la photo des registres est encore a nous
		if (!m_resolved.TryPush(*operation)) {
			APS5_FT_SCOPE(36, 37, 0);   // [frame-trace] resolution bloquee : execution en retard
			m_resolved.Push(std::move(*operation));
		}
	}
	helper.reset();
	m_resolved.Stop();
}

void GuestGpu::StopExecution() {
	WaitForExecution();
	m_operations.Stop();
	if (m_resolver.joinable()) {
		m_resolver.join();
	}
	if (m_executor.joinable()) {
		m_executor.join();
	}
}

void CommandProcessor::Reset() {
	m_sh_ctx.Reset();
	m_ucfg.Reset();
	m_ctx.Reset();
	m_ctx_dirty    = true;
	m_ucfg_dirty   = true;
	m_sh_ctx_dirty = true;
	m_saved_ctx.reset();
	m_index_type_and_size              = 0;
	m_index_buffer_size                = 0;
	m_index_base_addr                  = 0;
	m_num_instances.value              = 1;
	m_num_instances.sequence++;
	m_predicate_skip                   = false;
	m_draw_indirect_args_base_addr     = 0;
	m_dispatch_indirect_args_base_addr = 0;
	if (TableContinueEnabled()) {
		if (m_draw_observer == nullptr) m_draw_observer = std::make_unique<DrawStateObserver>();
		m_draw_observer->Invalidate();
	}
}

void CommandProcessor::ResetQueue(uint32_t op) {
	if ((op & Pm4::ResetQueueOp::PopContext) != 0 && m_saved_ctx.has_value()) {
		ApplyContextStateOperation(ContextStateOperation::Pop);
	}
	if ((op & Pm4::ResetQueueOp::CxState) != 0) {
		m_ctx.Reset();
		m_ctx_dirty = true;
	}
	if ((op & Pm4::ResetQueueOp::ShState) != 0) {
		m_sh_ctx.Reset();
		m_sh_ctx_dirty = true;
	}
	if ((op & Pm4::ResetQueueOp::UcState) != 0) {
		m_ucfg.Reset();
		m_ucfg_dirty = true;
	}
}

void CommandProcessor::ApplyContextStateOperation(ContextStateOperation operation) {
	m_ctx_dirty = true;
	switch (operation) {
		case ContextStateOperation::Clear: m_ctx.Reset(); break;
		case ContextStateOperation::Push:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			break;
		case ContextStateOperation::Pop:
			EXIT_IF(!m_saved_ctx.has_value());
			m_ctx = *m_saved_ctx;
			m_saved_ctx.reset();
			break;
		case ContextStateOperation::PushClear:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			m_ctx.Reset();
			break;
	}
}

GpuOperation CommandProcessor::MakeOperation(GpuOperationKind kind) {
	GpuOperation operation;
	operation.kind          = kind;
	operation.processor     = this;
	operation.submit_id     = m_submit_id;
	operation.num_instances = m_num_instances;
	operation.after_wait    = std::exchange(m_wait_since_operation, false);
	operation.guest_sync    = std::exchange(m_acquire_since_operation, false) || operation.after_wait;
	operation.clean         = m_draw_observer != nullptr &&
	                          (kind == GpuOperationKind::DrawIndex || kind == GpuOperationKind::DrawIndirect) &&
	                          m_draw_observer->LastClean();
	if (m_scout_packet != nullptr && (kind == GpuOperationKind::DrawIndex || kind == GpuOperationKind::DrawAuto ||
	                                  kind == GpuOperationKind::DrawIndirect)) {
		operation.scout_packet   = m_scout_packet;
		operation.scout_sequence = m_scout_sequence;
		operation.scout_ordinal  = m_scout_ordinal;
	}
	if (m_pipeline == nullptr) {
		operation.state = {&m_ctx, &m_ucfg, &m_sh_ctx};
	} else if (kind == GpuOperationKind::Callback) {
		operation.state = m_pipeline->NeutralState();
	} else {
		operation.state = SnapshotState(m_pipeline->NextSequence());
	}
	return operation;
}

static std::atomic<size_t> g_aps5_cp_anneau {[] {   // [anneau]
	const char* v = std::getenv("APS5_CP_ANNEAU");
	return v != nullptr ? static_cast<size_t>(std::atoi(v)) : size_t {512};
}()};
template <typename T>
const T* CommandProcessor::Snapshot(SnapshotRing<T>& ring, const T& live, bool& dirty,
                                    uint64_t sequence, uint64_t* id) {
	static_assert(std::is_trivially_copyable_v<T>);
	if (dirty || ring.current == SnapshotRing<T>::Size) {
		if (ring.slots == nullptr) {
			ring.slots = std::make_unique<typename SnapshotRing<T>::Slot[]>(SnapshotRing<T>::Size);
			ring.last_use = std::make_unique<uint64_t[]>(SnapshotRing<T>::Size);
		}
		auto& slot = ring.slots[ring.next];
		m_pipeline->WaitForExecution(ring.last_use[ring.next]);
		slot.value   = live;
		slot.id      = 0;
		ring.current = ring.next;
		const size_t capacity = std::clamp<size_t>(g_aps5_cp_anneau.load(std::memory_order_relaxed), 512, SnapshotRing<T>::Size);
		if (++ring.next >= capacity) {
			ring.next %= capacity;
		}
		dirty        = false;
	}
	ring.last_use[ring.current] = sequence;
	if (id != nullptr) {
		auto& current_id = ring.slots[ring.current].id;
		if (current_id == 0) {
			current_id = s_snapshot_ids.fetch_add(1, std::memory_order_relaxed) + 1;
		}
		*id = current_id;
	}
	return &ring.slots[ring.current].value;
}

bool CommandProcessor::MatchesState(const GpuRegisterState& state) const {
	if (state.context == nullptr || state.user_config == nullptr || state.shaders == nullptr) {
		return false;
	}
	return SameBytes(m_ctx, *state.context) && SameBytes(m_ucfg, *state.user_config) &&
	       SameBytes(m_sh_ctx, *state.shaders);
}

GpuRegisterState CommandProcessor::SnapshotState(uint64_t sequence) {
	GpuRegisterState state;
	state.context     = Snapshot(m_ctx_snapshots, m_ctx, m_ctx_dirty, sequence, &state.context_id);
	state.user_config = Snapshot(m_ucfg_snapshots, m_ucfg, m_ucfg_dirty, sequence, &state.user_config_id);
	state.shaders     = Snapshot(m_sh_ctx_snapshots, m_sh_ctx, m_sh_ctx_dirty, sequence);
	return state;
}

uint64_t CommandProcessor::Emit(GpuOperation&& operation) {
	// [aps5-spec] Etape 7 : cloture des lectures de l'operation qui vient d'etre decidee. Une operation
	// sans lecture (registre seul) donne une passe vide, comptee comme telle.
	if (Aps5Spec::Enabled()) {
		// Etape 8 : ce que l'operation vient de lire reste « chaud » quelques milliers d'operations.
		// On le recopie AVANT ClosePass, qui vide le journal.
		for (const auto& lecture : m_spec_reads.Reads().Ranges()) {
			m_spec_recent.Insert(lecture.begin, lecture.Size());
		}
		const auto stats = m_spec_reads.ClosePass();
		Aps5Spec::NoteReads(stats.ranges, stats.bytes);
		if (++m_spec_recent_ops > SpecRecentOps) {
			m_spec_recent.Clear();
			m_spec_recent_ops = 0;
			Aps5Spec::NoteForget();
		}
	}
	if (m_pipeline != nullptr) {
		EXIT_IF(operation.kind != GpuOperationKind::Callback &&
		        m_pipeline->NextSequence() !=
		            m_ctx_snapshots.last_use[m_ctx_snapshots.current]);
		return m_pipeline->EmitOperation(std::move(operation));
	}
	Execute(operation);
	return 0;
}

void CommandProcessor::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size,
                                      const void* value) {
	// [aps5-spec] Etape 8 : une ecriture invitee qui tombe dans ce que la traduction vient de lire est
	// exactement ce qui rendrait une traduction anticipee perimee. On la compte, on ne fait rien d'autre.
	if (Aps5Spec::Enabled() && size != 0 && m_spec_recent.Touches(address, size)) {
		Aps5Spec::NoteCollision();
	}
	YieldIfWaitedOn(address, size);
	if (m_interrupt_event_id == 0 && size != 0 && Scout::Running()) Scout::NoteWrite(reinterpret_cast<const void*>(address), static_cast<uint32_t>(std::min<uint64_t>(size, UINT32_MAX)), value);
	if (m_pipeline != nullptr && size != 0) {
		m_pipeline->NoteGuestWrite(sequence, address, size, value);
	}
}

void CommandProcessor::EmitHostCommand(Common::UniqueFunction<void>&& command) {
	EmitCallback(std::move(command));
}

void CommandProcessor::ReadDecisionMemory(const volatile void* address, void* value,
                                          size_t size) {
	// [aps5-spec] Etape 7 : la lecture qui sert a decider une operation est exactement celle qu'une
	// traduction anticipee devrait valider. On la note, sans rien changer a la lecture elle-meme.
	if (Aps5Spec::Enabled()) {
		m_spec_reads.NoteRead(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(
		                          const_cast<const void*>(address))),
		                      size);
	}
	if (m_pipeline != nullptr) {
		m_pipeline->ReadDecisionMemory(address, value, size);
		return;
	}
	// [decision-backing] port de WriteGuard::GuardedBacking (ArchGPU local/write-guard.h, GPL-2) par Claude, 06/12 :
	// le fil GPU qui lit une etiquette (WAIT_REG_MEM, COND_EXEC...) sur une page protegee parce que le GPU a ecrit
	// AILLEURS dans la page la lit par la vue de backing, si ces octets-la ne sont pas sales cote GPU, au lieu de
	// fauter et de relire la page entiere depuis la carte (site 26, ~6 ms piece). APS5_DECISION_BACKING=1 ; 0/absent = inerte.
	static const bool decision_backing = [] {
		const char* v = std::getenv("APS5_DECISION_BACKING");
		const bool  on = v != nullptr && v[0] == '1';
		if (on) { std::fprintf(stderr, "[decision-backing] actif : lectures de decision du fil GPU par le backing\n"); }
		return on;
	}();
	if (decision_backing && GuestGpu::IsGpuThread() &&
	    LibKernel::Memory::TryReadGpuCleanBacking(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(const_cast<const void*>(address))),
	                                              value, size)) {
		static std::atomic<uint64_t> served {0};
		const auto n = served.fetch_add(1, std::memory_order_relaxed) + 1;
		if ((n & (n - 1)) == 0 && n >= 1024) { std::fprintf(stderr, "[decision-backing] servies=%llu\n", static_cast<unsigned long long>(n)); }
		return;
	}
	CopyFromGuest(value, address, size);
}

uint64_t CommandProcessor::EmitCallback(GpuCallback&& callback, const GpuGuestWrite& write,
                                        uint8_t prof_class) {
	auto operation        = MakeOperation(GpuOperationKind::Callback);
	operation.callback    = std::move(callback);
	operation.guest_write = write;
	if (prof_class != 0) operation.prof_class = prof_class;
	return Emit(std::move(operation));
}

// ============================================================================================================
// [op-prof] levier APS5_OP_PROF=N (Claude 15/12) : voir liaison\outils-claude\patch-op-prof.py. 0/absent = inerte.
// Fil d'execution GPU seulement (Execute est sequentiel) : aucune synchronisation.
// ============================================================================================================
namespace OpProf {
std::atomic<int> g_vif {1};   // levier opprof= : le chronometre de la carte ne tourne que pendant sa mesure
int Pas() {
	static const int n = [] {
		const char* v = std::getenv("APS5_OP_PROF");
		const int   k = v != nullptr ? std::atoi(v) : 0;
		return k < 0 ? 0 : k;
	}();
	return g_vif.load(std::memory_order_relaxed) != 0 ? n : 0;
}
constexpr uint32_t kSlots = 16384;   // paires de requetes
struct Rec {
	uint64_t tick   = 0;
	uint64_t hash   = 0;
	uint8_t  cls    = 0;
	uint8_t  async  = 0;   // v2 : file de calcul asynchrone du jeu
	uint64_t groups = 0;   // v2 : groupes (dispatch direct)
};
struct Acc {
	uint64_t n       = 0;
	uint64_t ns      = 0;
	uint64_t async_n = 0;   // v2
	uint64_t groups  = 0;   // v2
};
struct Prog {   // v2 : adresse -> programme traduit
	uint64_t hash    = 0;
	uint32_t threads = 0;
};
std::unordered_map<uint64_t, Prog> g_prog;
vk::QueryPool                     g_pool = nullptr;
bool                              g_fail = false;
Rec                               g_rec[kSlots];
uint64_t                          g_head = 0, g_tail = 0;
Acc                               g_cls[16];
std::unordered_map<uint64_t, Acc> g_cs, g_ps;
uint64_t g_ticks_n = 0, g_ticks_ns = 0, g_ops_ns = 0, g_last_tick = 0, g_next = 0, g_t0 = 0, g_lost = 0, g_plein = 0;
const char* const kNoms[16] = {"drawIndex", "drawAuto", "drawIndirect", "dispatch", "dispatchIndirect", "callback",
                               "?", "?", "?", "?", "?", "?", "copie/blit", "clear", "sync", "?"};

uint64_t NowNs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
void Top(const char* nom, std::unordered_map<uint64_t, Acc>& m) {
	std::vector<std::pair<uint64_t, Acc>> v(m.begin(), m.end());
	std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
	char line[1400];
	int  r = std::snprintf(line, sizeof(line), "[op-prof-%s] top (adresse:ms/n)", nom);
	for (size_t i = 0; i < v.size() && i < 12 && r > 0 && r < static_cast<int>(sizeof(line)); i++) {
		r += std::snprintf(line + r, sizeof(line) - r, " %llx:%.1f/%llu", static_cast<unsigned long long>(v[i].first),
		                   static_cast<double>(v[i].second.ns) / 1e6, static_cast<unsigned long long>(v[i].second.n));
		if (nom[0] == 'c') {   // v2 : hash du programme, fils par groupe, groupes moyens, part async
			const auto p = g_prog.find(v[i].first);
			const auto& a = v[i].second;
			r += std::snprintf(line + r, sizeof(line) - r, "[h=%016llx fils=%u grp=%.0f async=%.0f%%]",
			                   static_cast<unsigned long long>(p != g_prog.end() ? p->second.hash : 0),
			                   p != g_prog.end() ? p->second.threads : 0u,
			                   a.n == 0 ? 0.0 : static_cast<double>(a.groups) / static_cast<double>(a.n),
			                   a.n == 0 ? 0.0 : 100.0 * static_cast<double>(a.async_n) / static_cast<double>(a.n));
		}
	}
	if (r > 0 && r < static_cast<int>(sizeof(line))) std::snprintf(line + r, sizeof(line) - r, "\n");
	std::fputs(line, stderr);
	m.clear();
}
void Rapport() {
	const uint64_t now = NowNs();
	if (g_next == 0) { g_next = now + 5'000'000'000ull; g_t0 = now; return; }
	if (now < g_next) return;
	g_next = now + 5'000'000'000ull;
	char line[1400];
	int  r = std::snprintf(line, sizeof(line),
	                       "[op-prof] t=%llus pas=%d ticks=%llu gpu_ticks_ms=%.1f ops_ms=%.1f hors_ops_ms=%.1f perdus=%llu plein=%llu |",
	                       static_cast<unsigned long long>((now - g_t0) / 1'000'000'000ull), Pas(),
	                       static_cast<unsigned long long>(g_ticks_n), static_cast<double>(g_ticks_ns) / 1e6,
	                       static_cast<double>(g_ops_ns) / 1e6,
	                       g_ticks_ns > g_ops_ns ? static_cast<double>(g_ticks_ns - g_ops_ns) / 1e6 : 0.0,
	                       static_cast<unsigned long long>(g_lost), static_cast<unsigned long long>(g_plein));
	for (int c = 0; c < 16 && r > 0 && r < static_cast<int>(sizeof(line)); c++) {
		if (g_cls[c].n == 0) continue;
		r += std::snprintf(line + r, sizeof(line) - r, " %s=%.1fms/%llu", kNoms[c], static_cast<double>(g_cls[c].ns) / 1e6,
		                   static_cast<unsigned long long>(g_cls[c].n));
		g_cls[c] = {};
	}
	if (r > 0 && r < static_cast<int>(sizeof(line))) std::snprintf(line + r, sizeof(line) - r, "\n");
	std::fputs(line, stderr);
	Top("cs", g_cs);
	Top("ps", g_ps);
	std::fflush(stderr);
	g_ticks_n = g_ticks_ns = g_ops_ns = g_lost = g_plein = 0;
}
void Recolte(CommandScheduler& s) {
	if (g_pool == nullptr || g_tail == g_head) return;
	const uint64_t done = s.GetMasterSemaphore().KnownGpuTick();
	uint64_t       end  = g_tail;
	while (end < g_head && g_rec[end % kSlots].tick < done) end++;   // tick < done : la fin a pu tomber au tick suivant
	if (end == g_tail) return;
	const auto   dev    = s.Aps5Device();
	const double period = s.Aps5TimestampPeriod();
	static std::vector<uint64_t> buf;
	for (uint64_t a = g_tail; a < end;) {
		const uint32_t i   = static_cast<uint32_t>(a % kSlots);
		const uint32_t cnt = static_cast<uint32_t>(std::min<uint64_t>(end - a, kSlots - i));
		buf.assign(static_cast<size_t>(cnt) * 4, 0);   // (valeur, disponibilite) x 2
		const auto res = dev.getQueryPoolResults(g_pool, i * 2, cnt * 2, buf.size() * sizeof(uint64_t), buf.data(),
		                                         2 * sizeof(uint64_t),
		                                         vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
		for (uint32_t k = 0; k < cnt; k++) {
			const uint64_t b = buf[k * 4 + 0], ba = buf[k * 4 + 1], e = buf[k * 4 + 2], ea = buf[k * 4 + 3];
			const Rec&     rec = g_rec[(i + k) % kSlots];
			if ((res != vk::Result::eSuccess && res != vk::Result::eNotReady) || ba == 0 || ea == 0 || e < b) {
				g_lost++;
				continue;
			}
			const uint64_t ns = static_cast<uint64_t>(static_cast<double>(e - b) * period);
			g_cls[rec.cls & 15].n++;
			g_cls[rec.cls & 15].ns += ns;
			g_ops_ns += ns;
			if (rec.cls == 3 || rec.cls == 4) {
				g_cs[rec.hash].n++;
				g_cs[rec.hash].ns += ns;
				g_cs[rec.hash].async_n += rec.async;
				g_cs[rec.hash].groups += rec.groups;
			} else if (rec.cls <= 2) {
				g_ps[rec.hash].n++;
				g_ps[rec.hash].ns += ns;
			}
			if (rec.tick != g_last_tick) {   // duree GPU totale du tick (sondes [rb-t], APS5_RB_T=1)
				g_last_tick = rec.tick;
				uint64_t sub = 0, gb = 0, ge = 0;
				if (s.Aps5RbTTickSpan(rec.tick, &sub, &gb, &ge) == 2 && ge > gb) {
					g_ticks_n++;
					g_ticks_ns += ge - gb;
				}
			}
		}
		dev.resetQueryPool(g_pool, i * 2, cnt * 2);
		a += cnt;
	}
	g_tail = end;
}
// Rend l'indice de la paire, ou UINT64_MAX si l'operation n'est pas chronometree.
uint64_t Debut(CommandScheduler& s, CommandBuffer& buffer, const GpuOperation& op) {
	if (Pas() == 0) return UINT64_MAX;
	Recolte(s);
	Rapport();
	if (g_fail) return UINT64_MAX;
	if (g_pool == nullptr) {
		vk::QueryPoolCreateInfo info {};
		info.queryType  = vk::QueryType::eTimestamp;
		info.queryCount = kSlots * 2;
		if (s.Aps5Device().createQueryPool(&info, nullptr, &g_pool) != vk::Result::eSuccess) {
			g_fail = true;
			std::fprintf(stderr, "[op-prof] creation du pool impossible\n");
			return UINT64_MAX;
		}
		s.Aps5Device().resetQueryPool(g_pool, 0, kSlots * 2);
		std::fprintf(stderr, "[op-prof] actif : 1 tick sur %d\n", Pas());
	}
	const uint64_t tick = s.CurrentTick();
	if (tick % static_cast<uint64_t>(Pas()) != 0) return UINT64_MAX;
	if (g_head - g_tail >= kSlots) { g_plein++; return UINT64_MAX; }
	if (buffer.IsInvalid()) return UINT64_MAX;
	Rec& rec = g_rec[g_head % kSlots];
	rec.tick = tick;
	rec.cls  = op.prof_class != 0 ? static_cast<uint8_t>(10 + op.prof_class) : static_cast<uint8_t>(op.kind);
	rec.hash   = 0;
	rec.async  = 0;
	rec.groups = 0;
	if (op.state.shaders != nullptr) {
		if (op.kind == GpuOperationKind::DispatchDirect || op.kind == GpuOperationKind::DispatchIndirect) {
			rec.hash   = op.state.shaders->GetCs().cs_regs.data_addr;
			rec.async  = (op.processor != nullptr && op.processor->IsAsyncComputeQueue()) ? 1 : 0;
			rec.groups = op.kind == GpuOperationKind::DispatchDirect
			                 ? static_cast<uint64_t>(op.dispatch.thread_group_x) * op.dispatch.thread_group_y *
			                       op.dispatch.thread_group_z
			                 : 0;
		} else if (op.kind == GpuOperationKind::DrawIndex || op.kind == GpuOperationKind::DrawAuto ||
		           op.kind == GpuOperationKind::DrawIndirect) {
			rec.hash = op.state.shaders->GetPs().ps_regs.data_addr;
		}
	}
	const uint64_t slot = g_head % kSlots;
	buffer.Handle().writeTimestamp(vk::PipelineStageFlagBits::eAllCommands, g_pool, static_cast<uint32_t>(slot * 2));
	g_head++;
	return slot;
}
void Fin(CommandBuffer& buffer, uint64_t slot) {
	if (buffer.IsInvalid()) return;   // jamais ecrite : comptee perdue a la recolte (disponibilite 0)
	buffer.Handle().writeTimestamp(vk::PipelineStageFlagBits::eAllCommands, g_pool, static_cast<uint32_t>(slot * 2 + 1));
}
}   // namespace OpProf

}   // namespace Libs::Graphics
namespace Libs::Graphics { uint64_t g_aps5_acb_borne = [] { const char* v = std::getenv("APS5_ACB_BORNE"); return v != nullptr ? std::strtoull(v, nullptr, 0) : 0ull; }(); }
namespace Libs::Graphics {   // [acb-zone]
uint64_t g_aps5_acb_zones[4][2] = {};   // [acb-zone] zones [lo, hi), nombre ci-dessous
int      g_aps5_acb_nzones      = 0;
int      g_aps5_acb_lecteurs    = [] { const char* v = std::getenv("APS5_ACB_LECTEURS"); return v != nullptr ? std::atoi(v) : 0; }();
int      g_aps5_acb_prive       = [] { const char* v = std::getenv("APS5_ACB_PRIVE"); return v != nullptr ? std::atoi(v) : 0; }();
int      g_aps5_srt_miroir      = [] { const char* v = std::getenv("APS5_SRT_MIROIR"); return v != nullptr ? std::atoi(v) : 0; }();
static void Aps5AcbZone(const char* v) {
	uint64_t z[4][2] = {};
	int      n       = 0;
	while (v != nullptr && n < 4) {
		char*          fin = nullptr;
		const uint64_t lo  = std::strtoull(v, &fin, 16);
		if (fin == v || *fin != '-') { break; }
		char*          fin2 = nullptr;
		const uint64_t hi   = std::strtoull(fin + 1, &fin2, 16);
		if (hi > lo) { z[n][0] = lo; z[n][1] = hi; n++; }
		v = *fin2 == ',' ? fin2 + 1 : nullptr;
	}
	if (n != g_aps5_acb_nzones || std::memcmp(z, g_aps5_acb_zones, sizeof(z)) != 0) {
		std::fprintf(stderr, "[acb-zone] %d zone(s) :", n);
		for (int i = 0; i < n; i++) { std::fprintf(stderr, " %llx-%llx", (unsigned long long)z[i][0], (unsigned long long)z[i][1]); }
		std::fprintf(stderr, "\n");
	}
	std::memcpy(g_aps5_acb_zones, z, sizeof(z));
	g_aps5_acb_nzones = n;
}
}
uint64_t g_aps5_acb_op_cs   = 0;   // [acb-q-ecr] operation en cours (fil d'execution)
uint32_t g_aps5_acb_op_info = 0;
extern "C" uint64_t Aps5RbTNowNs();
extern std::atomic<int> g_aps5_veilleurs;   // [veilleurs] SpinBackoffAtLoad.cpp
extern std::atomic<int> g_aps5_pause0;
static std::atomic<int> g_aps5_flip_tot {[] { const char* v = std::getenv("APS5_FLIP_TOT"); return v != nullptr ? std::atoi(v) : 0; }()};
static std::atomic<uint64_t> g_aps5_flip_rang {0};   // fil du CP
static std::atomic<int> g_aps5_cp_direct {[] {   // [cp-direct]
	const char* v = std::getenv("APS5_CP_DIRECT");
	return v != nullptr ? std::atoi(v) : 0;
}()};
static void Aps5CpDirectRegler(int v) {
	if (g_aps5_cp_direct.exchange(v) != v) { std::fprintf(stderr, "[cp-direct] %d\n", v); std::fflush(stderr); }
}
uint64_t g_aps5_acb_recopie_max = 0x400000;   // [acb-q] plafond par calcul
bool     g_aps5_acb_sonde       = false;      // [acb-q-ecr] [acb-q-dep] [acb-q-img2]
int      g_aps5_acb_narrow      = 1;          // [rb-narrow] avec la 2e file
int      g_aps5_acb_image       = [] { const char* v = std::getenv("APS5_ACB_IMAGE"); return v != nullptr ? std::atoi(v) : 1; }();   // 0 = ne pas attendre les images
int      g_aps5_acb_general     = [] { const char* v = std::getenv("APS5_ACB_GENERAL"); return v != nullptr ? std::atoi(v) : 0; }();   // [acb-general]
int      g_aps5_acb_recopie     = -1;         // -1 = variable d'environnement
static int g_aps5_acb_jeu       = -1;         // -1 = mode (3 -> non)
namespace Libs::Graphics {
// Diagnostic only. Resolve each dispatched program once per map generation.
// Never substitute one guest address for another on the strength of a trace.
static void TraceComputeIdentity(uint64_t addr, bool matched, bool opened) {
    static const bool enabled = [] {
        const char* v = std::getenv("APS5_ACB_IDENTITIES");
        return v && std::strcmp(v, "1") == 0;
    }();
    if (!enabled || !addr) return;
    struct Seen { uint64_t generation, hash; unsigned states; };
    static thread_local std::unordered_map<uint64_t, Seen> seen;
    const auto generation = ShaderMapGeneration();
    auto& entry = seen[addr];
    const unsigned state = 1u << (2u * unsigned(matched) + unsigned(opened));
    if (entry.generation != generation || !entry.states) {
        const auto hash = ShaderHashAt(addr);
        if (entry.hash != hash) entry.states = 0;
        entry.hash = hash;
        entry.generation = generation;
    }
    if (entry.states & state) return;
    entry.states |= state;
    std::fprintf(stderr, "[acb-id] cs=%llx hash=%016llx match=%d open=%d\n",
                 (unsigned long long)addr, (unsigned long long)entry.hash, int(matched), int(opened));
}

// 1.07: same five programs, different guest locations on the Pro path.
// Keep the existing allowlist and verify the actual mapped code before routing.
static uint64_t AcbProfileKey(uint64_t cs) {
    static const bool pro = [] {
        const char* value = std::getenv("APS5_SUPER_RES_LOAD");
        return value && std::strcmp(value, "1") == 0;
    }();
    if (!pro) return cs;
    struct Program { uint64_t standard, pro, hash; };
    static constexpr Program programs[] = {
        {0x2488bf600, 0x2488c0e00, 0xbdd66efac4eea394ULL},
        {0x2489b2900, 0x2489ca500, 0xefd0e4fc3d867bcdULL},
        {0x2489b3100, 0x2489cad00, 0x9c63c492870cd001ULL},
        {0x2489b6600, 0x2489ce200, 0x78ba7ec89e620596ULL},
        {0x2489e0400, 0x2489f8000, 0x3854cd9ed63e9e6bULL},
    };
    // [empreinte] (Claude 21/12) l'adresse depend de la taille des shaders charges avant : en melangeant les versions PS5 et
    // PS5 Pro, elles bougent et la deuxieme file s'eteignait (partie de 23h40, 49 fps). On reconnait donc le code lui-meme.
    if (cs < 0x248000000ULL || cs >= 0x24a000000ULL) return cs;
    struct Cached { uint64_t generation, key; };
    static thread_local std::unordered_map<uint64_t, Cached> cache;
    const auto generation = ShaderMapGeneration();
    auto [hit, neuf] = cache.try_emplace(cs, Cached {});
    if (neuf || hit->second.generation != generation) {
        const auto hash = ShaderHashAt(cs);
        uint64_t key = cs;
        for (const auto& program : programs) {
            if (cs == program.pro || cs == program.standard) key = 0;   // adresse connue avec un autre code : ce n'est pas lui
        }
        for (const auto& program : programs) {
            if (hash == program.hash) key = program.standard;
        }
        hit->second = {generation, key};
    }
    return hit->second.key;
}

static bool Aps5AcbPromo(uint64_t cs) {   // cs = 0 : le levier est-il pose ?
	const auto lire = [](const char* v) {
		std::vector<uint64_t> l;
		while (v != nullptr && *v != 0) {
			char* fin = nullptr;
			const auto a = std::strtoull(v, &fin, 16);
			if (fin == v) break;
			if (a != 0) l.push_back(a);
			v = *fin == ',' ? fin + 1 : fin;
		}
		return l;
	};
	static std::vector<uint64_t> liste = lire(std::getenv("APS5_ACB_PROMO"));
	static const bool            zone_env = [] { Aps5AcbZone(std::getenv("APS5_ACB_ZONE")); return true; }();   // [acb-zone]
	(void)zone_env;
	static const char* const     live  = std::getenv("APS5_ACB_LIVE");
	static uint32_t              appels = 0;
	static uint64_t              prochain = 0;
	if (live != nullptr && (appels++ & 0xffu) == 0 && Aps5RbTNowNs() >= prochain) {
		prochain = Aps5RbTNowNs() + 2'000'000'000ull;
		static std::string avant;
		std::string        texte;
		if (std::FILE* f = std::fopen(live, "rb"); f != nullptr) {
			char buf[2048];
			texte.assign(buf, std::fread(buf, 1, sizeof(buf), f));
			std::fclose(f);
		}
		if (!texte.empty() && texte != avant) {
			avant            = texte;
			const auto champ = [&](const char* nom) -> const char* {
				const auto p = texte.find(nom);
				return p == std::string::npos ? nullptr : texte.c_str() + p + std::strlen(nom);
			};
			if (const char* v = champ("promo=")) { liste = lire(v); }
			if (const char* v = champ("acb=")) { g_aps5_acb_jeu = std::atoi(v); }
			if (const char* v = champ("recopie_max=")) { g_aps5_acb_recopie_max = std::strtoull(v, nullptr, 0); }
			if (const char* v = champ("recopie=")) { g_aps5_acb_recopie = std::atoi(v); }
			if (const char* v = champ("sonde=")) { g_aps5_acb_sonde = std::atoi(v) != 0; }
			if (const char* v = champ("narrow=")) { g_aps5_acb_narrow = std::atoi(v); }
			if (const char* v = champ("anneau=")) { g_aps5_cp_anneau.store(static_cast<size_t>(std::atoi(v)), std::memory_order_relaxed); }
			if (const char* v = champ("veilleurs=")) { g_aps5_veilleurs.store(std::atoi(v)); }
			if (const char* v = champ("pause0=")) { g_aps5_pause0.store(std::atoi(v)); }
			std::fprintf(stderr, "[veilleurs] %d pause0=%d anneau=%zu\n", g_aps5_veilleurs.load(), g_aps5_pause0.load(), g_aps5_cp_anneau.load());
			if (const char* v = champ("nuit=")) { Common::g_aps5_nuit.store(std::atoi(v)); std::fprintf(stderr, "[nuit] %d\n", std::atoi(v)); }
			if (const char* v = champ("opprof=")) { OpProf::g_vif.store(std::atoi(v)); }
			if (const char* v = champ("coeur=")) {   // [coeur]
				static int pose = 0;
				if (const int n = std::atoi(v); n != pose) { pose = n; Common::Thread::KeepCoreForCurrent(n); }
			}
			if (const char* v = champ("leger=")) { Common::g_aps5_exec_leger.store(std::atoi(v)); std::fprintf(stderr, "[exec-leger] %d\n", std::atoi(v)); }
			if (const char* v = champ("zone=")) { Aps5AcbZone(v); }   // [acb-zone]
			if (const char* v = champ("vis=")) { VisLien::Regler(std::atoi(v)); }   // [vis-cpu]
			if (const char* v = champ("triangles=")) { TriLien::Regler(std::atoi(v)); }   // [triangles]
			if (const char* v = champ("reglages=")) { RegLien::Regler(v); }   // [reglages]
			if (const char* v = champ("photo=")) { PhotoRecon::Regler(std::atoi(v)); }   // [photo-recon]
			if (const char* v = champ("ui=")) { PhotoRecon::g_ui.store(std::atoi(v)); }   // [ui-trace]
			if (const char* v = champ("cumul=")) { PhotoRecon::g_cumul.store(std::atoi(v)); }   // [cumul-menu]
			if (const char* v = champ("avant=")) { PositionsAvant::Regler(std::atoi(v)); }   // [avant]
			if (const char* v = champ("compte=")) { CompteTuiles::Regler(std::atoi(v)); }   // [compte]
			if (const char* v = champ("tresse=")) { RenderExecutor::TresseRegler(std::atoi(v)); }   // [tresse]
			if (const char* v = champ("rapide2=")) {   // [rapide2]
				const int m = std::clamp(std::atoi(v), 0, 2);
				if (RenderExecutor::s_rapide2_mode.exchange(m) != m) { std::fprintf(stderr, "[rapide2] mode=%d\n", m); std::fflush(stderr); }
			}
			if (const char* v = champ("voies=")) { Voies::Regler(std::atoi(v)); }   // [voies]
			if (const char* v = champ("passes=")) { Passes::Regler(std::atoi(v)); }   // [passes]
			if (const char* v = champ("prepasse=")) { Passes::ReglerPrepasse(std::atoi(v)); }   // [prepasse] mesure de plafond
			if (const char* v = champ("denombre=")) { DenombreLien::Regler(std::atoi(v)); }   // [denombre]
			if (const char* v = champ("raw=")) { RenderExecutor::RawRegler(static_cast<uint32_t>(std::atoi(v))); }   // [raw]
			if (const char* v = champ("tisse-plus=")) { RenderExecutor::s_tisse_plus.store(static_cast<uint32_t>(std::atoi(v)), std::memory_order_relaxed); }   // [tisse]
			if (const char* v = champ("tisse=")) { TisseLien::Regler(std::atoi(v)); }   // [tisse]
			if (const char* v = champ("decal=")) { Decal::Regler(std::atoi(v)); }   // [decal]
			if (const char* v = champ("ombres=")) { Aps5OmbresLampes_nid_no_patch(std::atoi(v)); }   // [ombres-moyen]
			if (const char* v = champ("lecteurs=")) { Libs::Graphics::g_aps5_acb_lecteurs = std::atoi(v); }   // [acb-lect]
			if (const char* v = champ("prive=")) { Libs::Graphics::g_aps5_acb_prive = std::atoi(v); }   // [acb-prive]
			if (const char* v = champ("miroir=")) { Libs::Graphics::g_aps5_srt_miroir = std::atoi(v); }   // [srt-miroir]
			if (const char* v = champ("borne=")) { Libs::Graphics::g_aps5_acb_borne = std::strtoull(v, nullptr, 0); }   // [acb-borne]
			if (const char* v = champ("flip=")) { g_aps5_flip_tot.store(std::atoi(v)); }
			if (const char* v = champ("direct=")) { Aps5CpDirectRegler(std::atoi(v)); }   // [cp-direct]
#if defined(ARCHPC_ARCH)
			if (const char* v = champ("trace=")) {   // [frame-trace] trace=N : nouvelle capture quand N change
				static int dernier = 0;
				if (const int k = std::atoi(v); k != dernier) { dernier = k; if (k > 0) Aps5FrameTrace::Relancer(k); }
			}
#endif
			std::fprintf(stderr, "[flip-tot] %d\n", g_aps5_flip_tot.load());
			if (const char* v = champ("image=")) { g_aps5_acb_image = std::atoi(v); }
			if (const char* v = champ("fg=")) { Libs::Graphics::ImageGen::Set(std::atoi(v)); }   // [gen-images]
			if (const char* v = champ("general=")) { g_aps5_acb_general = std::atoi(v); std::fprintf(stderr, "[acb-general] %d\n", g_aps5_acb_general); }
			std::fprintf(stderr, "[acb-q-live] borne=%llu prive=%d lecteurs=%d miroir=%d image=%d", (unsigned long long)Libs::Graphics::g_aps5_acb_borne, Libs::Graphics::g_aps5_acb_prive, Libs::Graphics::g_aps5_acb_lecteurs, Libs::Graphics::g_aps5_srt_miroir, g_aps5_acb_image);
			std::fprintf(stderr, " [acb-q-live] promo=%zu acb=%d recopie=%d max=%llu\n", liste.size(), g_aps5_acb_jeu, g_aps5_acb_recopie,
			             (unsigned long long)g_aps5_acb_recopie_max);
			std::fflush(stderr);
		}
	}
	if (cs == 0) return !liste.empty();
	for (const auto a: liste) { if (a == cs) return true; }
	return false;
}
void CommandProcessor::Execute(GpuOperation& operation) {
	// [frame-trace] execution d'une operation : file<<56 | nature<<48 | shader de calcul
	APS5_FT_LAZY_SCOPE(5, 6, (static_cast<uint64_t>(m_interrupt_event_id & 0xff) << 56u) | (static_cast<uint64_t>(operation.kind) << 48u) |
	    ((operation.kind == GpuOperationKind::DispatchDirect || operation.kind == GpuOperationKind::DispatchIndirect) &&
	             operation.state.shaders != nullptr ? (operation.state.shaders->GetCs().cs_regs.data_addr & 0xffffffffffffull) : 0));
	EXIT_IF(operation.processor != this);
	const Passes::Suivi passes_suivi(operation, m_renderer.FrameNumber(), static_cast<uint32_t>(m_interrupt_event_id));   // [passes]
	struct OpProfFin {   // [op-prof] levier APS5_OP_PROF, inerte a 0
		CommandProcessor* cp;
		uint64_t          slot;
		~OpProfFin() {
			if (slot != UINT64_MAX) OpProf::Fin(cp->CurrentBuffer(), slot);
		}
	} op_prof_fin {this, OpProf::Pas() != 0 ? OpProf::Debut(GetScheduler(), CurrentBuffer(), operation) : UINT64_MAX};
	// [perf-lot2] chronometre le bloc fixe (jusqu'a SetStreamInPlace) quand gpu-op-prof est on.
	const bool     aps5_fixe_prof = Aps5GpuOpProfOn() != 0;
	const uint64_t aps5_fixe_t0   = aps5_fixe_prof ? Aps5NowUs() : 0;
	if (operation.scout_packet != nullptr && Scout::Running())
		Scout::NoteDrawAt(operation.scout_packet, operation.scout_sequence, operation.scout_ordinal);
	BindState(operation.state);
	m_renderer.GetRenderExecutor().SetTableTicket(operation.table_ticket);
	m_renderer.NoteOperation(operation.submit_id, operation.after_wait);
	auto& executor = m_renderer.GetRenderExecutor();
	executor.UseContextId(operation.state.context_id, operation.state.user_config_id);
	executor.BeginGuestOperation(static_cast<uint32_t>(m_interrupt_event_id),
	                             operation.kind == GpuOperationKind::DispatchDirect ||
	                                 operation.kind == GpuOperationKind::DispatchIndirect,
	                             operation.kind == GpuOperationKind::DrawIndex ||
	                                 operation.kind == GpuOperationKind::DrawAuto ||
	                                 operation.kind == GpuOperationKind::DrawIndirect,
	                             operation.guest_sync);
	if (CommandScheduler::AcbMode() != 0) {   // [acb-q] file Vulkan de cette operation
		g_aps5_acb_op_cs   = operation.state.shaders != nullptr ? operation.state.shaders->GetCs().cs_regs.data_addr : 0;
		g_aps5_acb_op_info = (static_cast<uint32_t>(m_interrupt_event_id) << 8u) | static_cast<uint32_t>(operation.kind);
		const bool calcul = operation.kind == GpuOperationKind::DispatchDirect ||
		                    operation.kind == GpuOperationKind::DispatchIndirect;
		const auto key = calcul ? AcbProfileKey(g_aps5_acb_op_cs) : 0;
		const bool promoted = key && Aps5AcbPromo(key);
		if (promoted) {
			GetScheduler().AcbSelect(true);
		} else if (!IsAsyncComputeQueue()) {
			// etiquettes / synchronisations entre deux calculs promus : ne pas couper le lot
			if (operation.kind != GpuOperationKind::Callback || !Aps5AcbPromo(0)) { GetScheduler().AcbSelect(false); }
		} else if (calcul && (g_aps5_acb_jeu >= 0 ? g_aps5_acb_jeu == 0 : CommandScheduler::AcbMode() == 3)) {
			GetScheduler().AcbSelect(false);
		} else if (calcul) {
			const uint64_t cs = operation.state.shaders != nullptr ? operation.state.shaders->GetCs().cs_regs.data_addr : 0;
			GetScheduler().AcbSelect(GetScheduler().AcbPick(cs ^ (static_cast<uint64_t>(m_interrupt_event_id) << 52u)));
		}
		if (calcul) TraceComputeIdentity(g_aps5_acb_op_cs, promoted, GetScheduler().AcbOpen());
	}
	if (CommandScheduler::AcbMode() != 0) { m_renderer.GetBufferCache().AcbRemarquer(); }   // [acb-q]
	if (m_renderer.GetGraphics().diagnostic_checkpoints && VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdSetCheckpointNV != nullptr &&
	    operation.kind != GpuOperationKind::Callback && operation.state.shaders != nullptr) {
		const bool     c = operation.kind == GpuOperationKind::DispatchDirect || operation.kind == GpuOperationKind::DispatchIndirect;
		const uint64_t a = c ? operation.state.shaders->GetCs().cs_regs.data_addr : operation.state.shaders->GetPs().ps_regs.data_addr;
		CurrentBuffer().Handle().marque(reinterpret_cast<const void*>((static_cast<uint64_t>(static_cast<uint32_t>(operation.kind) + 1u) << 56u) |
		                                                              (static_cast<uint64_t>(m_interrupt_event_id & 0xff) << 48u) | (a & 0xffffffffffffull)));
	}
	if (operation.after_wait) {
		executor.InvalidateRenderTargetMemo();
	}
	if (operation.kind != GpuOperationKind::DrawIndex &&
	    operation.kind != GpuOperationKind::DrawAuto &&
	    operation.kind != GpuOperationKind::DrawIndirect) {
		executor.InvalidateRenderTargetMemo();
		if (auto* copies = GetScheduler().HostCopies();
		    copies != nullptr && operation.kind == GpuOperationKind::Callback) {
			copies->Drain();
		}
	}
	m_renderer.GetBufferCache().SetStreamInPlace(operation.stream_in_place);
	if (aps5_fixe_prof) {
		const uint64_t us = Aps5NowUs() - aps5_fixe_t0;
		g_aps5_fixe_us.fetch_add(us, std::memory_order_relaxed);
		g_aps5_fixe_count.fetch_add(1, std::memory_order_relaxed);
		Aps5GpuOpNoteMax(g_aps5_fixe_max_us, us);
	}
	struct CommitWriteTicks {
		RenderContext& renderer;
		~CommitWriteTicks() {
			if (renderer.GetBufferCache().CommitWriteTicks()) {
				renderer.GetCommandScheduler().Flush();
			}
		}
	} commit_write_ticks {m_renderer};
	const uint32_t aps5_prev_cause = g_archpc_walk_cause;
	g_archpc_walk_cause            = Aps5CauseOfKind(operation.kind);
	switch (operation.kind) {
		case GpuOperationKind::DrawIndex:
		case GpuOperationKind::DrawAuto: {
			CountDraw();
			const int      aps5_mode  = Aps5ResolveAllMode();
			const uint32_t aps5_cause = operation.resolved != nullptr
			                                ? static_cast<uint32_t>(kCauseResolved)
			                                : (operation.resolve_cause != 0
			                                       ? operation.resolve_cause
			                                       : static_cast<uint32_t>(kCauseOther));
			if (aps5_mode == 2 && operation.resolved != nullptr) {
				const uint64_t noted = Aps5TakeResolved(operation.resolved);
				g_aps5_resolve.checked.fetch_add(1, std::memory_order_relaxed);
				if (noted == 0 || noted != Aps5DrawFingerprint(operation)) {
					g_aps5_resolve.mismatch.fetch_add(1, std::memory_order_relaxed);
				}
			}
			Aps5ResolveFixNoteIn(static_cast<uint32_t>(Aps5CauseOfKind(operation.kind)),
			                     operation.resolved == nullptr ? 1u : 0u);
			executor.UseResolvedDraw(aps5_mode == 2 ? nullptr : operation.resolved);
			uint64_t aps5_t0 = 0;
			if (aps5_cause != kCauseResolved) {
				g_aps5_resolve.draws[aps5_cause].fetch_add(1, std::memory_order_relaxed);
				aps5_t0 = TraceFrameStalls() ? Aps5NowUs() : 0;   // [nuit]
			}
			if (operation.kind == GpuOperationKind::DrawIndex) {
				ExecuteDrawIndex(operation, operation.draw_index);
			} else {
				ExecuteDrawAuto(operation, operation.draw_auto);
			}
			if (aps5_t0 != 0) {
				g_aps5_resolve.ns[aps5_cause].fetch_add(Aps5NowUs() - aps5_t0,
				                                        std::memory_order_relaxed);
			}
			executor.UseResolvedDraw(nullptr);
			Aps5ReportResolve();
			if (operation.resolved != nullptr) {
				RenderExecutor::ReleaseResolvedDraw(operation.resolved);
			}
			break;
		}
		case GpuOperationKind::DrawIndirect: {
			CountDraw();
			const int      aps5_mode  = Aps5ResolveAllMode();
			const uint32_t aps5_cause = operation.resolved != nullptr
			                                ? static_cast<uint32_t>(kCauseResolved)
			                                : (operation.resolve_cause != 0
			                                       ? operation.resolve_cause
			                                       : static_cast<uint32_t>(kCauseOther));
			if (aps5_mode == 2 && operation.resolved != nullptr) {
				const uint64_t noted = Aps5TakeResolved(operation.resolved);
				g_aps5_resolve.checked.fetch_add(1, std::memory_order_relaxed);
				if (noted == 0 || noted != Aps5DrawFingerprint(operation)) {
					g_aps5_resolve.mismatch.fetch_add(1, std::memory_order_relaxed);
				}
			}
			Aps5ResolveFixNoteIn(static_cast<uint32_t>(Aps5CauseOfKind(operation.kind)),
			                     operation.resolved == nullptr ? 1u : 0u);
			executor.UseResolvedDraw(aps5_mode == 2 ? nullptr : operation.resolved);
			uint64_t aps5_t0 = 0;
			if (aps5_cause != kCauseResolved) {
				g_aps5_resolve.draws[aps5_cause].fetch_add(1, std::memory_order_relaxed);
				aps5_t0 = TraceFrameStalls() ? Aps5NowUs() : 0;   // [nuit]
			}
			ExecuteDrawIndirect(operation);
			if (aps5_t0 != 0) {
				g_aps5_resolve.ns[aps5_cause].fetch_add(Aps5NowUs() - aps5_t0,
				                                        std::memory_order_relaxed);
			}
			executor.UseResolvedDraw(nullptr);
			Aps5ReportResolve();
			}
			if (operation.resolved != nullptr) {
				RenderExecutor::ReleaseResolvedDraw(operation.resolved);
			}
			break;
		case GpuOperationKind::DispatchDirect: {
			const auto& dispatch = operation.dispatch;
			if (operation.state.shaders != nullptr) { const auto& cs = operation.state.shaders->GetCs(); CompteTuiles::Direct(cs.cs_regs.data_addr, cs.cs_user_sgpr.value); }   // [compte]
			Aps5ResolveFixNoteIn(4u, operation.resolved == nullptr ? 1u : 0u);
			Decal::Suite decal = Decal::Suite::Rien;   // [decal]
			if (Decal::Actif() && operation.state.shaders != nullptr) {
				const auto& cs = operation.state.shaders->GetCs();
				decal = Decal::Avant(m_renderer, cs.cs_regs.data_addr, cs.cs_user_sgpr.value, dispatch.thread_group_x, dispatch.thread_group_y, dispatch.thread_group_z);
			}
			if (decal != Decal::Suite::Inutile) {
			executor.UseResolvedDraw(operation.resolved);
			ExecuteDispatchDirect(operation, dispatch.thread_group_x, dispatch.thread_group_y,
			                      dispatch.thread_group_z, dispatch.mode);
			executor.UseResolvedDraw(nullptr);
			}
			if (decal == Decal::Suite::Rendre) { Decal::Apres(m_renderer); }   // [decal]
			if (operation.resolved != nullptr) {
				RenderExecutor::ReleaseResolvedDraw(operation.resolved);
			}
			break;
		}
		case GpuOperationKind::DispatchIndirect:
			if (operation.state.shaders != nullptr) { CompteTuiles::Indirect(operation.state.shaders->GetCs().cs_regs.data_addr, operation.dispatch.args_addr); }   // [compte]
			Aps5ResolveFixNoteIn(4u, operation.resolved == nullptr ? 1u : 0u);
			executor.UseResolvedDraw(operation.resolved);
			ExecuteDispatchIndirect(operation);
			CompteTuiles::Fin();   // [compte]
			executor.UseResolvedDraw(nullptr);
			if (operation.resolved != nullptr) {
				RenderExecutor::ReleaseResolvedDraw(operation.resolved);
			}
			break;
		case GpuOperationKind::Callback:
			if (operation.callback) {
				operation.callback();
			}
			break;
	}
	g_archpc_walk_cause = aps5_prev_cause;
	if (auto* copies = GetScheduler().HostCopies(); copies != nullptr) {
		(void)copies->Flush();
	}
}

// [tisse] La partie fixe d'Execute pour un dessin de la file graphique, une fois par morceau.
bool CommandProcessor::TisseColler(const GpuOperation& operation, RenderExecutor::TisseCarnet& carnet, uint32_t morceau) {
	if (m_flush_draws != 0 || operation.processor != this || m_renderer.GetGraphics().diagnostic_checkpoints || Aps5TileTraceFlag() != 0) return false;
	auto& executor = m_renderer.GetRenderExecutor();
	if (operation.scout_packet != nullptr && Scout::Running())
		Scout::NoteDrawAt(operation.scout_packet, operation.scout_sequence, operation.scout_ordinal);
	BindState(operation.state);
	executor.SetTableTicket(nullptr);
	m_renderer.NoteOperation(operation.submit_id, operation.after_wait);
	executor.UseContextId(operation.state.context_id, operation.state.user_config_id);
	executor.BeginGuestOperation(static_cast<uint32_t>(m_interrupt_event_id), false, true, operation.guest_sync);
	if (CommandScheduler::AcbMode() != 0) {
		GetScheduler().AcbSelect(false);
		m_renderer.GetBufferCache().AcbRemarquer();
	}
	if (operation.after_wait) executor.InvalidateRenderTargetMemo();
	m_renderer.GetBufferCache().SetStreamInPlace(operation.stream_in_place);
	if (!executor.TisseColler(CurrentBuffer(), carnet, morceau)) return false;
	TisseSauter(operation);
	if (m_renderer.GetBufferCache().CommitWriteTicks()) {
		TisseFermerZone();   // l'envoi fait aussi le menage des caches
		GetScheduler().Flush();
	}
	if (auto* copies = GetScheduler().HostCopies(); copies != nullptr) (void)copies->Flush();
	return true;
}

// [tisse] Un dessin deja colle : ce qu'il laisse derriere lui en dehors du rendu.
void CommandProcessor::TisseSauter(const GpuOperation& operation) {
	if (operation.scout_packet != nullptr && Scout::Running())
		Scout::NoteDrawAt(operation.scout_packet, operation.scout_sequence, operation.scout_ordinal);
	NoteRecordedWork();
	if (operation.kind == GpuOperationKind::DrawIndirect) {
		const auto& indirect = operation.draw_indirect;
		DrawIndirectArgs records {indirect.args_base + indirect.data_offset, indirect.max_count, indirect.stride};
		(void)IndirectDrawOffsets(indirect.registers, records.offsets);
		if (indirect.run_offsets != nullptr) {
			records.address = indirect.args_base + indirect.run_offsets[5 * (indirect.max_count - 1)];
			records.count   = 1;
		}
		m_gpu_indirect_instances      = records;
		m_indirect_instances_sequence = operation.num_instances.sequence;
		m_has_indirect_instances      = true;
		Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, indirect.max_count);
	}
	if (operation.resolved != nullptr) RenderExecutor::ReleaseResolvedDraw(operation.resolved);
}

void CommandProcessor::BindState(const GpuRegisterState& state) {
	GetScheduler().Begin(*state.context, *state.user_config, *state.shaders);
}

void CommandProcessor::BufferInit() {
	if (m_pipeline == nullptr) {
		Emit(MakeOperation(GpuOperationKind::Callback));
	}
}

void CommandProcessor::BufferFlush() {
	EmitCallback([this] { GetScheduler().Flush(); }, {},
	             Aps5GpuOpProfOn() != 0 ? static_cast<uint8_t>(kAps5GpuOpFlush) : 0u);
}

void CommandProcessor::NoteRecordedWork() {
	const auto tick = GetScheduler().CurrentTick();
	if (tick != m_batch_tick) {
		m_batch_tick = tick;
		m_batch_work = 0;
	}
	m_batch_work++;
}

// [perf-lot1] Seuil du lot de soumissions. Levier APS5_BATCH_MIN, lu une seule fois :
//   64 (defaut) = une soumission par lot de 64 travaux enregistres dans le meme tick ;
//   0           = une soumission a chaque appel de BufferFlushIfBatchReady, c'est-a-dire
//                 le comportement d'avant le lot (temoin pour l'A/B, meme binaire) ;
//   n > 0       = lot de n travaux (n plus grand = moins de vkQueueSubmit par image).
extern "C" int Aps5TuneGet(int slot);   // [G3b] levier tune lu a chaud

static uint32_t Aps5BatchMinWork() {
	static const uint32_t env_value = [] {
		const char* raw = std::getenv("APS5_BATCH_MIN");
		const long  n   = raw != nullptr ? std::strtol(raw, nullptr, 10) : -1L;
		if (n < 0 || n > 100000000L) { return 64u; }
		return static_cast<uint32_t>(n);
	}();
	// [G3b] Levier 34 (tune "batch-draw") : taille de lot imposee a chaud, 0 = valeur d'environnement
	// (64). Permet l'A/B dans un seul run (0 puis 256 puis 0 ...) sans relancer le jeu.
	const int lever = Aps5TuneGet(34);
	return lever > 0 ? static_cast<uint32_t>(lever) : env_value;
}

// [G3b] Debit de soumissions reellement observe (une par Flush par lot pret), imprime toutes les 10 s.
static std::atomic<uint64_t> g_batch_flush_count {0};
static std::atomic<int64_t>  g_batch_flush_stamp {0};

static bool AdaptiveBatches() {
	static const bool enabled = [] {
		const char* value = std::getenv("ARCHSTONE_ADAPTIVE_BATCH");
		return value && value[0] == '1' && value[1] == 0;
	}();
	return enabled;
}

static void NoteBatchFlush(uint32_t limit) {
	static std::atomic<uint64_t> small{}, medium{}, large{};
	if (AdaptiveBatches()) {
		if (limit == 16) small.fetch_add(1, std::memory_order_relaxed);
		if (limit == 32) medium.fetch_add(1, std::memory_order_relaxed);
		if (limit == 96) large.fetch_add(1, std::memory_order_relaxed);
	}
	g_batch_flush_count.fetch_add(1, std::memory_order_relaxed);
	const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::steady_clock::now().time_since_epoch())
	                        .count();
	int64_t last = g_batch_flush_stamp.load(std::memory_order_relaxed);
	if (now - last >= 10000 && g_batch_flush_stamp.compare_exchange_strong(last, now)) {
		char line[160];
		std::snprintf(line, sizeof(line), "[batch-draw] lot=%u flush=%llu en %.1f s\n", Aps5BatchMinWork(),
		              static_cast<unsigned long long>(g_batch_flush_count.exchange(0)),
		              static_cast<double>(now - last) / 1000.0);
		std::fputs(line, stderr);
		if (AdaptiveBatches()) {
			std::fprintf(stderr, "[batch-feedback] limit16=%llu limit32=%llu limit96=%llu\n",
			    static_cast<unsigned long long>(small.exchange(0)),
			    static_cast<unsigned long long>(medium.exchange(0)),
			    static_cast<unsigned long long>(large.exchange(0)));
		}
		std::fflush(stderr);   // [G4] sans fflush, stdout bufferise: aucune ligne avant la sortie
	}
}

void CommandProcessor::BufferFlushIfBatchReady() {
	EmitCallback(
	    [this] {
		    auto& scheduler = GetScheduler();
		    const auto current = scheduler.CurrentTick();
		    if (current != m_batch_tick) return;
		    auto limit = Aps5BatchMinWork();
		    if (AdaptiveBatches() && limit == 64) {
			    if (m_batch_work < 16) return;
			    const auto sent = scheduler.SubmittedTick();
			    const auto done = scheduler.GetMasterSemaphore().KnownGpuTick();
			    limit = ArchBatch::Limit(limit, current, sent, done, scheduler.NeedsReadbackSubmit());
		    }
		    if (m_batch_work >= limit) {
			    NoteBatchFlush(limit);
			    scheduler.Flush();
		    }
	    },
	    {}, Aps5GpuOpProfOn() != 0 ? static_cast<uint8_t>(kAps5GpuOpFlush) : 0u);
}

void CommandProcessor::BufferWait() {
	EmitCallback([this] { GetScheduler().Finish(); });
}

void CommandProcessor::RunGarbageCollector() {
	EmitCallback([this] { m_renderer.RunGarbageCollector(); });
}

#if defined(ARCHPC_ARCH)
void CommandProcessor::WaitForRewind(bool valid, const uint32_t* control) {
	if (!valid) {
		if (g_gpu_state != nullptr) {
			g_gpu_state->NoteBlockedRewind(reinterpret_cast<uint64_t>(control));
		}
		SuspendPm4();
	}
}
#else
void CommandProcessor::WaitForRewind(bool valid) {
	if (!valid) {
		SuspendPm4();
	}
}
#endif

bool TestWaitRegMemValue(uint64_t value, uint64_t ref, uint64_t mask, uint32_t func) {
	switch (func) {
		case 0: return true;
		case 1: return (value & mask) < ref;
		case 2: return (value & mask) <= ref;
		case 3: return (value & mask) == ref;
		case 4: return (value & mask) != ref;
		case 5: return (value & mask) >= ref;
		case 6: return (value & mask) > ref;
		default: EXIT("unknown wait compare function: %" PRIu32 "\n", func);
	}

	return false;
}

template <typename T>
void CommandProcessor::WaitRegMem(uint32_t func, const T* addr, T ref, T mask, uint32_t wait_op) {
	EXIT_IF(addr == nullptr);
	if ((wait_op & ~1u) != 0) {
		EXIT("unsupported wait_reg_mem operation: 0x%08" PRIx32 "\n", wait_op);
	}

	m_wait_since_operation = true;
	if (!TestWaitRegMemValue(ReadDecisionValue<T>(addr), ref, mask, func)) {
		if (g_gpu_state != nullptr) {
#if defined(ARCHPC_ARCH)
			g_gpu_state->NoteBlockedWait(reinterpret_cast<uint64_t>(addr), sizeof(T), ref, mask,
			                             func);
#else
			g_gpu_state->NoteBlockedWait(reinterpret_cast<uint64_t>(addr), sizeof(T));
#endif
		}
		SuspendPm4();
	}
}

// ============================================================================================================
// [acb-eager] levier APS5_ACB_EAGER (Claude 15/12, piste D12-a ; mesure [rb-t] : le calcul async attendu passe
// derriere 7-9 ms de rendu dans la file unique). 0/absent = inerte. Voir patch-acb-eager.py.
// ============================================================================================================
static int Aps5AcbEagerMode() {
	static const int mode = [] {
		const char* v = std::getenv("APS5_ACB_EAGER");
		return v != nullptr ? std::atoi(v) : 0;
	}();
	return mode;
}
static uint64_t Aps5AcbNowNs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
namespace AcbEager {
uint64_t g_n = 0, g_lat_ns = 0, g_lat_max = 0, g_cedes = 0, g_flush = 0, g_next = 0, g_t0 = 0;   // fil CP seulement
void Rapport() {
	const uint64_t now = Aps5AcbNowNs();
	if (g_next == 0) { g_next = now + 5'000'000'000ull; g_t0 = now; return; }
	if (now < g_next) return;
	g_next = now + 5'000'000'000ull;
	std::fprintf(stderr, "[acb-eager] mode=%d t=%llus soumissions_async=%llu latence_moy_us=%.0f latence_max_us=%llu cedes=%llu flush=%llu\n",
	             Aps5AcbEagerMode(), static_cast<unsigned long long>((now - g_t0) / 1'000'000'000ull),
	             static_cast<unsigned long long>(g_n), g_n == 0 ? 0.0 : static_cast<double>(g_lat_ns) / 1000.0 / static_cast<double>(g_n),
	             static_cast<unsigned long long>(g_lat_max / 1000), static_cast<unsigned long long>(g_cedes),
	             static_cast<unsigned long long>(g_flush));
	std::fflush(stderr);
	g_n = g_lat_ns = g_lat_max = g_cedes = g_flush = 0;
}
}   // namespace AcbEager

bool GuestGpu::Aps5AcbEagerYield() noexcept {
	const uint64_t e = m_acb_epoch.load(std::memory_order_acquire);
	if (e == m_acb_epoch_seen) return false;
	m_acb_epoch_seen = e;
	AcbEager::g_cedes++;
	return true;
}

void CommandProcessor::YieldIfWaitedOn(uint64_t address, uint64_t size) {
	if (g_gpu_state != nullptr && g_current_execution != nullptr &&
	    g_gpu_state->OtherQueueWaitsOn(address, size)) {
		g_current_execution->m_yield = true;
	}
}

template void CommandProcessor::WaitRegMem<uint32_t>(uint32_t, const uint32_t*, uint32_t, uint32_t,
                                                     uint32_t);
template void CommandProcessor::WaitRegMem<uint64_t>(uint32_t, const uint64_t*, uint64_t, uint64_t,
                                                     uint32_t);

void CommandProcessor::MemSemaphore(uint64_t* counter, bool signal, bool write) {
	if (signal) {
		*counter = write ? 1u : *counter + 1u;
		YieldIfWaitedOn(reinterpret_cast<uint64_t>(counter), sizeof(*counter));
	} else if (*counter == 0) {
		if (g_gpu_state != nullptr) {
#if defined(ARCHPC_ARCH)
			g_gpu_state->NoteBlockedWait(reinterpret_cast<uint64_t>(counter), sizeof(*counter), 0,
			                             ~uint64_t {0}, 6);
#else
			g_gpu_state->NoteBlockedWait(reinterpret_cast<uint64_t>(counter), sizeof(*counter));
#endif
		}
		SuspendPm4();
	} else {
		(*counter)--;
	}
}

void CommandProcessor::WriteData(uint32_t* dst, const uint32_t* src, uint32_t dw_num,
                                 uint32_t write_control) {
	const uint32_t dst_sel = ((write_control >> 30u) & 0x1u) | ((write_control >> 7u) & 0x1eu);
	const bool     write_one_address = ((write_control >> 16u) & 0x1u) != 0;

	switch (dst_sel) {
		case 0:
		case 2:
		case 4:
		case 5:
		case 6: break;
		default: EXIT("unsupported writeData destination selector 0x%02" PRIx32 "\n", dst_sel);
	}
	if (dw_num == 0) {
		return;
	}

	const auto sequence = EmitCallback([this, dst, src, dw_num, write_one_address] {
		const auto* data  = write_one_address ? src + dw_num - 1 : src;
		const auto  bytes = uint64_t {write_one_address ? 1u : dw_num} * sizeof(uint32_t);
		m_renderer.GetBufferCache().NoteCpLabel(reinterpret_cast<uint64_t>(dst), bytes);   // [cp-labels]
		if (m_renderer.WriteAroundGpuWrites(dst, data, bytes)) {
			LibKernel::Memory::NoteEmulatorWrite(reinterpret_cast<uint64_t>(dst), bytes);
			return;
		}
		m_renderer.PrepareGpuWrite(dst, bytes);
		auto* output = static_cast<volatile uint32_t*>(dst);
		for (uint32_t i = 0; i < dw_num; i++) {
			*output = src[i];
			output += !write_one_address;
		}
		LibKernel::Memory::NoteEmulatorWrite(reinterpret_cast<uint64_t>(dst), bytes);
	}, {.address = reinterpret_cast<uint64_t>(dst), .data = src, .dwords = dw_num,
	    .one_address = write_one_address});
	if (write_one_address) {
		NoteGuestWrite(sequence, reinterpret_cast<uint64_t>(dst), sizeof(uint32_t),
		               src + dw_num - 1);
	} else {
		NoteGuestWrite(sequence, reinterpret_cast<uint64_t>(dst),
		               uint64_t {dw_num} * sizeof(uint32_t), src);
	}
}

void CommandProcessor::WriteReferenceClock(uint64_t dst_address, uint32_t num_bytes) {
	if (dst_address == 0 || (num_bytes != sizeof(uint32_t) && num_bytes != sizeof(uint64_t)) ||
	    (dst_address & (num_bytes - 1u)) != 0) {
		EXIT("invalid reference-clock copy, dst=0x%016" PRIx64 " size=%u\n", dst_address,
		     num_bytes);
	}
	const auto sequence = EmitCallback([this, dst_address, num_bytes] {
		auto& buffers = m_renderer.GetBufferCache();
		if (GuestRange {dst_address, num_bytes}.Valid() &&
		    !buffers.IsRegionGpuModified(dst_address, num_bytes)) {
			void* address = reinterpret_cast<void*>(dst_address);
			m_renderer.PrepareGpuWrite(address, num_bytes);
			m_deferred_labels.fetch_add(1, std::memory_order_relaxed);
#if defined(ARCHPC_ARCH)
			s_deferred_labels.fetch_add(1, std::memory_order_relaxed);
#endif
			GetScheduler().DeferPriorityOperation(
			    [this, address, num_bytes] {
				    const auto value = Sync::ReadReferenceClock();
				    m_renderer.WriteFromCompletion(address, &value, num_bytes);
				    m_deferred_labels.fetch_sub(1, std::memory_order_release);
#if defined(ARCHPC_ARCH)
				    s_deferred_labels.fetch_sub(1, std::memory_order_release);
#endif
			    },
			    dst_address, num_bytes);
			GetScheduler().Flush();
			return;
		}
		const auto value = Sync::ReadReferenceClock();
		std::memcpy(reinterpret_cast<void*>(dst_address), &value, num_bytes);
		LibKernel::Memory::NoteEmulatorWrite(dst_address, num_bytes);
		static std::atomic<uint32_t> clock_log_count {0};
		if (clock_log_count.fetch_add(1) < 64) {
			LOGF("\t copy_data reference clock: dst=0x%016" PRIx64 " value=0x%016" PRIx64
			     " size=%u\n",
			     dst_address, value, num_bytes);
		}
	});
	NoteGuestWrite(sequence, dst_address, num_bytes);
}

void CommandProcessor::DmaData(uint8_t dst_sel, uint64_t dst_address_or_offset, uint8_t src_sel,
                               uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes) {
	if (num_bytes == 0 || static_cast<uint32_t>(dst_address_or_offset) == 0x3022cu) {
		return;
	}
	auto decode_gds = [](uint8_t selector, bool& is_gds) {
		switch (selector) {
			case 0:
			case 3: is_gds = false; return true;
			case 1: is_gds = true; return true;
			default: return false;
		}
	};
	if (dst_sel == 2) {
		if (src_sel != 3) {
			EXIT("unsupported dmaData nowhere source selector 0x%02" PRIx8 "\n", src_sel);
		}
		return;
	}
	bool dst_gds = false;
	if (!decode_gds(dst_sel, dst_gds)) {
		EXIT("unsupported dmaData destination selector 0x%02" PRIx8 "\n", dst_sel);
	}
	bool src_gds = false;
	if (src_sel != 2) {
		if (!decode_gds(src_sel, src_gds)) {
			EXIT("unsupported dmaData source selector 0x%02" PRIx8 "\n", src_sel);
		}
		if (src_gds && dst_gds) {
			EXIT("unsupported dmaData GDS-to-GDS copy\n");
		}
	}
	// gpu-op-prof : FillBuffer (src_sel == 2) est un fill/clear, sinon CopyBuffer = copy/blit.
	const uint8_t prof_class = Aps5GpuOpProfOn() != 0
	                               ? static_cast<uint8_t>(src_sel == 2 ? kAps5GpuOpClear : kAps5GpuOpCopy)
	                               : 0u;
	const auto sequence = EmitCallback([=, this] {
		ExecuteDmaData(dst_gds, dst_address_or_offset, src_sel, src_gds,
		               src_address_or_offset_or_immediate, num_bytes);
	}, {}, prof_class);
	if (!dst_gds) {
		NoteGuestWrite(sequence, dst_address_or_offset, num_bytes);
	}
}

void CommandProcessor::ExecuteDmaData(bool dst_gds, uint64_t dst_address_or_offset,
                                      uint8_t src_sel, bool src_gds,
                                      uint64_t src_address_or_offset_or_immediate,
                                      uint32_t num_bytes) {
	auto& buffer_cache = m_renderer.GetBufferCache();
	if (src_sel == 2) {
		buffer_cache.FillBuffer(
		    dst_address_or_offset, num_bytes,
		    static_cast<uint32_t>(src_address_or_offset_or_immediate & 0xffffffffu), dst_gds);
		return;
	}
	if (!src_gds) {
		m_renderer.GetOcclusionQueries().WaitForCounters(src_address_or_offset_or_immediate,
		                                                 num_bytes);
	}
	buffer_cache.CopyBuffer(dst_address_or_offset, src_address_or_offset_or_immediate, num_bytes,
	                        dst_gds, src_gds);
}

void GuestGpu::Enqueue(Submission submission) {
	APS5_FT_E(3, static_cast<uint64_t>(submission.type));   // [frame-trace] soumission du jeu
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	if (submission.queue_id == 0 && submission.type == SubmissionType::Commands) {
		if (Scout::Running()) {
			submission.scout_sequence = ++m_scout_sequence;
			Scout::Feed(submission.scout_sequence, submission.commands, false, m_scout_reset);
		}
		m_scout_reset = false;
	} else if (submission.queue_id == 0) {
		m_scout_reset = true;
	}
	if (submission.queue_id != 0 && submission.type == SubmissionType::Commands && Aps5AcbEagerMode() != 0) {   // [acb-eager]
		submission.acb_enq_ns = Aps5AcbNowNs();
		m_acb_epoch.fetch_add(1, std::memory_order_release);
	}
	m_queues[submission.queue_id].push_back(std::move(submission));
	m_submission_count++;
	m_work_epoch.fetch_add(1, std::memory_order_release);
	m_work_available.Signal();
}

void GuestGpu::WaitForIdle() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	Common::LockGuard lock(m_queue_mutex);
	while (m_processing || !m_commands.empty() || m_submission_count != 0) {
		m_idle.Wait(&m_queue_mutex);
	}
}

// [g-probe] Ou passe le temps du FIL INVITE (celui qui soumet), mesure le 27/11 :
// frame-resid = 32 ms = le mur, alors que op-exec (18 ms) tourne en PARALLELE sur le fil
// d'execution GPU. Ce fil n'etait instrumente nulle part : quatre tranches, sans imbrication
// cachee (pm4 est inclus dans process, on le lit comme une sous-partie).
namespace {
enum : int { kGpAttente = 0, kGpProcess, kGpPm4, kGpSync, kGpTour, kGpSlots };
struct GProbeBlock {
	std::atomic<uint64_t> us[kGpSlots] {};
};
GProbeBlock g_gprobe;
struct GProbeScope {
	int      slot;
	uint64_t t0;
	explicit GProbeScope(int s) : slot(s), t0(TraceFrameStalls() ? Aps5NowUs() : 0) {}
	~GProbeScope() {
		if (!t0) return;
		g_gprobe.us[slot].fetch_add(Aps5NowUs() - t0, std::memory_order_relaxed);
	}
};
void GProbePrint(uint64_t subs) {
	static uint64_t last_us[kGpSlots] {};
	const double    inv = subs != 0 ? 0.001 / static_cast<double>(subs) : 0.0;   // us -> ms par soumission
	double          ms[kGpSlots] {};
	for (int i = 0; i < kGpSlots; i++) {
		const uint64_t us = g_gprobe.us[i].load();
		ms[i]             = static_cast<double>(us - last_us[i]) * inv;
		last_us[i]        = us;
	}
	const double reste = ms[kGpTour] - ms[kGpAttente] - ms[kGpProcess];
	char         line[320];
	std::snprintf(line, sizeof(line),
	              "[g-probe-v2] tour=%.6fms attente=%.6f process=%.6f pm4=%.6f sync=%.6f reste=%.6f"
	              " (par soumission, subs=%llu)\n",
	              ms[kGpTour], ms[kGpAttente], ms[kGpProcess], ms[kGpPm4], ms[kGpSync],
	              reste < 0.0 ? 0.0 : reste, static_cast<unsigned long long>(subs));
	fputs(line, stderr);
	std::fflush(stderr);
}
}   // namespace

void GuestGpu::ThreadRun(void* data) {
	auto* gpu = static_cast<GuestGpu*>(data);
	EXIT_IF(gpu == nullptr);
	ARCH_PROFILER_THREAD("Thread_Gpu");
	g_gpu_thread = !gpu->m_pipelined;
	g_cp_thread  = gpu->m_pipelined;
	g_gpu_state  = gpu;
		g_pause_gpu.store(gpu, std::memory_order_relaxed);
	// [vp-arch] la protection de lecture du travail GPU est differee sur ce fil : inerte tant que
	// le levier slot 15 est a 0 (Protect teste le levier avant de consulter ce drapeau).
	PageManager::DeferReadProtection(true);
	if (gpu->m_pipelined) {
		Config::ConfigureGpuStageThread(Config::GpuStageThread::CommandProcessor);
	}

	std::optional<std::chrono::steady_clock::time_point> blocked_since;
	bool                                                  spin_blocked = false;

	for (;;) {
		g_ww_progress.fetch_add(1, std::memory_order_relaxed);
		const GProbeScope gs_tour(kGpTour);
		// [vp-arch] l'invite peut apprendre au tour precedent que son travail a tourne : les
		// protections differees passent avant tout ce que ce tour rend visible (vide a 0).
		{ APS5_FT_SCOPE(46, 47, 0); PageManager::FlushDeferredProtection(); }
		Submission                   submission;
		Common::UniqueFunction<void> command;
		bool                         has_submission = false;
		bool                         should_stop    = false;
		if (spin_blocked) {
			spin_blocked      = false;
			APS5_FT_SCOPE(48, 49, 0);
			const auto epoch  = gpu->m_work_epoch.load(std::memory_order_acquire);
			const auto target = std::chrono::steady_clock::now() + BlockedRetryInterval;
			while (gpu->m_work_epoch.load(std::memory_order_acquire) == epoch &&
			       std::chrono::steady_clock::now() < target) {
				Common::SpinPause();
			}
		}
		if (gpu->m_pipelined) {
			bool     no_work = false;
			uint64_t epoch   = 0;
			uint64_t direct_epoch = 0;   // [cp-direct]
			{
				Common::LockGuard lock(gpu->m_queue_mutex);
				direct_epoch = gpu->m_work_epoch.load(std::memory_order_acquire);
				no_work = gpu->m_commands.empty() && gpu->m_submission_count == 0 &&
				          !gpu->m_stopping;
			}
			if (no_work) {
				{
					WaitWatch ww_cp_exec("cp: WaitForExecution");
					const ArchDiagnostics::LongWait drain("producer_drain");
					GProbeScope gs(0);
					APS5_FT_SCOPE(40, 41, 0);
					if (g_aps5_cp_direct.load(std::memory_order_relaxed) != 0) {   // [cp-direct]
						const auto debut = std::chrono::steady_clock::now();
						uint32_t   tours = 0;
						while (gpu->m_executed.Load() < gpu->m_emitted) {
							if (gpu->m_work_epoch.load(std::memory_order_acquire) != direct_epoch) { break; }
							for (int s = 0; s < 32; ++s) { Common::SpinPause(); }
							if ((++tours & 15u) == 0 && std::chrono::steady_clock::now() - debut > std::chrono::microseconds(100)) {
								// reveille tout de suite par Enqueue (m_work_available) ; sinon revient voir dans ~1 ms
								Common::LockGuard lock(gpu->m_queue_mutex);
								if (gpu->m_commands.empty() && gpu->m_submission_count == 0 && !gpu->m_stopping) {
									gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 1000);
								}
							}
						}
						if (gpu->m_work_epoch.load(std::memory_order_acquire) != direct_epoch &&
						    gpu->m_executed.Load() < gpu->m_emitted) {
							bool travail = false;
							{
								Common::LockGuard lock(gpu->m_queue_mutex);
								travail = !gpu->m_commands.empty() || gpu->m_submission_count != 0 || gpu->m_stopping;
							}
							if (!travail) { continue; }
							goto direct_suite;   // du travail est la : pas d'etat « au repos », on le traite
						}
					} else {
						gpu->WaitForExecution();
					}
				}
				{
					Common::LockGuard lock(gpu->m_queue_mutex);
					epoch = gpu->m_work_epoch.load(std::memory_order_acquire);
					if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
						gpu->m_processing = false;
						gpu->m_idle.SignalAll();
					}
				}
				APS5_FT_SCOPE(50, 51, 0);
				Common::SpinWait spin;
				while (gpu->m_work_epoch.load(std::memory_order_acquire) == epoch && spin.Spin()) {
				}
			}
		}
	direct_suite:
		std::chrono::steady_clock::time_point inputStart{}, inputEnd{};
		{
			Common::LockGuard lock(gpu->m_queue_mutex);
			while (gpu->m_commands.empty() && gpu->m_submission_count == 0 && !gpu->m_stopping) {
				gpu->m_processing = false;
				gpu->m_idle.Signal();
				{
					WaitWatch ww_cp_work("cp: work_available");
					GProbeScope gs(0);
					APS5_FT_SCOPE(42, 43, 0);
					if (inputStart == std::chrono::steady_clock::time_point{}) {
						inputStart = ArchDiagnostics::Stamp(ArchDiagnostics::FrameTimes());
					}
					gpu->m_work_available.Wait(&gpu->m_queue_mutex);
					inputEnd = ArchDiagnostics::Stamp(ArchDiagnostics::FrameTimes());
				}
			}
			if (gpu->m_stopping && gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_processing = false;
				gpu->m_idle.SignalAll();
				should_stop = true;
			} else if (!gpu->m_commands.empty()) {
				command = std::move(gpu->m_commands.front());
				gpu->m_commands.pop_front();
				EXIT_IF(gpu->m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
				gpu->m_processing = true;
#if defined(ARCHPC_ARCH)
			} else if (gpu->m_hold.load(std::memory_order_acquire) && !gpu->m_stopping) {
				gpu->m_processing = false;
				{ GProbeScope gs(0); gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 100); }
				continue;
#endif
			} else {
				int selected_queue = -1;
				for (uint32_t offset = 0; offset < QueueCount; offset++) {
					const auto id = (gpu->m_next_queue + offset) % QueueCount;
					if (!gpu->m_queues[id].empty() && !gpu->m_queues[id].front().blocked) {
						selected_queue = static_cast<int>(id);
						break;
					}
				}
				if (selected_queue < 0) {
					gpu->m_processing = false;
					const auto now    = std::chrono::steady_clock::now();
					if (gpu->m_pipelined && !blocked_since) {
						blocked_since = now;
					}
					if (gpu->m_pipelined && now - *blocked_since < Common::SpinBudget()) {
						spin_blocked = true;
					} else if (g_aps5_cp_direct.load(std::memory_order_relaxed) >= 2 &&
					           now - *blocked_since < std::chrono::milliseconds(2)) {   // [cp-direct]
						spin_blocked = true;
					} else {
						APS5_FT_SCOPE(44, 45, 0);
						{ GProbeScope gs(0); gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 100); }
					}
					for (auto& queue: gpu->m_queues) {
						if (!queue.empty()) {
							queue.front().blocked = false;
						}
					}
					continue;
				}
				auto& queue = gpu->m_queues[static_cast<uint32_t>(selected_queue)];
				submission  = std::move(queue.front());
				queue.pop_front();
				gpu->m_submission_count--;
				gpu->m_next_queue = (static_cast<uint32_t>(selected_queue) + 1) % QueueCount;
				gpu->m_processing = true;
#if defined(ARCHPC_ARCH)
				gpu->m_in_submission = true;
#endif
			}
		}
		// Keep stderr outside the submission lock, including after spurious wakes.
		ArchDiagnostics::LongWait::Report("producer_input", inputStart, inputEnd);
		if (should_stop) {
			// [vp-arch] aucune plage ne doit rester differee a la sortie du fil (elle ne serait
			// jamais appliquee : ce serait des pages laissees accessibles).
			PageManager::DeferReadProtection(false);
			gpu->m_gfx_cp->BufferWait();
			if (gpu->m_pipelined) {
				gpu->StopExecution();
			}
			g_gpu_state  = nullptr;
			g_gpu_thread = false;
			g_cp_thread  = false;
			return;
		}

		if (command) {
			EXIT_IF(g_current_processor != nullptr);
			if (gpu->m_pipelined) {
				gpu->m_gfx_cp->EmitHostCommand(std::move(command));
				continue;
			}
			{
				Common::DebugCounters::ScopedTimer busy(
				    Common::DebugCounters::Counter::GpuThreadBusyNs);
				command();
			}

			Common::LockGuard lock(gpu->m_queue_mutex);
			gpu->m_processing = false;
			if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_idle.SignalAll();
			}
			continue;
		}

		const bool complete = [&] {
			Common::DebugCounters::ScopedTimer busy(
			    Common::DebugCounters::Counter::GpuThreadBusyNs);
			GProbeScope gs(1);
			return gpu->Process(submission);
		}();
		if (complete) {
			blocked_since.reset();
		}
		{
			static uint64_t gprobe_frames = 0;
			if (TraceFrameStalls() && (++gprobe_frames & 4095u) == 0u) { GProbePrint(4096); }
		}

		Common::LockGuard lock(gpu->m_queue_mutex);
#if defined(ARCHPC_ARCH)
		gpu->m_in_submission = false;
		if (gpu->m_hold.load(std::memory_order_acquire)) {
			gpu->m_idle.SignalAll();
		}
#endif
		if (submission.yielded) {
			blocked_since.reset();
			for (auto& queue: gpu->m_queues) {
				if (!queue.empty()) {
					queue.front().blocked = false;
				}
			}
		}
		if (!complete) {
			submission.blocked = !submission.yielded;
			gpu->m_queues[submission.queue_id].push_front(std::move(submission));
			gpu->m_submission_count++;
		} else {
			for (auto& queue: gpu->m_queues) {
				if (!queue.empty()) {
					queue.front().blocked = false;
				}
			}
		}
		if (gpu->m_pipelined) {
			continue;
		}
		gpu->m_processing = false;
		if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
			gpu->m_idle.SignalAll();
		}
	}
}

#if defined(ARCHPC_ARCH)
void GuestGpu::NoteBlockedWait(uint64_t address, uint64_t size, uint64_t reference,
                               uint64_t mask, uint32_t function) {
#else
void GuestGpu::NoteBlockedWait(uint64_t address, uint64_t size) {
#endif
	APS5_FT_E(28, (static_cast<uint64_t>(m_current_queue) << 56u) | address);   // [frame-trace] CP bloque sur une etiquette
	auto& range = m_wait_ranges[m_current_queue];
	if (range.begin == range.end) {
		m_waiting_queues++;
	}
	range = {address, address + size};
#if defined(ARCHPC_ARCH)
	RecordBlockedWait(address, reference, mask, function, static_cast<uint32_t>(size));
#endif
}
#if defined(ARCHPC_ARCH)

void GuestGpu::NoteBlockedRewind(uint64_t control) {
	RecordBlockedWait(control, 0, 0, 0, 0);
}

void GuestGpu::RecordBlockedWait(uint64_t address, uint64_t reference, uint64_t mask,
                                 uint32_t function, uint32_t bytes) {
	auto&      slot     = m_blocked_slots[m_current_queue];
	const auto sequence = slot.sequence.load(std::memory_order_relaxed);
	slot.sequence.store(sequence + 1, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_release);
	slot.address.store(address, std::memory_order_relaxed);
	slot.reference.store(reference, std::memory_order_relaxed);
	slot.mask.store(mask, std::memory_order_relaxed);
	slot.shape.store(function | (uint64_t {bytes} << 32u), std::memory_order_relaxed);
	slot.sequence.store(sequence + 2, std::memory_order_release);
}

size_t GuestGpu::BlockedWaits(BlockedWait* waits, size_t capacity) const {
	size_t count = 0;
	for (uint32_t queue = 0; queue < QueueCount && count < capacity; queue++) {
		const auto& slot = m_blocked_slots[queue];
		for (int attempt = 0; attempt < 4; attempt++) {
			const auto before = slot.sequence.load(std::memory_order_acquire);
			if ((before & 1u) != 0) {
				continue;
			}
			BlockedWait wait;
			wait.address     = slot.address.load(std::memory_order_relaxed);
			wait.reference   = slot.reference.load(std::memory_order_relaxed);
			wait.mask        = slot.mask.load(std::memory_order_relaxed);
			const auto shape = slot.shape.load(std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_acquire);
			if (slot.sequence.load(std::memory_order_relaxed) != before) {
				continue;
			}
			if (wait.address != 0) {
				wait.function  = static_cast<uint32_t>(shape);
				wait.bytes     = static_cast<uint32_t>(shape >> 32u);
				wait.queue     = queue;
				waits[count++] = wait;
			}
			break;
		}
	}
	return count;
}

bool GuestGpu::HoldSubmissions(uint32_t timeout_ms) {
	EXIT_IF(IsGpuThread() || g_cp_thread);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	Common::LockGuard lock(m_queue_mutex);
	m_hold.store(true, std::memory_order_release);
	while (m_in_submission) {
		if (std::chrono::steady_clock::now() >= deadline) {
			m_hold.store(false, std::memory_order_release);
			m_work_epoch.fetch_add(1, std::memory_order_release);
			m_work_available.Signal();
			return false;
		}
		m_idle.WaitFor(&m_queue_mutex, 50);
	}
	return true;
}

void GuestGpu::ReleaseSubmissions() {
	Common::LockGuard lock(m_queue_mutex);
	m_hold.store(false, std::memory_order_release);
	m_work_epoch.fetch_add(1, std::memory_order_release);
	m_work_available.Signal();
}
#endif

bool GuestGpu::OtherQueueWaitsOn(uint64_t address, uint64_t size) const {
	if (m_waiting_queues == 0) {
		return false;
	}
	for (uint32_t queue = 0; queue < QueueCount; queue++) {
		const auto& range = m_wait_ranges[queue];
		if (queue != m_current_queue && range.begin < address + size && address < range.end) {
			return true;
		}
	}
	return false;
}

bool GuestGpu::Process(Submission& submission) {
	APS5_FT_SCOPE(1, 2, static_cast<uint64_t>(submission.type));   // [frame-trace] CP
	m_current_queue = submission.queue_id;
#if defined(ARCHPC_ARCH)
	if (m_blocked_slots[m_current_queue].address.load(std::memory_order_relaxed) != 0) {
		RecordBlockedWait(0, 0, 0, 0, 0);
	}
#endif
	if (auto& range = m_wait_ranges[m_current_queue]; range.begin != range.end) {
		range = {};
		m_waiting_queues--;
	}
	submission.yielded = false;
	auto& cp           = GetProcessor(submission.queue_id);
	if (submission.queue_id != 0 && submission.acb_enq_ns != 0 && !submission.acb_started) {   // [acb-eager] latence
		submission.acb_started = true;
		const uint64_t lat     = Aps5AcbNowNs() - submission.acb_enq_ns;
		AcbEager::g_n++;
		AcbEager::g_lat_ns += lat;
		AcbEager::g_lat_max = std::max(AcbEager::g_lat_max, lat);
	}
	if (Aps5AcbEagerMode() != 0) { AcbEager::Rapport(); }

	cp.BufferInit();
	bool complete = true;

	switch (submission.type) {
		case SubmissionType::Commands: {
			if (submission.scout_sequence != 0) submission.execution.SetScoutSequence(submission.scout_sequence);
			const auto result  = cp.Process(submission.execution, submission.commands);
			complete           = result == Pm4ProcessResult::Complete;
			submission.yielded = result == Pm4ProcessResult::Yielded;
			if (submission.execution.MadeProgress() && !submission.yielded) {
				// [perf-lot1] un vkQueueSubmit etait emis a chaque submission PM4 qui avancait
				// (~40 soumissions/image mesurees par fence-wait) : on ne soumet plus qu'une fois
				// par lot pret (BufferFlushIfBatchReady, MinBatchWork travaux dans le meme tick).
				// Les deux autres chemins (attente de fence plus bas, SuspendPoint en fin d'image)
				// restent des flush inconditionnels : l'ordre copies/draws ne change pas.
				cp.BufferFlushIfBatchReady();
			}
			if (Aps5AcbEagerMode() == 1 && submission.queue_id != 0 && complete && submission.execution.MadeProgress()) {
				cp.BufferFlush();   // [acb-eager] le calcul async part tout de suite vers la carte
				AcbEager::g_flush++;
			}
#if defined(ARCHPC_ARCH)
			if (submission.execution.MadeProgress()) {
				submission.wait_flushed = 0;
			} else if (!complete && !submission.yielded) {
				const auto& range = m_wait_ranges[m_current_queue];
				if (range.begin != range.end) {
					const auto newest = m_renderer.GetCommandScheduler().NewestPendingGuestOperation(
					    range.begin, range.end - range.begin, submission.wait_flushed);
					if (newest != 0) {
						cp.BufferFlush();
						submission.wait_flushed = newest;
					}
				}
			}
#endif
			break;
		}
		case SubmissionType::FlipPreparation:
			cp.PrepareCpuFlip(submission.flip_request_id);
			break;
		case SubmissionType::SuspendPoint:
			cp.RunGarbageCollector();
			cp.EmitHostCommand([this, ready = m_suspend_point_ready] {
				m_renderer.GetCommandScheduler().DeferHostOperation([ready] { ready->release(); },
				                                                    true);
			});
#if defined(ARCHPC_ARCH)
			if (submission.frame_end) {
				cp.EmitHostCommand([this, frame = m_frame_ready] {
					m_renderer.GetCommandScheduler().DeferHostOperation([frame] { frame->release(); },
					                                                    true);
				});
			}
#endif
			cp.BufferFlush();
			cp.Reset();
			break;
	}

	return complete;
}

Pm4ProcessResult CommandProcessor::Process(Pm4Execution&             execution,
                                           std::span<const uint32_t> commands) {
	ARCH_PROFILER_BLOCK("CommandProcessor::Process");
	EXIT_IF(g_current_execution != nullptr);
	EXIT_IF(commands.size() > UINT32_MAX);
	if (execution.m_buffer_stack.empty() && !commands.empty()) {
		execution.m_buffer_stack.push_back({commands});
	}
	execution.m_suspended     = false;
	execution.m_yield         = false;
	execution.m_made_progress = false;

	struct ExecutionScope {
		explicit ExecutionScope(Pm4Execution& execution) { g_current_execution = &execution; }
		~ExecutionScope() { g_current_execution = nullptr; }
	} execution_scope(execution);

	ProcessPm4(execution);
	if (execution.m_buffer_stack.empty()) {
		return Pm4ProcessResult::Complete;
	}
	return execution.m_suspended ? Pm4ProcessResult::Blocked : Pm4ProcessResult::Yielded;
}

void CommandProcessor::ProcessIndirectBuffer(std::span<const uint32_t> commands, bool chain) {
	EXIT_IF(g_current_execution == nullptr);
	EXIT_IF(!g_current_execution->m_next_buffer.empty());
	g_current_execution->m_next_buffer = commands;
	g_current_execution->m_chain       = chain;
}

void CommandProcessor::SyncFetchWithExecution() {
	if (m_pipeline != nullptr) {
		m_fetch_sync_sequence = m_pipeline->NextSequence() - 1;
	}
}

void CommandProcessor::PrepareCommandFetch(std::span<const uint32_t> commands) {
	if (m_fetch_sync_sequence == 0 || m_pipeline == nullptr) {
		return;
	}
	{ GProbeScope gs(3); m_pipeline->WaitForExecution(std::exchange(m_fetch_sync_sequence, 0)); }
	const auto address = reinterpret_cast<uint64_t>(commands.data());
	const auto size    = commands.size_bytes();
	auto&      buffers = m_renderer.GetBufferCache();
	if (size != 0 && GuestRange {address, size}.Valid() && buffers.MayBeGpuModified(address, size) &&
	    buffers.IsRegionGpuModified(address, size)) {
		Aps5ReadbackCaller(23);
		buffers.ReadMemory(address, size);
		Aps5ReadbackCaller(0);
	}
}

void CommandProcessor::SuspendPm4() {
	EXIT_IF(g_current_execution == nullptr);
	g_current_execution->m_suspended = true;
}

void CommandProcessor::ProcessPm4(Pm4Execution& execution) {
	GProbeScope gs_pm4(2);
	const bool debug_dump = graphics_debug_dump_enabled();
	while (!execution.m_buffer_stack.empty()) {
		if (g_gpu_state != nullptr) {
			g_gpu_state->ProcessCommands();
		}
		auto& cursor = execution.m_buffer_stack.back();
		if (cursor.offset_dw == cursor.commands.size()) {
			execution.m_buffer_stack.pop_back();
			continue;
		}

		const auto* const packet        = cursor.commands.data() + cursor.offset_dw;
		const auto        total_dw      = static_cast<uint32_t>(cursor.commands.size());
		const auto        remaining_dw  = total_dw - cursor.offset_dw;
		const auto        packet_header = packet[0];
		const auto        opcode        = (packet_header >> 8u) & 0xffu;

		if (packet_header == 0x80000000u || Pm4::PacketSizeDw(packet_header) == 1u) {
			cursor.offset_dw++;
			execution.m_made_progress = true;
			continue;
		}

		if (remaining_dw < 2) {
			static std::atomic<uint32_t> tail_log_count {0};
			if (tail_log_count.fetch_add(1, std::memory_order_relaxed) < 16) {
				LOGF("CP: trailing dword 0x%08" PRIx32 " at offset=0x%05" PRIx32 "\n", packet[0],
				     total_dw - remaining_dw);
			}
			cursor.offset_dw++;
			execution.m_made_progress = true;
			continue;
		}

		if (debug_dump) {
			LOGF("CP packet: offset=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " op=0x%02" PRIx32
			     " len=%" PRIu32 "\n",
			     cursor.offset_dw, packet_header, opcode, ARCH_PM4_LEN(packet_header));
		}

		if ((packet_header & 1u) != 0 && ShouldSkipPredicatedPackets()) {
			auto packet_dw = ARCH_PM4_LEN(packet_header);
			EXIT_NOT_IMPLEMENTED(packet_dw > remaining_dw);
			if (m_draw_observer != nullptr) m_draw_observer->ObservePacket(opcode, packet, packet_dw, true);
			cursor.offset_dw += packet_dw;
			execution.m_made_progress = true;
			if (execution.m_scout_sequence != 0 && Scout::IsDraw(opcode)) execution.m_scout_ordinal++;
			continue;
		}

		// [vp-arch] seul l'etat, les draws et les dispatches gardent les protections differees :
		// avant un label, une ecriture memoire, une attente ou autre, ce que le travail GPU lit
		// est protege (PageManager::DeferReadProtection). Inerte a 0.
		if (!KeepsDeferredProtection(opcode)) {
			PageManager::FlushDeferredProtection();
		}
		auto handler = g_cp_op_func[opcode];
		if (m_draw_observer != nullptr) {
			m_draw_observer->ObservePacket(opcode, packet, std::min(ARCH_PM4_LEN(packet_header), remaining_dw), false);
		}

		if (handler == nullptr) {
			const auto offset = cursor.offset_dw;
			LOGF("unknown PM4 packet: data=0x%016" PRIx64 ", num_dw=%" PRIu32
			     ", offset=0x%05" PRIx32 ", current=0x%016" PRIx64 "\n",
			     reinterpret_cast<uint64_t>(packet - offset), total_dw, offset,
			     reinterpret_cast<uint64_t>(packet));
			const auto  dump_begin = (offset > 8 ? offset - 8 : 0);
			const auto  dump_end   = std::min<uint32_t>(total_dw, offset + 16);
			auto* const base       = packet - offset;
			for (uint32_t i = dump_begin; i < dump_end; i++) {
				LOGF("\t%05" PRIx32 "%s %08" PRIx32 "\n", i, (i == offset ? ":" : " "), base[i]);
			}
			EXIT("unknown op\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32 "\n", offset, packet_header);
		}

		const bool scout_draw = execution.m_scout_sequence != 0 && Scout::IsDraw(opcode);
		if (scout_draw) {
			m_scout_packet   = packet;
			m_scout_sequence = execution.m_scout_sequence;
			m_scout_ordinal  = execution.m_scout_ordinal;
			m_scout_skipped  = 0;
		}
		const auto start_packet = TraceIndividualCommands() ? Aps5NowUs() : 0;
		const auto packet_dw =
		    handler(*this, packet_header & ~1u, packet + 1, remaining_dw, total_dw) + 1;
		if (start_packet) NoteFrameStall("packet", opcode, start_packet);
		EXIT_IF(packet_dw > remaining_dw);
		if (scout_draw) {
			m_scout_packet = nullptr;
			if (!execution.m_suspended) execution.m_scout_ordinal += 1 + std::exchange(m_scout_skipped, 0u);
		}
		if (execution.m_suspended) {
			return;
		}
		cursor.offset_dw += packet_dw;
		execution.m_made_progress = true;
		if (!execution.m_next_buffer.empty()) {
			if (execution.m_chain) {
				cursor = {execution.m_next_buffer};
			} else {
				execution.m_buffer_stack.push_back({execution.m_next_buffer});
			}
			execution.m_next_buffer = {};
		}
		if (execution.m_yield) {
			return;
		}
		// [acb-eager] mode 1 : une soumission async vient d'arriver -> la file graphique cede apres ce paquet
		if (Aps5AcbEagerMode() == 1 && !IsAsyncComputeQueue() && g_gpu_state != nullptr &&
		    g_gpu_state->Aps5AcbEagerYield()) {
			execution.m_yield = true;
			return;
		}
	}
}

void CommandProcessor::SetIndexType(uint32_t index_type_and_size) {
	m_index_type_and_size = index_type_and_size & 0x3u;
}

void CommandProcessor::SetIndexBaseAddress(uint64_t index_base_addr) {
	m_index_base_addr = index_base_addr;
}

void CommandProcessor::SetIndexBufferSize(uint32_t index_buffer_size) {
	m_index_buffer_size = index_buffer_size;
}

void CommandProcessor::SetDrawIndirectArgsBaseAddress(uint64_t draw_indirect_args_base_addr) {
	m_draw_indirect_args_base_addr = draw_indirect_args_base_addr;
}

void CommandProcessor::SetDispatchIndirectArgsBaseAddress(
    uint64_t dispatch_indirect_args_base_addr) {
	m_dispatch_indirect_args_base_addr = dispatch_indirect_args_base_addr;
}

void CommandProcessor::SetNumInstances(uint32_t num_instances) {
	if (num_instances == 0) {
		num_instances = 1;
	}

	m_num_instances.value = num_instances;
	m_num_instances.sequence++;
}

uint32_t CommandProcessor::ResolveNumInstances(const GpuOperation& operation) {
	if (m_has_indirect_instances &&
	    m_indirect_instances_sequence == operation.num_instances.sequence) {
		const auto& gpu = m_gpu_indirect_instances;
		if (gpu.address != 0) {
			uint32_t count = gpu.count;
			if (gpu.count_address != 0) {
				const uint32_t written =
				    *reinterpret_cast<const volatile uint32_t*>(gpu.count_address);
				count = std::min(written, count);
			}
			m_indirect_instances =
			    count != 0 ? *reinterpret_cast<const volatile uint32_t*>(
			                     gpu.address + uint64_t {count - 1} * gpu.stride +
			                     offsetof(vk::DrawIndirectCommand, instanceCount))
			               : m_indirect_instances;
			m_gpu_indirect_instances = {};
		}
		return m_indirect_instances;
	}
	return operation.num_instances.value;
}

void CommandProcessor::SetPredication(uint32_t condition, uint32_t op, uint32_t wait_op,
                                      const volatile void* address) {
	uint64_t value = 0;

	switch (op) {
		case 0x00:
			m_predicate_skip = false;
			return;
		case 0x01: {
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			constexpr uint64_t      ready_bit = 1ull << 63u;
			std::array<uint64_t, 32> results {};
			ReadDecisionMemory(address, results.data(), sizeof(results));
			for (uint32_t db = 0; db < 16u; db++) {
				const auto begin = results[db * 2u];
				const auto end   = results[db * 2u + 1u];
				if ((begin & end & ready_bit) == 0) {
					if (wait_op == 0) {
						if (!m_occlusion_wait_requested) {
							m_occlusion_wait_requested = true;
							EmitCallback([this] {
								auto& queries = m_renderer.GetOcclusionQueries();
								if (queries.HasPendingDumps()) {
									GetScheduler().Finish();
									queries.PublishCompleted(true);
								}
							});
						}
						SuspendPm4();
					} else {
						m_predicate_skip = false;
					}
					return;
				}
				value += end - begin;
			}
			m_occlusion_wait_requested = false;
		} break;
		case 0x03:
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			value = ReadDecisionValue<uint64_t>(address);
			break;
		default: EXIT("unknown predication op: 0x%08" PRIx32 "\n", op);
	}
	switch (condition) {
		case 0x00: m_predicate_skip = (value != 0); break;
		case 0x01: m_predicate_skip = (value == 0); break;
		default: EXIT("unknown predication condition: 0x%08" PRIx32 "\n", condition);
	}
}

void CommandProcessor::CountDraw() {
	// Journal de tiling : ordinal de draw, incremente seulement quand APS5_TILE_TRACE est actif.
	if (Aps5TileTraceFlag() != 0) {
		g_aps5_draw_seq.fetch_add(1, std::memory_order_relaxed);
	}
	if (m_flush_draws == 0) {
		return;
	}
	if (const auto tick = GetScheduler().CurrentTick(); tick != m_flush_tick) {
		m_flush_tick = tick;
		m_draws      = 0;
	}
	if (m_draws == m_flush_draws) {
		GetScheduler().Flush();
		m_flush_tick = GetScheduler().CurrentTick();
		m_draws      = 0;
	}
	m_draws++;
}

void CommandProcessor::DrawIndex(DrawIndexArgs args) {
	// [phase-prof] (a) soumission d'un draw cote shim : de l'entree guest au retour.
	APS5_PHASE_SCOPE(kDrawSubmit);
	args.index_type_and_size = m_index_type_and_size;
	auto operation       = MakeOperation(GpuOperationKind::DrawIndex);
	operation.draw_index = args;
	Emit(std::move(operation));
}

static uint64_t VoiesProgramme(const GpuOperation& operation, bool pixel) {   // [voies]
	if (operation.state.shaders == nullptr) return 0;
	return pixel ? operation.state.shaders->GetPs().ps_regs.data_addr : operation.state.shaders->GetVs().es_regs.data_addr;
}

void CommandProcessor::ExecuteDrawIndex(const GpuOperation& operation, DrawIndexArgs args) {
	NoteRecordedWork();
	if (args.instance_count == 0) {
		args.instance_count = ResolveNumInstances(operation);
	}
	auto& executor = m_renderer.GetRenderExecutor();
	if (Passes::ASauter(operation, m_renderer.FrameNumber())) return;   // [prepasse]
	const Voies::Dessin voie(VoiesProgramme(operation, false), VoiesProgramme(operation, true));   // [voies]
	if (args.indirect.address == 0) {
		if (executor.TableXprTry(CurrentBuffer(), 0, 1, 0, 0, 0, vk::IndexType::eUint16, &args, operation.clean)) {
			Voies::Dessin::Par(Voies::Table);
			return;
		}
		if (!executor.TableStoreRequested() && executor.NativeXprTryDirect(CurrentBuffer(), args)) {
			Voies::Dessin::Par(Voies::Direct);
			return;
		}
	}
	executor.DrawIndex(CurrentBuffer(), args);
	if (args.indirect.address == 0) {
		executor.NativeXprEndDraw();
	}
}

const void* CommandProcessor::IndexAddress(uint64_t base, uint32_t type_and_size,
                                           uint32_t first_index) {
	uint64_t index_size = 0;
	switch (type_and_size) {
		case 0: index_size = 2; break;
		case 1: index_size = 4; break;
		case 2: index_size = 1; break;
		default: EXIT("unknown index_type_and_size: %u\n", type_and_size);
	}
	return reinterpret_cast<const void*>(base + first_index * index_size);
}

const void* CommandProcessor::IndexAddress(uint32_t first_index) const {
	return IndexAddress(m_index_base_addr, m_index_type_and_size, first_index);
}

void CommandProcessor::DrawIndexOffset(uint32_t index_offset, uint32_t index_count) {
	DrawIndex({.index_count = index_count, .index_addr = IndexAddress(index_offset)});
}

static bool IndirectDrawOffsets(IndirectDrawRegisters registers, ShaderIndirectOffsets& offsets) {
	if (registers.index_offset != Pm4::SH_NOP || registers.draw_index != Pm4::SH_NOP) {
		return false;
	}
	for (const auto [location, slot]: {std::pair {registers.vertex_offset, &offsets.vertex},
	                                   std::pair {registers.instance_offset, &offsets.instance}}) {
		if (location == Pm4::SH_NOP) {
			continue;
		}
		const uint32_t index = location - Pm4::SPI_SHADER_USER_DATA_GS_0;
		if (index >= HW::UserSgprInfo::SGPRS_MAX) {
			return false;
		}
		*slot = static_cast<uint8_t>(index);
	}
	return true;
}

void CommandProcessor::DrawIndirectMulti(uint32_t data_offset, uint32_t max_count_or_count,
                                         const volatile uint32_t* count_addr,
                                         uint32_t stride_in_bytes, IndirectDrawRegisters registers,
                                         uint32_t draw_initiator, bool indexed, const uint32_t* run_offsets) {
	EXIT_NOT_IMPLEMENTED((draw_initiator & ~0x20u) != (indexed ? 0u : 2u));
	EXIT_NOT_IMPLEMENTED(m_draw_indirect_args_base_addr == 0);
	EXIT_NOT_IMPLEMENTED((stride_in_bytes & 3u) != 0 ||
	                     stride_in_bytes < (indexed ? sizeof(vk::DrawIndexedIndirectCommand)
	                                                : sizeof(vk::DrawIndirectCommand)));

	auto operation          = MakeOperation(GpuOperationKind::DrawIndirect);
	operation.draw_indirect = {.args_base         = m_draw_indirect_args_base_addr,
	                           .data_offset       = data_offset,
	                           .max_count         = max_count_or_count,
	                           .count_addr        = count_addr,
	                           .stride            = stride_in_bytes,
	                           .draw_initiator    = draw_initiator,
	                           .index_buffer_size = m_index_buffer_size,
	                           .index_type        = static_cast<uint8_t>(m_index_type_and_size),
	                           .indexed           = indexed,
	                           .multi             = true,
	                           .index_base        = m_index_base_addr,
	                           .registers         = registers,
	                           .run_offsets       = run_offsets};
	Emit(std::move(operation));
}

bool CommandProcessor::TakesDrawRuns() const {
	const auto& executor = m_renderer.GetRenderExecutor();
	return executor.TableDrewDraws() && (executor.TableHint(m_sh_ctx) & 1u) != 0;
}

void CommandProcessor::DrawIndirectRun(const uint32_t* packets, uint32_t count, IndirectDrawRegisters registers,
                                       uint32_t draw_initiator) {
	DrawIndirectMulti(packets[0], count, nullptr, sizeof(vk::DrawIndexedIndirectCommand), registers, draw_initiator,
	                  true, packets);
}

static bool PatchUserSgpr(HW::Shader& shaders, uint32_t location, uint32_t value) {
	const auto in  = [location](uint32_t base) { return location >= base && location < base + 32u; };
	const auto set = [value](const HW::UserSgprInfo& sgprs, uint32_t id, auto&& setter) {
		if (sgprs.value[id] == value) {
			return false;
		}
		setter(id, value);
		return true;
	};
	if (in(Pm4::SPI_SHADER_USER_DATA_GS_0)) {
		return set(shaders.GetVs().gs_user_sgpr, location - Pm4::SPI_SHADER_USER_DATA_GS_0,
		           [&](uint32_t id, uint32_t v) { shaders.SetGsUserSgpr(id, v); });
	}
	if (in(Pm4::SPI_SHADER_USER_DATA_HS_0)) {
		return set(shaders.GetVs().hs_user_sgpr, location - Pm4::SPI_SHADER_USER_DATA_HS_0,
		           [&](uint32_t id, uint32_t v) { shaders.SetHsUserSgpr(id, v); });
	}
	if (in(Pm4::SPI_SHADER_USER_DATA_PS_0)) {
		return set(shaders.GetPs().ps_user_sgpr, location - Pm4::SPI_SHADER_USER_DATA_PS_0,
		           [&](uint32_t id, uint32_t v) { shaders.SetPsUserSgpr(id, v); });
	}
	EXIT("unsupported indirect draw offset register 0x%" PRIx32 "\n", location);
	return false;
}

bool CommandProcessor::PatchIndirectDrawOffsets(const GpuOperation& operation,
                                                uint32_t vertex_offset, uint32_t instance_offset,
                                                uint32_t first_index, uint32_t draw_index) {
	const auto& registers = operation.draw_indirect.registers;
	if (registers.vertex_offset == Pm4::SH_NOP && registers.instance_offset == Pm4::SH_NOP &&
	    registers.index_offset == Pm4::SH_NOP && registers.draw_index == Pm4::SH_NOP) {
		return false;
	}
	const std::pair<uint32_t, uint32_t> writes[] = {{registers.vertex_offset, vertex_offset},
	                                                {registers.instance_offset, instance_offset},
	                                                {registers.index_offset, first_index},
	                                                {registers.draw_index, draw_index}};
	if (m_pipeline == nullptr) {
		for (const auto& [location, value]: writes) {
			if (location == Pm4::SH_NOP) {
				continue;
			}
			EXIT_NOT_IMPLEMENTED(location >= Pm4::SH_NUM ||
			                     g_hw_sh_indirect_func[location] == nullptr);
			g_hw_sh_indirect_func[location](*this, location, value);
		}
		return true;
	}
	if (m_indirect_shaders == nullptr) {
		m_indirect_shaders = std::make_unique<HW::Shader>();
	}
	*m_indirect_shaders = *operation.state.shaders;
	bool changed        = false;
	for (const auto& [location, value]: writes) {
		if (location != Pm4::SH_NOP) {
			changed |= PatchUserSgpr(*m_indirect_shaders, location, value);
		}
	}
	if (changed) {
		m_renderer.GetRenderExecutor().UseResolvedDraw(nullptr);
	}
	GetScheduler().Begin(*operation.state.context, *operation.state.user_config,
	                     *m_indirect_shaders);
	return true;
}

void CommandProcessor::ExecuteDrawIndirect(const GpuOperation& operation) {
	const auto& indirect = operation.draw_indirect;
	if (indirect.max_count == 0) {
		return;
	}
	const Voies::Dessin voie(VoiesProgramme(operation, false), VoiesProgramme(operation, true));   // [voies]
	const auto  args_addr = indirect.args_base + indirect.data_offset;
	const auto& registers = indirect.registers;
	const auto record_address = [&](uint32_t i) {
		return indirect.run_offsets != nullptr ? indirect.args_base + indirect.run_offsets[5 * i]
		                                       : args_addr + uint64_t {i} * indirect.stride;
	};
	const auto count_address = reinterpret_cast<uint64_t>(indirect.count_addr);
	uint32_t   first_cpu_draw = 0;
	DrawIndirectArgs records {args_addr, indirect.max_count, indirect.stride};
	records.count_address = count_address;
	if ((count_address == 0 || (m_renderer.GetGraphics().indirect_draws_enabled &&
	                            (count_address & 3u) == 0)) &&
	    IndirectDrawOffsets(registers, records.offsets) &&
	    (!indirect.indexed || indirect.index_buffer_size != 0)) {
		m_gpu_indirect_instances = records;
		if (indirect.run_offsets != nullptr) {
			m_gpu_indirect_instances.address = record_address(indirect.max_count - 1);
			m_gpu_indirect_instances.count   = 1;
		}
		m_indirect_instances_sequence = operation.num_instances.sequence;
		m_has_indirect_instances      = true;
		NoteRecordedWork();
		if (Passes::ASauter(operation, m_renderer.FrameNumber())) return;   // [prepasse]
		auto& executor = m_renderer.GetRenderExecutor();
		if (indirect.indexed && count_address == 0 && indirect.max_count <= 64 &&
		    indirect.stride >= sizeof(vk::DrawIndexedIndirectCommand) && (indirect.stride & 3u) == 0 &&
		    (indirect.index_type == 0 || indirect.index_type == 1) &&
		    (executor.TableXprTry(CurrentBuffer(), args_addr, indirect.max_count, indirect.stride,
		                          indirect.index_base,
		                          uint64_t {indirect.index_buffer_size} * (indirect.index_type == 0 ? 2u : 4u),
		                          indirect.index_type == 0 ? vk::IndexType::eUint16 : vk::IndexType::eUint32,
		                          nullptr, operation.clean, records.offsets, indirect.run_offsets) ||
		     (indirect.max_count == 1 && !executor.TableStoreRequested() &&
		      executor.NativeXprTry(CurrentBuffer(), args_addr, indirect.index_base,
		                            uint64_t {indirect.index_buffer_size} *
		                                (indirect.index_type == 0 ? 2u : 4u),
		                            indirect.index_type == 0 ? vk::IndexType::eUint16
		                                                     : vk::IndexType::eUint32)))) {
			Voies::Dessin::SiComplet(Voies::Direct);
			Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, indirect.max_count);
			return;
		}
		while (indirect.run_offsets != nullptr && first_cpu_draw < indirect.max_count) {
			DrawIndirectArgs record = records;
			record.address          = record_address(first_cpu_draw);
			record.count            = 1;
			const bool drawn_one =
			    executor.DrawIndex(CurrentBuffer(), {.index_count         = indirect.index_buffer_size,
			                                         .index_addr          = IndexAddress(indirect.index_base,
			                                                                             indirect.index_type, 0),
			                                         .index_type_and_size = indirect.index_type,
			                                         .indirect            = record});
			executor.NativeXprEndDraw();
			if (!drawn_one) break;
			Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, 1);
			if (++first_cpu_draw == indirect.max_count) return;
		}
		if (indirect.run_offsets == nullptr) {
			const bool drawn =
			    indirect.indexed
			        ? executor.DrawIndex(CurrentBuffer(),
			                             {.index_count         = indirect.index_buffer_size,
			                              .index_addr          = IndexAddress(indirect.index_base,
			                                                                  indirect.index_type, 0),
			                              .index_type_and_size = indirect.index_type,
			                              .indirect            = records})
			        : executor.DrawAuto(CurrentBuffer(), {.indirect = records});
			executor.NativeXprEndDraw();
			if (drawn) {
				Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws,
				                           indirect.max_count);
				return;
			}
		}
	}

	Voies::Dessin::Par(Voies::Processeur);
	uint32_t draw_count = indirect.max_count;
	if (indirect.count_addr != nullptr) {
		draw_count = *indirect.count_addr;
		if (draw_count > indirect.max_count) {
			draw_count = indirect.max_count;
		}
	}
	m_gpu_indirect_instances = {};
	if (draw_count <= first_cpu_draw) {
		return;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, draw_count - first_cpu_draw);

	const uint32_t max_indices = indirect.index_buffer_size != 0 ? indirect.index_buffer_size : UINT32_MAX;
	for (uint32_t i = first_cpu_draw; i < draw_count; i++) {
		const auto* record_addr = reinterpret_cast<const void*>(record_address(i));

		if (!indirect.indexed) {
			vk::DrawIndirectCommand args {};
			std::memcpy(&args, record_addr, sizeof(args));
			m_indirect_instances          = args.instanceCount;
			m_indirect_instances_sequence = operation.num_instances.sequence;
			m_has_indirect_instances      = true;
			PatchIndirectDrawOffsets(operation, args.firstVertex, args.firstInstance, 0, i);
			ExecuteDrawAuto(operation, {.vertex_count   = args.vertexCount,
			                            .instance_count = args.instanceCount,
			                            .first_vertex   = args.firstVertex,
			                            .first_instance = args.firstInstance,
			                            .offset_source  = DrawOffsetSource::IndirectArgs});
			continue;
		}

		vk::DrawIndexedIndirectCommand args {};
		std::memcpy(&args, record_addr, sizeof(args));
		PatchIndirectDrawOffsets(operation, static_cast<uint32_t>(args.vertexOffset),
		                         args.firstInstance, args.firstIndex, i);

		const auto*    index_addr = IndexAddress(indirect.index_base, indirect.index_type, args.firstIndex);
		const uint32_t index_count = std::min(args.indexCount, max_indices);
		m_indirect_instances          = args.instanceCount;
		m_indirect_instances_sequence = operation.num_instances.sequence;
		m_has_indirect_instances      = true;
		ExecuteDrawIndex(operation, {.index_count         = index_count,
		                             .index_addr          = index_addr,
		                             .instance_count      = args.instanceCount,
		                             .index_type_and_size = indirect.index_type,
		                             .base_vertex    = args.vertexOffset,
		                             .first_instance = args.firstInstance,
		                             .offset_source  = DrawOffsetSource::IndirectArgs});
	}
}

Psr::Shader CommandProcessor::ComputePsrShader(uint64_t data_addr) {
	auto [it, inserted] = m_cs_psr_shaders.try_emplace(data_addr, Psr::Shader::None);
	if (inserted) {
		it->second = Psr::IdentifyShader(data_addr);
	}
	return it->second;
}

static void ReadGuestAroundGpuWrites(uint64_t vaddr, void* data, uint64_t size) {
	if (!Libs::LibKernel::Memory::TryReadAroundGpuWrites(vaddr, data, size)) {
		std::memcpy(data, reinterpret_cast<const void*>(vaddr), size);
	}
}

bool CommandProcessor::HleBlasDispatch(uint64_t data_addr) {
	if (data_addr == 0 || !m_renderer.GetRayTracing()->Enabled()) {
		return false;
	}
	using Psr::Shader;
	const auto shader       = ComputePsrShader(data_addr);
	const bool base515      = Psr::LibraryGeneration() == Psr::Generation::Base515;
	const bool refit_shader = shader == Shader::QbvhFanRefitCopyDispatchArgs ||
	                          shader == Shader::QbvhFanRefitAsync ||
	                          shader == Shader::QbvhFanRefitRecoverAabbs ||
	                          shader == Shader::QbvhRefitBottomLevel ||
	                          (base515 && shader == Shader::QbvhFanRefitAsyncShaderMesh);
	if (base515 && m_hle_refit_window && shader != Shader::QbvhFanRefitCopyDispatchArgs) {
		EmitHleRefitArgs();
	}
	if (!refit_shader) {
		if (m_hle_refit_window && shader != Shader::None) {
			Psr::StopReplacement("a BLAS refit runs a pass the native refit does not replace",
			                     ShaderRegisteredName(data_addr));
			if (shader == Shader::MortonCaptureMemory) {
				m_hle_refit_window = false;
				EmitHleRefit();
			}
		}
		return false;
	}
	if (!m_hle_refit_window) {
		if (shader != Shader::QbvhFanRefitCopyDispatchArgs || !Psr::ReplacementEnabled()) {
			return false;
		}
		m_hle_refit_window = true;
		m_hle_refit_blases.clear();
		m_hle_refit_geometries.clear();
		m_hle_refit_finished = 0;
		m_hle_refit_args     = 0;
	}
	const auto& user = m_sh_ctx.GetCs().cs_user_sgpr.value;
	if (shader == Shader::QbvhFanRefitCopyDispatchArgs) {
		m_hle_refit_blases.push_back((uint64_t {user[0]} | (uint64_t {user[1]} << 32u)) &
		                             0xffffffffffffull);
	} else if (shader == Shader::QbvhFanRefitAsyncShaderMesh) {
		return false;
	} else if (shader == Shader::QbvhFanRefitAsync) {
		m_hle_refit_geometries.push_back(
		    {.blas     = uint64_t {user[4]} | (uint64_t {user[5] & 0xffffu} << 32u),
		     .table    = uint64_t {user[0]} | (uint64_t {user[1] & 0xffffu} << 32u),
		     .geometry = Psr::LibraryGeneration() == Psr::Generation::Base252 ? user[6] : user[8]});
	} else if (shader == Shader::QbvhRefitBottomLevel &&
	           ++m_hle_refit_finished == m_hle_refit_blases.size()) {
		m_hle_refit_window = false;
		EmitHleRefit();
	}
	return true;
}

void CommandProcessor::EmitHleRefitArgs() {
	if (m_hle_refit_args >= m_hle_refit_blases.size()) {
		return;
	}
	std::vector<uint64_t> blases(m_hle_refit_blases.begin() + static_cast<ptrdiff_t>(m_hle_refit_args),
	                             m_hle_refit_blases.end());
	m_hle_refit_args = m_hle_refit_blases.size();
	EmitHostCommand([this, blases = std::move(blases)] {
		auto& context = m_renderer;
		auto& cache   = context.GetBufferCache();
		for (const auto blas: blases) {
			uint32_t size = 0;
			ReadGuestAroundGpuWrites(blas + 16, &size, sizeof(size));
			if (blas != 0 && size > 256u) {
				(void)cache.ObtainBuffer(blas, size, true);
			}
		}
		context.PrepareBda(true, false);
		auto& command = context.GetCommandScheduler().Current();
		command.EndRendering();
		context.GetRayTracing()->RecordHleRefit(command.Handle(), blases, {}, 2, true);
	});
}

void CommandProcessor::EmitHleRefit() {
	const auto     generation    = Psr::LibraryGeneration();
	const uint32_t header_layout = generation == Psr::Generation::Base252   ? 1u
	                               : generation == Psr::Generation::Base515 ? 2u
	                                                                        : 0u;
	if (header_layout == 2) {
		EmitHleRefitArgs();
	}
	EmitHostCommand([this, blases = m_hle_refit_blases, refs = m_hle_refit_geometries, header_layout] {
		auto&                                          context = m_renderer;
		auto&                                          cache   = context.GetBufferCache();
		std::vector<RayTracing::HleRefitGeometry> geometries;
		geometries.reserve(refs.size());
		uint64_t last_vertices = 0;
		for (const auto& ref: refs) {
			if (ref.blas == 0 || ref.table == 0) {
				continue;
			}
			std::array<uint32_t, 30> entry {};
			ReadGuestAroundGpuWrites(ref.table + uint64_t {ref.geometry} * 120u, entry.data(),
			                         sizeof(entry));
			RayTracing::HleRefitGeometry geometry {.blas = ref.blas, .geometry = ref.geometry};
			std::memcpy(geometry.vsharp.data(), &entry[2], sizeof(geometry.vsharp));
			std::memcpy(geometry.matrix.data(), &entry[14], sizeof(geometry.matrix));
			ShaderBufferResource vsharp;
			std::memcpy(vsharp.fields, geometry.vsharp.data(), sizeof(vsharp.fields));
			if (vsharp.Base48() != 0 && vsharp.Base48() != last_vertices && vsharp.GetSize() != 0) {
				last_vertices = vsharp.Base48();
				cache.PrepareDeviceAddressRead(vsharp.Base48(), vsharp.GetSize());
			}
			geometries.push_back(geometry);
		}
		for (const auto blas: blases) {
			uint32_t size = 0;
			ReadGuestAroundGpuWrites(blas + 16, &size, sizeof(size));
			if (blas != 0 && size > 256u && header_layout == 2) {
				(void)cache.ObtainBuffer(blas, size, true);
			} else if (blas != 0 && size > 256u) {
				cache.PrepareDeviceAddressRead(blas, 256u);
				(void)cache.ObtainBuffer(blas + 256u, size - 256u, true);
			}
		}
		context.PrepareBda(true, false);
		auto& command = context.GetCommandScheduler().Current();
		command.EndRendering();
		context.GetRayTracing()->RecordHleRefit(command.Handle(), blases, geometries, header_layout);
	});
}

bool CommandProcessor::HleTlasBuild::Native() const {
	return count == 0 || (input != 0 && stride >= 96 && stride % 16 == 0 &&
	                      count <= RayTracing::HleTlasMaxInstances);
}

bool CommandProcessor::HleTlasDispatch(uint64_t data_addr) {
	if (data_addr == 0 || !m_renderer.GetRayTracing()->Enabled()) {
		return false;
	}
	using Psr::Shader;
	const auto shader = ComputePsrShader(data_addr);
	if (shader == Shader::None) {
		return false;
	}
	if (!Psr::IsTopLevelBuildShader(shader)) {
		if (m_hle_tlas_window) {
			Psr::StopReplacement("a top level build runs a pass the native build does not replace",
			                     ShaderRegisteredName(data_addr));
			if (shader == Shader::MortonCaptureMemory) {
				m_hle_tlas_window = false;
				if (!m_hle_tlas_observe) {
					m_hle_tlas_builds.resize(m_hle_tlas_finished);
					EmitHleTlas();
				}
			}
		}
		return false;
	}
	const auto& user = m_sh_ctx.GetCs().cs_user_sgpr.value;
	const auto  list = [&] {
		const bool base252 = Psr::LibraryGeneration() == Psr::Generation::Base252;
		const auto v       = base252 ? 4u : 6u;
		return HleTlasBuild {.input  = uint64_t {user[v]} | (uint64_t {user[v + 1] & 0xffffu} << 32u),
		                     .stride = (user[v + 1] >> 16u) & 0x3fffu,
		                     .count  = user[v + 2],
		                     .format = base252 ? RayTracing::HleTlasFormat::Base252
		                                       : RayTracing::HleTlasFormat::Base460};
	};
	if (m_guest_tlas_builds != 0) {
		if (shader == Shader::MortonComputeBoundingBoxForInstances) {
			m_guest_tlas_builds++;
		} else if (shader == Shader::CollapseToQbvhSimpleTop) {
			m_guest_tlas_builds--;
		}
		return false;
	}
	if (!m_hle_tlas_window) {
		if (shader != Shader::MortonComputeBoundingBoxForInstances || !Psr::ReplacementEnabled()) {
			return false;
		}
		if (!list().Native()) {
			m_guest_tlas_builds = 1;
			return false;
		}
		m_hle_tlas_window = true;
		m_hle_tlas_builds.clear();
		m_hle_tlas_finished = 0;
		m_hle_tlas_observe = !m_hle_tlas_known;
	}
	if (m_hle_tlas_observe) {
		if (shader == Shader::MortonComputeBoundingBoxForInstances) {
			m_hle_tlas_builds.emplace_back();
		} else if (shader == Shader::CollapseToQbvhSimpleTop && ++m_hle_tlas_finished >= m_hle_tlas_builds.size()) {
			m_hle_tlas_window = false;
			m_hle_tlas_known  = Psr::ReplacementEnabled();
		}
		return false;
	}
	if (shader == Shader::MortonComputeBoundingBoxForInstances) {
		m_hle_tlas_builds.push_back(list());
	}
	if (shader != Shader::CollapseToQbvhSimpleTop) {
		return true;
	}
	if (m_hle_tlas_finished < m_hle_tlas_builds.size()) {
		m_hle_tlas_builds[m_hle_tlas_finished].header =
		    (uint64_t {user[0]} | (uint64_t {user[1]} << 32u)) & 0xffffffffffffull;
	}
	if (++m_hle_tlas_finished < m_hle_tlas_builds.size()) {
		return true;
	}
	m_hle_tlas_window = false;
	EmitHleTlas();
	return true;
}

void CommandProcessor::EmitHleTlas() {
	EmitHostCommand([this, builds = m_hle_tlas_builds] {
		auto&                 context = m_renderer;
		auto&                 cache   = context.GetBufferCache();
		std::vector<uint8_t>  list;
		std::vector<uint64_t> blases;
		for (const auto& build: builds) {
			if (build.header == 0 || !build.Native()) {
				Common::HackNotice::Report(
				    "native TLAS build skipped for an instance list it cannot read",
				    "CommandProcessor::HleTlasDispatch", 0, build.stride,
				    fmt::format("{} instances of {} bytes at 0x{:x}, TLAS at 0x{:x}", build.count,
				                build.stride, build.input, build.header));
				continue;
			}
			if (build.count != 0) {
				const auto bytes = uint64_t {build.stride} * build.count;
				cache.PrepareDeviceAddressRead(build.input, bytes);
				list.resize(bytes);
				ReadGuestAroundGpuWrites(build.input, list.data(), bytes);
				blases.clear();
				for (uint32_t i = 0; i < build.count; i++) {
					uint64_t blas = 0;
					std::memcpy(&blas, list.data() + uint64_t {i} * build.stride, sizeof(blas));
					if (blas != 0) {
						blases.push_back(blas);
					}
				}
				std::ranges::sort(blases);
				blases.erase(std::unique(blases.begin(), blases.end()), blases.end());
				constexpr uint64_t BlasReadSize = 256 + 64;
				for (const auto blas: blases) {
					if (context.IsMapped(blas, BlasReadSize) && !cache.IsRegionGpuModified(blas, BlasReadSize)) {
						cache.PrepareDeviceAddressRead(blas, BlasReadSize);
					}
				}
			}
			std::array<uint32_t, 32> header {};
			const auto size = RayTracing::HleTlasHeader(build.count, build.format, header);
			Libs::LibKernel::Memory::WriteBacking(build.header, header.data(), sizeof(header));
			(void)cache.ObtainBuffer(build.header + 256u, size - 256u, true);
			context.NoteHleTlas(build.header, size, build.count != 0 ? blases : std::vector<uint64_t> {});
		}
		context.PrepareBda(true, false);
		auto& command = context.GetCommandScheduler().Current();
		command.EndRendering();
		for (const auto& build: builds) {
			if (build.header != 0 && build.Native()) {
				context.GetRayTracing()->RecordHleTlas(command.Handle(), build.input,
				                                            build.count, build.stride,
				                                            build.header, build.format);
			}
		}
	});
}

void CommandProcessor::PsrBlasDispatch(uint64_t data_addr) {
	if (data_addr == 0 || !m_renderer.GetRayTracing()->Enabled()) {
		return;
	}
	using Psr::Shader;
	const auto shader = ComputePsrShader(data_addr);
	if (shader == Shader::Trinity) {
		Psr::StopReplacement("the game builds kTrinity BVHs", ShaderRegisteredName(data_addr));
	}
	const auto generation = Psr::LibraryGeneration();
	if (!Psr::ReplacementEnabled() ||
	    (generation != Psr::Generation::Base460 && generation != Psr::Generation::Base252)) {
		m_psr_blas_builds.clear();
		m_psr_captured.clear();
		return;
	}
	const bool base252 = generation == Psr::Generation::Base252;
	auto       pass    = shader;
	if (base252 && shader == Shader::CollapseToQbvhSimpleTop && !m_hle_tlas_window && m_guest_tlas_builds == 0) {
		pass = Shader::CollapseToQbvhSimpleBottom;
	}
	if (pass != Shader::MortonComputeBoundingBoxForVertices && pass != Shader::MortonComputeCodeForMesh &&
	    pass != Shader::CollapseToQbvhSimpleBottom && pass != Shader::MortonCaptureMemory &&
	    pass != Shader::DecompressHeaderBase && pass != Shader::DecompressComputeFanNode) {
		return;
	}
	const auto& user = m_sh_ctx.GetCs().cs_user_sgpr.value;
	const auto address = [&](uint32_t sgpr) {
		return uint64_t {user[sgpr]} | (uint64_t {user[sgpr + 1] & 0xffffu} << 32u);
	};
	if (shader == Shader::MortonCaptureMemory) {
		if (m_psr_captured.size() >= 4096) {
			m_psr_captured.clear();
		}
		m_psr_captured[address(0)] = user[2];
		EmitHostCommand([this, memory = address(0), size = user[2]] { m_renderer.NoteGuestBvhMemory(memory, size); });
		return;
	}
	if (shader == Shader::DecompressHeaderBase || shader == Shader::DecompressComputeFanNode) {
		const auto blas = uint64_t {user[6]} | (uint64_t {user[1] & 0xffffu} << 32u);
		const auto it   = m_psr_captured.find(blas);
		if (it == m_psr_captured.end()) {
			return;
		}
		if (shader == Shader::DecompressComputeFanNode) {
			m_psr_decompressed      = blas;
			m_psr_decompressed_size = it->second;
		}
		return;
	}
	constexpr uint32_t GeometryStride = 120;
	constexpr uint32_t MaxGeometries  = 1024;
	constexpr size_t MaxBuilds = 4096;
	if (shader == Shader::MortonComputeBoundingBoxForVertices || shader == Shader::MortonComputeCodeForMesh) {
		const auto table = address(0);
		const auto count = user[2];
		const auto geometry = shader == Shader::MortonComputeBoundingBoxForVertices ? user[9]
		                      : base252                                             ? user[6] >> 18u
		                                                                            : user[7];
		if (m_psr_blas_builds.size() >= MaxBuilds) {
			m_psr_blas_builds.clear();
		}
		auto& state = m_psr_blas_builds[address(4)];
		if (table != state.table || count != state.seen.size()) {
			state.table = count != 0 && count <= MaxGeometries ? table : 0;
			state.seen.assign(state.table != 0 ? count : 0, 0);
		}
		if (geometry < state.seen.size()) {
			state.seen[geometry] = 1;
		}
		return;
	}
	const auto blas = address(0);
	const auto primitives = base252 ? user[14] + 1u : user[14];
	const auto it         = m_psr_blas_builds.find(address(2));
	if (it == m_psr_blas_builds.end()) {
		return;
	}
	const auto table = it->second.table;
	const auto seen  = std::move(it->second.seen);
	m_psr_blas_builds.erase(it);
	if (blas == 0 || table == 0 || std::ranges::find(seen, 0) != seen.end()) {
		return;
	}
	RayTracing::GuestBlasBuild build {.blas_va = blas, .header_layout = base252 ? 1u : 0u};
	std::vector<uint32_t>            entries(seen.size() * GeometryStride / 4);
	ReadGuestAroundGpuWrites(table, entries.data(), entries.size() * 4);
	uint64_t triangles = 0;
	for (size_t g = 0; g < seen.size(); g++) {
		const auto* entry = &entries[g * GeometryStride / 4];
		if (entry[0] != 1) {
			return;
		}
		build.geometries.emplace_back(entry[8], (entry[1] & 1u) != 0);
		triangles += entry[8];
	}
	if (triangles == 0 || primitives < triangles) {
		return;
	}
	m_psr_blas_built = std::move(build);
}

void CommandProcessor::GuestTlasDispatch(uint64_t data_addr) {
	if (data_addr == 0 || !m_renderer.GetRayTracing()->Enabled()) {
		return;
	}
	using Psr::Shader;
	const auto shader = ComputePsrShader(data_addr);
	if (shader == Shader::MortonComputeBoundingBoxForInstances) {
		EmitHostCommand([this] { m_renderer.ForgetHleTlas(0); });
	} else if (shader == Shader::CollapseToQbvhSimpleTop) {
		const auto& user = m_sh_ctx.GetCs().cs_user_sgpr.value;
		EmitHostCommand([this, header = (uint64_t {user[0]} | (uint64_t {user[1]} << 32u)) & 0xffffffffffffull] {
			m_renderer.ForgetHleTlas(header);
		});
	}
}

void CommandProcessor::EmitPsrBlasBuilt() {
	if (m_psr_decompressed != 0) {
		EmitHostCommand([this, blas = m_psr_decompressed, size = m_psr_decompressed_size] {
			m_renderer.GetRayTracing()->NoteGuestBlasDecompressed(blas, size);
		});
		m_psr_decompressed = 0;
	}
	if (m_psr_blas_built.blas_va == 0) {
		return;
	}
	EmitHostCommand([this, build = std::move(m_psr_blas_built)] {
		m_renderer.GetRayTracing()->NoteGuestBlasBuilds(std::span(&build, 1));
	});
	m_psr_blas_built = {};
}

void CommandProcessor::DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y,
                                      uint32_t thread_group_z, uint32_t mode) {
	if (!IsAsyncComputeQueue()) {   // [vis-cpu] masques deja calcules par le processeur : la carte n'a rien a refaire
		const auto& cs = m_sh_ctx.GetCs();
		if (auto fait = VisLien::Remplace(cs.cs_regs.data_addr, cs.cs_user_sgpr.value); fait != nullptr) {
			if (!fait->attente_posee.exchange(true)) {
				EmitCallback([fait] { VisLien::Lien::AttendreFin(fait); });
			}
			return;
		}
	}
	PsrBlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr);
	if (HleTlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr) ||
	    HleBlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr)) {
		return;
	}
	GuestTlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr);
	const auto wave_size = Pm4::ComputeWaveSize(mode);
	if (m_sh_ctx.GetCs().cs_regs.wave_size != wave_size) {
		GetShCtx().SetCsWaveSize(wave_size);
	}
	auto operation     = MakeOperation(GpuOperationKind::DispatchDirect);
	operation.dispatch = {.thread_group_x = thread_group_x,
	                      .thread_group_y = thread_group_y,
	                      .thread_group_z = thread_group_z,
	                      .mode           = mode};
	Emit(std::move(operation));
	EmitPsrBlasBuilt();
}

void CommandProcessor::ExecuteDispatchDirect(const GpuOperation& operation, uint32_t thread_group_x,
                                             uint32_t thread_group_y, uint32_t thread_group_z,
                                             uint32_t mode) {
	NoteRecordedWork();

	m_renderer.GetRenderExecutor().DispatchDirect(CurrentBuffer(), thread_group_x,
	                                              thread_group_y, thread_group_z, mode,
	                                              IsAsyncComputeQueue());
}

void CommandProcessor::ProcessPssr(const Pssr::Request& request) {
	EXIT_NOT_IMPLEMENTED(IsAsyncComputeQueue());
	EmitHostCommand([this, request] {
		m_renderer.GetRenderExecutor().ProcessPssr(CurrentBuffer(), request);
	});
}

void CommandProcessor::DispatchIndirect(uint64_t args_addr, uint32_t mode) {
	PsrBlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr);
	if (HleTlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr) ||
	    HleBlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr)) {
		return;
	}
	GuestTlasDispatch(m_sh_ctx.GetCs().cs_regs.data_addr);
	EXIT_NOT_IMPLEMENTED(args_addr == 0 || (args_addr & 3u) != 0);
	const auto wave_size = Pm4::ComputeWaveSize(mode);
	if (m_sh_ctx.GetCs().cs_regs.wave_size != wave_size) {
		GetShCtx().SetCsWaveSize(wave_size);
	}
	auto operation     = MakeOperation(GpuOperationKind::DispatchIndirect);
	operation.dispatch = {.mode = mode, .args_addr = args_addr};
	Emit(std::move(operation));
	EmitPsrBlasBuilt();
}

void CommandProcessor::ExecuteDispatchIndirect(const GpuOperation& operation) {
	const auto& dispatch = operation.dispatch;
	NoteRecordedWork();
	if ((dispatch.mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0) {
		m_renderer.GetRenderExecutor().DispatchIndirectThreads(CurrentBuffer(), dispatch.args_addr,
		                                                       dispatch.mode,
		                                                       IsAsyncComputeQueue());
		return;
	}
	m_renderer.GetRenderExecutor().DispatchIndirect(CurrentBuffer(),
	                                                dispatch.args_addr, dispatch.mode,
	                                                IsAsyncComputeQueue());
}

void CommandProcessor::DrawIndexAuto(DrawAutoArgs args) {
	auto operation      = MakeOperation(GpuOperationKind::DrawAuto);
	operation.draw_auto = args;
	Emit(std::move(operation));
}

void CommandProcessor::ExecuteDrawAuto(const GpuOperation& operation, DrawAutoArgs args) {
	NoteRecordedWork();
	if (args.instance_count == 0) {
		args.instance_count = ResolveNumInstances(operation);
	}
	m_renderer.GetRenderExecutor().DrawAuto(CurrentBuffer(), args);
}

void CommandProcessor::WaitFlipDone(const uint64_t* label) {
	EmitCallback([this, label] {
		GetScheduler().Flush();
		m_renderer.GetVideoOut().WaitFlipDone(label);
	});
}

void CommandProcessor::ReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address,
                                  uint64_t data, uint32_t interrupt_context_id,
                                  bool gl2_writeback) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::ReleaseMem()\n"
		     "\t data_sel           = %" PRIu32 "\n"
		     "\t interrupt_selector = %" PRIu32 "\n"
		     "\t address            = 0x%016" PRIx64 "\n"
		     "\t data               = 0x%016" PRIx64 "\n"
		     "\t interrupt_context  = 0x%08" PRIx32 "\n",
		     data_sel, interrupt_selector, reinterpret_cast<uint64_t>(address), data,
		     interrupt_context_id);
	}

	EXIT_NOT_IMPLEMENTED(interrupt_selector > 4);
	const bool interrupt = (interrupt_selector != 0 && interrupt_selector != 3);
	if (address == nullptr || interrupt_selector == 4 ||
	    (interrupt_selector == 1 && !IsAsyncComputeQueue())) {
		data_sel = 0;
	}
	if (gl2_writeback) {
		WriteBackImages();
	}
	if (data_sel == 0 && !interrupt) {
		return;
	}

	APS5_FT_E(26, reinterpret_cast<uint64_t>(address) | (interrupt ? 1ull << 63u : 0ull));   // [frame-trace] etiquette lue par le CP
	const auto sequence = EmitCallback([=, this] {
		ExecuteReleaseMem(data_sel, interrupt, address, data, interrupt_context_id);
	}, {}, Aps5GpuOpProfOn() != 0 ? static_cast<uint8_t>(kAps5GpuOpSync) : 0u);
	const auto destination = reinterpret_cast<uint64_t>(address);
	switch (data_sel) {
		case 1: {
			const auto value = static_cast<uint32_t>(data);
			NoteGuestWrite(sequence, destination, sizeof(value), &value);
			break;
		}
		case 2: NoteGuestWrite(sequence, destination, sizeof(data), &data); break;
		case 3: NoteGuestWrite(sequence, destination, sizeof(data)); break;
		case 5:
			NoteGuestWrite(sequence, destination,
			               uint64_t {static_cast<uint32_t>(data) >> 16u} * sizeof(uint32_t));
			break;
		default: break;
	}
}

#if defined(ARCHPC_ARCH)
bool CommandProcessor::LabelsAfterDumps() {
	static const bool enabled = [] {
		const char*            value = std::getenv("ARCH_LABELS_AFTER_DUMPS");
		const std::string_view text {value == nullptr ? "" : value};
		if (!text.empty() && text != "0" && text != "1") {
			EXIT("invalid ARCH_LABELS_AFTER_DUMPS: %s (0 or 1)\n", value);
		}
		return text != "0";
	}();
	return enabled;
}

#endif
void CommandProcessor::ExecuteReleaseMem(uint32_t data_sel, bool interrupt, void* address,
                                         uint64_t data, uint32_t interrupt_context_id) {
	(void)CurrentBuffer().Handle();
	// [cp-labels] (APS5_CP_LABELS, 0 defaut) : ce mot est une etiquette ecrite par le processeur de commandes.
	if (address != nullptr && data_sel >= 1 && data_sel <= 3) {
		m_renderer.GetBufferCache().NoteCpLabel(reinterpret_cast<uint64_t>(address),
		                                        data_sel == 1 ? sizeof(uint32_t) : sizeof(uint64_t));
	}

	const auto write_label = [this, address](const void* value, uint64_t size) {
		APS5_FT_E(20, reinterpret_cast<uint64_t>(address));   // [frame-trace] etiquette ecrite par le CP
		VisLien::EtiquetteEcrite(reinterpret_cast<uint64_t>(address));   // [vis-cpu]
		const auto vaddr   = reinterpret_cast<uint64_t>(address);
		auto&      buffers = m_renderer.GetBufferCache();
		if (!GuestRange {vaddr, size}.Valid() || !buffers.IsRegionGpuModified(vaddr, size) ||
		    buffers.HasGpuDirtyBytes(vaddr, size) ||
		    !LibKernel::Memory::TryWriteBacking(vaddr, value, size)) {
			m_renderer.PrepareGpuWrite(address, size);
			std::memcpy(address, value, size);
			LibKernel::Memory::NoteEmulatorWrite(vaddr, size);
		}
	};
#if defined(ARCHPC_ARCH)
	const auto labels_pending = [this] {
		return (m_labels_after_dumps ? s_deferred_labels : m_deferred_labels)
		    .load(std::memory_order_acquire);
	};
#else
	const auto labels_pending = [this] { return m_deferred_labels.load(std::memory_order_acquire); };
#endif
	// [gpu-pace] a 1 : l'etiquette n'est jamais ecrite au moment ou le CP lit le paquet (bien avant la carte) ;
	// elle passe par une operation prioritaire du tick courant, donc visible quand la carte a fini ce tick et
	// APRES publication des copies servies sans attente <= ce tick (CommandScheduler::PaceBefore).
	if (data_sel != 0 &&
	    (m_renderer.GetOcclusionQueries().HasPendingDumps() || labels_pending() != 0 || Aps5GpuPaceOn())) {
		const auto     vaddr = reinterpret_cast<uint64_t>(address);
		const uint64_t size  = data_sel == 1 ? sizeof(uint32_t) : sizeof(uint64_t);
		if (data_sel <= 3 && GuestRange {vaddr, size}.Valid() &&
		    !m_renderer.GetBufferCache().IsRegionGpuModified(vaddr, size)) {
			m_renderer.PrepareGpuWrite(address, size);
			m_deferred_labels.fetch_add(1, std::memory_order_relaxed);
#if defined(ARCHPC_ARCH)
			s_deferred_labels.fetch_add(1, std::memory_order_relaxed);
#endif
			auto write_deferred = [this, address, data, data_sel] {
				if (data_sel == 1) {
					const auto value = static_cast<uint32_t>(data);
					m_renderer.WriteFromCompletion(address, &value, sizeof(value));
				} else {
					const uint64_t value = data_sel == 3 ? Sync::ReadReferenceClock() : data;
					m_renderer.WriteFromCompletion(address, &value, sizeof(value));
				}
				m_deferred_labels.fetch_sub(1, std::memory_order_release);
#if defined(ARCHPC_ARCH)
				s_deferred_labels.fetch_sub(1, std::memory_order_release);
#endif
			};
#if defined(ARCHPC_ARCH)
			if (Aps5GpuPaceOn()) {   // [gpu-pace] jamais avant la fin du tick courant sur la carte
				GetScheduler().DeferPriorityOperationAfter(
				    std::max<uint64_t>({m_renderer.GetOcclusionQueries().LastPendingDumpTick(),
				                        GetScheduler().CurrentTick(), 1}),
				    std::move(write_deferred), vaddr, size);
			} else if (m_labels_after_dumps) {
				GetScheduler().DeferPriorityOperationAfter(
				    std::max<uint64_t>(m_renderer.GetOcclusionQueries().LastPendingDumpTick(), 1),
				    std::move(write_deferred), vaddr, size);
			} else {
				GetScheduler().DeferPriorityOperation(std::move(write_deferred), vaddr, size);
			}
#else
			GetScheduler().DeferPriorityOperation(std::move(write_deferred), vaddr, size);
#endif
			if (interrupt) {
				DeferEopInterrupt(interrupt_context_id);
			}
			return;
		}
		if (Aps5GpuPaceOn()) {   // [gpu-pace] etiquette dans une zone GPU-modifiee : compteur (chemin d'origine)
			static std::atomic<uint64_t> s_pace_label_gpu {0};
			const auto n = s_pace_label_gpu.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 4 || (n % 1024) == 0) {
				std::fprintf(stderr, "[gpu-pace] etiquette en zone GPU-modifiee (attente d'origine) n=%llu\n",
				             static_cast<unsigned long long>(n));
				std::fflush(stderr);
			}
		}
		if (labels_pending() != 0) {
			auto&      scheduler = GetScheduler();
			const auto tick      = scheduler.CurrentTick();
			{
				Common::WaitSiteScope wait_site(1);   // [wait-site] levier 44
				scheduler.Wait(tick);
				scheduler.WaitPriorityOperations(tick);
			}
		}
	}
	switch (data_sel) {
		case 0: break;
		case 1: {
			const auto value = static_cast<uint32_t>(data);
			write_label(&value, sizeof(value));
			break;
		}
		case 3: data = Sync::ReadReferenceClock(); [[fallthrough]];
		case 2: write_label(&data, sizeof(data)); break;
		case 5: {
			GetScheduler().Finish();
			const auto gds = static_cast<uint32_t>(data);
			Sync::ReadGds(*m_renderer.GetBufferCache().GetGdsBuffer(),
			              static_cast<uint32_t*>(address), gds & 0xffffu, gds >> 16u);
			break;
		}
		default: EXIT("unknown release_mem data selector: %" PRIu32 "\n", data_sel);
	}

	if (interrupt) {
		DeferEopInterrupt(interrupt_context_id);
	}
}

void CommandProcessor::WriteBackImages() {
	if (!m_renderer.GetTextureCache().StorageReadbackEnabled()) {
		return;
	}
	EmitCallback([this] {
		if (m_renderer.GetTextureCache().WriteBackImages()) {
			GetScheduler().Flush();
		}
	});
}

void CommandProcessor::DeferEopInterrupt(uint32_t interrupt_context_id) {
	(void)CurrentBuffer().Handle();
	GetScheduler().DeferHostOperation(
	    [&renderer = m_renderer, event_id = m_interrupt_event_id, interrupt_context_id] {
		    renderer.TriggerInterrupt(event_id, interrupt_context_id);
	    },
	    true);
}

void CommandProcessor::TriggerEvent(uint32_t event_type, uint32_t event_index,
                                    uint64_t event_address) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::TriggerEvent()\n"
		     "\t event_type  = 0x%08" PRIx32 "\n"
		     "\t event_index = 0x%08" PRIx32 "\n"
		     "\t address     = 0x%016" PRIx64 "\n",
		     event_type, event_index, event_address);
	}

	const auto sequence = EmitCallback([this, event_type, event_index, event_address] {
		ExecuteTriggerEvent(event_type, event_index, event_address);
	});
	if (event_type == 0x00000039) {
		NoteGuestWrite(sequence, event_address, 16u * 2u * sizeof(uint64_t));
	}
}

void CommandProcessor::ExecuteTriggerEvent(uint32_t event_type, uint32_t event_index,
                                           uint64_t event_address) {
	const auto valid_cache_event_index = event_index == 0x00000000 || event_index == 0x00000007;
	switch (event_type) {
		case 0x00000007:
		case 0x0000000f:
		case 0x00000010: break;
		case 0x00000016:
		case 0x00000031:
		case 0x0000002a:
		case 0x0000002c:
		case 0x0000002e:
			if (!valid_cache_event_index) {
				EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type,
				     event_index);
			}
			break;
		case 0x0000000d:
		case 0x0000000e:
		case 0x00000012:
		case 0x00000017:
		case 0x00000018:
		case 0x00000019:
		case 0x0000001a:
		case 0x0000001b:
		case 0x00000038:
		case 0x0000003a:
			LOGF("\t temporary: ignoring unsupported event_write type 0x%08" PRIx32
			     ", index 0x%08" PRIx32 "\n",
			     event_type, event_index);
			break;
		case 0x00000039: {
			if (event_index != 0x00000001 || event_address == 0 || (event_address & 0x7u) != 0) {
				EXIT("invalid occlusion-counter dump: index=0x%08" PRIx32 ", address=0x%016" PRIx64
				     "\n",
				     event_index, event_address);
			}
			auto& queries = m_renderer.GetOcclusionQueries();
			if (queries.Enabled()) {
				queries.Dump(GetScheduler(), event_address);
				break;
			}
			static std::once_flag warning_once;
			std::call_once(warning_once, [] {
				std::printf("Warning: game uses occlusion queries, which are treated as always "
				            "visible without --occlusion-queries; GPU usage may be higher and FPS "
				            "may be lower.\n");
			});

			constexpr uint64_t ready_bit    = 1ull << 63u;
			constexpr uint64_t counter_mask = ready_bit - 1u;
			auto*              results      = reinterpret_cast<volatile uint64_t*>(event_address);
			const auto         value        = ready_bit | m_synthetic_occlusion_counter;
			for (uint32_t db = 0; db < 16u; db++) {
				results[db * 2u] = value;
			}
			m_synthetic_occlusion_counter = (m_synthetic_occlusion_counter + 1u) & counter_mask;
			break;
		}
		default:
#if defined(ARCHPC_ARCH)
			if (Common::Fallback::Enabled()) {
				Common::HackNotice::Report("GPU event ignored: Arch does not know the event type",
				                           "ExecuteTriggerEvent", 0, uint64_t {event_index} << 32u | event_type);
				break;
			}
#endif
			EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type, event_index);
	}
}

void CommandProcessor::WriteLodStats(void* dst, uint32_t size, uint32_t control) {
	EmitCallback([this, dst, size, control] {
		m_renderer.GetLodStats().Report(reinterpret_cast<uint64_t>(dst), size, control);
	});
}

void CommandProcessor::Flip(int handle, int index, int flip_mode, int64_t flip_arg) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::Flip()\n");
	}

	EmitCallback([this, handle, index, flip_mode, flip_arg] {
		auto& command = CurrentBuffer();
		m_renderer.GetOcclusionQueries().OnFrame();
		PositionsAvant::ImageSuivante();   // [avant]
		auto  request = Sync::PrepareVideoOutFlip(command, handle, index, flip_mode, flip_arg);
#if defined(ARCHPC_ARCH)
		GetScheduler().DeferFlipCompletion(
		    [&renderer = m_renderer, request] { renderer.GetVideoOut().CompleteFlip(request); });
#else
		GetScheduler().DeferHostOperation(
		    [&renderer = m_renderer, request] { renderer.GetVideoOut().CompleteFlip(request); },
		    true);
#endif
		GetScheduler().Flush();
	});
	const auto rang = g_aps5_flip_rang.fetch_add(1) + 1;   // [flip-tot]
	if (const int mode = g_aps5_flip_tot.load(std::memory_order_relaxed); mode != 0 && m_pipeline != nullptr) {
		GetScheduler().FlipAttendrePrecedent(rang, mode);
		m_renderer.GetVideoOut().FlipAnticipe(handle, index, flip_arg);
		APS5_FT_E(24, rang);   // [frame-trace] flip annonce au jeu
	}
}

void CommandProcessor::PrepareCpuFlip(uint64_t request_id) {
	g_aps5_flip_rang.fetch_add(1);   // [flip-tot]
	if (g_current_processor != nullptr) {
		EXIT("invalid graphics-thread CPU flip preparation\n");
	}
	EmitCallback([this, request_id] {
		struct ProcessorScope {
			explicit ProcessorScope(CommandProcessor& processor) {
				g_current_processor = &processor;
			}
			~ProcessorScope() { g_current_processor = nullptr; }
		};
		ProcessorScope processor_scope(*this);

		PositionsAvant::ImageSuivante();   // [avant]
		m_renderer.GetVideoOut().PrepareFlip(request_id, CurrentBuffer());
#if defined(ARCHPC_ARCH)
		GetScheduler().DeferFlipCompletion(
		    [this, request_id] { m_renderer.GetVideoOut().CompleteFlip(request_id); });
#else
		GetScheduler().DeferHostOperation(
		    [this, request_id] { m_renderer.GetVideoOut().CompleteFlip(request_id); }, true);
#endif
		GetScheduler().Flush();
	});
}

void GuestGpu::RunUrgentCommandsWhileWaiting() {
	if (g_executing_gpu != nullptr) {
		g_executing_gpu->RunUrgentCommands();
	}
}

bool GuestGpu::IsGpuThread() noexcept {
	return g_gpu_thread;
}

bool GuestGpu::IsCommandProcessorThread() noexcept {
	return g_cp_thread;
}

}

// [op-prof] v2 : adresse du shader de calcul -> programme traduit (appele par renderCompute.cpp), inerte a 0
extern "C" void Aps5OpProfNoteHash(uint64_t addr, uint64_t hash, uint32_t threads) {
	if (Libs::Graphics::OpProf::Pas() == 0) return;
	auto& p   = Libs::Graphics::OpProf::g_prog[addr];
	p.hash    = hash;
	p.threads = threads;
}
