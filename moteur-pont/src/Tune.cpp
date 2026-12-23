// [greffe2] nos leviers, sans l'ancien moteur : environnement, sinon valeur d'origine (memes tables que Tune.cpp)
#include <windows.h>
#include <array>
#include <cstdlib>
namespace {
constexpr int kSlots = 46;
const char* const kEnvs[kSlots]  = {"APS5_REARM_BACKOFF", "APS5_SRT_NOEXC", "APS5_AHEAD_SKIP",
                                    "APS5_SUBMIT_WHY", "APS5_REARM_HASH", "APS5_READBACK_TRACE",
                                    "APS5_CEIL_NOREADBACK", "APS5_CEIL_NOREARM", "APS5_RB_FAST", "APS5_FAULT_PROF", "APS5_RB_LAZY", "APS5_RB_LAZY_US", "APS5_VP_MERGE_PROF", "APS5_DIRTY_RING", "APS5_IDLE_BACKOFF", "APS5_VP_ARCH", "APS5_VP_DIAG",
                                    "APS5_RB_FALSE_DEP", "APS5_RR_LOCAL", "APS5_FB_LOCAL", "APS5_RES_PATCH", "APS5_EV_COUNT", "APS5_MTX_WIN", "APS5_MTX_DESTROY",
                                    "APS5_DIRTY_TRACK", "APS5_GPUOP_PROF", "APS5_INV_COALESCE", "APS5_HOT_PAGES", "APS5_ORPHAN_RESTORE", "APS5_PROT_ORIGIN",
                                    "APS5_NO_PROT_CHURN", "APS5_PHASE_PROF",
                                    "APS5_PROT_COALESCE", "APS5_WRITE_MEMO", "APS5_BATCH_DRAW",
                                    "APS5_SERVE_FLIP_WAITS", "APS5_SPIN_BACKOFF", "APS5_PIPE_FAST",
                                    "APS5_RESTORE_UNWATCHED", "APS5_INVALIDATE_WIN16",
                                    "APS5_WAIT_NATIVE", "APS5_SPIN_US", "APS5_LOCK_SRW", "APS5_WAIT_DUMP", "APS5_WAIT_SITE",
                                    "APS5_RB_ATTRIB"};
// 6 et 7 : tests de plafond. 0 = comportement d'origine, strictement inchange.
const int         kDefaults[kSlots] = {
    0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 2000,    //  0 rearm-backoff, 1 srt-noexc, 2 ahead-skip 1, 3 submit-why, 4 rearm-hash,
                                             //  5 readback-trace, 6 ceil-noreadback, 7 ceil-norearm, 8 rb-fast, 9 fault-prof,
                                             // 10 rb-lazy 1, 11 rb-lazy-us 2000
    0, 0, 0, 4, 0, 0, 0, 0, 0, 0,            // 12 vp-merge-prof, 13 dirty-ring, 14 idle-backoff, 15 vp-arch 4, 16 vp-diag,
                                             // 17 rb-false-dep, 18 rr-local, 19 fb-local, 20 res-patch, 21 ev-count
    0, 1, 0, 0, 0, 0, 0, 0,                  // 22 mtx-win, 23 mtx-destroy 1, 24 dirty-track, 25 gpuop-prof, 26 inv-coalesce,
                                             // 27 hot-pages, 28 orphan-restore, 29 prot-origin
    0, 0, 0, 0, 0, 0, 0, 0,                  // 30 no-prot-churn, 31 phase-prof, 32 prot-coalesce, 33 write-memo,
                                             // 34 batch-draw, 35 serve-flip-waits, 36 spin-backoff, 37 pipe-fast
    0, 0,                                    // 38 restore-unwatched, 39 invalide-16k
    1, 50, 0, 1, 0, 0                       // 40 wait-native 1, 41 spin-us 50 (DEFAUT 20/12 23h25, registre : -1,4 coeur, fps egaux ou mieux ; 0/2000 = origine),
                                             // 42 lock-srw 0, 43 wait-dump 1, 44 wait-site 0,
                                             // 45 rb-attrib 0 (inerte, mesure seule)
};   // 40 wait-native 0 / 41 spin-us 2000 (comportement d'origine) / 42 lock-srw 0 / 43 wait-dump 1   // 38/39 = 0 (chemin d'origine, au bit pres)   // 30 = no-prot-churn, 0 = comportement d'origine   // 24 = dirty-track (0 = comportement d'origine)   // RC2 : slot 15 = 4 par defaut (bit 4 seul, bits 1 et 2 a 0)   // slot 10 rb-lazy = 1 par defaut (GO Claude 24-11)   // 8 = rb-fast (refus du flush borne)
}
extern "C" int Aps5TuneGet(int slot) {
	if (slot < 0 || slot >= kSlots) return 0;
	static const auto valeurs = [] {
		std::array<int, kSlots> v {};
		for (int i = 0; i < kSlots; ++i) {
			const char* e = kEnvs[i] != nullptr ? std::getenv(kEnvs[i]) : nullptr;
			v[i] = e != nullptr && *e != 0 ? std::atoi(e) : kDefaults[i];
		}
		return v;
	}();
	return valeurs[slot];
}
#include <cstdint>
#include <cstdio>
#include <atomic>
// mesures de l'ancien moteur, neutres ici
extern "C" std::uint64_t Aps5VpBegin() { return 0; }
extern "C" void          Aps5VpEnd(std::uint64_t, int) {}
extern "C" std::uint64_t Aps5VpFuncBegin() { return 0; }
extern "C" void          Aps5VpFuncEnd(std::uint64_t) {}
extern "C" std::uint64_t Aps5CurrentFrame() { static std::atomic<std::uint64_t> n {0}; return n.load(std::memory_order_relaxed); }
extern "C" void Aps5BeginImageRenewal(std::uint32_t l, std::uint32_t h, bool) { char t[48]; std::snprintf(t, sizeof(t), "%ux%u/created", l, h); SetEnvironmentVariableA("APS5_RENDER_STATUS", t); std::fprintf(stderr, "[greffe2] taille du rendu changee en jeu : %ux%u\n", l, h); }
