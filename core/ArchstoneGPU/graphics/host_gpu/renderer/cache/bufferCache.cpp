#include "graphics/host_gpu/renderer/passesLien.h"   // [passes]
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/renderDiagnostics.h"
#include "common/waitSite.h"   // [wait-site] levier 44

#include "phaseProf.h"   // [phase-prof] levier 35
#include "aps5GpuPace.h"   // [gpu-pace] levier APS5_GPU_PACE
#include <chrono>   // [rb-lazy] attente bornee
#include <algorithm>
#include <map>
#include <tuple>
#include <thread>   // [rb-lazy] petits pas

#include "common/alignment.h"
#ifdef _WIN32
#include <windows.h>
#endif
#include "gpu_tiler_shaders/buffer_scatter_spv.h"
#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/hackNotice.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/spscQueue.h"
#include "graphics/guest_gpu/compteTuiles.h"   // [compte]
#include "aps5FrameTrace.h"   // [relecture] diagnostic
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/scout.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/execHelpers.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/bdaDirtyRegions.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "kernel/memory.h"
#include "loader/demonsSoulsTitle.h"

extern "C" int Aps5TuneGet(int slot);   // Tune.cpp : leviers relus en direct (tune.txt)
extern "C" int Aps5FaultProfOn();              // [fault-prof] sous-etapes du cache

// [rb-lazy] attente de la soumission naturelle au lieu d un Flush au milieu de l image.
std::atomic<uint64_t> g_aps5_lazy_attentes {0};
std::atomic<uint64_t> g_aps5_lazy_secours {0};
std::atomic<uint64_t> g_aps5_lazy_flush_inactif {0};
std::atomic<uint64_t> g_aps5_lazy_flush_vide_evite {0};
std::atomic<uint64_t> g_aps5_lazy_us_sum {0};
std::atomic<uint64_t> g_aps5_lazy_us_max {0};
extern "C" void Aps5LazyNoteFlushVideEvite() {
	g_aps5_lazy_flush_vide_evite.fetch_add(1, std::memory_order_relaxed);
}
// [rb-attrib] levier 45 (APS5_RB_ATTRIB) : a qui appartiennent les attentes s6, et sur quelles pages.
// Inerte a 0 (un test par attente) ; aucun autre chemin touche.
std::atomic<uint64_t> g_aps5_attr_site[32] {};
std::atomic<uint64_t> g_aps5_attr_site_us[32] {};
std::atomic<uint64_t> g_aps5_attr_site_caller[32] {};
std::atomic<uint64_t> g_aps5_attr_total {0};
std::atomic<uint64_t> g_aps5_attr_total_us {0};
// [rb-attrib v2] une page = 4 Kio ; on garde n, us cumules et l appelant du 1er evenement.
struct AttrPageBucket {
	std::atomic<uint64_t> page {0};
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> us {0};
	std::atomic<uint64_t> caller {0};
};
AttrPageBucket g_aps5_attr_pages[64] {};
extern "C" void Aps5RbAttribNote(int site, uint64_t page, uint64_t us, uint64_t caller) {
	const int s = site & 31;
	g_aps5_attr_site[s].fetch_add(1, std::memory_order_relaxed);
	g_aps5_attr_site_us[s].fetch_add(us, std::memory_order_relaxed);
	g_aps5_attr_total.fetch_add(1, std::memory_order_relaxed);
	g_aps5_attr_total_us.fetch_add(us, std::memory_order_relaxed);
	if (caller != 0) {
		uint64_t vide = 0;
		(void)g_aps5_attr_site_caller[s].compare_exchange_strong(vide, caller, std::memory_order_relaxed);
	}
	AttrPageBucket* libre  = nullptr;
	AttrPageBucket* froide = nullptr;
	for (auto& slot: g_aps5_attr_pages) {
		const uint64_t p = slot.page.load(std::memory_order_relaxed);
		const uint64_t c = slot.n.load(std::memory_order_relaxed);
		if (p == page && p != 0) {
			slot.n.fetch_add(1, std::memory_order_relaxed);
			slot.us.fetch_add(us, std::memory_order_relaxed);
			if (caller != 0) {
				uint64_t vide = 0;
				(void)slot.caller.compare_exchange_strong(vide, caller, std::memory_order_relaxed);
			}
			return;
		}
		if (c == 0 && libre == nullptr) { libre = &slot; }
		if (froide == nullptr || c < froide->n.load(std::memory_order_relaxed)) { froide = &slot; }
	}
	AttrPageBucket* cible = libre != nullptr ? libre : froide;
	if (cible != nullptr) {
		cible->page.store(page, std::memory_order_relaxed);
		cible->n.store(1, std::memory_order_relaxed);
		cible->us.store(us, std::memory_order_relaxed);
		cible->caller.store(caller, std::memory_order_relaxed);
	}
}
extern "C" void Aps5RbAttribPrint() {
	if (Aps5TuneGet(45) == 0) { return; }
	// module+offset local (le helper A1Trace::ModOffset a liege interne, inutilisable ici)
	auto sym_of = [](const void* a, char* buf, size_t taille) {
#ifdef _WIN32
		HMODULE mod = nullptr;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
		                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                       static_cast<LPCSTR>(a), &mod) != 0 && mod != nullptr) {
			char  chemin[MAX_PATH] {};
			DWORD len  = GetModuleFileNameA(mod, chemin, MAX_PATH);
			const char* nom = chemin;
			for (DWORD i = 0; i < len; i++) {
				if (chemin[i] == '\\' || chemin[i] == '/') { nom = chemin + i + 1; }
			}
			std::snprintf(buf, taille, "%s+0x%llx", nom,
			              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(a) -
			                                              reinterpret_cast<uintptr_t>(mod)));
			return;
		}
#endif
		std::snprintf(buf, taille, "?+0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(a)));
	};
	const uint64_t total    = g_aps5_attr_total.load(std::memory_order_relaxed);
	const uint64_t total_us = g_aps5_attr_total_us.load(std::memory_order_relaxed);
	std::fprintf(stderr, "[rb-attrib] total=%llu us=%llu moyenne=%llu us\n",
	             static_cast<unsigned long long>(total), static_cast<unsigned long long>(total_us),
	             static_cast<unsigned long long>(total != 0 ? total_us / total : 0));
	// top 15 appelants (sites) par temps cumule
	bool     pris[32] = {};
	for (int k = 0; k < 15; k++) {
		int      best  = -1;
		uint64_t bestu = 0;
		for (int s = 0; s < 32; s++) {
			if (pris[s]) { continue; }
			const uint64_t u = g_aps5_attr_site_us[s].load(std::memory_order_relaxed);
			if (u > bestu) { bestu = u; best = s; }
		}
		if (best < 0) { break; }
		pris[best] = true;
		const uint64_t n  = g_aps5_attr_site[best].load(std::memory_order_relaxed);
		const uint64_t u  = g_aps5_attr_site_us[best].load(std::memory_order_relaxed);
		const void*    a  = reinterpret_cast<const void*>(
            static_cast<uintptr_t>(g_aps5_attr_site_caller[best].load(std::memory_order_relaxed)));
		char sym[260] {};
		sym_of(a, sym, sizeof(sym));
		std::fprintf(stderr, "[rb-attrib-site] rang=%d site=s%d appels=%llu us=%llu moy=%llu us appelant=%s\n",
		             k + 1, best, static_cast<unsigned long long>(n),
		             static_cast<unsigned long long>(u),
		             static_cast<unsigned long long>(n != 0 ? u / n : 0), sym);
	}
	// top 15 pages (4 Kio) par temps cumule
	bool pris_page[64] = {};
	for (int k = 0; k < 15; k++) {
		int      best  = -1;
		uint64_t bestu = 0;
		for (int p = 0; p < 64; p++) {
			if (pris_page[p]) { continue; }
			const uint64_t c = g_aps5_attr_pages[p].n.load(std::memory_order_relaxed);
			const uint64_t u = g_aps5_attr_pages[p].us.load(std::memory_order_relaxed);
			if (c == 0) { continue; }
			if (u > bestu) { bestu = u; best = p; }
		}
		if (best < 0) { break; }
		pris_page[best] = true;
		const uint64_t n  = g_aps5_attr_pages[best].n.load(std::memory_order_relaxed);
		const uint64_t u  = g_aps5_attr_pages[best].us.load(std::memory_order_relaxed);
		const uint64_t pg = g_aps5_attr_pages[best].page.load(std::memory_order_relaxed);
		const void*    a  = reinterpret_cast<const void*>(
            static_cast<uintptr_t>(g_aps5_attr_pages[best].caller.load(std::memory_order_relaxed)));
		char sym[260] {};
		sym_of(a, sym, sizeof(sym));
		std::fprintf(stderr, "[rb-attrib-page] rang=%d page=%llx appels=%llu us=%llu moy=%llu us premier=%s\n",
		             k + 1, static_cast<unsigned long long>(pg), static_cast<unsigned long long>(n),
		             static_cast<unsigned long long>(u),
		             static_cast<unsigned long long>(n != 0 ? u / n : 0), sym);
	}
}

// ============================================================================
// [rb-v2] levier APS5_RB_V2 (absent/0 = inerte). Plage 0x2609a0000..0x260ac0000,
// arme a 170 s. Instrumentation seule :
//   (a) tampon proprietaire : creation/agrandissement qui recouvre la plage ;
//   (b) ecrivains GPU : ObtainBuffer(is_written) et NoteGpuWrites, 3 frames, top 10 ;
//   (d) fautes : tick requis vs CurrentTick/SubmittedTick + histogramme de read_size.
// ============================================================================
namespace RbV2 {
constexpr uint64_t Lo = 0x2609a0000ull;
constexpr uint64_t Hi = 0x260ac0000ull;

std::atomic<uint64_t> g_events {0};
std::atomic<uint64_t> g_fautes {0};
std::atomic<uint64_t> g_h4k {0}, g_h8_64k {0}, g_h64k {0};
std::atomic<uint64_t> g_deja_soumis {0}, g_futur {0};
std::atomic<uint64_t> g_delai_sum {0}, g_delai_max {0};
std::atomic<uint64_t> g_prop_events {0};
std::atomic<uint64_t> g_prop_taille_max {0};

struct Entree {
	std::atomic<uint64_t> cle {0};
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> f0 {0};
	std::atomic<uint64_t> f1 {0};
	std::atomic<uint64_t> f2 {0};
};
Entree g_ecrivains[32] {};

std::chrono::steady_clock::time_point g_t0 = std::chrono::steady_clock::now();
double Secs() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
}

void SymMod(uint64_t adresse, char* buf, size_t n) {
#ifdef _WIN32
	HMODULE mod = nullptr;
	if (adresse != 0 &&
	    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       reinterpret_cast<LPCSTR>(static_cast<uintptr_t>(adresse)), &mod) != 0 &&
	    mod != nullptr) {
		char        chemin[MAX_PATH] {};
		const DWORD len = GetModuleFileNameA(mod, chemin, MAX_PATH);
		const char* nom = chemin;
		for (DWORD i = 0; i < len; i++) {
			if (chemin[i] == '\\' || chemin[i] == '/') { nom = chemin + i + 1; }
		}
		std::snprintf(buf, n, "%s+0x%llx", nom,
		              static_cast<unsigned long long>(adresse - reinterpret_cast<uintptr_t>(mod)));
		return;
	}
#endif
	std::snprintf(buf, n, "?+0x%llx", static_cast<unsigned long long>(adresse));
}

inline bool Dedans(uint64_t v, uint64_t t) {
	return t != 0 && v < Hi && Lo < v + t;
}

bool Arme() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_RB_V2");
		if (v == nullptr || v[0] != '1') { return false; }
		std::atexit([] {
			const uint64_t n = g_events.load(std::memory_order_relaxed);
			std::fprintf(stderr,
			             "[rb-v2] ecrivains=%llu fautes=%llu histo[4k=%llu 8-64k=%llu >64k=%llu] "
			             "deja_soumis=%llu futur=%llu delai_moy=%llu us max=%llu us "
			             "proprietaires=%llu taille_max=%llx\n",
			             static_cast<unsigned long long>(n),
			             static_cast<unsigned long long>(g_fautes.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_h4k.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_h8_64k.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_h64k.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_deja_soumis.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_futur.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_delai_sum.load(std::memory_order_relaxed) /
			                                             (g_fautes.load(std::memory_order_relaxed) != 0
			                                                  ? g_fautes.load(std::memory_order_relaxed)
			                                                  : 1)),
			             static_cast<unsigned long long>(g_delai_max.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_prop_events.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(g_prop_taille_max.load(std::memory_order_relaxed)));
			for (int i = 0; i < 32; i++) {
				const uint64_t c = g_ecrivains[i].n.load(std::memory_order_relaxed);
				if (c == 0) { continue; }
				char a[200] {}, b[200] {}, d[200] {};
				SymMod(g_ecrivains[i].f0.load(std::memory_order_relaxed), a, sizeof(a));
				SymMod(g_ecrivains[i].f1.load(std::memory_order_relaxed), b, sizeof(b));
				SymMod(g_ecrivains[i].f2.load(std::memory_order_relaxed), d, sizeof(d));
				std::fprintf(stderr, "[rb-v2-ecrivain] n=%llu %s <- %s <- %s\n",
				             static_cast<unsigned long long>(c), a, b, d);
			}
			std::fflush(stderr);
		});
		return true;
	}();
	return on && Secs() >= 170.0;
}

// [rb-v2 live] (Claude 14/12) la table des ecrivains n'etait imprimee qu'a atexit, jamais atteint
// (runs finis par taskkill) -> « aucun ecrivain » FAUX le 07/12. Impression en direct toutes les 20000.
void DumpEcrivains(uint64_t n) {
	std::fprintf(stderr, "[rb-v2-live] ecrivains=%llu t=%.1f s\n", static_cast<unsigned long long>(n), Secs());
	for (int i = 0; i < 32; i++) {
		const uint64_t c = g_ecrivains[i].n.load(std::memory_order_relaxed);
		if (c == 0) { continue; }
		char a[200] {}, b[200] {}, d[200] {};
		SymMod(g_ecrivains[i].f0.load(std::memory_order_relaxed), a, sizeof(a));
		SymMod(g_ecrivains[i].f1.load(std::memory_order_relaxed), b, sizeof(b));
		SymMod(g_ecrivains[i].f2.load(std::memory_order_relaxed), d, sizeof(d));
		std::fprintf(stderr, "[rb-v2-ecrivain] n=%llu %s <- %s <- %s\n", static_cast<unsigned long long>(c), a, b, d);
	}
	std::fflush(stderr);
}

void Ecrivain(uint64_t vaddr, uint64_t taille, const char* source, void** frames) {
	if (!Arme() || !Dedans(vaddr, taille)) { return; }
	if (const uint64_t ev = g_events.fetch_add(1, std::memory_order_relaxed) + 1; (ev % 20000) == 0) {
		DumpEcrivains(ev);
	}
	const uint64_t f0 = frames != nullptr ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[0])) : 0;
	const uint64_t f1 = frames != nullptr ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[1])) : 0;
	const uint64_t f2 = frames != nullptr ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[2])) : 0;
	// cle = f0 ^ source : on garde 32 seaux, premier arrive garde les frames
	for (auto& e: g_ecrivains) {
		const uint64_t cur = e.cle.load(std::memory_order_relaxed);
		if (cur == f0 && cur != 0) {
			e.n.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (cur == 0) {
			uint64_t vide = 0;
			if (e.cle.compare_exchange_strong(vide, f0 == 0 ? 1 : f0)) {
				e.n.store(1, std::memory_order_relaxed);
				e.f0.store(f0, std::memory_order_relaxed);
				e.f1.store(f1, std::memory_order_relaxed);
				e.f2.store(f2, std::memory_order_relaxed);
				return;
			}
		}
	}
}

void Proprietaire(uint64_t vaddr, uint64_t taille, const char* quoi) {
	if (!Arme() || !Dedans(vaddr, taille)) { return; }
	const uint64_t n = g_prop_events.fetch_add(1, std::memory_order_relaxed) + 1;
	uint64_t ancien = g_prop_taille_max.load(std::memory_order_relaxed);
	while (taille > ancien && !g_prop_taille_max.compare_exchange_weak(ancien, taille)) {}
	if (n <= 40) {
		std::fprintf(stderr, "[rb-v2-proprio] n=%llu %s vaddr=%llx taille=%llx t=%.1f s\n",
		             static_cast<unsigned long long>(n), quoi,
		             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(taille), Secs());
	}
}

struct Appelant {
	std::atomic<uint64_t> cle {0};
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> f1 {0};
	std::atomic<uint64_t> f2 {0};
	std::atomic<uint64_t> taille {0};
};
Appelant g_appelants[24] {};
std::atomic<uint64_t> g_appelants_total {0};

void AppelantNote(uint64_t taille_demandee, uint64_t lu, void** frames) {
	if (!Arme()) { return; }
	const uint64_t f0 = frames != nullptr ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[0])) : 0;
	const uint64_t f1 = frames != nullptr ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[1])) : 0;
	const uint64_t f2 = frames != nullptr ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(frames[2])) : 0;
	const uint64_t n  = g_appelants_total.fetch_add(1, std::memory_order_relaxed) + 1;
	for (auto& e: g_appelants) {
		const uint64_t cur = e.cle.load(std::memory_order_relaxed);
		if (cur == f0 && cur != 0) {
			e.n.fetch_add(1, std::memory_order_relaxed);
			e.taille.fetch_add(taille_demandee, std::memory_order_relaxed);
			return;
		}
		if (cur == 0) {
			uint64_t vide = 0;
			if (e.cle.compare_exchange_strong(vide, f0 == 0 ? 1 : f0)) {
				e.n.store(1, std::memory_order_relaxed);
				e.f1.store(f1, std::memory_order_relaxed);
				e.f2.store(f2, std::memory_order_relaxed);
				e.taille.store(taille_demandee, std::memory_order_relaxed);
				break;
			}
		}
	}
	if ((n % 5000) == 0) {
		char a[200] {}, b[200] {}, c[200] {};
		std::fprintf(stderr, "[rb-v2-appelants] n=%llu (top a cet instant)\n",
		             static_cast<unsigned long long>(n));
		for (int i = 0; i < 24; i++) {
			const uint64_t k = g_appelants[i].n.load(std::memory_order_relaxed);
			if (k == 0) { continue; }
			SymMod(g_appelants[i].f1.load(std::memory_order_relaxed), a, sizeof(a));
			SymMod(g_appelants[i].f2.load(std::memory_order_relaxed), b, sizeof(b));
			std::fprintf(stderr, "[rb-v2-appelant] n=%llu demande_moy=%llu lu=%llu %s <- %s\n",
			             static_cast<unsigned long long>(k),
			             static_cast<unsigned long long>(g_appelants[i].taille.load(std::memory_order_relaxed) / k),
			             static_cast<unsigned long long>(lu), a, b);
		}
		std::fflush(stderr);
	}
}

void Faute(uint64_t vaddr, uint64_t lu, uint64_t tick, uint64_t courant, uint64_t soumis, uint64_t attendu_us) {
	if (!Arme() || !Dedans(vaddr, 1)) { return; }
	g_fautes.fetch_add(1, std::memory_order_relaxed);
	if (lu <= 4096) { g_h4k.fetch_add(1, std::memory_order_relaxed); }
	else if (lu <= 65536) { g_h8_64k.fetch_add(1, std::memory_order_relaxed); }
	else { g_h64k.fetch_add(1, std::memory_order_relaxed); }
	if (tick <= soumis) { g_deja_soumis.fetch_add(1, std::memory_order_relaxed); }
	else { g_futur.fetch_add(1, std::memory_order_relaxed); }
	g_delai_sum.fetch_add(attendu_us, std::memory_order_relaxed);
	uint64_t m = g_delai_max.load(std::memory_order_relaxed);
	while (attendu_us > m && !g_delai_max.compare_exchange_weak(m, attendu_us)) {}
	const uint64_t n = g_fautes.load(std::memory_order_relaxed);
	if (n <= 40 || (n % 20000) == 0) {
		std::fprintf(stderr,
		             "[rb-v2-faute] n=%llu vaddr=%llx lu=%llx tick=%llu courant=%llu soumis=%llu attente=%llu us t=%.1f s\n",
		             static_cast<unsigned long long>(n), static_cast<unsigned long long>(vaddr),
		             static_cast<unsigned long long>(lu), static_cast<unsigned long long>(tick),
		             static_cast<unsigned long long>(courant), static_cast<unsigned long long>(soumis),
		             static_cast<unsigned long long>(attendu_us), Secs());
		std::fflush(stderr);
	}
}
}   // namespace RbV2

extern "C" void Aps5LazyNoteFlushInactif() {
	const auto n = g_aps5_lazy_flush_inactif.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((n % 300) == 1) {
		std::fprintf(stderr, "[rb-lazy] attentes=%llu secours=%llu flush_inactif=%llu vide_evite=%llu attente_moy=%llu us max=%llu us\n",
		             static_cast<unsigned long long>(g_aps5_lazy_attentes.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(g_aps5_lazy_secours.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(n),
		             static_cast<unsigned long long>(g_aps5_lazy_flush_vide_evite.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(g_aps5_lazy_attentes.load(std::memory_order_relaxed) != 0
		                                                 ? g_aps5_lazy_us_sum.load(std::memory_order_relaxed) /
		                                                       g_aps5_lazy_attentes.load(std::memory_order_relaxed)
		                                                 : 0),
		             static_cast<unsigned long long>(g_aps5_lazy_us_max.load(std::memory_order_relaxed)));
		Aps5RbAttribPrint();   // [rb-attrib] meme fenetre que la ligne [rb-lazy]
	}
}
extern "C" uint64_t Aps5FpNow();
extern "C" void Aps5FpTally(int step, uint64_t t0);

#include <algorithm>
#include <array>
#include <bit>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>   // [A3 axe1 / rr-local] std::this_thread::yield (barriere du perdant)
#include <utility>
#include <vector>

extern "C" void Aps5SubmitWhySet(int reason);   // [submit-why] cause du flush (readback CPU)
extern "C" void Aps5ReadbackNote(uint64_t pages_begin, uint64_t pages_end, uint64_t write_tick);
extern "C" int      Aps5RbFdOn();                                                        // [rb-false-dep]
extern "C" uint64_t Aps5RbFdNowUs();
// [rb-t] levier APS5_RB_T=1 (Claude 15/12, piste D2) : decoupe de chaque attente de relecture.
//   aller1      : entree -> fin du 1er aller-retour urgent (montage de la relecture)
//   soumission  : attente que le tick soit soumis (rb-lazy)
//   notif       : vkQueueSubmit -> le fil voit la soumission (seulement quand la soumission a eu lieu pendant l'attente)
//   gpu_brut    : fil voit la soumission -> le fil voit le tick fini (semaphore ou fence de la file de copie)
//     fileGPU   :   partie ou le GPU n'avait pas encore COMMENCE le tick (travail plus ancien devant)
//     execGPU   :   partie ou le GPU executait le tick attendu
//     reveil    :   fin GPU du tick -> le fil repart (copie sur la file de relecture comprise pour chemin=file)
//   prio        : WaitPriorityOperations ; recopie : WriteBacking (chemin file) ; aller2 : 2e aller-retour urgent
// execTick = duree GPU totale du tick attendu ; deja_fini = le GPU avait fini avant l'entree. 0/absent = inerte.
extern "C" bool     Aps5RbTOn();
extern "C" uint64_t Aps5RbTNowNs();
// [rb-t] v2 : composition de chaque tick (dispatchs issus d'une file de calcul asynchrone du jeu / des autres).
namespace RbTCompo {
struct Case {
	std::atomic<uint64_t> tick {0};
	std::atomic<uint32_t> async_n {0};
	std::atomic<uint32_t> sync_n {0};
};
inline Case g_cases[1024];
}
extern "C" void Aps5RbTNoteDispatch(uint64_t tick, int async_compute) {
	if (!Aps5RbTOn()) return;
	auto& c = RbTCompo::g_cases[tick % 1024];
	if (c.tick.load(std::memory_order_relaxed) != tick) {
		c.async_n.store(0, std::memory_order_relaxed);
		c.sync_n.store(0, std::memory_order_relaxed);
		c.tick.store(tick, std::memory_order_release);
	}
	(async_compute != 0 ? c.async_n : c.sync_n).fetch_add(1, std::memory_order_relaxed);
}
static bool Aps5RbTCompo(uint64_t tick, uint32_t* async_n, uint32_t* sync_n) {
	const auto& c = RbTCompo::g_cases[tick % 1024];
	if (c.tick.load(std::memory_order_acquire) != tick) { *async_n = 0; *sync_n = 0; return false; }
	*async_n = c.async_n.load(std::memory_order_relaxed);
	*sync_n  = c.sync_n.load(std::memory_order_relaxed);
	return true;
}                                                     // [rb-false-dep]
extern "C" int      Aps5RbFdCanHash(const void* p, uint64_t n);                           // [rb-false-dep]
extern "C" void     Aps5RbFdNote(uint64_t read_bytes, uint64_t span_bytes, uint64_t granule_bytes,
                                 uint64_t us, uint64_t us_soum, uint64_t us_gpu, uint64_t us_ar,
                                 int ar_measured);                                       // [rb-false-dep v3]
// [A3 dl-i v4] compare la copie GPU (staging) a l'empreinte des octets invites prise AVANT le
// telechargement (fenetre (i)). A la publication les pages portent encore la garde de readback :
// on ne relit donc plus la memoire invitee ici, on compare a l'empreinte.
extern "C" int      Aps5RbFdDownloadCompare(const void* guest, const void* gpu, uint64_t n);   // [A3 dl-i v4]
// [A3 dl-i v4] fenetre (i) : etat de la garde a l'entree de ReadMemoryAsync, puis empreinte de la
// plage de pages avant que le telechargement ne consomme les plages GPU-modifiees.
extern "C" void     Aps5RbFdSnapProbe(const void* p, uint64_t n);                               // [A3 dl-i v4]
extern "C" int      Aps5RbFdSnapTake(uint64_t vaddr, uint64_t bytes);                            // [A3 dl-i v4]
// [a3-issues] issue de chaque aller-retour de ReadMemoryAsync (meme levier, meme fenetre) :
// 0 = (a) sortie is_write non enregistree, 1 = (b) TryGuestReadFromFeedback,
// 2 = (c) tick==0 et rien a telecharger, 3 = (d) telechargement sans attente,
// 4 = (e) attente GPU. On compte n et us par issue : c'est exactement ce qu'un chemin
// rapide cote fil invite ferait disparaitre.
extern "C" void     Aps5RbFdIssue(int issue, uint64_t us);                                      // [a3-issues]
// [A3 axe1 / rr-local] levier slot 18 : qui publie le telechargement GPU -> invite (invite ou fil
// des operations differees), et combien d'allers-retours avec le fil de commande restent.
extern "C" int      Aps5RbRrOn();                                                    // [rr-local]
extern "C" void     Aps5RbRrNote(int who, uint64_t us);                              // [rr-local]
extern "C" void     Aps5RbRrAttente(uint32_t gen, uint64_t us);                    // [rr-local v2]
extern "C" void     Aps5RbRrWaitPrio(uint64_t us);                                  // [rr-local v2]
// [A3 axe3 / fb-local] levier slot 19 : lectures tranchees par l'invite, et raison des refus.
extern "C" int      Aps5RbFbOn();                                                    // [fb-local]
extern "C" void     Aps5RbFbNote(int issue, uint64_t us);                            // [fb-local]
// [A3 axe3 / deprotection] l'invite deprotege elle-meme la page qu'elle vient de servir, et
// elle compte : deprots = deprotections faites dans le chemin de l'invite, refautes = meme
// page refautee en moins de 1 ms (signature d'une boucle faute -> fb-local -> faute).
extern "C" void     Aps5RbFbDeprot();                                                // [fb-local]
extern "C" void     Aps5RbFbRefault(uint64_t page);                                  // [fb-local]

namespace Libs::Graphics {

namespace {

constexpr uint64_t MiB           = 1024 * 1024;
constexpr uint64_t GdsBufferSize = 64 * 1024;

std::pair<Buffer*, uint64_t> UploadMemory(GraphicContext& graphics, CommandScheduler& scheduler,
                                        StreamBuffer& staging, uint64_t size, uint64_t alignment,
                                        vk::BufferUsageFlags usage, const auto& write,
                                        bool wait = true) {
	const auto [mapped, offset] = staging.Map(size, alignment, wait);
	if (mapped != nullptr) {
		write(mapped, offset);
		staging.Commit();
		return {&staging, offset};
	}

	auto temporary = std::make_unique<Buffer>(graphics, scheduler, MemoryUsage::Upload, 0,
	                                         usage, size);
	write(temporary->Mapped().data(), 0);
	temporary->Flush(0, size);
	auto* buffer = temporary.get();
	scheduler.DeferHostOperation([owner = std::move(temporary)]() mutable { owner.reset(); });
	return {buffer, 0};
}

}

void BufferCache::WriteDataBuffer(Buffer& buffer, uint64_t address, const void* source,
                                  uint64_t size) {
	auto* bytes = static_cast<const uint8_t*>(source);
	while (size != 0) {
		const auto chunk  = std::min(size, m_staging_buffer.Size());
		const auto offset = m_staging_buffer.Copy(bytes, chunk, 4);
		const auto destination_offset = buffer.Offset(address);
		EXIT_IF(destination_offset > buffer.Size() || chunk > buffer.Size() - destination_offset);
		m_scheduler.EndRendering();
		const auto command = m_scheduler.Current().Handle();
		vk::BufferMemoryBarrier2 before {};
		before.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		before.srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		before.dstStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		before.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
		before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.buffer        = buffer.Handle();
		before.offset        = destination_offset;
		before.size          = chunk;
		vk::DependencyInfo dependency {};
		dependency.dependencyFlags          = vk::DependencyFlagBits::eByRegion;
		dependency.bufferMemoryBarrierCount = 1;
		dependency.pBufferMemoryBarriers    = &before;
		command.pipelineBarrier2(dependency);
		const vk::BufferCopy copy {offset, destination_offset, chunk};
		command.copyBuffer(m_staging_buffer.Handle(), buffer.Handle(), 1, &copy);
		auto after          = before;
		after.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		after.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
		after.dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		after.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		dependency.pBufferMemoryBarriers = &after;
		command.pipelineBarrier2(dependency);
		bytes += chunk;
		address += chunk;
		size -= chunk;
	}
}

void BufferCache::Register(BufferId id) {
	ChangeRegister<true>(id);
}

void BufferCache::Unregister(BufferId id) {
	ChangeRegister<false>(id);
}

template <bool insert>
void BufferCache::ChangeRegister(BufferId id) {
	auto& buffer = m_slot_buffers[id];
	if constexpr (!insert) InvalidateCopyFeedback(buffer.CpuAddress(), buffer.Size());
	PageTable::PageRange pages {};
	EXIT_IF(!(GuestRange {buffer.CpuAddress(), buffer.Size()}.Valid()) ||
	        !PageTable::TryGetPageRange(buffer.CpuAddress(), buffer.Size(), pages));
	for (size_t page = pages.first; page < pages.last_exclusive; ++page) {
		if constexpr (insert) {
			m_page_table[page] = id;
		} else {
			m_page_table[page] = {};
		}
	}
	{
		const auto epoch = m_registration_epoch.load(std::memory_order_relaxed) + 1;
		if (m_registration_spans.size() < 64) {
			m_registration_spans.push_back({buffer.CpuAddress(), buffer.Size()});
		} else {
			m_registration_spans_lost = true;
		}
		for (auto region = buffer.CpuAddress() / TRACKER_REGION_SIZE,
		          last   = (buffer.CpuAddress() + buffer.Size() - 1) / TRACKER_REGION_SIZE;
		     region <= last && region < TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE; ++region) {
			m_region_registrations[region].store(epoch, std::memory_order_release);
			BdaDirtyRegions::Mark(region);
		}
		m_registration_epoch.store(epoch, std::memory_order_release);
	}
	const auto size_pages = pages.last_exclusive - pages.first;
	const auto table_offset = PageIndex(buffer.CpuAddress()) * sizeof(vk::DeviceAddress);
	m_acb_table_tick        = m_scheduler.CurrentTick();   // [acb-q]
	if constexpr (insert) {
		m_buffers.emplace(buffer.CpuAddress(), id);
		m_register_epoch++;
		m_buffer_set_epoch++;
		NoteBufferRegions(buffer, true);
		m_total_used_memory += buffer.Size();
		buffer.lru_id = m_lru_cache.Insert(id, m_gc_tick);
		std::vector<vk::DeviceAddress> addresses;
		addresses.reserve(size_pages);
		for (uint64_t i = 0; i < size_pages; ++i) {
			addresses.push_back(buffer.BufferDeviceAddress() + (i << CACHING_PAGEBITS));
		}
		WriteDataBuffer(m_bda_pagetable_buffer, table_offset,
		                addresses.data(), addresses.size() * sizeof(vk::DeviceAddress));
	} else {
		m_buffers.erase(m_buffers.find(buffer.CpuAddress()));
		m_buffer_set_epoch++;
		NoteBufferRegions(buffer, false);
		m_total_used_memory -= buffer.Size();
		m_lru_cache.Free(buffer.lru_id);
		m_bda_pagetable_buffer.Fill(table_offset,
		                            size_pages * sizeof(vk::DeviceAddress), 0);
		buffer.is_deleted = true;
	}
}

bool BufferCache::TouchLiveBuffer(BufferId id, vk::Buffer handle, uint64_t vaddr, uint64_t size) {
	auto* buffer = GetBufferIfLive(id);
	if (buffer == nullptr || buffer->Handle() != handle || !buffer->IsInBounds(vaddr, size)) {
		return false;
	}
	TouchBuffer(*buffer);
	return true;
}

void BufferCache::EnsureBufferContents(uint64_t vaddr, uint64_t size) {
	auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
	(void)SynchronizeBuffer(buffer, vaddr, size, false, false);
}

void BufferCache::TouchBuffer(const Buffer& buffer) {
	m_lru_cache.Touch(buffer.lru_id, m_gc_tick);
}

void BufferCache::DeleteBuffer(BufferId id) {
	Unregister(id);
	if (m_scheduler.Active()) {
		m_scheduler.DeferHostOperation([this, id] {
			WaitReadbackQueueCopies(m_slot_buffers[id].Handle());
			m_slot_buffers.erase(id);
		});
	} else {
		m_slot_buffers.erase(id);
	}
}

void BufferCache::CollectDownloadCopies(const Buffer& buffer, uint64_t vaddr, uint64_t size,
                                        std::vector<vk::BufferCopy>& copies,
                                        uint64_t&                    total_size) {
	const auto buffer_address = buffer.CpuAddress();
	m_memory_tracker.ForEachDownloadRange<false>(
	    vaddr, size, [&](uint64_t address, uint64_t bytes) noexcept {
		    m_memory_tracker.ValidateGpuDirtyPages(m_gpu_modified_ranges, address, bytes,
		                                           "buffer download");
		    m_gpu_modified_ranges.ForEachInRange(address, bytes, [&](uint64_t start, uint64_t end) {
			    copies.emplace_back(start - buffer_address, total_size, end - start);
			    total_size += Common::AlignUp(end - start, 64);
		    });
		    if (m_gpu_modified_ranges.Subtract(address, bytes)) {
			    NoteGpuModifiedChange(address, bytes, false);
		    }
		    ForgetColorMetadataChecks(address, bytes);
	    });
	if (!copies.empty()) {
		Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferDownloadBytes, total_size);
	}
}

// [wait-site] levier 44 : qui demande le telechargement synchrone (site 2 par defaut) ?
// 20 = DiscardGpuWrites (le CPU ecrit dans une page en partie ecrite par le GPU : on rapatrie les bords),
// 21 = ReadMemory sur le fil GPU (le CPU lit une donnee ecrite par le GPU). Compteur seulement.
static thread_local int t_dl_wait_site = 2;
// [wait-site] appelant de ReadMemory sur le fil GPU (22-26, pose par Aps5ReadbackCaller) ; 0 = inconnu -> 21
static thread_local int t_rb_caller = 0;
static thread_local int      t_rb_cas    = 0;   // [rb-cas]
static thread_local uint64_t t_rb_cas_t0 = 0;
static thread_local std::uint64_t t_fault_rip = 0;   // [s26]
void Aps5ReadbackCaller(int site) { t_rb_caller = site; }

// [s26] levier APS5_S26_TRACE : rip de l instruction fautive, pose par Faults.cpp avant ReadMemory.
extern "C" void Aps5SetFaultRip(std::uint64_t rip) { t_fault_rip = rip; }
extern "C" std::uint64_t Aps5GetFaultRip() { return t_fault_rip; }   // [faute-pile] lecture par ThreadDump.cpp

// [rb-cas] levier APS5_RB_CAS=1 : classification des fautes de lecture par tick d ecriture GPU.
static std::atomic<uint64_t> g_rbcas_n[5] {};
static std::atomic<uint64_t> g_rbcas_us[5] {};
static std::atomic<uint64_t> g_rbcas_file {0};
static std::atomic<uint64_t> g_rbcas_dl {0};
static bool Aps5RbCasOn() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_RB_CAS");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}
static void Aps5RbCasChemin(bool file) {
	if (!Aps5RbCasOn()) { return; }
	(file ? g_rbcas_file : g_rbcas_dl).fetch_add(1, std::memory_order_relaxed);
}
static thread_local uint64_t t_rbt_fence = 0;   // [rb-t] FinishReadbackQueueRead : fence vue
static thread_local uint64_t t_rbt_prio  = 0;   // [rb-t]   apres WaitPriorityOperations
static thread_local uint64_t t_rbt_wb    = 0;   // [rb-t]   apres WriteBacking
namespace RbT {
enum Etape { kAller1, kSoum, kGpuBrut, kFile, kExec, kReveil, kPrio, kRecopie, kAller2, kTotal, kNb };
const char* const kNoms[kNb] = {"aller1", "soumission", "gpu_brut", "fileGPU", "execGPU",
                                "reveil", "prio", "recopie", "aller2", "total"};
struct Chemin {
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> n_gpu {0};       // echantillons avec timestamps GPU
	std::atomic<uint64_t> deja_fini {0};
	std::atomic<uint64_t> neg {0};         // incoherence de calibrage > 200 us
	std::atomic<uint64_t> notif_n {0};
	std::atomic<uint64_t> notif_us {0};
	std::atomic<uint64_t> exec_tick_us {0};
	std::atomic<uint64_t> us[kNb] {};
};
Chemin                g_chemins[2];   // 0 = direct (semaphore maitre), 1 = file de relecture
std::atomic<uint64_t> g_prochain {0};
std::atomic<uint64_t> g_debut {0};
inline uint64_t Us(uint64_t a, uint64_t b) { return b > a ? (b - a) / 1000 : 0; }
// [rb-t] v2 : ce qui est devant le tick attendu au moment ou le fil commence a attendre la carte.
struct Devant {
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> ticks {0};          // ticks soumis non finis devant
	std::atomic<uint64_t> exec_us {0};        // somme de leur duree GPU
	std::atomic<uint64_t> max_us {0};         // somme du plus long tick devant
	std::atomic<uint64_t> async_d {0};        // dispatchs asynchrones devant
	std::atomic<uint64_t> sync_d {0};         // dispatchs non asynchrones devant
	std::atomic<uint64_t> att_async_ticks {0};   // echantillons ou le tick attendu contient du calcul async
	std::atomic<uint64_t> att_async_d {0};
	std::atomic<uint64_t> att_sync_d {0};
	std::atomic<uint64_t> att_connu {0};
};
inline Devant g_devant[2];
void NoteDevant(int chemin, uint64_t n_ticks, uint64_t exec_us, uint64_t max_us, uint64_t async_d, uint64_t sync_d,
                bool att_connu, uint32_t att_async, uint32_t att_sync) {
	auto& d = g_devant[chemin];
	d.n.fetch_add(1, std::memory_order_relaxed);
	d.ticks.fetch_add(n_ticks, std::memory_order_relaxed);
	d.exec_us.fetch_add(exec_us, std::memory_order_relaxed);
	d.max_us.fetch_add(max_us, std::memory_order_relaxed);
	d.async_d.fetch_add(async_d, std::memory_order_relaxed);
	d.sync_d.fetch_add(sync_d, std::memory_order_relaxed);
	if (att_connu) {
		d.att_connu.fetch_add(1, std::memory_order_relaxed);
		if (att_async != 0) d.att_async_ticks.fetch_add(1, std::memory_order_relaxed);
		d.att_async_d.fetch_add(att_async, std::memory_order_relaxed);
		d.att_sync_d.fetch_add(att_sync, std::memory_order_relaxed);
	}
}
void RapportDevant(int c) {
	auto&          d = g_devant[c];
	const uint64_t n = d.n.exchange(0);
	const uint64_t k = d.att_connu.exchange(0);
	const uint64_t ti = d.ticks.exchange(0), ex = d.exec_us.exchange(0), mx = d.max_us.exchange(0);
	const uint64_t ad = d.async_d.exchange(0), sd = d.sync_d.exchange(0);
	const uint64_t at = d.att_async_ticks.exchange(0), aad = d.att_async_d.exchange(0), asd = d.att_sync_d.exchange(0);
	if (n == 0) return;
	const double dn = static_cast<double>(n);
	const double dk = k == 0 ? 1.0 : static_cast<double>(k);
	std::fprintf(stderr,
	             "[rb-t-devant] chemin=%s n=%llu ticks_devant=%.2f gpu_devant_us=%.0f plus_long_us=%.0f "
	             "dispatchs_devant(async/autres)=%.1f/%.1f | tick_attendu: avec_async=%.0f%% dispatchs(async/autres)=%.1f/%.1f connu=%llu\n",
	             c != 0 ? "file" : "direct", static_cast<unsigned long long>(n), static_cast<double>(ti) / dn,
	             static_cast<double>(ex) / dn, static_cast<double>(mx) / dn, static_cast<double>(ad) / dn,
	             static_cast<double>(sd) / dn, 100.0 * static_cast<double>(at) / dk, static_cast<double>(aad) / dk,
	             static_cast<double>(asd) / dk, static_cast<unsigned long long>(k));
}
void Rapport(uint64_t now) {
	uint64_t due = g_prochain.load(std::memory_order_relaxed);
	if (due == 0) {
		if (g_prochain.compare_exchange_strong(due, now + 5'000'000'000ull)) g_debut.store(now);
		return;
	}
	if (now < due || !g_prochain.compare_exchange_strong(due, now + 5'000'000'000ull)) return;
	for (int c = 0; c < 2; c++) {
		auto&          ch = g_chemins[c];
		const uint64_t n  = ch.n.exchange(0);
		const uint64_t ng = ch.n_gpu.exchange(0);
		uint64_t       v[kNb];
		for (int e = 0; e < kNb; e++) v[e] = ch.us[e].exchange(0);
		const uint64_t nn = ch.notif_n.exchange(0), nu = ch.notif_us.exchange(0), ex = ch.exec_tick_us.exchange(0);
		const uint64_t df = ch.deja_fini.exchange(0), ng2 = ch.neg.exchange(0);
		if (n == 0) continue;
		char line[900];
		int  r = std::snprintf(line, sizeof(line), "[rb-t] t=%llus chemin=%s n=%llu (%.1f/s) moy_us:",
		                       static_cast<unsigned long long>((now - g_debut.load()) / 1'000'000'000ull),
		                       c != 0 ? "file" : "direct", static_cast<unsigned long long>(n), static_cast<double>(n) / 5.0);
		for (int e = 0; e < kNb && r > 0 && r < static_cast<int>(sizeof(line)); e++) {
			const bool gpu_part = e == kFile || e == kExec || e == kReveil;
			const uint64_t d    = gpu_part ? ng : n;
			r += std::snprintf(line + r, sizeof(line) - r, " %s=%.0f", kNoms[e],
			                   d == 0 ? 0.0 : static_cast<double>(v[e]) / static_cast<double>(d));
		}
		if (r > 0 && r < static_cast<int>(sizeof(line))) {
			std::snprintf(line + r, sizeof(line) - r,
			              " | notif=%.0f (n=%llu) execTick=%.0f avec_gpu=%llu deja_fini=%llu neg=%llu\n",
			              nn == 0 ? 0.0 : static_cast<double>(nu) / static_cast<double>(nn), static_cast<unsigned long long>(nn),
			              ng == 0 ? 0.0 : static_cast<double>(ex) / static_cast<double>(ng), static_cast<unsigned long long>(ng),
			              static_cast<unsigned long long>(df), static_cast<unsigned long long>(ng2));
		}
		std::fputs(line, stderr);
		RapportDevant(c);
	}
	std::fflush(stderr);
}
// g : resultat de Aps5RbTTickSpan (0 rien, 1 soumission seule, 2 complet)
void Note(int chemin, int g, uint64_t sub, uint64_t gb, uint64_t ge, uint64_t t0, uint64_t t_aller1,
          uint64_t t_soum, uint64_t t_gpu, uint64_t t_prio, uint64_t t_wb, uint64_t t_fin) {
	auto& ch = g_chemins[chemin];
	ch.n.fetch_add(1, std::memory_order_relaxed);
	ch.us[kAller1].fetch_add(Us(t0, t_aller1), std::memory_order_relaxed);
	ch.us[kSoum].fetch_add(Us(t_aller1, t_soum), std::memory_order_relaxed);
	ch.us[kGpuBrut].fetch_add(Us(t_soum, t_gpu), std::memory_order_relaxed);
	ch.us[kPrio].fetch_add(Us(t_gpu, t_prio), std::memory_order_relaxed);
	ch.us[kRecopie].fetch_add(Us(t_prio, t_wb), std::memory_order_relaxed);
	ch.us[kAller2].fetch_add(Us(t_wb, t_fin), std::memory_order_relaxed);
	ch.us[kTotal].fetch_add(Us(t0, t_fin), std::memory_order_relaxed);
	if (g >= 1 && sub > t_aller1 && sub <= t_soum) {
		ch.notif_n.fetch_add(1, std::memory_order_relaxed);
		ch.notif_us.fetch_add(Us(sub, t_soum), std::memory_order_relaxed);
	}
	if (g == 2) {
		ch.n_gpu.fetch_add(1, std::memory_order_relaxed);
		const uint64_t ref = t_soum;
		ch.us[kFile].fetch_add(Us(ref, gb), std::memory_order_relaxed);
		ch.us[kExec].fetch_add(Us(std::max(gb, ref), ge), std::memory_order_relaxed);
		ch.us[kReveil].fetch_add(Us(std::max(ge, ref), t_gpu), std::memory_order_relaxed);
		ch.exec_tick_us.fetch_add(Us(gb, ge), std::memory_order_relaxed);
		if (ge <= t0) ch.deja_fini.fetch_add(1, std::memory_order_relaxed);
		if (ge > t_gpu + 200'000ull) ch.neg.fetch_add(1, std::memory_order_relaxed);
	}
	Rapport(t_fin);
}
}   // namespace RbT

static void Aps5RbCasClose(int cas, uint64_t t0, bool file) {
	if (!Aps5RbCasOn() || cas == 0) { return; }
	const uint64_t dt = Aps5RbFdNowUs() - t0;
	const uint64_t n  = g_rbcas_n[cas].fetch_add(1, std::memory_order_relaxed) + 1;
	g_rbcas_us[cas].fetch_add(dt, std::memory_order_relaxed);
	if ((n % 500) == 0) {
		std::fprintf(stderr,
		             "[rb-cas] A(non soumis)=%llu/%llu us B(soumis non fini)=%llu/%llu us "
		             "C(deja fini)=%llu/%llu us D(jamais)=%llu/%llu us file=%llu dl=%llu\n",
		             static_cast<unsigned long long>(g_rbcas_n[1].load()), static_cast<unsigned long long>(g_rbcas_us[1].load()),
		             static_cast<unsigned long long>(g_rbcas_n[2].load()), static_cast<unsigned long long>(g_rbcas_us[2].load()),
		             static_cast<unsigned long long>(g_rbcas_n[3].load()), static_cast<unsigned long long>(g_rbcas_us[3].load()),
		             static_cast<unsigned long long>(g_rbcas_n[4].load()), static_cast<unsigned long long>(g_rbcas_us[4].load()),
		             static_cast<unsigned long long>(g_rbcas_file.load()), static_cast<unsigned long long>(g_rbcas_dl.load()));
		std::fflush(stderr);
	}
}


template <bool async>
bool BufferCache::DownloadBufferMemory(Buffer& buffer, uint64_t vaddr, uint64_t size,
                                       uint64_t pages_begin, uint64_t pages_end, bool is_write) {
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size     = 0;
	const auto                  buffer_address = buffer.CpuAddress();
	CollectDownloadCopies(buffer, vaddr, size, copies, total_size);
	if (copies.empty()) {
		return false;
	}

	if constexpr (!async) {
		if (DownloadOnReadbackQueue(buffer, copies, total_size)) {
			return true;
		}
	}
	m_scheduler.AcbForceGraphics();   // [acb-q] telechargement enregistre : file graphique
	auto download = m_download_buffer.MapDownload(total_size, 64);
	for (auto& copy: copies) {
		copy.dstOffset += download.offset;
	}

	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto              native = command.Handle();
	vk::BufferMemoryBarrier before {};
	before.srcAccessMask       = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask       = vk::AccessFlagBits::eTransferRead;
	before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.buffer              = buffer.Handle();
	before.offset              = 0;
	before.size                = buffer.Size();
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr, 1, &before, 0,
	                       nullptr);
	native.copyBuffer(buffer.Handle(), download.buffer->Handle(),
	                  static_cast<uint32_t>(copies.size()), copies.data());

	auto after          = before;
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	after.buffer        = download.buffer->Handle();
	after.offset        = download.offset;
	after.size          = total_size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands |
	                           vk::PipelineStageFlagBits::eHost,
	                       {}, 0, nullptr, 1, &after, 0, nullptr);
	uint64_t written_begin = UINT64_MAX;
	uint64_t written_end   = 0;
	for (const auto& copy: copies) {
		written_begin = std::min(written_begin, buffer_address + copy.srcOffset);
		written_end   = std::max(written_end, buffer_address + copy.srcOffset + copy.size);
	}
	auto publish = [total_size, buffer_address, copies = std::move(copies),
	                download = std::move(download)] {
		download.buffer->Invalidate(download.offset, total_size);
		for (const auto& copy: copies) {
			// [A3 dl-i v4] la copie GPU va etre ecrite chez l'invite, mais ses pages portent encore
			// la garde de readback : on ne lit plus la memoire invitee ici, on compare la copie a
			// l'empreinte prise au debut du readback (fenetre (i)).
			if (Aps5RbFdOn() != 0) {
				(void)Aps5RbFdDownloadCompare(
				    reinterpret_cast<const void*>(buffer_address + copy.srcOffset),
				    download.mapped + (copy.dstOffset - download.offset), copy.size);
			}
			Libs::LibKernel::Memory::WriteBacking(
			    buffer_address + copy.srcOffset,
			    download.mapped + (copy.dstOffset - download.offset), copy.size);
		}
	};
	if constexpr (async) {
		// [A3 axe1 / rr-local] le descripteur est publie AVANT l'operation differee : l'invite peut
		// revendiquer la publication des qu'il a attendu le tick. Si l'enregistrement echoue (levier
		// a 0, descripteur deja en vol), on retombe exactement sur le chemin d'origine.
		if (Aps5RbRrOn() == 0 ||
		    !TryRegisterReadbackPublish(std::move(publish), m_scheduler.CurrentTick(), pages_begin,
		                                pages_end, is_write, written_begin, written_end)) {
			m_scheduler.DeferPriorityOperation(std::move(publish), written_begin,
			                                   written_end - written_begin);
		}
	} else {
		const auto tick = m_scheduler.CurrentTick();
		{
			Common::WaitSiteScope wait_site(t_dl_wait_site);   // [wait-site] levier 44 (2, 20 ou 21)
			m_scheduler.Wait(tick);
			m_scheduler.WaitPriorityOperations(tick);
		}
		publish();
	}
	return true;
}
// ---------------------------------------------------------------------------------------------
// [A3 axe1 v2 / rr-local] (levier slot 18) : qui publie le telechargement GPU -> invite ?
//
// UN SEUL mot atomique 64 bits (ReadbackPublish::state) porte la generation (partie haute) ET
// l'etat (partie basse) :
//     state = (gen << 32) | phase      phase 0 = libre, 1 = revendique, 2 = publie
// Le fil de commande ecrit ses champs, puis publie (gen << 32) | 0 en RELEASE : c'est le point de
// visibilite du descripteur. L'invite (apres GetMasterSemaphore().Wait(tick)) et le fil des
// operations differees (apres m_master.Wait(tick)) tentent tous deux le CAS EXACT
//     (gen << 32) | 0  ->  (gen << 32) | 1
// Le gagnant publie (invalidation du mapping + WriteBacking) puis ecrit (gen << 32) | 2 en RELEASE.
//
// POURQUOI L'ABA EST FERME (v1 = drapeau 32 bits + generation separee)
//  - le mot ne revient jamais a une generation anterieure : la generation ne change que par un
//    enregistrement, et un enregistrement n'est accepte que si la generation courante a atteint la
//    phase 2 (ou s'il n'y a jamais eu de descripteur). La phase ne repasse a 0 que pour la
//    generation SUIVANTE, dans le meme store release qui publie ses champs.
//  - un invite en retard ne peut donc pas reussir un CAS sur un descripteur neuf : son attendu
//    (ancienne_gen << 32) | 0 ne peut pas egaler (nouvelle_gen << 32) | 0. En v1 l'attendu etait
//    `0`, la valeur du drapeau seul, identique d'une generation a l'autre : le CAS gagnait sur un
//    descripteur neuf, publiant des octets perimes, et le fil differe perdait son propre CAS puis
//    attendait un done qui ne venait plus.
//  - corollaire : l'identite (tick, pages) n'est PLUS reverifiee apres le claim, et le claim n'est
//    JAMAIS rendu. Les deux etaient imposes par v1 parce que le drapeau pouvait revenir a 0 ; ici
//    rendre le claim (CAS (gen,1) -> (gen,0)) rouvrirait exactement la fenetre ABA. Un CAS gagnant
//    sur (gen,0) prouve que la generation est encore celle qu'on a lue, et ses champs ne peuvent
//    pas etre reecrits tant que la phase n'est pas 2 (enregistrement refuse).
//  - horizon : la generation stockee fait 32 bits et est derivee du mot (+1, valeur 0 interdite).
//    Elle ne revient en arriere qu'apres 2^32 enregistrements (~12 jours de jeu continu a ~70
//    readbacks par image). Meme la, l'ABA exigerait qu'un claim reste en vol pendant ces 2^32
//    generations, ce qu'interdit le protocole : un claim en vol (phase 1) bloque tout
//    enregistrement. Le cas est instrumente (compteur refuse_en_vol).
//
// Autres points verifies (voir liaison\a3-axe1-v2.md) :
//  - WriteBacking est appelable depuis l'invite : il ecrit dans le magasin de repli (memoire hote),
//    pas dans la vue invite gardee, et n'exige aucune synchronisation externe. L'invalidation du
//    mapping (Buffer::Invalidate -> vkInvalidateMappedMemoryRanges) porte sur la plage du tampon de
//    telechargement, dont la copie est terminee (on a attendu le tick) : aucun autre fil n'y touche
//    tant que la phase 2 n'est pas publiee.
//  - l'operation differee ne tourne PAS sur le fil de commande mais sur
//    CommandScheduler::PriorityOperationsThread : elle ne touche ni m_inflight_readbacks ni
//    m_write_ticks, qui appartiennent au fil de commande. Le menage (ReleaseReadback) reste fait par
//    l'aller-retour urgent de l'invite, exactement comme avant.
//  - duree de vie du tampon de telechargement : AUCUN chemin ne rend le tampon au recycleur avant
//    l'etat final. Le fil differe ne sort de son attente que sur l'etat final (phase 2 de sa
//    generation, ou generation posterieure) : pas de sortie de boucle, donc pas de retour anticipe
//    de l'operation differee ; or l'anneau ne recycle qu'apres le RETOUR de cette operation
//    (streamBuffer.cpp:327-346 -> commandScheduler.cpp:548-573 et 583-600). Cote invite, la
//    publication (WriteBacking) precede sa propre sortie.
bool BufferCache::TryRegisterReadbackPublish(Common::UniqueFunction<void>&& publish, uint64_t tick,
                                             uint64_t pages_begin, uint64_t pages_end, bool is_write,
                                             uint64_t written_begin, uint64_t written_end) {
	if (!publish) {
		return false;
	}
	auto&           desc  = *m_rb_publish;
	const uint64_t  etat  = desc.state.load(std::memory_order_acquire);
	const uint32_t  gen   = static_cast<uint32_t>(etat >> 32);
	const uint32_t  phase = static_cast<uint32_t>(etat & 0xFFFFFFFFu);
	// Enregistrement accepte seulement si la generation precedente est terminee (phase 2) ou s'il
	// n'y a jamais eu de descripteur. Sinon on n'ecrit RIEN : les champs appartiennent a un
	// descripteur en vol, et un claim peut etre en cours de lecture dessus.
	if (gen != 0 && phase != 2) {
		Aps5RbRrNote(7, 0);   // en vol : chemin d'origine, champs intacts
		return false;
	}
	uint32_t suivant = gen + 1;
	if (suivant == 0) {
		suivant = 1;   // 0 est reserve a "aucun descripteur" ; cf. horizon dans le commentaire
	}
	desc.publish     = std::move(publish);
	desc.tick        = tick;
	desc.pages_begin = pages_begin;
	desc.pages_end   = pages_end;
	desc.is_write    = is_write;
	// Point de visibilite : les champs ci-dessus sont ecrits AVANT ce store release, et le CAS des
	// deux candidats porte sur ce meme mot en acquire -> aucun candidat ne peut lire des champs
	// partiels, ni ceux d'une autre generation.
	desc.state.store((static_cast<uint64_t>(suivant) << 32) | 0u, std::memory_order_release);
	m_scheduler.DeferPriorityOperation([this, suivant] { FinishReadbackPublish(suivant); },
	                                   written_begin, written_end - written_begin);
	return true;
}

void BufferCache::FinishReadbackPublish(uint32_t gen) {
	auto&          desc       = *m_rb_publish;
	const uint64_t t0         = Aps5RbFdNowUs();
	uint64_t       attendu    = (static_cast<uint64_t>(gen) << 32) | 0u;
	const uint64_t revendique = (static_cast<uint64_t>(gen) << 32) | 1u;
	if (desc.state.compare_exchange_strong(attendu, revendique, std::memory_order_acq_rel,
	                                       std::memory_order_acquire)) {
		desc.publish();
		desc.state.store((static_cast<uint64_t>(gen) << 32) | 2u, std::memory_order_release);
		Aps5RbRrNote(1, Aps5RbFdNowUs() - t0);
		return;
	}
	// Perdu : on ne publie pas. Attente NON BORNEE de l'etat final de NOTRE generation. C'est la
	// barriere qui protege la duree de vie du tampon : tant qu'elle dure, l'operation differee n'a
	// pas rendu, donc l'anneau de telechargement ne peut pas recycler la plage. Instrumentee
	// (compteur + duree max + log toutes les 5 s), jamais ecourtee : il n'y a AUCUNE sortie de
	// boucle ici, seulement la condition d'etat final.
	uint32_t tours   = 0;
	uint64_t annonce = 0;
	while (!ReadbackPublishFinished(gen)) {
		if ((++tours & 0x3FFFu) == 0) {   // un releve d'horloge tous les 16384 tours
			const uint64_t attente = Aps5RbFdNowUs() - t0;
			if (attente >= annonce + 5000000u) {
				annonce = attente;
				Aps5RbRrAttente(gen, attente);
			}
		}
		std::this_thread::yield();
	}
	Aps5RbRrNote(3, Aps5RbFdNowUs() - t0);
}

bool BufferCache::ReadbackPublishFinished(uint32_t gen) const {
	const uint64_t etat   = m_rb_publish->state.load(std::memory_order_acquire);
	const uint32_t courante = static_cast<uint32_t>(etat >> 32);
	const uint32_t phase    = static_cast<uint32_t>(etat & 0xFFFFFFFFu);
	// Generation posterieure : la notre a forcement atteint la phase 2 (sinon l'enregistrement
	// aurait ete refuse). Meme generation : il faut la phase 2, et rien d'autre.
	return courante > gen || (courante == gen && phase == 2);
}

bool BufferCache::TryPublishReadbackLocally(uint64_t tick, uint64_t pages_begin,
                                            uint64_t pages_end) {
	auto&          desc  = *m_rb_publish;
	const uint64_t etat  = desc.state.load(std::memory_order_acquire);
	const uint32_t gen   = static_cast<uint32_t>(etat >> 32);
	const uint32_t phase = static_cast<uint32_t>(etat & 0xFFFFFFFFu);
	if (gen == 0) {
		Aps5RbRrNote(4, 0);   // pas de descripteur : chemin d'origine
		return false;
	}
	if (phase != 0) {
		// phase 1 : le fil differe publie en ce moment ; phase 2 : il a deja publie. Dans les deux
		// cas l'invite ne publie pas, et il DOIT passer par WaitPriorityOperations : le tampon
		// n'est pas encore rendu.
		Aps5RbRrNote(2, 0);
		return false;
	}
	if (desc.tick != tick || desc.pages_begin != pages_begin || desc.pages_end != pages_end) {
		Aps5RbRrNote(5, 0);   // descripteur d'un autre readback
		return false;
	}
	uint64_t attendu = (static_cast<uint64_t>(gen) << 32) | 0u;
	if (!desc.state.compare_exchange_strong(attendu, (static_cast<uint64_t>(gen) << 32) | 1u,
	                                        std::memory_order_acq_rel,
	                                        std::memory_order_acquire)) {
		Aps5RbRrNote(2, 0);   // le fil differe a gagne entre notre lecture et le CAS
		return false;
	}
	// Aucune reverification, aucun retour du claim : cf. l'en-tete du bloc. Le CAS sur (gen,0) a
	// reussi -> la generation est toujours la notre et ses champs ne peuvent plus bouger.
	const uint64_t t0 = Aps5RbFdNowUs();
	desc.publish();
	desc.state.store((static_cast<uint64_t>(gen) << 32) | 2u, std::memory_order_release);
	Aps5RbRrNote(0, Aps5RbFdNowUs() - t0);
	return true;
}

BufferCache::BufferCache(GraphicContext& graphics, CommandScheduler& scheduler,
                         PageManager& page_manager, TextureCache& texture_cache, RenderContext* resources)
    : m_graphics(graphics), m_scheduler(scheduler), m_resources(resources),
      m_fault_manager(graphics, scheduler, *this),
      m_gds_buffer(graphics, scheduler, MemoryUsage::Stream, 0, AllFlags, GdsBufferSize),
      m_bda_pagetable_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 0, AllFlags,
                             BDA_PAGETABLE_SIZE),
      m_memory_tracker(page_manager),
      m_staging_buffer(graphics, scheduler, MemoryUsage::Upload, 512 * MiB),
      m_stream_buffer(graphics, scheduler, MemoryUsage::Stream, 64 * MiB),
      m_download_buffer(graphics, scheduler, MemoryUsage::Download, 64 * MiB),
      m_device_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 128 * MiB),
      m_texture_cache(texture_cache) {
	std::memset(m_gds_buffer.Mapped().data(), 0, static_cast<size_t>(m_gds_buffer.Size()));
	m_gds_buffer.Flush(0, m_gds_buffer.Size());
	if (m_graphics.acb_queue) {   // [acb-q]
		m_write_ticks.AcbBlocks();
		m_upload_ticks.AcbBlocks();
	}
	SetVulkanObjectNameF(m_graphics.device, m_bda_pagetable_buffer.Handle(),
	                     "BDA Page Table Buffer");
	m_scheduler.BeginCommand();
	for (auto* buffer: {&m_bda_pagetable_buffer, m_fault_manager.GetFaultBuffer()}) {
		buffer->Fill(0, buffer->Size(), 0);
	}
	const auto null_id =
	    m_slot_buffers.insert(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, 0, AllFlags, 16);
	EXIT_IF(null_id != NULL_BUFFER_ID);
	SetVulkanObjectNameF(m_graphics.device, GetBuffer(null_id).Handle(), "Arch.NullBuffer");
	GetBuffer(null_id).Fill(0, 16, 0);
	m_scheduler.SetSubmitHook(
	    [](void* self, CommandBuffer& command) {
		    static_cast<BufferCache*>(self)->RecordMirrorCopies(command);
	    },
	    this);
	if (Aps5GpuPaceOn()) {   // [gpu-pace] pose AVANT toute lecture servie (garde des etiquettes)
		m_scheduler.SetPaceHook(&BufferCache::PaceHookThunk, this);
		std::fprintf(stderr, "[gpu-pace] actif : lecture au rythme de la carte (APS5_GPU_PACE=1)\n");
		std::fflush(stderr);
	}
	if (!m_graphics.CanReportMemoryUsage()) {
		return;
	}
	constexpr int64_t GiB              = 1024ll * 1024 * 1024;
	constexpr int64_t target_threshold = 8 * GiB;
	const auto        budget =
	    static_cast<int64_t>(std::min<uint64_t>(m_graphics.GetTotalMemoryBudget(), INT64_MAX));
	const auto threshold = std::min(budget, target_threshold);
	const auto expected  = std::min(budget - 6 * threshold / 10, budget - GiB);
	const auto critical  = std::min(budget - 2 * threshold / 10, budget - GiB / 2);
	m_trigger_gc_memory  = static_cast<uint64_t>(std::max<int64_t>(expected, GiB));
	m_critical_gc_memory = static_cast<uint64_t>(std::max<int64_t>(critical, 2 * GiB));
}

BufferCache::~BufferCache() {
	m_scheduler.SetSubmitHook(nullptr, nullptr);
	if (m_scatter_pipeline) {
		m_graphics.device.destroyPipeline(m_scatter_pipeline);
	}
	if (m_scatter_layout) {
		m_graphics.device.destroyPipelineLayout(m_scatter_layout);
	}
	if (m_readback.pool) {
		m_graphics.device.destroyFence(m_readback.fence);
		m_graphics.device.destroyCommandPool(m_readback.pool);
	}
	for (auto& slot: m_readback_slots) {
		if (slot.queue.pool) {
			(void)m_graphics.device.waitForFences(1, &slot.queue.fence, VK_TRUE, UINT64_MAX);
			m_graphics.device.destroyFence(slot.queue.fence);
			m_graphics.device.destroyCommandPool(slot.queue.pool);
		}
	}
	if (!m_gpu_modified_ranges.Empty()) {
		EXIT("BufferCache: destroyed with pending GPU-modified ranges\n");
	}
	for (const auto& [vaddr, id]: m_buffers) {
		(void)vaddr;
		const auto& buffer = m_slot_buffers[id];
		if (m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size())) {
			EXIT("BufferCache: destroyed with GPU-modified buffer\n");
		}
	}
}

void BufferCache::InvalidateMemory(uint64_t vaddr, uint64_t size, bool guest_fault) {
	const bool fp = guest_fault && Aps5FaultProfOn() != 0;   // [fault-prof] 20/12 : suivi (verrou + protection) / lecture carte
	for (;;) {
		bool gpu_modified = false;
		uint64_t fp_t0 = fp ? Aps5FpNow() : 0;
		m_memory_tracker.InvalidateRegion(vaddr, size, [&gpu_modified] { gpu_modified = true; });
		if (fp) {
			Aps5FpTally(11, fp_t0);
			if (Aps5FpNow() - fp_t0 > 100000) Aps5FpTally(14, fp_t0);
		}
		if (!gpu_modified) {
			return;
		}
		fp_t0 = fp ? Aps5FpNow() : 0;
		ReadMemory(vaddr, size, true, guest_fault);
		if (fp) Aps5FpTally(12, fp_t0);
	}
}

void BufferCache::InvalidateMemoryForWrite(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid memory-invalidation range\n");
	}
	bool requested = false;
	m_memory_tracker.InvalidateRegion(vaddr, size, [&] {
		if (std::exchange(requested, true)) return;
		if (GuestGpu::IsGpuThread()) {
			DiscardGpuWrites(vaddr, size);
			return;
		}
		m_scheduler.Context().GetGpu().SendUrgentCommandSync([this, vaddr, size] { DiscardGpuWrites(vaddr, size); });
	});
}

void BufferCache::DiscardGpuWrites(uint64_t vaddr, uint64_t size) {
	const auto end   = vaddr + size;
	const auto first = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto last  = Common::AlignUp(end, TRACKER_PAGE_SIZE);
	if (!IsRegionRegistered(vaddr, size)) {
		return;
	}
	if (const auto inflight = InFlightReadbackTick(first, last); inflight != 0) {
		{
			Common::WaitSiteScope wait_site(3);   // [wait-site] levier 44
			m_scheduler.Wait(inflight);
			m_scheduler.WaitPriorityOperations(inflight);
		}
		std::erase_if(m_inflight_readbacks, [inflight](const InFlightReadback& readback) { return readback.tick <= inflight; });
		NoteInflightReadback(false, 0, 0);   // [A3 axe3 / fb-local]
	}
	for (const auto& [begin, stop]: {std::pair {first, vaddr}, std::pair {end, last}}) {
		if (begin >= stop || !m_gpu_modified_ranges.Intersects(begin, stop - begin)) continue;
		auto& buffer = m_slot_buffers[FindBuffer(Common::AlignDown(begin, TRACKER_PAGE_SIZE), TRACKER_PAGE_SIZE)];
		t_dl_wait_site = 20;   // [wait-site] bords de page avant une ecriture CPU
		(void)DownloadBufferMemory<false>(buffer, begin, stop - begin);
		t_dl_wait_site = 2;
	}
	if (m_gpu_modified_ranges.Subtract(first, last - first)) {
		NoteGpuModifiedChange(first, last - first, false);
	}
	ForgetColorMetadataChecks(first, last - first);
	m_memory_tracker.UnmarkRegionAsGpuModified(first, last - first);
	m_memory_tracker.MarkRegionAsCpuModified(vaddr, size);
}

int BufferCache::RendreAuProcesseur(uint64_t vaddr, uint64_t size) {   // [decal]
	const auto first = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto last  = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	if (size == 0 || !GuestRange {vaddr, size}.Valid() || InFlightReadbackTick(first, last) != 0) {
		return 2;   // une relecture en vol pourrait encore recopier l'ancienne valeur : chemin d'origine
	}
	if (m_gpu_modified_ranges.Subtract(vaddr, size)) {
		NoteGpuModifiedChange(vaddr, size, false);
	}
	int reste = 0;
	for (auto page = first; page < last; page += TRACKER_PAGE_SIZE) {
		if (m_gpu_modified_ranges.Intersects(page, TRACKER_PAGE_SIZE) || m_texture_cache.IsRegionGpuModified(page, TRACKER_PAGE_SIZE)) {
			reste = 1;
		} else {
			m_memory_tracker.UnmarkRegionAsGpuModified(page, TRACKER_PAGE_SIZE);
		}
	}
	return reste;
}

void BufferCache::InvalidateUnlessGpuModified(uint64_t vaddr, uint64_t size) noexcept {
	if (GuestRange {vaddr, size}.Valid()) {
		m_memory_tracker.InvalidateRegion(vaddr, size, [] {});
	}
}

// ------------------------------------------------------------------ inv-coalesce (levier 26)
// Principe repris de ArchGPU (PageManager::Protect / coalescence de runs contigus, GPL-2,
// https://github.com/InoriRus/Kyty) : on n'invalide pas page par page, on invalide d'un seul
// appel la plus longue suite de pages VOISINES QUI ONT FAUTE. Une page qui n'a pas faute
// n'entre jamais dans le run : la condition est un bitmap de pages fautives par bloc de 64 Kio.
// A 0 : la fonction n'est meme pas appelee, chemin d'origine strictement inchange.
namespace {
constexpr int kCoalesceSlots = 16;
constexpr uint64_t kCoalesceBlock = 64 * 1024;

struct CoalesceEntry {
	uint64_t block = ~0ull;
	uint64_t bits  = 0;
};

thread_local CoalesceEntry g_coalesce[kCoalesceSlots];
thread_local int           g_coalesce_next = 0;
std::atomic<uint64_t>      g_coalesce_runs {0};
std::atomic<uint64_t>      g_coalesce_pages {0};
}   // namespace

bool Aps5InvCoalesceOn() {
	static const bool on = [] {
		if (const char* value = std::getenv("APS5_INV_COALESCE"); value != nullptr) {
			return std::atoi(value) != 0;
		}
		if (std::FILE* file = std::fopen("inv-coalesce.txt", "r"); file != nullptr) {
			int       value = 0;
			const int got   = std::fscanf(file, "%d", &value);
			std::fclose(file);
			return got == 1 && value != 0;
		}
		return false;
	}();
	return on;
}

extern "C" unsigned long long Aps5InvCoalesceRuns() { return g_coalesce_runs.load(std::memory_order_relaxed); }
extern "C" unsigned long long Aps5InvCoalescePages() { return g_coalesce_pages.load(std::memory_order_relaxed); }

// Marque `page` comme fautive et renvoie [begin, end) de la suite contigue qui la contient,
// si elle compte au moins deux pages. Le bitmap n'est jamais elargi a une page non fautive.
bool Aps5CoalesceRun(uint64_t page, uint64_t* begin, uint64_t* end) {
	const uint64_t block = Common::AlignDown(page, kCoalesceBlock);
	CoalesceEntry* entry = nullptr;
	for (int i = 0; i < kCoalesceSlots; ++i) {
		if (g_coalesce[i].block == block) {
			entry = &g_coalesce[i];
			break;
		}
	}
	if (entry == nullptr) {
		entry           = &g_coalesce[g_coalesce_next];
		g_coalesce_next = (g_coalesce_next + 1) % kCoalesceSlots;
		entry->block    = block;
		entry->bits     = 0;
	}
	const unsigned index = static_cast<unsigned>((page - block) / TRACKER_PAGE_SIZE);
	entry->bits |= (1ull << index);
	unsigned lo = index;
	unsigned hi = index;
	while (lo > 0 && (entry->bits & (1ull << (lo - 1))) != 0) { --lo; }
	while (hi + 1 < 64 && (entry->bits & (1ull << (hi + 1))) != 0) { ++hi; }
	if (hi - lo + 1 < 2) {
		return false;
	}
	*begin = block + lo * TRACKER_PAGE_SIZE;
	*end   = block + (hi + 1) * TRACKER_PAGE_SIZE;
	return true;
}

// [invalide-16k] portage de GpuResourceManager::TryInvalidateCpuWriteWindow de ArchGPU
// (gpuResourceManager.cpp:55-84) et de MemoryTracker::TryInvalidateCpuWriteWindow (memoryTracker.cpp:109).
// La reference etend une faute d'ecriture a une fenetre alignee de 16 Kio : les ecritures CPU sequentielles
// payaient sinon une faute, un ChangeState et une protection par page. Gardes identiques : plage valide et
// entierement mappee, fenetre dans une seule region (un seul verrou, comme la reference), aucun octet
// GPU-modifie, aucune image GPU-ecrite qui aliaserait la fenetre (sinon c'est le cache texture qui tranche,
// page par page). Le travail est fait par InvalidateMemory, le meme primitif que le chemin 64 Kio.
bool BufferCache::TryInvalidateCpuWriteWindow(uint64_t fault, uint64_t* window_begin) {
	constexpr uint64_t WindowSize = 4 * TRACKER_PAGE_SIZE;
	const uint64_t     begin      = Common::AlignDown(fault, WindowSize);
	if (begin == 0 || !GuestRange {begin, WindowSize}.Valid()) {
		return false;
	}
	if (begin / TRACKER_REGION_SIZE != (begin + WindowSize - 1) / TRACKER_REGION_SIZE) {
		return false;
	}
	if (!m_scheduler.Context().IsMapped(begin, WindowSize)) {
		return false;
	}
	if (m_memory_tracker.IsRegionGpuModified(begin, WindowSize)) {
		return false;
	}
	if (m_texture_cache.HasGpuWrittenImages(begin, WindowSize)) {
		return false;
	}
	InvalidateMemory(begin, WindowSize, true);
	if (window_begin != nullptr) {
		*window_begin = begin;
	}
	return true;
}

static thread_local int t_fault_overwrite = 0;   // [fault-overwrite] pose par Faults.cpp
extern "C" void Aps5SetFaultOverwrite(int on) { t_fault_overwrite = on; }
extern "C" void Aps5NoteInvLect(std::uint64_t addr);   // [invlect-rip] Faults.cpp
static bool Aps5InvLectLever() { static const bool on = [] { const char* v = std::getenv("ARCHSTONE_INVLECT_RIP"); return v != nullptr && v[0] == '1'; }(); return on; }

void BufferCache::InvalidateFaultedPage(uint64_t vaddr) {
	if (Aps5InvLectLever() && m_memory_tracker.IsRegionGpuModified(Common::AlignDown(vaddr, TRACKER_PAGE_SIZE), TRACKER_PAGE_SIZE)) {
		Aps5NoteInvLect(vaddr);   // [invlect-rip] page ecrite par la carte : cas qui attend la relecture
	}
	// [fault-overwrite] la page entiere va etre reecrite : jeter l'ecriture de la carte. Seulement si la carte a
	// vraiment ecrit dans la page (seul cas qui attend une relecture) ; sinon chemin normal (bloc de 64 Kio,
	// sinon 4x plus de fautes : mesure 20/12 serie3).
	if (t_fault_overwrite != 0 &&
	    m_memory_tracker.IsRegionGpuModified(Common::AlignDown(vaddr, TRACKER_PAGE_SIZE), TRACKER_PAGE_SIZE)) {
		InvalidateMemoryForWrite(Common::AlignDown(vaddr, TRACKER_PAGE_SIZE), TRACKER_PAGE_SIZE);
		return;
	}
	static constexpr uint64_t FaultBlockSize = 64 * 1024;
	static_assert(TRACKER_REGION_SIZE % FaultBlockSize == 0);
	// [fault-prof] sous-etapes : 7 note_faute, 8 tests_bloc, 9 inv_64k, 10 inv_1
	const bool     fp       = Aps5FaultProfOn() != 0;
	const bool     coalesce = Aps5InvCoalesceOn();
	uint64_t       fp_t0 = fp ? Aps5FpNow() : 0;
	const auto page = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	m_memory_tracker.NoteGuestWriteFault(page);
	if (fp) { Aps5FpTally(7, fp_t0); fp_t0 = Aps5FpNow(); }
	const auto end  = Common::AlignDown(page, FaultBlockSize) + FaultBlockSize;
	const bool invalide_bloc =
	    page >= TRACKER_PAGE_SIZE && GuestRange {page - TRACKER_PAGE_SIZE, end - page}.Valid() &&
	    m_memory_tracker.IsRegionCpuModified(page - TRACKER_PAGE_SIZE, TRACKER_PAGE_SIZE) &&
	    !m_memory_tracker.IsRegionGpuModified(page, end - page);
	if (fp) { Aps5FpTally(8, fp_t0); fp_t0 = Aps5FpNow(); }
	if (invalide_bloc) {
		InvalidateMemory(page, end - page, true);
		if (fp) { Aps5FpTally(9, fp_t0); }
		return;
	}
	if (coalesce) {
		uint64_t run_begin = 0;
		uint64_t run_end   = 0;
		if (Aps5CoalesceRun(page, &run_begin, &run_end)) {
			InvalidateMemory(run_begin, run_end - run_begin, true);
			g_coalesce_runs.fetch_add(1, std::memory_order_relaxed);
			g_coalesce_pages.fetch_add((run_end - run_begin) / TRACKER_PAGE_SIZE, std::memory_order_relaxed);
			if (fp) { Aps5FpTally(10, fp_t0); }
			return;
		}
	}
	InvalidateMemory(vaddr, 1, true);
	if (fp) {
		if (Aps5FpNow() - fp_t0 > 100000) Aps5FpTally(13, fp_t0);   // [fault-prof] 20/12 : queue lente (> 100 us)
		Aps5FpTally(10, fp_t0);
	}
}

// ===========================================================================
// [a1-trace] levier APS5_A1_TRACE (0 par defaut, 1 = actif). INSTRUMENTATION SEULE :
// aucun correctif de comportement, rien n'est modifie dans les bindings ni dans l'ordre
// des commandes ; on lit les bindings deja prepares et on ecrit sur stderr.
//
// A chaque draw et a chaque dispatch, pour chaque etage lie (VS/PS/CS...), on parcourt
// PreparedBindings::buffer_sources (adresse + taille invitees du V#) et on journalise
// ceux qui sont lies EN ECRITURE (UAV) et dont l'intervalle recouvre le tampon du Nexus :
//   [rb-owner] page=248f87000 ... usage=device-local debut=248f84000 taille=4000 fin=248f88000
//
// "Lie en ecriture" vient de DEUX sources, toutes deux imprimees :
//   ecrit_isa    : program.info.buffers[i].written (analyse du code invite par le recompilateur).
//   ecrit_spirv  : analyse du SPIR-V traduit (Aps5A1ScanSpirv) - voir la methode exacte et
//                  ses faux positifs dans liaison\RAPPORT-A1-TRACE.md.
// Plafond dur : 2000 lignes [a1-*] au total, puis un unique resume final (atexit).
// ===========================================================================
namespace A1Trace {

// Plages tracees. A1 par defaut : le tampon 16 Kio du Nexus (ligne [rb-owner]).
// A2 (levier APS5_A2_TRACE) : les tampons 16 Kio 0x2609d4000..0x260ac0000.
// APS5_TRACE_LO / APS5_TRACE_HI (hex) surchargent la plage si besoin.
uint64_t    EcranDebut = 0x248f84000ull;
uint64_t    EcranFin   = 0x248f88000ull;
uint64_t    Cible      = 0x248f87004ull;   // adresse relue 3 992 fois (FAUTE-PILE-V2)
const char* PlageNom   = "a1";
constexpr uint32_t Plafond    = 2000u;            // plafond dur, toutes lignes [a1-*] confondues
constexpr uint32_t PlafondSpirv = 250u;           // sous-plafond des lignes [a1-spirv] (analyse)

struct Spirv {
	uint32_t                                    buffers = 0;
	uint32_t                                    dyn     = 0;   // chaine d'index non constante
	uint32_t                                    atomes  = 0;   // ecritures atomiques vues (non comptees)
	std::vector<uint8_t>                        ecrit;         // par descriptor_index des Buffers
	std::unordered_map<uint64_t, uint8_t>       images;        // (binding<<32|element) -> ecrit
	uint64_t                                    ecrit_isa = 0; // masque des descriptor_index ecrits (ISA)
};

struct Etat {
	std::mutex                          verrou;
	uint32_t                            lignes        = 0;
	uint32_t                            lignes_spirv  = 0;
	uint64_t                            ops           = 0;
	uint64_t                            draws         = 0;
	uint64_t                            dispatchs     = 0;
	uint64_t                            binds_ecr     = 0;
	uint64_t                            binds_log     = 0;
	uint64_t                            lecteurs      = 0;
	uint64_t                            lecteurs_log  = 0;
	uint64_t                            shaders       = 0;
	uint64_t                            ecarts        = 0;
	bool                                resume        = false;
};

Etat                                g_etat;
std::unordered_map<uint64_t, Spirv> g_spirv;
uint64_t                            g_t0 = 0;

double T() {
	if (g_t0 == 0) { g_t0 = Aps5FpNow(); }
	return static_cast<double>(Aps5FpNow() - g_t0) / 1000.0;   // ms
}

// --- A1 v2 : armement tardif (170 s), sous-plafonds par categorie, ecritures "sale" ---
uint64_t g_arm_ms        = 170000ull;
uint32_t PlafondBinds    = 600u;
uint32_t PlafondLecteurs = 200u;
uint32_t PlafondSale     = 600u;
uint32_t lignes_binds    = 0;
uint32_t lignes_lecteurs = 0;
uint32_t lignes_sale     = 0;
uint64_t sale_vus        = 0;
uint64_t sale_log        = 0;
uint64_t lecteurs_apres  = 0;
uint64_t lecteurs_arm_t0 = 0;
unsigned long tid_gpu    = 0;
uint64_t src_obtain_memo = 0, src_obtain = 0, src_note = 0, src_tracker = 0, src_autre = 0;

// [a1-obtain] : qui appelle ObtainBuffer(is_written) sur nos plages.
uint32_t PlafondObtain = 600u;
uint32_t lignes_obtain = 0;
uint64_t obtain_vus    = 0;
uint64_t obtain_log    = 0;
struct Appelant {
	uint64_t ou;
	uint64_t n;
};
Appelant appelants[8] {};
uint32_t nb_appelants = 0;

void BumpAppelant(uint64_t ou) {
	for (uint32_t i = 0; i < nb_appelants; i++) {
		if (appelants[i].ou == ou) {
			++appelants[i].n;
			return;
		}
	}
	if (nb_appelants < 8) {
		appelants[nb_appelants].ou = ou;
		appelants[nb_appelants].n  = 1;
		++nb_appelants;
	}
}

// plage active OU plage a2 (0x2609d4000..0x2609d8000), quelle que soit celle armee
bool RecouvrePlages(uint64_t vaddr, uint64_t taille) {
	if (taille != 0 && vaddr < EcranFin && EcranDebut < vaddr + taille) { return true; }
	return taille != 0 && vaddr < 0x2609d8000ull && 0x2609d4000ull < vaddr + taille;
}

// Horloge reelle (independante de Aps5FpNow, dont l unite n est pas fiable) : sert a
// l armement a 170 s et a l horodatage en secondes des lignes [a1-sale].
std::chrono::steady_clock::time_point g_debut = std::chrono::steady_clock::now();
double Secs() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_debut).count();
}
bool Arme() { return Secs() >= static_cast<double>(g_arm_ms) / 1000.0; }

thread_local const char* t_src = "autre";
struct Src {
	const char* old;
	explicit Src(const char* s) : old(t_src) { t_src = s; }
	~Src() { t_src = old; }
};
const char* SourceCourante() { return t_src; }

void BumpSrc(const char* s) {
	if (std::strcmp(s, "obtain-memo") == 0) { ++src_obtain_memo; }
	else if (std::strcmp(s, "obtain") == 0) { ++src_obtain; }
	else if (std::strcmp(s, "notegpuwrites") == 0) { ++src_note; }
	else if (std::strcmp(s, "tracker") == 0) { ++src_tracker; }
	else { ++src_autre; }
}

// vrai si [vaddr, vaddr+taille) recouvre la page de la cible, soit Cible&~0xfff .. +0x10
bool RecouvreCible(uint64_t vaddr, uint64_t taille) {
	const uint64_t page = Cible & ~uint64_t {0xfffull};
	return taille != 0 && vaddr < page + 0x10 && page < vaddr + taille;
}

// module+offset d une adresse de retour (jamais (1) : on n affiche l adresse brute qu en
// dernier recours, et jamais la valeur d un frame pointer).
void ModOffset(void* adresse, char* buf, size_t n) {
#ifdef _WIN32
	HMODULE mod = nullptr;
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
	                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       static_cast<LPCSTR>(adresse), &mod) != 0 &&
	    mod != nullptr) {
		char  chemin[MAX_PATH] {};
		DWORD len  = GetModuleFileNameA(mod, chemin, MAX_PATH);
		const char* nom = chemin;
		for (DWORD i = 0; i < len; i++) {
			if (chemin[i] == '\\' || chemin[i] == '/') { nom = chemin + i + 1; }
		}
		std::snprintf(buf, n, "%s+0x%llx", nom,
		              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(adresse) -
		                                              reinterpret_cast<uintptr_t>(mod)));
		return;
	}
	std::snprintf(buf, n, "?+0x%llx",
	              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(adresse)));
#else
	std::snprintf(buf, n, "?+0x%llx",
	              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(adresse)));
#endif
}

void Resume_locked() {
	if (g_etat.resume) { return; }
	g_etat.resume = true;
	std::fprintf(stderr,
	             "[a1-resume] lignes=%u draws=%llu dispatchs=%llu binds_ecriture=%llu "
	             "binds_journalises=%llu lecteurs=%llu lecteurs_journalises=%llu "
	             "shaders_analyses=%llu shaders_ecart_isa_spirv=%llu plage=%s %llx-%llx t=%.1f ms "
	             "(arm=%llu ms) sale_vus=%llu sale_journalises=%llu "
	             "sources[obtain-memo=%llu obtain=%llu notegpuwrites=%llu tracker=%llu autre=%llu] "
	             "lecteurs_apres_arm=%llu lecteurs_par_s=%.2f "
	             "obtain_vus=%llu obtain_journalises=%llu\n",
	             g_etat.lignes, static_cast<unsigned long long>(g_etat.draws),
	             static_cast<unsigned long long>(g_etat.dispatchs),
	             static_cast<unsigned long long>(g_etat.binds_ecr),
	             static_cast<unsigned long long>(g_etat.binds_log),
	             static_cast<unsigned long long>(g_etat.lecteurs),
	             static_cast<unsigned long long>(g_etat.lecteurs_log),
	             static_cast<unsigned long long>(g_etat.shaders),
	             static_cast<unsigned long long>(g_etat.ecarts), PlageNom,
	             static_cast<unsigned long long>(EcranDebut),
	             static_cast<unsigned long long>(EcranFin), T(),
	             static_cast<unsigned long long>(g_arm_ms),
	             static_cast<unsigned long long>(sale_vus),
	             static_cast<unsigned long long>(sale_log),
	             static_cast<unsigned long long>(src_obtain_memo),
	             static_cast<unsigned long long>(src_obtain),
	             static_cast<unsigned long long>(src_note),
	             static_cast<unsigned long long>(src_tracker),
	             static_cast<unsigned long long>(src_autre),
	             static_cast<unsigned long long>(lecteurs_apres),
	             lecteurs_arm_t0 == 0
	                 ? 0.0
	                 : static_cast<double>(lecteurs_apres) * 1000.0 /
	                       std::max(0.001, T() - static_cast<double>(lecteurs_arm_t0)),
	             static_cast<unsigned long long>(obtain_vus),
	             static_cast<unsigned long long>(obtain_log));
	for (uint32_t i = 0; i < nb_appelants; i++) {
		std::fprintf(stderr, "[a1-obtain-resume] appelant[%u] ou=0x%llx n=%llu\n", i,
		             static_cast<unsigned long long>(appelants[i].ou),
		             static_cast<unsigned long long>(appelants[i].n));
	}
	std::fflush(stderr);
}

const char* NomEtage(ShaderType stage) {
	switch (stage) {
		case ShaderType::Vertex: return "vs";
		case ShaderType::Pixel: return "ps";
		case ShaderType::Compute: return "cs";
		case ShaderType::Mesh: return "ms";
		case ShaderType::Local: return "ls";
		case ShaderType::TessellationControl: return "hs";
		case ShaderType::TessellationEvaluation: return "ds";
		default: return "?";
	}
}

bool Recouvre(uint64_t addr, uint64_t taille) {
	return taille != 0 && addr != 0 && addr < EcranFin && EcranDebut < addr + taille;
}

}   // namespace A1Trace

extern "C" int Aps5A1On(void) {
	static const int on = [] {
		const char* v = std::getenv("APS5_A1_TRACE");
		const char* w = std::getenv("APS5_A2_TRACE");
		std::fprintf(stderr, "[a1-trace] sonde A1=%s A2=%s\n", v ? v : "(null)", w ? w : "(null)");
		std::fflush(stderr);
		if ((v == nullptr || v[0] != '1') && (w == nullptr || w[0] != '1')) { return 0; }
		if ((v == nullptr || v[0] != '1') && w != nullptr && w[0] == '1') {
			A1Trace::EcranDebut = 0x2609d4000ull;
			A1Trace::EcranFin   = 0x260ac0000ull;
			A1Trace::Cible      = 0x2609d4004ull;
			A1Trace::PlageNom   = "a2";
		}
		if (const char* lo = std::getenv("APS5_TRACE_LO")) {
			A1Trace::EcranDebut = std::strtoull(lo, nullptr, 16);
		}
		if (const char* hi = std::getenv("APS5_TRACE_HI")) {
			A1Trace::EcranFin = std::strtoull(hi, nullptr, 16);
		}
		std::fprintf(stderr, "[a1-trace] actif plage=%s %llx-%llx cible=%llx\n", A1Trace::PlageNom,
		             static_cast<unsigned long long>(A1Trace::EcranDebut),
		             static_cast<unsigned long long>(A1Trace::EcranFin),
		             static_cast<unsigned long long>(A1Trace::Cible));
		std::fflush(stderr);
		std::atexit([] {
			std::lock_guard<std::mutex> lk(A1Trace::g_etat.verrou);
			A1Trace::Resume_locked();
		});
		return 1;
	}();
	return on;
}

// Journalise une commande (draw ou dispatch) : pour chaque etage, les bindings de tampon
// lies EN ECRITURE dont l'intervalle recouvre 0x248f84000..0x248f88000.
extern "C" void Aps5A1NoteOp(const char* op, uint32_t indexed, uint32_t mesh, uint64_t count0,
                             uint64_t count1, uint64_t count2, uint64_t offset0,
                             const Aps5A1StageRef* stages, uint32_t stage_count) {
	if (Aps5A1On() == 0 || stages == nullptr) { return; }
	using namespace A1Trace;
	std::lock_guard<std::mutex> lk(g_etat.verrou);
	++g_etat.ops;
	if (std::strncmp(op, "dispatch", 8) == 0) {
		++g_etat.dispatchs;
	} else {
		++g_etat.draws;
	}
	for (uint32_t s = 0; s < stage_count && s < 4; ++s) {
		const auto* runtime = static_cast<const ShaderStageRuntime*>(stages[s].runtime);
		const auto* prepared = static_cast<const PreparedBindings*>(stages[s].bindings);
		if (runtime == nullptr || prepared == nullptr || !*runtime) { continue; }
		const auto& info = runtime->module->info;
		const auto  st   = static_cast<uint32_t>(info.stage);
		const Spirv* sp  = nullptr;
		if (const auto it = g_spirv.find(info.shader_hash); it != g_spirv.end()) { sp = &it->second; }
		// --- tampons lies en ecriture ---
		for (uint32_t i = 0; i < prepared->buffer_sources.size(); ++i) {
			const auto& src = prepared->buffer_sources[i];
			if (!Recouvre(src.address, src.size)) { continue; }
			const ShaderRecompiler::IR::BufferResource* meta = nullptr;
			for (const auto& buffer: info.info.buffers) {
				if (buffer.descriptor_index == i) { meta = &buffer; break; }
			}
			const uint32_t ecrit_isa   = meta != nullptr && meta->written ? 1u : 0u;
			const uint32_t ecrit_spirv = sp != nullptr && i < sp->ecrit.size() ? sp->ecrit[i] : 0u;
			if (ecrit_isa == 0 && ecrit_spirv == 0) { continue; }   // lie en lecture seule
			++g_etat.binds_ecr;
			if (!Arme() || lignes_binds >= PlafondBinds) { continue; }
			++g_etat.lignes;
			++g_etat.binds_log;
			++lignes_binds;
			if (tid_gpu == 0) { tid_gpu = static_cast<unsigned long>(GetCurrentThreadId()); }
			const uint64_t recouvre = std::min(src.address + src.size, EcranFin) -
			                          std::max(src.address, EcranDebut);
			const uint32_t binding =
			    ShaderRecompiler::IR::NativeBinding(static_cast<ShaderType>(st),
			                                        ShaderRecompiler::IR::DescriptorBindingKind::Buffers) +
			    i;
			std::fprintf(stderr,
			             "[a1-bind] n=%u op=%s mesh=%u indexe=%u cpt=%llux%llux%llu off0=%llu "
			             "stage=%s shader=%016llx set=0 binding=%u kind=tampon idx=%u vaddr=%llx "
			             "taille=%llx recouvre=%llx off=%llx ecrit_isa=%u ecrit_spirv=%u dyn=%u "
			             "atome=%u t=%.1f ms\n",
			             g_etat.lignes, op, mesh, indexed,
			             static_cast<unsigned long long>(count0),
			             static_cast<unsigned long long>(count1),
			             static_cast<unsigned long long>(count2),
			             static_cast<unsigned long long>(offset0), NomEtage(static_cast<ShaderType>(st)),
			             static_cast<unsigned long long>(info.shader_hash), binding, i,
			             static_cast<unsigned long long>(src.address),
			             static_cast<unsigned long long>(src.size),
			             static_cast<unsigned long long>(recouvre),
			             static_cast<unsigned long long>(src.address - EcranDebut), ecrit_isa,
			             ecrit_spirv, sp != nullptr ? sp->dyn : 0u, sp != nullptr ? sp->atomes : 0u, T());
			std::fflush(stderr);
		}
		// --- images de stockage liees en ecriture (OpImageWrite), meme recouvrement ---
		for (uint32_t i = 0; i < info.info.images.size() && i < prepared->images.size(); ++i) {
			const auto& resource = info.info.images[i];
			if (resource.resource_class != ShaderRecompiler::IR::ImageResourceClass::Storage ||
			    resource.heap || !resource.written) {
				continue;
			}
			const auto kind_opt = ShaderRecompiler::IR::DescriptorBindingForImage(resource);
			if (!kind_opt.has_value()) { continue; }
			const uint64_t binding = ShaderRecompiler::IR::NativeBinding(
			    static_cast<ShaderType>(st), *kind_opt);
			const uint64_t cle = (binding << 32) | resource.descriptor_index;
			if (sp == nullptr || sp->images.find(cle) == sp->images.end()) { continue; }
			const auto& texture = prepared->images[i];
			if (!Recouvre(texture.desc.info.data.address, texture.desc.info.data.size)) { continue; }
			++g_etat.binds_ecr;
			if (!Arme() || lignes_binds >= PlafondBinds) { continue; }
			++g_etat.lignes;
			++g_etat.binds_log;
			++lignes_binds;
			if (tid_gpu == 0) { tid_gpu = static_cast<unsigned long>(GetCurrentThreadId()); }
			const auto&  plage = texture.desc.info.data;
			const uint64_t recouvre = std::min(plage.address + plage.size, EcranFin) -
			                          std::max(plage.address, EcranDebut);
			std::fprintf(stderr,
			             "[a1-bind] n=%u op=%s mesh=%u indexe=%u cpt=%llux%llux%llu off0=%llu "
			             "stage=%s shader=%016llx set=0 binding=%llu kind=image idx=%u vaddr=%llx "
			             "taille=%llx recouvre=%llx off=%llx ecrit_isa=1 ecrit_spirv=1 dyn=0 "
			             "atome=0 t=%.1f ms\n",
			             g_etat.lignes, op, mesh, indexed,
			             static_cast<unsigned long long>(count0),
			             static_cast<unsigned long long>(count1),
			             static_cast<unsigned long long>(count2),
			             static_cast<unsigned long long>(offset0), NomEtage(static_cast<ShaderType>(st)),
			             static_cast<unsigned long long>(info.shader_hash),
			             static_cast<unsigned long long>(binding), resource.descriptor_index,
			             static_cast<unsigned long long>(plage.address),
			             static_cast<unsigned long long>(plage.size),
			             static_cast<unsigned long long>(recouvre),
			             static_cast<unsigned long long>(plage.address - EcranDebut), T());
			std::fflush(stderr);
		}
	}
	if (g_etat.lignes >= Plafond) { Resume_locked(); }
}

// Un lecteur de la page 0x248f87000 (donc de 0x248f87004). `pile` est deja formatee
// (module+offset) par l appelant, qui seul a le contexte Windows.
extern "C" void Aps5A1NoteReader(uint64_t addr, uint64_t rip, const char* pile) {
	if (Aps5A1On() == 0) { return; }
	using namespace A1Trace;
	std::lock_guard<std::mutex> lk(g_etat.verrou);
	++g_etat.lecteurs;
	if (Arme()) {
		if (lecteurs_arm_t0 == 0) { lecteurs_arm_t0 = static_cast<uint64_t>(T()); }
		++lecteurs_apres;
	}
	if (!Arme() || lignes_lecteurs >= PlafondLecteurs) { return; }
	++g_etat.lignes;
	++g_etat.lecteurs_log;
	++lignes_lecteurs;
	std::fprintf(stderr, "[a1-lecteur] n=%u adresse=%llx rip=%llx pile=%s t=%.1f ms\n", g_etat.lignes,
	             static_cast<unsigned long long>(addr), static_cast<unsigned long long>(rip),
	             pile != nullptr ? pile : "?", T());
	std::fflush(stderr);
}

// [a1-obtain] ObtainBuffer(is_written) sur une de nos plages : qui l appelle.
// La pile reelle est prise par RtlCaptureStackBackTrace (frame 0 = ObtainBuffer, 1 = son
// appelant, 2 = le suivant) : insensible aux inlining, contrairement a __builtin_return_address.
extern "C" void Aps5A1NoteObtain(uint64_t vaddr, uint64_t taille) {
	if (Aps5A1On() == 0) { return; }
	using namespace A1Trace;
	void*  frames[8] {};
	USHORT nf = RtlCaptureStackBackTrace(1, 6, frames, nullptr);
	char   f0[128] {};
	char   f1[128] {};
	char   f2[128] {};
	ModOffset(nf > 0 ? frames[0] : nullptr, f0, sizeof(f0));
	ModOffset(nf > 1 ? frames[1] : nullptr, f1, sizeof(f1));
	ModOffset(nf > 2 ? frames[2] : nullptr, f2, sizeof(f2));
	std::lock_guard<std::mutex> lk(g_etat.verrou);
	++obtain_vus;
	BumpAppelant(nf > 1 ? reinterpret_cast<uint64_t>(frames[1]) : 0ull);
	if (!Arme() || lignes_obtain >= PlafondObtain) { return; }
	++lignes_obtain;
	++g_etat.lignes;
	++obtain_log;
	const unsigned long tid = static_cast<unsigned long>(GetCurrentThreadId());
	std::fprintf(stderr,
	             "[a1-obtain] n=%u vaddr=%llx taille=%llx pile=%s <- %s <- %s fil=%lu%s t=%.1f s\n",
	             g_etat.lignes, static_cast<unsigned long long>(vaddr),
	             static_cast<unsigned long long>(taille), f0, f1, f2, tid,
	             (tid_gpu != 0 && tid == tid_gpu) ? "(gpu)" : "(cpu)", Secs());
	std::fflush(stderr);
	if (lignes_obtain >= PlafondObtain) { Resume_locked(); }
}

// [a1-sale] ecriture GPU-sale recouvrant la page de la cible. `source` vient du thread_local
// pose par l appelant, `ou` est le module+offset de l appelant immediat.
extern "C" void Aps5A1NoteSale(uint64_t vaddr, uint64_t size, const char* source,
                                const char* ou) {
	if (Aps5A1On() == 0) { return; }
	using namespace A1Trace;
	std::lock_guard<std::mutex> lk(g_etat.verrou);
	++sale_vus;
	BumpSrc(source != nullptr ? source : "autre");
	if (!Arme() || lignes_sale >= PlafondSale) { return; }
	++lignes_sale;
	++g_etat.lignes;
	++sale_log;
	const unsigned long tid = static_cast<unsigned long>(GetCurrentThreadId());
	std::fprintf(stderr,
	             "[a1-sale] n=%u source=%s vaddr=%llx taille=%llx ou=%s fil=%lu%s t=%.1f s\n",
	             g_etat.lignes, source != nullptr ? source : "?", 
	             static_cast<unsigned long long>(vaddr),
	             static_cast<unsigned long long>(size), ou != nullptr ? ou : "?",
	             tid, (tid_gpu != 0 && tid == tid_gpu) ? "(gpu)" : "(cpu)", Secs());
	std::fflush(stderr);
	if (lignes_sale >= PlafondSale) { Resume_locked(); }
}

// Analyse du SPIR-V traduit : OpStore / OpCopyMemory / OpImageWrite atteignant la variable
// globale decoree (DescriptorSet=0, Binding=NativeBinding(etage, Buffers)) pour l element
// `descriptor_index` de son tableau. Voir RAPPORT-A1-TRACE.md (methode + faux positifs).
extern "C" void Aps5A1ScanSpirv(uint64_t shader_hash, uint32_t stage, const uint32_t* words,
                                uint64_t word_count, const void* compiled_info) {
	if (Aps5A1On() == 0 || words == nullptr || word_count < 8 ||
	    compiled_info == nullptr) {
		return;
	}
	using namespace A1Trace;
	const auto& info = *static_cast<const ShaderRecompiler::IR::CompiledShaderInfo*>(compiled_info);
	constexpr uint32_t OpDecorate = 71, OpVariable = 59, OpConstant = 43;
	constexpr uint32_t OpAccessChain = 65, OpInBoundsAccessChain = 66, OpPtrAccessChain = 67;
	constexpr uint32_t OpStore = 62, OpCopyMemory = 63, OpLoad = 61, OpImageWrite = 99;
	constexpr uint32_t DecorationBinding = 33, DecorationDescriptorSet = 34;
	const uint32_t buf_binding = ShaderRecompiler::IR::NativeBinding(
	    static_cast<ShaderType>(stage), ShaderRecompiler::IR::DescriptorBindingKind::Buffers);
	std::lock_guard<std::mutex> lk(g_etat.verrou);
	if (g_spirv.find(shader_hash) != g_spirv.end()) { return; }
	Spirv      sp;
	sp.buffers = static_cast<uint32_t>(info.bindings.descriptor_counts[static_cast<size_t>(
	    ShaderRecompiler::IR::DescriptorBindingKind::Buffers)]);
	sp.ecrit.assign(sp.buffers, 0);
	// passe 1 : decorations, constantes entieres, variables
	std::unordered_map<uint32_t, uint32_t> set_of, bind_of, var_binding;
	std::unordered_map<uint32_t, int64_t>  consts;
	uint32_t                               buf_var = 0;
	for (uint64_t i = 5; i < word_count;) {
		const uint32_t wc  = words[i] >> 16u;
		const uint32_t op  = words[i] & 0xffffu;
		if (wc == 0 || i + wc > word_count) { break; }
		const uint32_t* w = words + i;
		if (op == OpDecorate && wc >= 4) {
			if (w[2] == DecorationDescriptorSet) { set_of[w[1]] = w[3]; }
			if (w[2] == DecorationBinding) { bind_of[w[1]] = w[3]; }
		} else if (op == OpConstant && wc >= 4) {
			consts[w[2]] = static_cast<int64_t>(static_cast<int32_t>(w[3]));
			if (wc >= 5) { consts[w[2]] = static_cast<int64_t>((static_cast<uint64_t>(w[4]) << 32) | w[3]); }
		} else if (op == OpVariable && wc >= 4) {
			const auto b = bind_of.find(w[2]);
			if (b != bind_of.end() && (set_of.find(w[2]) == set_of.end() || set_of[w[2]] == 0)) {
				var_binding[w[2]] = b->second;
				if (b->second == buf_binding) { buf_var = w[2]; }
			}
		}
		i += wc;
	}
	// passe 2 : chaines et ecritures
	std::unordered_map<uint32_t, int>    derive;      // id -> descriptor_index (-1 = dynamique)
	std::unordered_map<uint32_t, uint64_t> img_ptr;   // id -> (binding<<32|element)
	std::unordered_map<uint32_t, uint64_t> img_val;   // id -> idem, apres OpLoad
	for (uint64_t i = 5; i < word_count;) {
		const uint32_t wc = words[i] >> 16u;
		const uint32_t op = words[i] & 0xffffu;
		if (wc == 0 || i + wc > word_count) { break; }
		const uint32_t* w = words + i;
		if ((op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain) && wc >= 5) {
			const uint32_t res  = w[2];
			const uint32_t base = w[3];
			const uint32_t premier = op == OpPtrAccessChain && wc >= 6 ? w[5] : w[4];
			if (buf_var != 0 && base == buf_var) {
				const auto c = consts.find(premier);
				const int  idx = c != consts.end() ? static_cast<int>(c->second) : -1;
				if (idx < 0) { sp.dyn = 1; }
				derive[res] = idx;
			} else if (const auto d = derive.find(base); d != derive.end()) {
				derive[res] = d->second;
			} else if (const auto vb = var_binding.find(base); vb != var_binding.end()) {
				const auto c = consts.find(premier);
				const uint64_t elem = c != consts.end() ? static_cast<uint64_t>(c->second) : 0xffffffffull;
				img_ptr[res] = (static_cast<uint64_t>(vb->second) << 32) | elem;
			} else if (const auto ip = img_ptr.find(base); ip != img_ptr.end()) {
				img_ptr[res] = ip->second;
			}
		} else if (op == OpLoad && wc >= 4) {
			if (const auto ip = img_ptr.find(w[3]); ip != img_ptr.end()) { img_val[w[2]] = ip->second; }
		} else if ((op == OpStore || op == OpCopyMemory) && wc >= 3) {
			if (const auto d = derive.find(w[1]); d != derive.end()) {
				if (d->second >= 0 && static_cast<uint32_t>(d->second) < sp.ecrit.size()) {
					sp.ecrit[static_cast<uint32_t>(d->second)] = 1;
				} else {
					sp.dyn = 1;
				}
			} else if (buf_var != 0 && w[1] == buf_var) {
				sp.dyn = 1;
			}
		} else if (op == OpImageWrite && wc >= 4) {
			if (const auto iv = img_val.find(w[1]); iv != img_val.end()) { sp.images[iv->second] = 1; }
		} else if (op >= 227 && op <= 247) {
			if (const auto d = derive.find(wc >= 4 ? w[3] : 0); d != derive.end()) { ++sp.atomes; }
		}
		i += wc;
	}
	for (const auto& buffer: info.info.buffers) {
		if (buffer.descriptor_index != UINT32_MAX && buffer.written &&
		    buffer.descriptor_index < 64) {
			sp.ecrit_isa |= uint64_t {1} << buffer.descriptor_index;
		}
	}
	uint64_t masque = 0;
	for (uint32_t i = 0; i < sp.ecrit.size() && i < 64; ++i) {
		if (sp.ecrit[i] != 0) { masque |= uint64_t {1} << i; }
	}
	++g_etat.shaders;
	const bool ecart = masque != sp.ecrit_isa;
	if (ecart) { ++g_etat.ecarts; }
	if (g_etat.lignes < Plafond && g_etat.lignes_spirv < PlafondSpirv) {
		++g_etat.lignes;
		++g_etat.lignes_spirv;
		std::fprintf(stderr,
		             "[a1-spirv] shader=%016llx stage=%s buffers=%u ecrit_isa=%016llx "
		             "ecrit_spirv=%016llx ecart=%u dyn=%u atomes=%u images=%zu\n",
		             static_cast<unsigned long long>(shader_hash), NomEtage(static_cast<ShaderType>(stage)),
		             sp.buffers, static_cast<unsigned long long>(sp.ecrit_isa),
		             static_cast<unsigned long long>(masque), ecart ? 1u : 0u, sp.dyn, sp.atomes,
		             sp.images.size());
		std::fflush(stderr);
	}
	g_spirv.emplace(shader_hash, std::move(sp));
}


void BufferCache::ReadMemory(uint64_t vaddr, uint64_t size, bool is_write, bool guest_fault) {
	if (!GuestGpu::IsGpuThread() && CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported buffer readback from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	// [a1-trace] lecteur direct de 0x248f87004 (sans faute de garde) : le chemin fautif est
	// journalise par Faults.cpp, ici on couvre les lectures d une page deja deprotegee.
	if (!guest_fault && Aps5A1On() != 0 && vaddr <= A1Trace::Cible &&
	    A1Trace::Cible < vaddr + size) {
		Aps5A1NoteReader(vaddr, 0, "read-memory(direct)");
	}
	if (!GuestGpu::IsGpuThread()) {
		ReadMemoryAsync(vaddr, size, is_write, guest_fault);
		return;
	}
	m_scheduler.Context().GetGpu().SendUrgentCommandSync([this, vaddr, size, is_write, guest_fault] {
		if (is_write && !IsRegionRegistered(vaddr, size)) {
			return;
		}
		if (TryGuestReadFromFeedback(vaddr, size, is_write)) {
			return;
		}
		auto&      buffer    = m_slot_buffers[FindBuffer(vaddr, size)];
		const auto read_size = guest_fault ? ReadAheadSize(buffer, vaddr, size) : size;

		const auto pages_begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
		const auto pages_end   = Common::AlignUp(vaddr + read_size, TRACKER_PAGE_SIZE);
		// [rb-owner-gpu] levier 45 : meme ligne [rb-owner] pour une lecture invitee faite SUR le fil GPU
		// (chemin synchrone, site 26 de la page 0x248f87000), plus le dernier tick d'ecriture GPU de la
		// plage et le tick courant : dit quel tampon couvre la page et si le GPU l'a ecrite recemment.
		if (guest_fault && !is_write && Aps5TuneGet(45) != 0) {
			Aps5RbOwnerNote(pages_begin, vaddr, size);
			static std::atomic<uint64_t> s_gpu_rb {0};
			const auto n = s_gpu_rb.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 20 || (n % 500) == 0) {
				std::fprintf(stderr,
				             "[rb-owner-gpu] n=%llu vaddr=%llx lu=%llx ecrit_tick=%llu tick=%llu soumis=%llu modifie=%d\n",
				             static_cast<unsigned long long>(n), static_cast<unsigned long long>(vaddr),
				             static_cast<unsigned long long>(read_size),
				             static_cast<unsigned long long>(m_write_ticks.Latest(pages_begin, pages_end)),
				             static_cast<unsigned long long>(m_scheduler.CurrentTick()),
				             static_cast<unsigned long long>(m_scheduler.SubmittedTick()),
				             m_gpu_modified_ranges.Intersects(pages_begin, pages_end - pages_begin) ? 1 : 0);
				std::fflush(stderr);
			}
		}
		if (const auto inflight = InFlightReadbackTick(pages_begin, pages_end); inflight != 0) {
			{
				Common::WaitSiteScope wait_site(4);   // [wait-site] levier 44
				m_scheduler.Wait(inflight);
				m_scheduler.WaitPriorityOperations(inflight);
			}
			std::erase_if(m_inflight_readbacks, [inflight](const InFlightReadback& readback) {
				return readback.tick <= inflight;
			});
			NoteInflightReadback(false, 0, 0);   // [A3 axe3 / fb-local]
		}
		// [s26] + [rb-cas] chemin SYNCHRONE (fil GPU, faute de lecture invitee) : etat de la page
		// juste avant le telechargement, puis fermeture du chrono apres la copie.
		if (guest_fault && !is_write) {
			Aps5S26Note(vaddr, read_size, pages_begin);
			if (Aps5RbCasOn()) {
				const uint64_t tp  = m_write_ticks.Latest(pages_begin, pages_end);
				const uint64_t sub = m_scheduler.SubmittedTick();
				const uint64_t fin = m_scheduler.GetMasterSemaphore().KnownGpuTick();
				t_rb_cas    = (tp == 0) ? 4 : (tp >= sub ? 1 : (tp > fin ? 2 : 3));
				t_rb_cas_t0 = Aps5RbFdNowUs();
			}
		}
		t_dl_wait_site = t_rb_caller != 0 ? t_rb_caller : 21;   // [wait-site] lecture CPU d une donnee ecrite par le GPU
		const bool downloaded = DownloadBufferMemory<false>(buffer, vaddr, read_size);
		t_dl_wait_site = 2;
		Aps5RbCasClose(t_rb_cas, t_rb_cas_t0, false);
		if (downloaded ||
		    !m_gpu_modified_ranges.Intersects(pages_begin, pages_end - pages_begin)) {
			m_memory_tracker.UnmarkRegionAsGpuModified(vaddr, read_size);
		}
		if (is_write) {
			m_memory_tracker.MarkRegionAsCpuModified(vaddr, size);
		}
	}, false);
}

static bool RbWindowOn();                 // [rb-window] defini plus bas
// [guest-stale] levier APS5_GUEST_STALE (0 par defaut, Claude 08/12). Piles des taches du jeu (relais 047) :
// 37-43 % du temps actif des BPE JobWorkerThread dans HandleHostFault -> ReadMemoryAsync -> MasterSemaphore::Wait.
// Idee des ports d Ocarina (NX2navi wb_lazy, Fritchii 5.8) : une lecture CPU de donnees ecrites par le GPU ne
// fait plus attendre la carte. A 1 : le telechargement est enregistre comme avant (publication differee a la fin
// du tick, WriteBacking), mais la page est rendue lisible TOUT DE SUITE avec la copie hote actuelle (perimee) ;
// la valeur fraiche arrive dans la copie hote quand le GPU a fini. Risque : scintillement ponctuel.
static int GuestStaleMode() {
	static const int mode = [] { const char* v = std::getenv("APS5_GUEST_STALE"); return v != nullptr ? std::atoi(v) : 0; }();
	return mode;
}
static bool GuestStaleOn() { return GuestStaleMode() == 1; }
// [guest-stale v2] mode 2 : on ne sert sans attente QUE si les seules ecritures GPU non recopiees sur la page sont
// des ecritures EN ATTENTE (m_pending_writes : travail traduit mais pas encore engage, donc pas execute) et que
// toute ecriture deja engagee sur la page a deja ete recopiee (g_page_saved >= son tick). C est ce que lirait une
// PS5 : la memoire telle qu elle est. Au CommitWriteTicks, les pages servies ainsi sont reprotegees (NoteGpuWrites).
static std::mutex                             g_gst2_lock;
static std::unordered_map<uint64_t, uint64_t> g_page_saved;   // page -> dernier tick recopie
static std::unordered_map<uint64_t, uint8_t>  g_stale_pages;  // pages servies en mode 2, a reproteger
static void GuestStaleNote() {
	static std::atomic<uint64_t> s_n {0};
	const auto n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((n & 0xfffu) == 0u) { std::fprintf(stderr, "[guest-stale] lectures servies sans attente=%llu\n", static_cast<unsigned long long>(n)); }
}
static void RbWindowNote(uint64_t bytes);

// BEGIN readback-link
// [readback-link] (Claude 20/12) levier ARCHSTONE_READBACK_LINK=1, 0 par defaut = strictement inerte.
// Regle pure (testee hors jeu par Archstone-Essais/outils-claude/test-readback-link.cpp) : une lecture CPU ne
// prend la file de copie, qui n'attend QUE la derniere ecriture GPU de la plage (pas le tick ouvert), que si
// cette ecriture est connue, deja soumise, sans copie en vol ni ecriture en attente sur la plage. Au moindre
// doute : ancien chemin complet. Fresh() refuse toute valeur perimee : une ecriture plus recente que celle liee
// au depart invalide la lecture (ReleaseReadback laisse alors les pages protegees).
namespace ReadbackLink {
inline bool On() {
	static const bool on = [] {
		const char* value = std::getenv("ARCHSTONE_READBACK_LINK");
		return value != nullptr && std::atoi(value) != 0;
	}();
	return on;
}
struct Query {
	bool     written       = false;   // la plage est marquee GPU-modifiee
	bool     unknown       = false;   // ecriture traduite mais tick inconnu, ou ecriture en attente
	bool     inflight      = false;   // une relecture recouvre deja la plage (copie pas finie)
	uint64_t needed        = 0;       // derniere ecriture GPU liee (tick)
	uint64_t needed_c      = 0;       // idem sur la file asynchrone (0 = aucune)
	uint64_t submitted     = 0;       // dernier tick soumis
	uint64_t current       = 0;       // tick ouvert
};
inline bool Queue(const Query& q) {
	if (!q.written || q.unknown || q.inflight) return false;
	if (q.needed == UINT64_MAX || q.needed_c == UINT64_MAX) return false;
	if (q.needed > q.submitted) return false;
	if (q.needed_c != 0 && q.needed_c >= q.current) return false;
	return true;
}
inline size_t SlotLimit(bool on, bool pace, size_t total) { return (on || pace) ? total : 8; }
inline bool Fresh(uint64_t linked, uint64_t latest_now) { return latest_now != UINT64_MAX && latest_now <= linked; }
}   // namespace ReadbackLink
// END readback-link
static thread_local uint64_t t_link_needed = 0;   // [readback-link] ecriture liee de la lecture en cours (fil du jeu)
static std::atomic<uint64_t> g_link_refus_inflight {0};
static std::atomic<uint64_t> g_link_perime {0};
static std::atomic<uint64_t> g_link_ok {0};
static void ReadbackLinkNote(bool perime) {
	const auto n = (perime ? g_link_perime : g_link_ok).fetch_add(1, std::memory_order_relaxed) + 1;
	if (perime || (n % 4096) == 1) {
		std::fprintf(stderr, "[readback-link] liees=%llu perimees_refusees=%llu refus_copie_en_vol=%llu\n",
		             static_cast<unsigned long long>(g_link_ok.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(g_link_perime.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(g_link_refus_inflight.load(std::memory_order_relaxed)));
	}
}

static bool RbNarrowOn();            // [rb-narrow] definis plus bas
static void RbNarrowNote(int issue);
// [rb-ticket] (Claude 14/12) levier APS5_RB_TICKET, 0 = strictement inerte. Ecart verifie avec ArchGPU
// (ref-65433d2 BeginGuestReadback : la page deja dans une lecture en vol rend le MEME ticket ; le lecteur
// n'attend que la copie). Chez nous la 2e lecture attendait la soumission puis la fin GPU de `recorded`
// (tick OUVERT) : rb-lazy + MasterSemaphore::Wait + WaitPriorityOperations. A 1 : si TOUTES les lectures en
// vol qui recouvrent les pages demandees sont des copies de la file de readback, on attend seulement leurs
// drapeaux `published` (WriteBacking fait), puis un aller-retour retire ces entrees et deprotege via
// ReleaseReadback (qui refuse si une nouvelle ecriture GPU est apparue : la faute repasse alors par le chemin
// normal). Toute entree Download ou pace (published nul) -> chemin d'origine.
static bool RbTicketOn() {
	static const bool on = [] {
		if (CommandScheduler::AcbMode() != 0) return true;   // [acb-q]
		const char* value = std::getenv("APS5_RB_TICKET");
		return value != nullptr && std::atoi(value) != 0;
	}();
	return on;
}
static void RbTicketNote(int issue, uint64_t us) {   // 0 = ticket partage, 1 = refus (entree sans published)
	static std::atomic<uint64_t> s_n[2] {};
	static std::atomic<uint64_t> s_us {0};
	static std::atomic<uint64_t> s_us_max {0};
	s_n[issue].fetch_add(1, std::memory_order_relaxed);
	if (issue == 0) {
		s_us.fetch_add(us, std::memory_order_relaxed);
		uint64_t prev = s_us_max.load(std::memory_order_relaxed);
		while (us > prev && !s_us_max.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
		}
	}
	const auto partages = s_n[0].load(std::memory_order_relaxed);
	const auto total    = partages + s_n[1].load(std::memory_order_relaxed);
	if ((total % 500) == 0) {
		std::fprintf(stderr, "[rb-ticket] tentatives=%llu partages=%llu refus=%llu us_moy=%llu us_max=%llu\n",
		             static_cast<unsigned long long>(total), static_cast<unsigned long long>(partages),
		             static_cast<unsigned long long>(total - partages),
		             static_cast<unsigned long long>(partages ? s_us.load(std::memory_order_relaxed) / partages : 0),
		             static_cast<unsigned long long>(s_us_max.load(std::memory_order_relaxed)));
		std::fflush(stderr);
	}
}
// [rb-t] v2 : ticks soumis non finis devant `tick` (au plus 32), leur duree GPU et leur composition.
void BufferCache::Aps5RbTDevant(int chemin, uint64_t tick, uint64_t known) {
	uint64_t n = 0, ex = 0, mx = 0, ad = 0, sd = 0;
	const uint64_t first = (tick > known + 33) ? tick - 32 : known + 1;
	for (uint64_t t = first; t < tick; t++) {
		uint64_t s = 0, b = 0, e = 0;
		n++;
		if (m_scheduler.Aps5RbTTickSpan(t, &s, &b, &e) == 2) {
			const uint64_t d = e > b ? (e - b) / 1000 : 0;
			ex += d;
			mx = std::max(mx, d);
		}
		uint32_t a = 0, o = 0;
		(void)Aps5RbTCompo(t, &a, &o);
		ad += a;
		sd += o;
	}
	uint32_t   aa = 0, ao = 0;
	const bool connu = Aps5RbTCompo(tick, &aa, &ao);
	RbT::NoteDevant(chemin, n, ex, mx, ad, sd, connu, aa, ao);
}

void BufferCache::ReadMemoryAsync(uint64_t vaddr, uint64_t size, bool is_write, bool guest_fault) {
	const ArchDiagnostics::LongWait readbackTime("readback");
	auto&             gpu         = m_scheduler.Context().GetGpu();
	uint64_t          tick        = 0;
	uint64_t          read_size   = size;
	uint64_t          pages_begin = 0;
	uint64_t          pages_end   = 0;
	ReadbackQueueRead queue_read;
	const bool        readback_queue = !GuestGpu::IsCommandProcessorThread();
	bool              lazy_used   = false;   // [rb-lazy] pose dans la lambda
	bool              stale_served = false;  // [guest-stale]
	bool              ticket_used  = false;  // [rb-ticket]
	uint64_t          ticket_pb    = 0;
	uint64_t          ticket_pe    = 0;
	std::vector<std::shared_ptr<std::atomic<bool>>> ticket_waits;
	// [rb-false-dep v3] les mesures sont declarees AVANT la lambda : la plage GPU-modifiee doit etre
	// relevee DEDANS, avant que le telechargement et ReleaseReadback ne l'effacent (v2 la relevait
	// apres l'attente -> granule_moy = 0).
	const bool        fd_on     = Aps5RbFdOn() != 0 && size != 0 && size <= 65536;
	uint64_t          fd_t0     = 0;
	uint64_t          fd_span   = 0;
	uint64_t          fd_gran   = 0;
	uint64_t          fd_soum   = 0;   // chrono 1 : soumission (WaitSubmittedFor + secours)
	uint64_t          fd_gpu    = 0;   // chrono 2 : fin GPU du tick (MasterSemaphore + prio)
	uint64_t          fd_ar     = 0;   // chrono 3 : aller-retour SendUrgentCommandSync
	int               fd_ar_n   = 0;   // nombre d'allers-retours reellement chronometres
	// [a3-issues] issue de CET aller-retour : posee dans la lambda, chronometree autour de l'appel.
	const uint64_t    iss_t0    = fd_on ? Aps5RbFdNowUs() : 0;
	int               fd_issue  = 5;   // 5 = inconnu (aucune branche prise : ne devrait pas arriver)
	if (fd_on) {
		// [A3 dl-i v4] fenetre (i) : la vue invite est-elle seulement lisible ICI, avant l'attente ?
		// C'est la mesure qui documente le refus a 100 % de la v3 (garde = page.NoAccess).
		Aps5RbFdSnapProbe(reinterpret_cast<const void*>(vaddr), size);
	}
	const bool     rbt      = Aps5RbTOn();   // [rb-t] piste D2, inerte a 0
	const uint64_t rbt_t0   = rbt ? Aps5RbTNowNs() : 0;
	uint64_t       rbt_a1   = 0;
	uint64_t       rbt_soum = 0;
	// [A3 axe3 / fb-local] levier 19 : l'invite tranche SEULE. Si le miroir publie par le fil de
	// commande couvre la lecture, les octets sont copies ici (meme slot, meme offset que la branche
	// (b)) et AUCUN aller-retour n'est emis. A 0 : un test de slot, rien d'autre, et le chemin
	// ci-dessous est strictement celui d'avant.
	if (Aps5TuneGet(19) != 0) {
		const uint64_t fb_t0 = Aps5RbFdNowUs();
		const int      issue = TryGuestReadFromFeedbackLocal(vaddr, size, is_write);
		Aps5RbFbNote(issue, Aps5RbFdNowUs() - fb_t0);
		if (issue == 0) {
			return;   // pas d'aller-retour, pas d'attente : rien a compter dans [a3-issues]
		}
	}
	if (Aps5GpuPaceOn()) {   // [gpu-pace] publie sans bloquer les copies deja terminees
		PacePublishReady();
	}
	gpu.SendUrgentCommandSync([&] {
		if (guest_fault && Aps5FrameTrace::EnCapture()) {   // [relecture] les octets lus sont-ils vraiment ecrits par la carte ? bit 62 : 8 octets, bit 61 : 32, bit 60 : 256
			uint64_t v = vaddr;
			if (m_gpu_modified_ranges.Intersects(vaddr, 8)) { v |= uint64_t {1} << 62u; }
			if (m_gpu_modified_ranges.Intersects(vaddr, 32)) { v |= uint64_t {1} << 61u; }
			if (m_gpu_modified_ranges.Intersects(Common::AlignDown(vaddr, 256), 256)) { v |= uint64_t {1} << 60u; }
			APS5_FT_E(73, v);
			m_gpu_modified_ranges.ForEachInRange(Common::AlignDown(vaddr, TRACKER_PAGE_SIZE), TRACKER_PAGE_SIZE, [&](uint64_t a, uint64_t b) { APS5_FT_E(74, a | ((b - a) << 44u)); });
		}
		if (Aps5GpuPaceOn()) {   // [gpu-pace] fil de commande : retire les lectures publiees de la liste en vol
			PaceSweep();
		}
		if (is_write && !IsRegionRegistered(vaddr, size)) {
			if (fd_on) { fd_issue = 0; }
			return;
		}
		if (TryGuestReadFromFeedback(vaddr, size, is_write)) {
			if (fd_on) { fd_issue = 1; }
			return;
		}
		if (guest_fault && !is_write && readback_queue && RbTicketOn()) {   // [rb-ticket]
			const uint64_t nb  = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
			const uint64_t ne  = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
			bool           any = false;
			bool           all = true;
			for (const auto& readback: m_inflight_readbacks) {
				if (readback.begin < ne && nb < readback.end) {
					any = true;
					if (!readback.published) {
						all = false;
						break;
					}
					if (std::find(ticket_waits.begin(), ticket_waits.end(), readback.published) == ticket_waits.end()) {
						ticket_waits.push_back(readback.published);
					}
				}
			}
			if (any && all) {
				ticket_used = true;
				ticket_pb   = nb;
				ticket_pe   = ne;
				return;
			}
			ticket_waits.clear();
			if (any) {
				RbTicketNote(1, 0);
			}
		}
		auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
		read_size    = guest_fault ? ReadAheadSize(buffer, vaddr, size) : size;
		pages_begin  = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
		pages_end    = Common::AlignUp(vaddr + read_size, TRACKER_PAGE_SIZE);
		uint64_t read_begin = vaddr;   // [rb-window]
		bool     windowed   = false;
		if (guest_fault && !is_write && RbWindowOn()) {
			constexpr uint64_t WindowSize = 512 * 1024;
			const uint64_t     aligned    = Common::AlignDown(vaddr, WindowSize);
			const uint64_t     wb         = std::max(aligned, buffer.CpuAddress());
			const uint64_t     we         = std::min(aligned + WindowSize, buffer.CpuAddress() + buffer.Size());
			bool               ok         = we > wb && !m_texture_cache.IsRegionGpuModified(wb, we - wb);
			for (const auto& [pending, bytes]: m_pending_writes) {
				if (pending < we && wb < pending + bytes) {
					ok = false;
				}
			}
			if (ok) {
				uint64_t lo = UINT64_MAX;
				uint64_t hi = 0;
				m_gpu_modified_ranges.ForEachInRange(wb, we - wb, [&](uint64_t first, uint64_t last) {
					lo = std::min(lo, std::max(first, wb));
					hi = std::max(hi, std::min(last, we));
				});
				for (const auto& readback: m_inflight_readbacks) {
					if (readback.begin < we && wb < readback.end) {
						lo = std::min(lo, std::max(readback.begin, wb));
						hi = std::max(hi, std::min(readback.end, we));
					}
				}
				if (lo != UINT64_MAX && hi > lo) {
					const uint64_t new_begin = std::min(Common::AlignDown(lo, TRACKER_PAGE_SIZE), pages_begin);
					const uint64_t new_end   = std::max(Common::AlignUp(hi, TRACKER_PAGE_SIZE), pages_end);
					if (new_begin < pages_begin || new_end > pages_end) {
						read_begin  = std::max(new_begin, buffer.CpuAddress());
						read_size   = std::min(new_end, buffer.CpuAddress() + buffer.Size()) - read_begin;
						pages_begin = Common::AlignDown(read_begin, TRACKER_PAGE_SIZE);
						pages_end   = Common::AlignUp(read_begin + read_size, TRACKER_PAGE_SIZE);
						windowed    = true;
						RbWindowNote(pages_end - pages_begin);
					}
				}
			}
		}
		tick         = InFlightReadbackTick(pages_begin, pages_end);
		// [rb-cas] levier APS5_RB_CAS=1 : la page fautive a-t-elle ete ecrite par le GPU dans le
		// tick courant non soumis (A), un tick soumis non termine (B), un tick deja termine (C),
		// ou jamais (D) ? + us cumules de l attente qui suit, et file de copie vs Download.
		if (Aps5RbCasOn()) {
			const uint64_t tp  = m_write_ticks.Latest(pages_begin, pages_end);
			const uint64_t sub = m_scheduler.SubmittedTick();
			const uint64_t fin = m_scheduler.GetMasterSemaphore().KnownGpuTick();
			t_rb_cas    = (tp == 0) ? 4 : (tp >= sub ? 1 : (tp > fin ? 2 : 3));
			t_rb_cas_t0 = Aps5RbFdNowUs();
		}
		NoteReadbackWait(pages_begin, pages_end, false,
		                 m_write_ticks.Latest(pages_begin, pages_end) >= m_scheduler.CurrentTick());
		// [rb-false-dep v3] la vraie dependance : la plus large plage GPU-modifiee qui recouvre la
		// lecture, relevee ICI (elle est encore marquee).
		if (fd_on) {
			m_gpu_modified_ranges.ForEachInRange(pages_begin, pages_end - pages_begin,
			                                     [&](uint64_t first, uint64_t last) {
				                                     fd_gran = std::max<uint64_t>(fd_gran, last - first);
			                                     });
		}
		// [A3 dl-i v4] fenetre (i) : empreinte de la plage de pages, prise AVANT que le
		// telechargement ne consomme les plages GPU-modifiees (CollectDownloadCopies) et avant la
		// publication. Les copies GPU publiees seront rapprochees de cette empreinte.
		if (fd_on) {
			(void)Aps5RbFdSnapTake(pages_begin, pages_end - pages_begin);
		}
		const bool guest_read = guest_fault && !is_write;
		// [gpu-pace] la page est ecrite par un tick que la carte n'a pas fini : pas d'attente, la page devient
		// lisible avec l'ancienne valeur et la copie part sur la file de copie (publiee a la fin du tick).
		// Une copie pace encore en vol sur ces pages (tampon reecrit a chaque image) ne bloque pas : la nouvelle
		// copie sera publiee apres elle (ordre des needed).
		if (guest_read && readback_queue && !windowed && Aps5GpuPaceOn() &&
		    (tick == 0 || PaceOnlyInflight(pages_begin, pages_end)) &&
		    PaceTryServe(buffer, pages_begin, pages_end)) {
			stale_served = true;
			return;
		}
		if (GuestStaleMode() == 2 && guest_read && tick == 0 && !windowed &&
		    !m_texture_cache.IsRegionGpuModified(pages_begin, pages_end - pages_begin)) {   // [guest-stale v2]
			bool any = false;
			bool ok  = true;
			m_gpu_modified_ranges.ForEachInRange(pages_begin, pages_end - pages_begin, [&](uint64_t first, uint64_t last) {
				const uint64_t a = std::max(first, pages_begin);
				const uint64_t b = std::min(last, pages_end);
				if (a >= b) return;
				any          = true;
				bool covered = false;
				for (const auto& [pv, pb]: m_pending_writes) {
					if (pv <= a && b <= pv + pb) { covered = true; break; }
				}
				if (!covered) ok = false;
			});
			if (any && ok) {
				std::lock_guard lock(g_gst2_lock);
				for (uint64_t page = pages_begin; ok && page < pages_end; page += TRACKER_PAGE_SIZE) {
					const uint64_t committed = m_write_ticks.MaxIgnoringGaps(page, page + TRACKER_PAGE_SIZE);
					if (committed == 0) continue;
					const auto found = g_page_saved.find(page);
					if (found == g_page_saved.end() || found->second < committed) ok = false;
				}
				if (ok) {
					for (uint64_t page = pages_begin; page < pages_end; page += TRACKER_PAGE_SIZE) g_stale_pages[page] = 1;
				}
			}
			if (any && ok) {
				m_memory_tracker.UnmarkRegionAsGpuModified(pages_begin, pages_end - pages_begin);
				stale_served = true;
				GuestStaleNote();
				return;
			}
		}
		// [rb-attrib] s26 : premier defaut sur une page -> une ligne qui nomme le tampon proprietaire.
		if (guest_read && Aps5TuneGet(45) != 0) { Aps5RbOwnerNote(pages_begin, vaddr, size); }
		// [rb-narrow] levier APS5_RB_NARROW=1 (0 = strictement inerte) : quand la file de copie est
		// refusee sur la plage ELARGIE par ReadAheadSize (jusqu'a 256 Kio), on la retente sur les seules
		// pages de la demande, comme ArchGPU (BeginGuestReadback : InflightWriteTick(page_begin, page_end)).
		// Memes gardes que la file (ecritures soumises, aucune ecriture en attente, aucun readback en vol) :
		// les pages voisines restent GPU-modifiees et seront servies par une faute ulterieure.
		const auto rb_narrow_try = [&]() -> bool {
			if (!guest_read || !readback_queue || windowed || !RbNarrowOn()) {
				return false;
			}
			const uint64_t nb = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
			const uint64_t ne = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
			if (nb == pages_begin && ne == pages_end) {
				RbNarrowNote(0);   // rien de plus etroit : la page demandee elle-meme n'est pas prete
				return false;
			}
			if (InFlightReadbackTick(nb, ne) != 0) {
				RbNarrowNote(1);
				return false;
			}
			const uint64_t cb = std::max(nb, buffer.CpuAddress());
			const uint64_t ce = std::min(ne, buffer.CpuAddress() + buffer.Size());
			if (ce <= cb || !StartReadbackQueueRead(buffer, cb, ce - cb, nb, ne, queue_read, false)) {
				RbNarrowNote(2);
				return false;
			}
			pages_begin = nb;
			pages_end   = ne;
			read_size   = ce - vaddr;
			RbNarrowNote(3);
			return true;
		};
		if (guest_read && tick == 0 && m_scheduler.AcbOpen() &&   // [acb-q] l'ecrivain est dans le tick async ouvert : l'envoyer
		    m_write_ticks.MaxIgnoringGaps(pages_begin, pages_end) == m_scheduler.CurrentTick()) {
			m_scheduler.Flush();
		}
		if (tick == 0 && readback_queue && !windowed &&
		    (Aps5RbCasChemin(true), StartReadbackQueueRead(buffer, vaddr, read_size, pages_begin, pages_end, queue_read,
		                            guest_read))) {
			tick = queue_read.recorded;
		} else if (rb_narrow_try()) {
			tick = queue_read.recorded;
		} else if ((Aps5RbCasChemin(false), DownloadBufferMemory<true>(buffer, read_begin, read_size, pages_begin, pages_end,
		                                       is_write))) {
			const auto recorded = m_scheduler.CurrentTick();
			m_inflight_readbacks.push_back({pages_begin, pages_end, recorded});
			NoteInflightReadback(true, pages_begin, pages_end);   // [A3 axe3 / fb-local]
			tick = std::max(tick, recorded);
		}
		if (guest_read && t_rb_caller == 26) {
			Aps5S26Note(vaddr, size, pages_begin);   // [s26] levier APS5_S26_TRACE, inerte a 0
		}
		if (guest_read) {
			NoteGuestReadPages(pages_begin, pages_end);
		}
		if (tick == 0) {
			if (fd_on) { fd_issue = 2; }
			ReleaseReadback(vaddr, size, pages_begin, pages_end, 0, is_write);
			return;
		}
		// [a3-issues] (d) le tick est deja soumis : l'attente qui suit est un simple Wait, pas un drain ;
		// (e) il faut attendre/drainer pour que le GPU ecrive ce que le CPU va lire.
		if (fd_on) { fd_issue = (tick < m_scheduler.CurrentTick()) ? 3 : 4; }
		if (GuestStaleOn() && guest_read && queue_read.slot == nullptr) {   // [guest-stale]
			const uint64_t done = m_scheduler.GetMasterSemaphore().KnownGpuTick();
			std::erase_if(m_inflight_readbacks, [done](const InFlightReadback& r) { return r.tick <= done; });
			NoteInflightReadback(false, 0, 0);
			m_memory_tracker.UnmarkRegionAsGpuModified(pages_begin, pages_end - pages_begin);
			stale_served = true;
			GuestStaleNote();
			return;
		}
		if (queue_read.slot == nullptr && tick >= m_scheduler.CurrentTick()) {
			Aps5SubmitWhySet(9);   // [submit-why] readback CPU d un buffer ecrit par le GPU
			Aps5ReadbackNote(pages_begin, pages_end, m_write_ticks.Latest(pages_begin, pages_end));   // [readback-trace]
			// rb-lazy=1 : pas de Flush ici. On compte un attendeur ; le fil de commande soumettra
			// quand il n aura plus rien a faire, et le fil appelant attendra ce tick borne.
			if (Aps5TuneGet(10) != 0) {
				m_scheduler.BeginReadbackWait(tick);
				lazy_used = true;
				return;
			}
			// ceil-noreadback=1 : plus de Flush() synchrone ; le CPU peut lire des donnees perimees.
			// rb-fast=1 : refus du flush si l ecriture GPU demandee est DEJA SOUMISE
			// (tick <= SubmittedTick, strictement) : on attend ce tick, on ne draine pas la frame.
			if (Aps5TuneGet(8) != 0 && tick <= m_scheduler.SubmittedTick()) {
				static std::atomic<uint64_t> s_rbfast_evites {0};
				const auto evites = s_rbfast_evites.fetch_add(1, std::memory_order_relaxed) + 1;
				if ((evites % 300) == 1) {
					std::fprintf(stderr,
					             "[rb-fast] flush_evites=%llu tick=%llu submitted=%llu (attente bornee, pas de drain)\n",
					             static_cast<unsigned long long>(evites), static_cast<unsigned long long>(tick),
					             static_cast<unsigned long long>(m_scheduler.SubmittedTick()));
				}
				if (Aps5TuneGet(6) == 0) {
					{
						Common::WaitSiteScope wait_site(5);   // [wait-site] levier 44
						m_scheduler.Wait(tick);
					}
				}
			} else if (Aps5TuneGet(6) == 0) {
				m_scheduler.Flush();
			}
		}
	}, false);
	if (rbt) { rbt_a1 = Aps5RbTNowNs(); }   // [rb-t] fin du 1er aller-retour
	// [a3-issues] l'aller-retour est termine : on range son issue et son cout.
	if (fd_on) { Aps5RbFdIssue(fd_issue, Aps5RbFdNowUs() - iss_t0); }
	if (ticket_used) {   // [rb-ticket] attendre seulement la copie en vol, hors de l'aller-retour
		const auto t0 = std::chrono::steady_clock::now();
		for (const auto& published: ticket_waits) {
			published->wait(false, std::memory_order_acquire);
		}
		const uint64_t attendu = static_cast<uint64_t>(
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		gpu.SendUrgentCommandSync([&] {
			std::erase_if(m_inflight_readbacks, [&](const InFlightReadback& readback) {
				return readback.published && readback.published->load(std::memory_order_acquire) &&
				       std::find(ticket_waits.begin(), ticket_waits.end(), readback.published) != ticket_waits.end();
			});
			NoteInflightReadback(false, 0, 0);   // [A3 axe3 / fb-local]
			ReleaseReadback(vaddr, size, ticket_pb, ticket_pe, 0, false);
		}, false, 3);
		RbTicketNote(0, attendu);
		return;
	}
	if (stale_served) {   // [guest-stale] pas d attente : la copie fraiche sera publiee a la fin du tick
		return;
	}
	if (tick == 0) {
		return;
	}
	// [A3 dl-i v4] question "cette attente a-t-elle transfere quelque chose de neuf" : repondue
	// par Aps5RbFdDownloadCompare, qui compare la copie GPU a l'empreinte prise AVANT le
	// telechargement (fenetre (i)). Ici on ne garde que les chronos.
	if (fd_on) {
		fd_t0   = Aps5RbFdNowUs();
		fd_span = pages_end - pages_begin;
	}
	if (lazy_used) {   // [rb-lazy] attente bornee de la soumission naturelle
		g_aps5_lazy_attentes.fetch_add(1, std::memory_order_relaxed);
		// [rb-attrib v2] l attribution est faite APRES l attente, pour avoir les us reels.
		const uint64_t limite_us = static_cast<uint64_t>(std::max(Aps5TuneGet(11), 0));
		// attente reveillee a la soumission (plus de sleep periodique)
		const auto     t0 = std::chrono::steady_clock::now();
		{
			Common::WaitSiteScope wait_site(6);   // [wait-site] levier 44
			m_scheduler.WaitSubmittedFor(tick, limite_us);
		}
		const uint64_t attendu = static_cast<uint64_t>(
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		g_aps5_lazy_us_sum.fetch_add(attendu, std::memory_order_relaxed);
		RbV2::Faute(pages_begin, read_size, tick, m_scheduler.CurrentTick(), m_scheduler.SubmittedTick(), attendu);
		if (!guest_fault && RbV2::Arme()) {
			void* bt[3] = {};
			RtlCaptureStackBackTrace(2, 3, bt, nullptr);
			RbV2::AppelantNote(size, read_size, bt);
		}
		// [rb-attrib v2] un evenement mesure : site (t_rb_caller), page de tete, us, appelant.
		if (Aps5TuneGet(45) != 0) {
			void*    bt[6]    = {};
			uint64_t appelant = 0;
			if (RtlCaptureStackBackTrace(1, 6, bt, nullptr) >= 2 && bt[1] != nullptr) {
				appelant = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bt[1]));
			}
			Aps5RbAttribNote(t_rb_caller, pages_begin, attendu, appelant);
		}
		::Aps5PhaseProf::AddNanos(::Aps5PhaseProf::Phase::kRbLazy, attendu * 1000);   // [phase-prof] (f) rb-lazy
		fd_soum += attendu;   // [rb-false-dep] chrono 1
		{
			uint64_t precedent = g_aps5_lazy_us_max.load(std::memory_order_relaxed);
			while (attendu > precedent &&
			       !g_aps5_lazy_us_max.compare_exchange_weak(precedent, attendu, std::memory_order_relaxed)) {
			}
		}
		if (m_scheduler.SubmittedTick() < tick) {   // secours : soumission forcee, comportement d origine
			g_aps5_lazy_secours.fetch_add(1, std::memory_order_relaxed);
			const uint64_t sec_t0 = fd_on ? Aps5RbFdNowUs() : 0;
			gpu.SendUrgentCommandSync([&] {
				if (tick >= m_scheduler.CurrentTick()) { m_scheduler.Flush(); }
			}, false, 2);   // [rb-false-dep] cause 2 = secours
			fd_soum += fd_on ? (Aps5RbFdNowUs() - sec_t0) : 0;
		}
		m_scheduler.EndReadbackWait();
	}
	uint64_t rbt_known = 0;
	if (rbt) {   // [rb-t] le tick est soumis (ou l'etait deja) ; v2 : tick GPU connu a cet instant
		rbt_soum = Aps5RbTNowNs();
		m_scheduler.GetMasterSemaphore().Refresh();
		rbt_known = m_scheduler.GetMasterSemaphore().KnownGpuTick();
	}
	Aps5RbCasClose(t_rb_cas, t_rb_cas_t0, queue_read.slot != nullptr);
	if (queue_read.slot != nullptr) {
		FinishReadbackQueueRead(queue_read);
		const uint64_t ar_t0 = fd_on ? Aps5RbFdNowUs() : 0;   // [rb-false-dep] chrono 3
		const ArchDiagnostics::LongWait lw_urgent_rt("urgent_rt");   // [pause-ring]
		gpu.SendUrgentCommandSync([&] {
			const auto own = std::find_if(m_inflight_readbacks.begin(), m_inflight_readbacks.end(),
			                              [&](const InFlightReadback& readback) {
				                              return readback.begin == pages_begin &&
				                                     readback.end == pages_end &&
				                                     readback.tick == queue_read.recorded;
			                              });
			if (own != m_inflight_readbacks.end()) {
				m_inflight_readbacks.erase(own);
			}
			NoteInflightReadback(false, 0, 0);   // [A3 axe3 / fb-local]
			if (ReadbackLink::On() && t_link_needed != 0) {   // [readback-link] ecriture plus recente que la liee ?
				ReadbackLinkNote(!ReadbackLink::Fresh(t_link_needed, m_write_ticks.Latest(pages_begin, pages_end)));
				t_link_needed = 0;
			}
			ReleaseReadback(vaddr, size, pages_begin, pages_end, 0, is_write);
			if (!queue_read.followers.empty()) {
				const auto& followers = queue_read.followers;
				std::vector<uint64_t> pages;
				pages.reserve(followers.size());
				for (const auto& follower: followers) {
					pages.push_back(follower.page);
				}
				std::sort(pages.begin(), pages.end());
				std::erase_if(m_inflight_readbacks, [&](const InFlightReadback& readback) {
					return readback.tick == queue_read.recorded &&
					       readback.end - readback.begin == TRACKER_PAGE_SIZE &&
					       std::binary_search(pages.begin(), pages.end(), readback.begin);
				});
				NoteInflightReadback(false, 0, 0);   // [A3 axe3 / fb-local]
				for (const auto& follower: followers) {
					if (InFlightReadbackTick(follower.page, follower.page + TRACKER_PAGE_SIZE) == 0 &&
					    !m_gpu_modified_ranges.Intersects(follower.page, TRACKER_PAGE_SIZE)) {
						m_memory_tracker.UnmarkRegionAsGpuModified(follower.page, TRACKER_PAGE_SIZE);
					}
				}
			}
		}, false, 3);   // [rb-false-dep] cause 3 = file de readback
		fd_ar += fd_on ? (Aps5RbFdNowUs() - ar_t0) : 0;
		fd_ar_n += fd_on ? 1 : 0;
		if (rbt) {   // [rb-t] chemin file de relecture
			uint64_t   sub = 0, gb = 0, ge = 0;
			const int  g   = m_scheduler.Aps5RbTTickSpan(tick, &sub, &gb, &ge);
			Aps5RbTDevant(1, tick, rbt_known);
			RbT::Note(1, g, sub, gb, ge, rbt_t0, rbt_a1, rbt_soum, t_rbt_fence, t_rbt_prio, t_rbt_wb, Aps5RbTNowNs());
		}
	} else {
		const uint64_t gpu_t0 = fd_on ? Aps5RbFdNowUs() : 0;   // [rb-false-dep] chrono 2
		m_scheduler.GetMasterSemaphore().Wait(tick);
		const uint64_t rbt_gpu = rbt ? Aps5RbTNowNs() : 0;   // [rb-t] le fil voit le tick fini
		if (Aps5GpuPaceOn()) {   // [gpu-pace] ordre de publication
			PacePublishUpTo(tick);
		}
		// [A3 axe1 / rr-local] l'invite revendique la publication : s'il gagne, il fait lui-meme
		// l'invalidation + WriteBacking et publie done. La deprotection et la comptabilite
		// (m_inflight_readbacks, m_ticks d'ecriture) restent au fil de commande : c'est lui qui les
		// possede, donc l'aller-retour urgent est conserve tel quel (sa part est mesuree).
		if (Aps5RbRrOn() != 0) {
			(void)TryPublishReadbackLocally(tick, pages_begin, pages_end);
			const uint64_t wpo_t0 = Aps5RbFdNowUs();
			m_scheduler.WaitPriorityOperations(tick);
			Aps5RbRrWaitPrio(Aps5RbFdNowUs() - wpo_t0);
		} else {
			m_scheduler.WaitPriorityOperations(tick);
		}
		fd_gpu += fd_on ? (Aps5RbFdNowUs() - gpu_t0) : 0;
		const uint64_t rbt_prio = rbt ? Aps5RbTNowNs() : 0;   // [rb-t]
		const uint64_t ar2_t0 = fd_on ? Aps5RbFdNowUs() : 0;   // [rb-false-dep] chrono 3
		const ArchDiagnostics::LongWait lw_urgent_rt2("urgent_rt2");   // [pause-ring]
		gpu.SendUrgentCommandSync(
		    [&] { ReleaseReadback(vaddr, size, pages_begin, pages_end, tick, is_write); }, false,
		    1);   // [rb-false-dep] cause 1 = attente de readback
		fd_ar += fd_on ? (Aps5RbFdNowUs() - ar2_t0) : 0;
		fd_ar_n += fd_on ? 1 : 0;
		if (rbt) {   // [rb-t] chemin direct
			uint64_t   sub = 0, gb = 0, ge = 0;
			const int  g   = m_scheduler.Aps5RbTTickSpan(tick, &sub, &gb, &ge);
			Aps5RbTDevant(0, tick, rbt_known);
			RbT::Note(0, g, sub, gb, ge, rbt_t0, rbt_a1, rbt_soum, rbt_gpu, rbt_prio, rbt_prio, Aps5RbTNowNs());
		}
	}
	if (fd_on) {
		const uint64_t fd_us = Aps5RbFdNowUs() - fd_t0;
		// read_size (et non size) : la taille REELLE telechargee, readahead compris. v2 passait
		// size, qui vaut 1 sur une faute de lecture d'un octet -> lues_moy = 1 o.
		Aps5RbFdNote(read_size, fd_span, fd_gran, fd_us, fd_soum, fd_gpu, fd_ar, fd_ar_n);
	}
}

void BufferCache::NoteGuestReadPages(uint64_t pages_begin, uint64_t pages_end) {
	const auto read = ++m_guest_reads;
	for (auto page = pages_begin; page < pages_end; page += TRACKER_PAGE_SIZE) {
		auto found = std::ranges::find(m_guest_read_pages, page, &GuestReadPage::page);
		if (found == m_guest_read_pages.end()) {
			if (m_guest_read_pages.size() >= MaxGuestReadPages) {
				found = std::ranges::min_element(m_guest_read_pages, {}, &GuestReadPage::read);
			} else {
				found = m_guest_read_pages.emplace(m_guest_read_pages.end());
			}
			found->page = page;
		}
		found->read = read;
	}
}

// [acb-q] lectures du jeu : quoi 0 = decision de la file de copie (v = 0 servie, 1..4 = motif de refus),
// 1 = attente us (tick graphique), 2 = attente us (tick async, double le rendu), 3 = idem avec ecriture anterieure.
static void AcbLecture(int quoi, uint64_t v) {
	if (CommandScheduler::AcbMode() == 0) return;
	static std::atomic<uint64_t> s_n[5] {}, s_us[4] {}, s_c[4] {}, s_next {0};
	if (quoi == 0) {
		s_n[v].fetch_add(1, std::memory_order_relaxed);
		return;
	}
	s_c[quoi].fetch_add(1, std::memory_order_relaxed);
	s_us[quoi].fetch_add(v, std::memory_order_relaxed);
	const uint64_t now  = Aps5RbTNowNs();
	uint64_t       next = s_next.load(std::memory_order_relaxed);
	if (now < next || !s_next.compare_exchange_strong(next, now + 5'000'000'000ull) || next == 0) return;
	uint64_t n[5], c[4], u[4];
	for (int i = 0; i < 5; i++) n[i] = s_n[i].exchange(0);
	for (int i = 0; i < 4; i++) { c[i] = s_c[i].exchange(0); u[i] = s_us[i].exchange(0); }
	const auto m = [&](int i) { return c[i] ? double(u[i]) / double(c[i]) : 0.0; };
	std::fprintf(stderr,
	             "[acb-q-lect] servies=%llu refus(rien=%llu inconnu=%llu non_soumis=%llu tick_ouvert=%llu) attente_us: graphique=%.0f/%llu "
	             "async=%.0f/%llu async_prior=%.0f/%llu\n",
	             (unsigned long long)n[0], (unsigned long long)n[1], (unsigned long long)n[2], (unsigned long long)n[3],
	             (unsigned long long)n[4], m(1), (unsigned long long)c[1], m(2), (unsigned long long)c[2], m(3), (unsigned long long)c[3]);
	std::fflush(stderr);
}

static std::mutex g_pace_queue_mutex;   // [gpu-pace] file de copie soumise depuis plusieurs fils si levier actif

// [acb-q-long] classes : 0 = deja fini, 1 = ecriture graphique, 2 = tick BDA graphique seul (portee inconnue),
// 3 = ecriture graphique + tick BDA plus recent, 4 = async
static void AcbLong(int classe, uint64_t page, uint64_t us) {
	struct Acc { uint64_t n = 0, us = 0, n_long = 0, us_long = 0; };
	static std::mutex m;
	static Acc a[5];
	static std::unordered_map<uint64_t, std::pair<uint32_t, uint64_t>> pages;
	static uint64_t next = 0;
	std::lock_guard lock(m);
	auto& c = a[classe];
	c.n++;
	c.us += us;
	if (us > 2000) {
		c.n_long++;
		c.us_long += us;
		auto& p = pages[(page & ~0xffffull) | static_cast<uint64_t>(classe)];
		p.first++;
		p.second += us;
	}
	const uint64_t now = Aps5RbTNowNs();
	if (now < next) return;
	const bool premier = next == 0;
	next = now + 10'000'000'000ull;
	if (premier) return;
	std::fprintf(stderr, "[acb-q-long] 10s");
	static const char* const noms[5] = {"fini", "ecr_gfx", "bda_gfx", "ecr+bda", "async"};
	for (int i = 0; i < 5; i++) {
		std::fprintf(stderr, " %s=%llu/%.0fus long=%llu/%.1fms |", noms[i], (unsigned long long)a[i].n, a[i].n ? double(a[i].us) / double(a[i].n) : 0.0,
		             (unsigned long long)a[i].n_long, a[i].n_long ? double(a[i].us_long) / double(a[i].n_long) / 1000.0 : 0.0);
		a[i] = {};
	}
	std::vector<std::pair<uint64_t, std::pair<uint32_t, uint64_t>>> tri(pages.begin(), pages.end());
	std::sort(tri.begin(), tri.end(), [](const auto& x, const auto& y) { return x.second.second > y.second.second; });
	std::fprintf(stderr, " top(64K:classe n ms)");
	for (size_t i = 0; i < tri.size() && i < 8; i++) {
		std::fprintf(stderr, " %llx:%d %u %.1f", (unsigned long long)(tri[i].first & ~0xffffull), int(tri[i].first & 7), tri[i].second.first, double(tri[i].second.second) / 1000.0);
	}
	std::fprintf(stderr, "\n");
	std::fflush(stderr);
	pages.clear();
}

void BufferCache::AcbSubmitCopy(const ReadbackQueue& queue, uint64_t needed, uint64_t needed_c) {
	const auto command = queue.command;
	const std::array<vk::Semaphore, 2> semaphores {m_scheduler.GetMasterSemaphore().Handle(), m_scheduler.AcbSemaphore()};
	const std::array<uint64_t, 2>      values {needed, needed_c};   // [acb-q] 2e attente : tick de la file async
	const std::array<vk::PipelineStageFlags, 2> wait_stages {vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer};
	const uint32_t                  wait_count = needed_c != 0 ? 2 : 1;
	vk::TimelineSemaphoreSubmitInfo timeline {};
	timeline.waitSemaphoreValueCount = wait_count;
	timeline.pWaitSemaphoreValues    = values.data();
	vk::SubmitInfo submit {};
	submit.pNext              = &timeline;
	submit.waitSemaphoreCount = wait_count;
	submit.pWaitSemaphores    = semaphores.data();
	submit.pWaitDstStageMask  = wait_stages.data();
	submit.commandBufferCount = 1;
	submit.pCommandBuffers    = &command;
	std::unique_lock<std::mutex> pace_queue_lock(g_pace_queue_mutex, std::defer_lock);   // [gpu-pace]
	pace_queue_lock.lock();   // [nuit] toujours : plusieurs fils du jeu peuvent soumettre
	if (m_graphics.readback_queue.submit(1, &submit, queue.fence) != vk::Result::eSuccess) {
		EXIT("BufferCache: readback queue submission failed\n");
	}
	if (pace_queue_lock.owns_lock()) {
		pace_queue_lock.unlock();
	}
}

// [nuit] enregistrement de la copie : appele par le fil d'execution, ou par le fil du jeu qui attend la relecture.
void BufferCache::RecordReadbackCopy(ReadbackQueueSlot* slot, const ReadbackQueueRead& read) {
	auto&      queue   = slot->queue;
	const auto command = queue.command;
	(void)command.reset({});
	vk::CommandBufferBeginInfo begin_info {};
	begin_info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
	(void)command.begin(&begin_info);
	command.copyBuffer(slot->source, queue.staging->Handle(),
	                   static_cast<uint32_t>(read.copies.size()), read.copies.data());
	for (const auto& follower: read.followers) {
		command.copyBuffer(follower.source, queue.staging->Handle(),
		                   static_cast<uint32_t>(follower.copies.size()), follower.copies.data());
	}
	vk::BufferMemoryBarrier after {};
	after.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask       = vk::AccessFlagBits::eHostRead;
	after.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	after.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	after.buffer              = queue.staging->Handle();
	after.offset              = 0;
	after.size                = read.total_size;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
	                        {}, 0, nullptr, 1, &after, 0, nullptr);
	(void)command.end();
}

bool BufferCache::StartReadbackQueueRead(const Buffer& buffer, uint64_t vaddr, uint64_t size,
                                         uint64_t pages_begin, uint64_t pages_end,
                                         ReadbackQueueRead& read, bool followers) {
	if (!m_graphics.readback_queue || m_device_address_pending) {
		return false;
	}
	const bool acb      = m_scheduler.AcbSemaphore() != nullptr;   // [acb-q]
	uint64_t   needed_c = 0;                                       // [acb-q] tick attendu sur la file async
	if (acb && m_scheduler.AcbIsTick(m_device_address_tick)) { needed_c = m_device_address_tick; }
	uint64_t needed  = needed_c != 0 ? 0 : m_device_address_tick;
	bool     unknown = false;
	bool     written = false;
	m_gpu_modified_ranges.ForEachInRange(pages_begin, pages_end - pages_begin, [&](uint64_t start,
	                                                                              uint64_t end) {
		const auto latest = m_write_ticks.Latest(start, end);
		unknown |= latest == UINT64_MAX;
		if (acb) {
			m_write_ticks.ForEach(start, end, [&](uint64_t tick) {
				auto& target = m_scheduler.AcbIsTick(tick) ? needed_c : needed;
				target       = std::max(target, tick);
			});
		} else {
			needed = std::max(needed, latest);
		}
		written = true;
		for (const auto& [pending, bytes]: m_pending_writes) {
			unknown |= pending < end && start < pending + bytes;
		}
	});
	if (acb) {   // [acb-q-long]
		const uint64_t fini = m_scheduler.GetMasterSemaphore().KnownGpuTick();
		const uint64_t bda  = m_scheduler.AcbIsTick(m_device_address_tick) ? 0 : m_device_address_tick;
		uint64_t       ecr  = 0;
		m_gpu_modified_ranges.ForEachInRange(pages_begin, pages_end - pages_begin, [&](uint64_t start, uint64_t end) {
			m_write_ticks.ForEach(start, end, [&](uint64_t tick) { if (!m_scheduler.AcbIsTick(tick)) { ecr = std::max(ecr, tick); } });
		});
		read.page   = pages_begin;
		read.classe = std::max(needed, needed_c) <= fini ? 0 : needed <= fini ? 4 : ecr <= fini ? 2 : bda > ecr ? 3 : 1;
	}
	if (needed_c != 0 && m_scheduler.GetMasterSemaphore().IsFree(needed_c)) {
		needed   = std::max(needed, needed_c);
		needed_c = 0;
	}
	AcbLecture(0, !written ? 1 : unknown ? 2 : needed > m_scheduler.SubmittedTick() ? 3 : needed_c >= m_scheduler.CurrentTick() ? 4 : 0);
	if (!written || unknown || needed > m_scheduler.SubmittedTick() || needed_c >= m_scheduler.CurrentTick()) {
		return false;
	}
	if (ReadbackLink::On()) {   // [readback-link] garde supplementaire, jamais plus permissive que l'origine
		const ReadbackLink::Query link {written, unknown, InFlightReadbackTick(pages_begin, pages_end) != 0, needed,
		                                needed_c, m_scheduler.SubmittedTick(), m_scheduler.CurrentTick()};
		if (!ReadbackLink::Queue(link)) {
			g_link_refus_inflight.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		t_link_needed = std::max(needed, needed_c);
	}
	if (needed_c != 0) {
		followers  = false;
		read.acb   = needed_c > needed;
		read.prior = m_scheduler.NewestPendingGuestOperation(pages_begin, pages_end - pages_begin, 0);
	}
	ReadbackQueueSlot* slot = nullptr;
	const size_t       slot_limit = ReadbackLink::SlotLimit(ReadbackLink::On(), Aps5GpuPaceOn(), m_readback_slots.size());   // [gpu-pace] 8 = origine ; [readback-link] 16
	for (size_t i = 0; i < slot_limit; i++) {
		auto& candidate = m_readback_slots[i];
		if (!candidate.busy.load(std::memory_order_acquire)) {
			slot = &candidate;
			break;
		}
	}
	if (slot == nullptr) {
		return false;
	}
	read.copies.clear();
	read.followers.clear();
	read.total_size = 0;
	CollectDownloadCopies(buffer, vaddr, size, read.copies, read.total_size);
	if (read.copies.empty()) {
		return false;
	}
	if (followers) {
		std::erase_if(m_guest_read_pages, [&](const GuestReadPage& entry) {
			return entry.read + GuestReadPageLifetime < m_guest_reads;
		});
		for (const auto& entry: m_guest_read_pages) {
			const auto page = entry.page;
			const auto end  = page + TRACKER_PAGE_SIZE;
			if ((page < pages_end && pages_begin < end) ||
			    !m_gpu_modified_ranges.Intersects(page, TRACKER_PAGE_SIZE) ||
			    InFlightReadbackTick(page, end) != 0 ||
			    m_texture_cache.IsRegionGpuModified(page, TRACKER_PAGE_SIZE)) {
				continue;
			}
			const auto* owner = m_page_table.Find(page >> PageTable::kPageBits);
			if (owner == nullptr || !*owner) {
				continue;
			}
			const auto& other = m_slot_buffers[*owner];
			if (!other.IsInBounds(page, TRACKER_PAGE_SIZE)) {
				continue;
			}
			uint64_t latest       = m_device_address_tick;
			bool     page_unknown = false;
			m_gpu_modified_ranges.ForEachInRange(page, TRACKER_PAGE_SIZE,
			                                     [&](uint64_t start, uint64_t finish) {
				                                     const auto tick = m_write_ticks.Latest(start, finish);
				                                     page_unknown |= tick == UINT64_MAX;
				                                     latest = std::max(latest, tick);
				                                     for (const auto& [pending, bytes]: m_pending_writes) {
					                                     page_unknown |=
					                                         pending < finish && start < pending + bytes;
				                                     }
			                                     });
			if (page_unknown || latest > m_scheduler.SubmittedTick() ||
			    (latest > needed && !m_scheduler.IsFree(latest))) {
				continue;
			}
			auto& follower = read.followers.emplace_back();
			CollectDownloadCopies(other, page, TRACKER_PAGE_SIZE, follower.copies, read.total_size);
			if (follower.copies.empty()) {
				read.followers.pop_back();
				continue;
			}
			follower.page           = page;
			follower.buffer_address = other.CpuAddress();
			follower.source         = other.Handle();
			needed                  = std::max(needed, latest);
		}
	}
	slot->many   = !read.followers.empty();
	slot->source = buffer.Handle();
	slot->busy.store(true, std::memory_order_release);
	auto& queue  = slot->queue;
	auto& device = m_graphics.device;
	if (!queue.pool) {
		vk::CommandPoolCreateInfo pool_info {};
		pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer |
		                             vk::CommandPoolCreateFlagBits::eTransient;
		pool_info.queueFamilyIndex = m_graphics.readback_family;
		vk::CommandBufferAllocateInfo allocate {};
		allocate.level              = vk::CommandBufferLevel::ePrimary;
		allocate.commandBufferCount = 1;
		vk::FenceCreateInfo fence_info {};
		fence_info.flags = vk::FenceCreateFlagBits::eSignaled;
		if (device.createCommandPool(&pool_info, nullptr, &queue.pool) != vk::Result::eSuccess ||
		    (allocate.commandPool = queue.pool,
		     device.allocateCommandBuffers(&allocate, &queue.command) != vk::Result::eSuccess) ||
		    device.createFence(&fence_info, nullptr, &queue.fence) != vk::Result::eSuccess) {
			EXIT("BufferCache: could not create the readback queue resources\n");
		}
	}
	if (!queue.staging || queue.staging->Size() < read.total_size) {
		queue.staging = std::make_unique<Buffer>(
		    m_graphics, m_scheduler, MemoryUsage::Download, 0,
		    vk::BufferUsageFlagBits::eTransferDst,
		    std::max<uint64_t>(Common::AlignUp(read.total_size, 1024 * 1024), 1024 * 1024));
	}
	(void)device.resetFences(1, &queue.fence);
	read.late_m = needed;
	read.late_c = needed_c;
	if ((Common::g_aps5_nuit.load(std::memory_order_relaxed) & 1) != 0) {   // [nuit] le fil du jeu enregistre et soumet : il attend de toute facon
		read.defer = true;
	} else {
		RecordReadbackCopy(slot, read);
		if (needed_c > m_scheduler.SubmittedTick()) {   // [acb-q] pas encore envoye : le fil du jeu soumettra la copie
			read.late = true;
		} else {
			AcbSubmitCopy(queue, needed, needed_c);
		}
	}
	read.slot           = slot;
	read.buffer_address = buffer.CpuAddress();
	read.needed         = std::max(needed, needed_c);   // [acb-q]
	read.recorded       = m_scheduler.CurrentTick();
	read.published      = std::make_shared<std::atomic<bool>>(false);
	m_inflight_readbacks.push_back({pages_begin, pages_end, read.recorded, read.published});   // [rb-ticket]
	NoteInflightReadback(true, pages_begin, pages_end);   // [A3 axe3 / fb-local]
	if (read.followers.empty()) {
		m_scheduler.DeferPriorityOperation(
		    [published = read.published] { published->wait(false, std::memory_order_acquire); },
		    pages_begin, pages_end - pages_begin);
		return true;
	}
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	ranges.reserve(read.followers.size() + 1);
	ranges.emplace_back(pages_begin, pages_end - pages_begin);
	for (const auto& follower: read.followers) {
		m_inflight_readbacks.push_back({follower.page, follower.page + TRACKER_PAGE_SIZE, read.recorded, read.published});   // [rb-ticket]
		NoteInflightReadback(true, follower.page, follower.page + TRACKER_PAGE_SIZE);   // [A3 axe3 / fb-local]
		ranges.emplace_back(follower.page, TRACKER_PAGE_SIZE);
	}
	m_scheduler.DeferPriorityOperation(
	    [published = read.published] { published->wait(false, std::memory_order_acquire); }, ranges);
	return true;
}

void BufferCache::WaitReadbackQueueCopies(vk::Buffer buffer) {
	if (Aps5GpuPaceOn()) {   // [gpu-pace] une copie pas encore soumise aurait une barriere jamais signalee
		std::lock_guard lock(m_pace_mutex);
		const uint64_t  submitted = m_scheduler.SubmittedTick();
		for (auto& entry: m_pace_pending) {
			if (!entry.submitted && entry.slot->source == buffer && entry.needed <= submitted) {
				PaceSubmitEntryLocked(entry);
			}
		}
	}
	for (auto& slot: m_readback_slots) {
		if (slot.busy.load(std::memory_order_acquire) && (slot.source == buffer || slot.many)) {
			const ArchDiagnostics::LongWait copyTime("copy_fence");
			(void)m_graphics.device.waitForFences(1, &slot.queue.fence, VK_TRUE, UINT64_MAX);
		}
	}
}

void Aps5FauteCarte(vk::Device device, vk::Result result);   // [faute-carte] masterSemaphore.cpp
void BufferCache::FinishReadbackQueueRead(ReadbackQueueRead& read) {
	auto& queue = read.slot->queue;
	const uint64_t acb_t0 = m_scheduler.AcbSemaphore() != nullptr ? Aps5RbTNowNs() : 0;   // [acb-q]
	if (read.defer) {   // [nuit]
		RecordReadbackCopy(read.slot, read);
	}
	if (read.late || read.defer) {
		if (read.late_c != 0) {
			while (!m_scheduler.WaitSubmittedFor(read.late_c, 100'000)) {
			}
		}
		AcbSubmitCopy(queue, read.late_m, read.late_c);
	}
	const auto readResult = [&] {
		const ArchDiagnostics::LongWait fenceTime("readback_fence");
		return m_graphics.device.waitForFences(1, &queue.fence, VK_TRUE, UINT64_MAX);
	}();
	if (const auto r = readResult; r != vk::Result::eSuccess) {
		Aps5FauteCarte(m_graphics.device, r);   // [faute-carte]
		EXIT("BufferCache: readback queue wait failed\n");
	}
	if (Aps5RbTOn()) { t_rbt_fence = Aps5RbTNowNs(); }   // [rb-t]
	if (!read.acb || read.prior != 0) {   // [acb-q] aucune ecriture anterieure en attente sur ces pages : ne pas attendre le rendu
		m_scheduler.WaitPriorityOperations(read.needed);
	}
	if (acb_t0 != 0) { AcbLong(read.classe, read.page, (Aps5RbTNowNs() - acb_t0) / 1000); }
	if (acb_t0 != 0) { AcbLecture(read.acb ? (read.prior != 0 ? 3 : 2) : 1, (Aps5RbTNowNs() - acb_t0) / 1000); }
	if (Aps5RbTOn()) { t_rbt_prio = Aps5RbTNowNs(); }    // [rb-t]
	if (Aps5GpuPaceOn()) {   // [gpu-pace] ordre de publication : les copies servies sans attente <= needed d'abord
		PacePublishUpTo(read.needed);
	}
	queue.staging->Invalidate(0, read.total_size);
	const auto* mapped = queue.staging->Mapped().data();
	for (const auto& copy: read.copies) {
		Libs::LibKernel::Memory::WriteBacking(read.buffer_address + copy.srcOffset,
		                                      mapped + copy.dstOffset, copy.size);
	}
	for (const auto& follower: read.followers) {
		for (const auto& copy: follower.copies) {
			Libs::LibKernel::Memory::WriteBacking(follower.buffer_address + copy.srcOffset,
			                                      mapped + copy.dstOffset, copy.size);
		}
	}
	if (Aps5RbTOn()) { t_rbt_wb = Aps5RbTNowNs(); }      // [rb-t]
	read.slot->busy.store(false, std::memory_order_release);
	read.published->store(true, std::memory_order_release);
	read.published->notify_all();
}

// ============================================================================================================
// [gpu-pace] lecture au rythme de la carte (levier APS5_GPU_PACE, 0 = inerte). Claude 14/12.
// Conception : claude/DERNIER-POINT.md. Fils :
//  - PaceTryServe : fil de commande (dans l'aller-retour urgent de la faute). Enregistre la copie (soumise tout
//    de suite si le tick est deja soumis, sinon plus tard), puis rend les pages lisibles (ancienne valeur).
//  - PacePublishUpTo(t) : n'importe quel fil, seulement quand la carte a FINI t. Publie, par needed croissant,
//    toutes les copies <= t. Appele par le crochet PaceBefore (avant chaque etiquette/EOP/publication du tick t
//    et avant chaque fin de flip) : c'est la garde « rien du tick >= T n'est visible avant les copies <= T ».
//  - PacePublishReady : publication opportuniste sans blocage (fautes suivantes).
//  - PaceSweep : fil de commande, retire de m_inflight_readbacks les lectures publiees.
// Une entree reste dans m_inflight_readbacks (tick = recorded) jusqu'au menage : une ecriture CPU sur ces pages
// passe par l'attente habituelle (WaitPriorityOperations(recorded)), donc APRES la publication.
// ============================================================================================================
namespace {
struct PaceStats {
	std::atomic<uint64_t> servies {0};
	std::atomic<uint64_t> publiees {0};
	std::atomic<uint64_t> garde {0};
	std::atomic<uint64_t> inconnu {0};
	std::atomic<uint64_t> termine {0};
	std::atomic<uint64_t> slot {0};
	std::atomic<uint64_t> bord {0};
	std::atomic<uint64_t> tex {0};
	std::atomic<uint64_t> autre {0};
	std::atomic<uint64_t> differees {0};
	std::atomic<uint64_t> pub_us {0};
	std::atomic<uint64_t> pub_us_max {0};
	std::atomic<uint64_t> octets {0};
};
PaceStats g_pace;
void PaceLog(size_t en_attente) {
	const auto n = g_pace.servies.load(std::memory_order_relaxed);
	if (n != 1 && (n % 1024) != 0) {
		return;
	}
	const auto pub = g_pace.publiees.load(std::memory_order_relaxed);
	std::fprintf(stderr,
	             "[gpu-pace] servies=%llu publiees=%llu en_attente=%zu differees=%llu repli_garde=%llu "
	             "refus(termine=%llu inconnu=%llu slot=%llu bord=%llu tex=%llu autre=%llu) "
	             "ko_moy=%llu attente_pub_us_moy=%llu max=%llu\n",
	             static_cast<unsigned long long>(n), static_cast<unsigned long long>(pub), en_attente,
	             static_cast<unsigned long long>(g_pace.differees.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.garde.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.termine.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.inconnu.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.slot.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.bord.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.tex.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.autre.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_pace.octets.load(std::memory_order_relaxed) / n / 1024),
	             static_cast<unsigned long long>(pub != 0 ? g_pace.pub_us.load(std::memory_order_relaxed) / pub : 0),
	             static_cast<unsigned long long>(g_pace.pub_us_max.load(std::memory_order_relaxed)));
	std::fflush(stderr);
}
}  // namespace

void BufferCache::PaceHookThunk(void* self, uint64_t tick) {
	static_cast<BufferCache*>(self)->PacePublishUpTo(tick);
}

bool BufferCache::PaceTryServe(const Buffer& buffer, uint64_t pages_begin, uint64_t pages_end) {
	if (!m_graphics.readback_queue || m_device_address_pending) {
		g_pace.autre.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	const uint64_t cb = std::max(pages_begin, buffer.CpuAddress());
	const uint64_t ce = std::min(pages_end, buffer.CpuAddress() + buffer.Size());
	// toutes les octets GPU-modifies des pages doivent etre dans CE tampon : sinon la page ne pourrait pas etre
	// rendue lisible (chemin d'origine).
	if (ce <= cb || (cb > pages_begin && m_gpu_modified_ranges.Intersects(pages_begin, cb - pages_begin)) ||
	    (ce < pages_end && m_gpu_modified_ranges.Intersects(ce, pages_end - ce))) {
		g_pace.bord.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	if (m_texture_cache.IsRegionGpuModified(pages_begin, pages_end - pages_begin)) {
		g_pace.tex.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	uint64_t needed  = m_device_address_tick;
	bool     unknown = false;
	bool     written = false;
	m_gpu_modified_ranges.ForEachInRange(cb, ce - cb, [&](uint64_t start, uint64_t end) {
		const auto latest = m_write_ticks.Latest(start, end);
		unknown |= latest == UINT64_MAX;
		needed  = std::max(needed, latest);
		written = true;
		for (const auto& [pending, bytes]: m_pending_writes) {
			unknown |= pending < end && start < pending + bytes;
		}
	});
	if (!written || unknown) {   // ecriture traduite mais pas encore engagee : tick inconnu -> chemin d'origine
		g_pace.inconnu.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	if (needed == 0 || needed > m_scheduler.CurrentTick() || m_scheduler.IsFree(needed)) {
		// la carte a deja fini : la donnee neuve arrive tout de suite par le chemin d'origine
		g_pace.termine.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	std::unique_lock lock(m_pace_mutex);
	// garde : si une etiquette / EOP / fin de flip d'un tick >= needed a deja pu devenir visible, le jeu a pu se
	// synchroniser dessus et doit lire la NOUVELLE valeur -> chemin d'origine (aucune modification faite ici).
	if (m_scheduler.PaceRanTick() >= needed) {
		g_pace.garde.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	ReadbackQueueSlot* slot = nullptr;
	for (auto& candidate: m_readback_slots) {
		if (!candidate.busy.load(std::memory_order_acquire)) {
			slot = &candidate;
			break;
		}
	}
	if (slot == nullptr) {
		g_pace.slot.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	PaceEntry entry;
	CollectDownloadCopies(buffer, cb, ce - cb, entry.copies, entry.total_size);
	if (entry.copies.empty()) {
		g_pace.autre.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	slot->many   = false;
	slot->source = buffer.Handle();
	slot->busy.store(true, std::memory_order_release);
	auto& queue  = slot->queue;
	auto& device = m_graphics.device;
	if (!queue.pool) {
		vk::CommandPoolCreateInfo pool_info {};
		pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer |
		                             vk::CommandPoolCreateFlagBits::eTransient;
		pool_info.queueFamilyIndex = m_graphics.readback_family;
		vk::CommandBufferAllocateInfo allocate {};
		allocate.level              = vk::CommandBufferLevel::ePrimary;
		allocate.commandBufferCount = 1;
		vk::FenceCreateInfo fence_info {};
		fence_info.flags = vk::FenceCreateFlagBits::eSignaled;
		if (device.createCommandPool(&pool_info, nullptr, &queue.pool) != vk::Result::eSuccess ||
		    (allocate.commandPool = queue.pool,
		     device.allocateCommandBuffers(&allocate, &queue.command) != vk::Result::eSuccess) ||
		    device.createFence(&fence_info, nullptr, &queue.fence) != vk::Result::eSuccess) {
			EXIT("BufferCache: could not create the readback queue resources (gpu-pace)\n");
		}
	}
	if (!queue.staging || queue.staging->Size() < entry.total_size) {
		queue.staging = std::make_unique<Buffer>(
		    m_graphics, m_scheduler, MemoryUsage::Download, 0, vk::BufferUsageFlagBits::eTransferDst,
		    std::max<uint64_t>(Common::AlignUp(entry.total_size, 1024 * 1024), 1024 * 1024));
	}
	const auto command = queue.command;
	(void)device.resetFences(1, &queue.fence);
	(void)command.reset({});
	vk::CommandBufferBeginInfo begin_info {};
	begin_info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
	(void)command.begin(&begin_info);
	command.copyBuffer(buffer.Handle(), queue.staging->Handle(), static_cast<uint32_t>(entry.copies.size()),
	                   entry.copies.data());
	vk::BufferMemoryBarrier after {};
	after.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask       = vk::AccessFlagBits::eHostRead;
	after.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	after.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	after.buffer              = queue.staging->Handle();
	after.offset              = 0;
	after.size                = entry.total_size;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 0,
	                        nullptr, 1, &after, 0, nullptr);
	(void)command.end();
	entry.slot           = slot;
	entry.buffer_address = buffer.CpuAddress();
	entry.needed         = needed;
	entry.recorded       = m_scheduler.CurrentTick();
	entry.pages_begin    = pages_begin;
	entry.pages_end      = pages_end;
	entry.seq            = ++m_pace_seq;
	entry.published      = std::make_shared<std::atomic<bool>>(false);
	if (needed <= m_scheduler.SubmittedTick()) {
		PaceSubmitEntryLocked(entry);
	} else {
		g_pace.differees.fetch_add(1, std::memory_order_relaxed);   // tick pas encore soumis (cas A)
	}
	const auto     published  = entry.published;
	const uint64_t recorded   = entry.recorded;
	const uint64_t octets     = entry.total_size;
	m_pace_pending.push_back(std::move(entry));
	const size_t   en_attente = m_pace_pending.size();
	lock.unlock();
	m_inflight_readbacks.push_back({pages_begin, pages_end, recorded});
	m_pace_inflight.push_back({pages_begin, pages_end, recorded});
	NoteInflightReadback(true, pages_begin, pages_end);   // [A3 axe3 / fb-local]
	m_scheduler.DeferPriorityOperation(
	    [published] { published->wait(false, std::memory_order_acquire); }, pages_begin,
	    pages_end - pages_begin);
	m_memory_tracker.UnmarkRegionAsGpuModified(pages_begin, pages_end - pages_begin);
	g_pace.octets.fetch_add(octets, std::memory_order_relaxed);
	g_pace.servies.fetch_add(1, std::memory_order_relaxed);
	PaceLog(en_attente);
	return true;
}

void BufferCache::PaceSubmitEntryLocked(PaceEntry& entry) {
	const auto                      semaphore  = m_scheduler.GetMasterSemaphore().Handle();
	const vk::PipelineStageFlags    wait_stage = vk::PipelineStageFlagBits::eTransfer;
	const uint64_t                  needed     = entry.needed;
	const auto                      command    = entry.slot->queue.command;
	vk::TimelineSemaphoreSubmitInfo timeline {};
	timeline.waitSemaphoreValueCount = 1;
	timeline.pWaitSemaphoreValues    = &needed;
	vk::SubmitInfo submit {};
	submit.pNext              = &timeline;
	submit.waitSemaphoreCount = 1;
	submit.pWaitSemaphores    = &semaphore;
	submit.pWaitDstStageMask  = &wait_stage;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers    = &command;
	{
		std::lock_guard queue_lock(g_pace_queue_mutex);
		if (m_graphics.readback_queue.submit(1, &submit, entry.slot->queue.fence) != vk::Result::eSuccess) {
			EXIT("BufferCache: readback queue submission failed (gpu-pace)\n");
		}
	}
	entry.submitted = true;
}

void BufferCache::PacePublishEntryLocked(PaceEntry& entry) {
	if (!entry.submitted) {
		PaceSubmitEntryLocked(entry);
	}
	auto&      queue = entry.slot->queue;
	const auto t0    = std::chrono::steady_clock::now();
	if (m_graphics.device.waitForFences(1, &queue.fence, VK_TRUE, UINT64_MAX) != vk::Result::eSuccess) {
		EXIT("BufferCache: readback queue wait failed (gpu-pace)\n");
	}
	const auto us = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
	g_pace.pub_us.fetch_add(us, std::memory_order_relaxed);
	uint64_t max = g_pace.pub_us_max.load(std::memory_order_relaxed);
	while (us > max && !g_pace.pub_us_max.compare_exchange_weak(max, us, std::memory_order_relaxed)) {
	}
	queue.staging->Invalidate(0, entry.total_size);
	const auto* mapped = queue.staging->Mapped().data();
	for (const auto& copy: entry.copies) {
		Libs::LibKernel::Memory::WriteBacking(entry.buffer_address + copy.srcOffset, mapped + copy.dstOffset,
		                                      copy.size);
	}
	entry.slot->busy.store(false, std::memory_order_release);
	entry.published->store(true, std::memory_order_release);
	entry.published->notify_all();
	m_pace_published.push_back({entry.pages_begin, entry.pages_end, entry.recorded});
	g_pace.publiees.fetch_add(1, std::memory_order_relaxed);
}

void BufferCache::PacePublishUpTo(uint64_t tick) {
	std::lock_guard lock(m_pace_mutex);
	if (m_pace_pending.empty()) {
		return;
	}
	std::sort(m_pace_pending.begin(), m_pace_pending.end(), [](const PaceEntry& a, const PaceEntry& b) {
		return a.needed != b.needed ? a.needed < b.needed : a.seq < b.seq;
	});
	size_t n = 0;
	while (n < m_pace_pending.size() && m_pace_pending[n].needed <= tick) {
		PacePublishEntryLocked(m_pace_pending[n]);
		n++;
	}
	m_pace_pending.erase(m_pace_pending.begin(), m_pace_pending.begin() + static_cast<std::ptrdiff_t>(n));
}

void BufferCache::PacePublishReady() {
	std::unique_lock lock(m_pace_mutex, std::try_to_lock);
	if (!lock.owns_lock() || m_pace_pending.empty()) {
		return;
	}
	const uint64_t submitted = m_scheduler.SubmittedTick();
	std::sort(m_pace_pending.begin(), m_pace_pending.end(), [](const PaceEntry& a, const PaceEntry& b) {
		return a.needed != b.needed ? a.needed < b.needed : a.seq < b.seq;
	});
	size_t n = 0;
	for (; n < m_pace_pending.size(); n++) {
		auto& entry = m_pace_pending[n];
		if (!entry.submitted) {
			if (entry.needed > submitted) {
				break;
			}
			PaceSubmitEntryLocked(entry);
		}
		if (m_graphics.device.getFenceStatus(entry.slot->queue.fence) != vk::Result::eSuccess) {
			break;   // ordre croissant : on ne publie jamais une copie avant une copie de tick inferieur
		}
		PacePublishEntryLocked(entry);
	}
	m_pace_pending.erase(m_pace_pending.begin(), m_pace_pending.begin() + static_cast<std::ptrdiff_t>(n));
	for (auto& entry: m_pace_pending) {
		if (!entry.submitted && entry.needed <= submitted) {
			PaceSubmitEntryLocked(entry);
		}
	}
}

void BufferCache::PaceSweep() {
	std::vector<InFlightReadback> done;
	{
		std::lock_guard lock(m_pace_mutex);
		const uint64_t  submitted = m_scheduler.SubmittedTick();
		for (auto& entry: m_pace_pending) {
			if (!entry.submitted && entry.needed <= submitted) {
				PaceSubmitEntryLocked(entry);
			}
		}
		if (m_pace_published.empty()) {
			return;
		}
		done.swap(m_pace_published);
	}
	const auto same = [](const InFlightReadback& a, const InFlightReadback& b) {
		return a.begin == b.begin && a.end == b.end && a.tick == b.tick;
	};
	for (const auto& d: done) {
		const auto own = std::find_if(m_inflight_readbacks.begin(), m_inflight_readbacks.end(),
		                              [&](const InFlightReadback& r) { return same(r, d); });
		if (own != m_inflight_readbacks.end()) {
			m_inflight_readbacks.erase(own);
		}
		const auto mine = std::find_if(m_pace_inflight.begin(), m_pace_inflight.end(),
		                               [&](const InFlightReadback& r) { return same(r, d); });
		if (mine != m_pace_inflight.end()) {
			m_pace_inflight.erase(mine);
		}
	}
	// entrees retirees de m_inflight_readbacks par un autre chemin (ReleaseReadback : tick <= X)
	std::erase_if(m_pace_inflight, [&](const InFlightReadback& p) {
		return std::none_of(m_inflight_readbacks.begin(), m_inflight_readbacks.end(),
		                    [&](const InFlightReadback& r) { return same(r, p); });
	});
	NoteInflightReadback(false, 0, 0);   // [A3 axe3 / fb-local]
}

bool BufferCache::PaceOnlyInflight(uint64_t begin, uint64_t end) const {
	for (const auto& r: m_inflight_readbacks) {
		if (r.begin < end && begin < r.end &&
		    std::none_of(m_pace_inflight.begin(), m_pace_inflight.end(), [&](const InFlightReadback& p) {
			    return p.begin == r.begin && p.end == r.end && p.tick == r.tick;
		    })) {
			return false;   // une lecture d'origine est en vol : on la laisse finir (chemin d'origine)
		}
	}
	return true;
}

uint64_t BufferCache::InFlightReadbackTick(uint64_t begin, uint64_t end) const {
	uint64_t tick = 0;
	for (const auto& readback: m_inflight_readbacks) {
		if (readback.begin < end && begin < readback.end) {
			tick = std::max(tick, readback.tick);
		}
	}
	return tick;
}

static bool CopyFeedbackOn() {
	static const bool on = [] {
		const char* value = std::getenv("ARCH_COPY_FEEDBACK");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

struct BufferCache::CopyFeedback {
	static constexpr uint64_t SlotSize  = 64 * 1024;
	static constexpr size_t   SlotCount = 512;
	struct Slot {
		uint64_t   address = 0, size = 0, tick = 0, mapping_epoch = 0;
		vk::Buffer owner   = nullptr;
	};
	Buffer                      download;
	std::array<Slot, SlotCount> slots {};
	std::vector<std::pair<uint64_t, size_t>> index;
	size_t                                   cursor = 0;
	[[nodiscard]] auto UpperBound(uint64_t address) {
		return std::upper_bound(index.begin(), index.end(), address,
		                        [](uint64_t value, const auto& entry) { return value < entry.first; });
	}
	[[nodiscard]] auto LowerBound(uint64_t address) {
		return std::lower_bound(index.begin(), index.end(), address,
		                        [](const auto& entry, uint64_t value) { return entry.first < value; });
	}
	bool Erase(uint64_t address) {
		const auto it = LowerBound(address);
		if (it == index.end() || it->first != address) return false;
		index.erase(it);
		return true;
	}
	bool Insert(uint64_t address, size_t slot) {
		const auto it = LowerBound(address);
		if (it != index.end() && it->first == address) return false;
		index.insert(it, {address, slot});
		return true;
	}
	std::array<uint16_t, 4096> granules {};
	void                       Count(const Slot& slot, int delta) {
		for (uint64_t g = slot.address >> 24u; g <= (slot.address + slot.size - 1) >> 24u; ++g)
			granules[g & 4095u] = static_cast<uint16_t>(granules[g & 4095u] + delta);
	}
	[[nodiscard]] bool MayOverlap(uint64_t vaddr, uint64_t size) const {
		const uint64_t first = vaddr >> 24u, last = (vaddr + size - 1) >> 24u;
		if (size == 0 || last - first >= granules.size()) return true;
		for (uint64_t g = first; g <= last; ++g)
			if (granules[g & 4095u] != 0) return true;
		return false;
	}
	CopyFeedback(GraphicContext& graphics, CommandScheduler& scheduler)
	    : download(graphics, scheduler, MemoryUsage::Download, 0, vk::BufferUsageFlagBits::eTransferDst,
	               SlotCount * SlotSize) {
		const auto atom = graphics.physical_device_properties.limits.nonCoherentAtomSize;
		EXIT_IF(atom == 0 || SlotSize % atom != 0);
	}
};

void BufferCache::InvalidateCopyFeedback(uint64_t vaddr, uint64_t size) noexcept {
	if (!m_copy_feedback || m_copy_feedback->index.empty()) return;
	auto& feedback = *m_copy_feedback;
	if (!feedback.MayOverlap(vaddr, size)) return;
	auto it = feedback.LowerBound(vaddr);
	if (it != feedback.index.begin()) {
		const auto  prior = std::prev(it);
		const auto& slot  = feedback.slots[prior->second];
		if (slot.address + slot.size > vaddr) it = prior;
	}
	auto last = it;
	for (; last != feedback.index.end() && last->first < vaddr + size; ++last) {
		feedback.Count(feedback.slots[last->second], -1);
		feedback.slots[last->second].address = 0;
		InvalidateCopyFeedbackSlot(static_cast<uint32_t>(last->second));   // [A3 axe3 / fb-local]
	}
	feedback.index.erase(it, last);
	m_copy_feedback_entries = feedback.index.size();
}

void BufferCache::ScheduleCopyFeedback(uint64_t vaddr, uint64_t size) {
	if (!CopyFeedbackOn() || m_resources == nullptr) return;
	const auto mapping_epoch = m_resources->MappingEpoch();
	if (size == 0 || !GuestRange {vaddr, size}.Valid() || ((vaddr | size) & 3u) != 0 ||
	    size > CopyFeedback::SlotSize || !m_gpu_modified_ranges.Contains(vaddr, size) ||
	    m_texture_cache.IsRegionRegistered(vaddr, size) || !m_resources->IsMapped(vaddr, size)) {
		return;
	}
	const auto* owner_id = m_page_table.Find(vaddr >> PageTable::kPageBits);
	auto*       owner    = owner_id != nullptr && *owner_id ? GetBufferIfLive(*owner_id) : nullptr;
	if (owner == nullptr || !owner->IsInBounds(vaddr, size)) {
		return;
	}
	if (!m_copy_feedback) m_copy_feedback = std::make_unique<CopyFeedback>(m_graphics, m_scheduler);
	// [A3 axe3 / fb-local] l'invite lit ce pointeur : il est publie une fois, apres la construction,
	// et le CopyFeedback vit jusqu'a la destruction du BufferCache.
	m_cf_feedback.store(m_copy_feedback.get(), std::memory_order_release);
	auto&  feedback = *m_copy_feedback;
	auto&  master   = m_scheduler.GetMasterSemaphore();
	size_t selected = CopyFeedback::SlotCount;
	for (unsigned refresh = 0; refresh < 2 && selected == CopyFeedback::SlotCount; ++refresh) {
		if (refresh != 0) master.Refresh();
		const auto completed = master.KnownGpuTick();
		for (unsigned evict = 0; evict < 2 && selected == CopyFeedback::SlotCount; ++evict) {
			for (size_t n = 0; n < CopyFeedback::SlotCount; ++n) {
				const auto  i    = (feedback.cursor + n) % CopyFeedback::SlotCount;
				const auto& slot = feedback.slots[i];
				if (slot.tick <= completed && (evict != 0 || slot.address == 0)) {
					selected = i;
					break;
				}
			}
		}
	}
	if (selected == CopyFeedback::SlotCount) {
		return;
	}
	if (m_resources->MappingEpoch() != mapping_epoch) return;
	auto& slot = feedback.slots[selected];
	if (slot.address != 0 && feedback.Erase(slot.address)) {
		feedback.Count(slot, -1);
	}
	InvalidateCopyFeedback(vaddr, size);
	// [A3 axe3 / fb-local] le slot va etre reecrit : toute entree publiee pour lui devient caduque
	// AVANT la copie (sinon un lecteur pourrait copier un melange ancien/nouveau et le valider).
	InvalidateCopyFeedbackSlot(static_cast<uint32_t>(selected));
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto              native = command.Handle();
	vk::BufferMemoryBarrier before {};
	before.srcAccessMask       = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask       = vk::AccessFlagBits::eTransferRead;
	before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.buffer              = owner->Handle();
	before.offset              = owner->Offset(vaddr);
	before.size                = size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 0,
	                       nullptr, 1, &before, 0, nullptr);
	const vk::BufferCopy copy {owner->Offset(vaddr), selected * CopyFeedback::SlotSize, size};
	native.copyBuffer(owner->Handle(), feedback.download.Handle(), 1, &copy);
	auto after          = before;
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	after.buffer        = feedback.download.Handle();
	after.offset        = selected * CopyFeedback::SlotSize;
	after.size          = size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, 0, nullptr,
	                       1, &after, 0, nullptr);
	slot = {vaddr, size, m_scheduler.CurrentTick(), mapping_epoch, owner->Handle()};
	if (feedback.Insert(vaddr, selected)) {
		feedback.Count(slot, 1);
		// [A3 axe3 / fb-local] ce slot est desormais l'entree autoritative de l'index pour cette
		// adresse : c'est exactement celui que TryReadCopyFeedback servirait. On ne publie donc
		// que dans ce cas (une copie non indexee ne doit jamais etre servie a la place).
		PublishCopyFeedbackSlot(static_cast<uint32_t>(selected), vaddr, size, slot.tick, mapping_epoch);
	}
	m_copy_feedback_entries = feedback.index.size();
	feedback.cursor         = (selected + 1) % CopyFeedback::SlotCount;
}

bool BufferCache::TryReadCopyFeedback(Buffer& buffer, uint64_t vaddr, uint64_t size) {
	if (!m_copy_feedback || m_resources == nullptr) return false;
	const auto begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto end   = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	if (!buffer.IsInBounds(begin, end - begin) || end - begin > CopyFeedback::SlotSize ||
	    m_texture_cache.IsRegionRegistered(begin, end - begin)) {
		return false;
	}
	std::vector<std::pair<uint64_t, uint64_t>> copies;
	m_memory_tracker.ForEachDownloadRange<false>(begin, end - begin, [&](uint64_t address, uint64_t bytes) noexcept {
		m_memory_tracker.ValidateGpuDirtyPages(m_gpu_modified_ranges, address, bytes, "copy feedback");
		m_gpu_modified_ranges.ForEachInRange(address, bytes,
		                                     [&](uint64_t first, uint64_t last) { copies.emplace_back(first, last - first); });
	});
	if (copies.empty()) return false;
	struct Part {
		uint64_t address, size, offset;
	};
	std::vector<Part> parts;
	auto&             feedback      = *m_copy_feedback;
	const auto        mapping_epoch = m_resources->MappingEpoch();
	uint64_t          latest_tick   = 0;
	for (const auto& [address, bytes_in]: copies) {
		auto cursor = address;
		while (cursor < address + bytes_in) {
			auto it = feedback.UpperBound(cursor);
			if (it == feedback.index.begin()) return false;
			--it;
			const auto& slot = feedback.slots[it->second];
			if (cursor >= slot.address + slot.size) return false;
			if (slot.owner != buffer.Handle() || m_resources->UnmappedSince(slot.mapping_epoch, slot.address, slot.size) ||
			    !m_resources->IsMapped(slot.address, slot.size)) {
				return false;
			}
			const auto bytes = std::min(address + bytes_in, slot.address + slot.size) - cursor;
			parts.push_back({cursor, bytes, it->second * CopyFeedback::SlotSize + cursor - slot.address});
			latest_tick = std::max(latest_tick, slot.tick);
			cursor += bytes;
		}
	}
	if (!m_scheduler.IsFree(latest_tick)) return false;
	m_scheduler.WaitPriorityOperations(latest_tick);
	if (m_resources->MappingEpoch() != mapping_epoch) return false;
	for (const auto& part: parts) feedback.download.Invalidate(part.offset, part.size);
	for (const auto& part: parts) {
		LibKernel::Memory::WriteBacking(part.address, feedback.download.Mapped().data() + part.offset, part.size);
	}
	for (const auto& [address, bytes]: copies) {
		if (m_gpu_modified_ranges.Subtract(address, bytes)) {
			NoteGpuModifiedChange(address, bytes, false);
		}
		ForgetColorMetadataChecks(address, bytes);
	}
	m_memory_tracker.UnmarkRegionAsGpuModified(begin, end - begin);
	return true;
}

bool BufferCache::TryGuestReadFromFeedback(uint64_t vaddr, uint64_t size, bool is_write) {
	if (m_copy_feedback_entries == 0 || !m_copy_feedback) return false;
	auto& feedback = *m_copy_feedback;
	if (!feedback.MayOverlap(vaddr, size) || !IsRegionRegistered(vaddr, size)) return false;
	auto first = vaddr, last = vaddr + size;
	if (auto it = feedback.UpperBound(vaddr); it != feedback.index.begin()) {
		const auto& slot = feedback.slots[std::prev(it)->second];
		if (slot.address <= vaddr && vaddr < slot.address + slot.size) {
			first = std::min(first, slot.address);
			last  = std::max(last, slot.address + slot.size);
		}
	}
	if (InFlightReadbackTick(Common::AlignDown(first, TRACKER_PAGE_SIZE), Common::AlignUp(last, TRACKER_PAGE_SIZE)) != 0)
		return false;
	auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
	if (last - first == size || !buffer.IsInBounds(first, last - first) ||
	    !TryReadCopyFeedback(buffer, first, last - first)) {
		if (!TryReadCopyFeedback(buffer, vaddr, size)) return false;
	}
	if (is_write) m_memory_tracker.MarkRegionAsCpuModified(vaddr, size);
	return true;
}

// [A3 axe3 / fb-local] ---------------------------------------------------------------------------
// Le miroir. A chaque remplissage d'un slot, le fil de commande publie l'identite des octets qu'il
// vient d'y copier (adresse invite, taille, tick, epoch de mapping) et une nouvelle generation pour
// ce slot. L'invite peut alors constater seule que la copie miroir couvre sa lecture, que le tick de
// cette copie est termine, que le mapping n'a pas bouge et qu'aucun readback n'est en vol dessus :
// dans ce cas elle lit les octets DU SLOT (jamais la memoire invitee, qui peut porter une garde) et
// les ecrit dans le magasin. C'est exactement la source, la plage et l'arithmetique d'offset de
// TryReadCopyFeedback : memes octets lus, sans aller-retour avec le fil de commande.
void BufferCache::PublishCopyFeedbackSlot(uint32_t slot, uint64_t address, uint64_t size, uint64_t tick,
                                          uint64_t epoch) {
	static_assert(CopyFeedbackMirror::kSlots == CopyFeedback::SlotCount,
	              "slot_seq doit couvrir CopyFeedback::SlotCount");
	auto&      mirror = m_cf_mirror;
	auto&      entry  = mirror.entries[mirror.cursor.fetch_add(1, std::memory_order_relaxed) %
                                  CopyFeedbackMirror::kEntries];
	entry.seq.store(0, std::memory_order_release);   // cette case ne designe plus rien
	const auto seq = mirror.slot_seq[slot].load(std::memory_order_relaxed) + 1;
	entry.address.store(address, std::memory_order_relaxed);
	entry.size.store(size, std::memory_order_relaxed);
	entry.tick.store(tick, std::memory_order_relaxed);
	entry.epoch.store(epoch, std::memory_order_relaxed);
	entry.slot.store(slot, std::memory_order_relaxed);
	mirror.slot_seq[slot].store(seq, std::memory_order_release);   // generation visible...
	entry.seq.store(seq, std::memory_order_release);               // ...puis l'entree
	m_cf_published.store(1, std::memory_order_release);
}

void BufferCache::InvalidateCopyFeedbackSlot(uint32_t slot) {
	// Toute entree publiee pour ce slot devient caduque : son seq ne vaudra plus slot_seq[slot].
	m_cf_mirror.slot_seq[slot].fetch_add(1, std::memory_order_acq_rel);
}

void BufferCache::NoteInflightReadback(bool add, uint64_t begin, uint64_t end) {
	if (add) {
		uint64_t cur = m_cf_inflight_begin.load(std::memory_order_relaxed);
		while (begin < cur && !m_cf_inflight_begin.compare_exchange_weak(cur, begin,
		                                                                std::memory_order_relaxed)) {
		}
		cur = m_cf_inflight_end.load(std::memory_order_relaxed);
		while (end > cur && !m_cf_inflight_end.compare_exchange_weak(cur, end,
		                                                             std::memory_order_relaxed)) {
		}
		m_cf_inflight.store(static_cast<uint32_t>(m_inflight_readbacks.size()),
		                    std::memory_order_release);
		return;
	}
	if (m_inflight_readbacks.empty()) {
		m_cf_inflight_begin.store(UINT64_MAX, std::memory_order_relaxed);
		m_cf_inflight_end.store(0, std::memory_order_relaxed);
	}
	m_cf_inflight.store(static_cast<uint32_t>(m_inflight_readbacks.size()), std::memory_order_release);
}

bool BufferCache::InflightReadbackOverlaps(uint64_t begin, uint64_t end) const {
	if (m_cf_inflight.load(std::memory_order_acquire) == 0) {
		return false;
	}
	const auto first = m_cf_inflight_begin.load(std::memory_order_relaxed);
	const auto last  = m_cf_inflight_end.load(std::memory_order_relaxed);
	return begin < last && first < end;
}

int BufferCache::TryGuestReadFromFeedbackLocal(uint64_t vaddr, uint64_t size, bool is_write) {
	// Retour : 0 = repondu ; 1 = miroir vide ; 2 = mapping change ; 3 = copie pas terminee ;
	// 4 = readback en vol ; 5 = revalidation ratee ; 6 = plage hors slot ; 7 = cas non traite ici.
	static thread_local std::array<uint8_t, 64 * 1024> scratch {};
	if (is_write || size == 0 || m_resources == nullptr || !CopyFeedbackOn()) {
		return 7;
	}
	auto* feedback = m_cf_feedback.load(std::memory_order_acquire);
	if (feedback == nullptr || m_cf_published.load(std::memory_order_acquire) == 0) {
		return 1;
	}
	if (size > CopyFeedback::SlotSize) {
		return 6;
	}
	auto&      mirror = m_cf_mirror;
	const auto epoch  = m_resources->MappingEpoch();
	for (auto& entry: mirror.entries) {
		const auto seq = entry.seq.load(std::memory_order_acquire);
		if (seq == 0) {
			continue;
		}
		const auto address = entry.address.load(std::memory_order_relaxed);
		const auto bytes   = entry.size.load(std::memory_order_relaxed);
		const auto tick    = entry.tick.load(std::memory_order_relaxed);
		const auto ep      = entry.epoch.load(std::memory_order_relaxed);
		const auto slot    = entry.slot.load(std::memory_order_relaxed);
		if (bytes == 0 || bytes > CopyFeedback::SlotSize || slot >= CopyFeedbackMirror::kSlots ||
		    address > vaddr || vaddr + size > address + bytes) {
			continue;   // l'entree ne couvre pas la lecture
		}
		if (entry.seq.load(std::memory_order_acquire) != seq ||
		    mirror.slot_seq[slot].load(std::memory_order_acquire) != seq) {
			continue;   // le contenu du slot a change pendant la lecture de l'entree
		}
		if (ep != epoch) {
			return 2;
		}
		if (!m_scheduler.IsFree(tick)) {
			return 3;
		}
		const auto begin = Common::AlignDown(address, TRACKER_PAGE_SIZE);
		const auto end   = Common::AlignUp(address + bytes, TRACKER_PAGE_SIZE);
		if (InflightReadbackOverlaps(begin, end)) {
			return 4;
		}
		const uint64_t offset = static_cast<uint64_t>(slot) * CopyFeedback::SlotSize;
		feedback->download.Invalidate(offset, bytes);
		std::memcpy(scratch.data(), feedback->download.Mapped().data() + offset,
		            static_cast<size_t>(bytes));
		// Revalidation APRES la copie : c'est elle qui rend l'egalite des octets demontrable. Tant
		// qu'elle tient, le slot n'a pas ete reecrit, le mapping n'a pas bouge et aucun readback plus
		// recent n'a demarre sur la plage : les octets copies sont ceux que TryReadCopyFeedback
		// aurait ecrits.
		// [A3 axe3 / seqlock] Barriere d'acquisition AVANT la revalidation : les lectures d'octets
		// (le memcpy ci-dessus, des loads ordinaires) ne doivent pas etre deplacees APRES les deux
		// loads de generation qui suivent. Sans elle, le compilateur ou le CPU peut charger
		// entry.seq / slot_seq avant d'avoir fini de lire le slot : la revalidation passerait alors
		// qu'un ecrivain a commence a ecraser la case, et les octets copies seraient un melange
		// ancien/nouveau valide a tort. Avec elle, tout ce qui precede (la copie) est acheve et
		// visible avant les loads qui suivent ; combines aux stores RELEASE de PublishCopyFeedbackSlot
		// (slot_seq du slot, puis entry.seq), ils forment la paire release/acquire du seqlock.
		std::atomic_thread_fence(std::memory_order_acquire);
		if (entry.seq.load(std::memory_order_acquire) != seq ||
		    mirror.slot_seq[slot].load(std::memory_order_acquire) != seq ||
		    m_resources->MappingEpoch() != epoch || InflightReadbackOverlaps(begin, end)) {
			return 5;
		}
		LibKernel::Memory::WriteBacking(address, scratch.data(), static_cast<size_t>(bytes));
		// [A3 axe3 / deprotection] La page qui vient d'etre servie est encore sous read-watch :
		// access_watchers != 0 -> PageState::Perms() == NoAccess (pageManager.cpp:356), donc la
		// PROCHAINE lecture de l'invite fauterait de nouveau, serait servie de nouveau ici, et
		// ainsi de suite. Le menage differe ne suffit pas : il ne passe qu'au prochain
		// PopPendingOperations du fil de commande (commandScheduler.cpp:239, appele par
		// Submit/Finish), soit au mieux un tick plus tard, et chaque faute empile un lambda dans
		// cette file. On deprotege donc ICI, avant de rendre la main.
		//   - UnmarkRegionAsGpuModified est sur depuis un fil invite : MemoryTracker prend le verrou
		//     de region (memoryTracker.cpp:104-109), et le chemin de faute le prend deja
		//     (InvalidateFaultedPage -> InvalidateMemory -> MemoryTracker::InvalidateRegion).
		//   - Il ne touche que l'etat de tracking ; m_gpu_modified_ranges, m_write_ticks et
		//     m_checked_color_metadata restent au fil de commande, par la file differee.
		//   - On ne deprotege que si le slot n'a pas ete republie depuis la revalidation (aucune
		//     copie plus recente n'a ete publiee), si le mapping n'a pas bouge et si aucun readback
		//     n'est en vol sur la plage. Sinon la garde reste : la faute suivante repart par le
		//     chemin d'avant, qui deprotege, et rien n'est perdu.
		// Fenetre residuelle : une ecriture GPU marquee mais pas encore publiee entre la
		// revalidation et l'appel ci-dessous. Elle existe deja, plus large, dans l'operation
		// differee (m_write_ticks relu puis Unmark) ; elle est ici de quelques instructions.
		if (entry.seq.load(std::memory_order_acquire) == seq &&
		    mirror.slot_seq[slot].load(std::memory_order_acquire) == seq &&
		    m_resources->MappingEpoch() == epoch && !InflightReadbackOverlaps(begin, end)) {
			m_memory_tracker.UnmarkRegionAsGpuModified(begin, end - begin);
			Aps5RbFbDeprot();
		}
		// Meme menage que TryReadCopyFeedback, mais m_gpu_modified_ranges et m_write_ticks
		// appartiennent au fil de commande : le menage lui est confie par la file d'operations
		// differees, avec une garde (une ecriture GPU plus recente annule le menage, la marque reste).
		m_scheduler.DeferHostOperation([this, address, bytes, tick, begin, end] {
			if (m_write_ticks.Latest(begin, end) > tick) {
				return;
			}
			if (m_gpu_modified_ranges.Subtract(address, bytes)) {
				NoteGpuModifiedChange(address, bytes, false);
			}
			ForgetColorMetadataChecks(address, bytes);
			m_memory_tracker.UnmarkRegionAsGpuModified(begin, end - begin);
		});
		return 0;
	}
	return 1;
}

void BufferCache::ReleaseReadback(uint64_t vaddr, uint64_t size, uint64_t pages_begin,
                                  uint64_t pages_end, uint64_t tick, bool is_write) {
	std::erase_if(m_inflight_readbacks,
	              [tick](const InFlightReadback& readback) { return readback.tick <= tick; });
	NoteInflightReadback(false, 0, 0);   // [A3 axe3 / fb-local]
	if (InFlightReadbackTick(pages_begin, pages_end) != 0 ||
	    m_gpu_modified_ranges.Intersects(pages_begin, pages_end - pages_begin)) {
		return;
	}
	if (GuestStaleMode() == 2) {   // [guest-stale v2] ces pages sont recopiees jusqu au tick
		const uint64_t saved = tick != 0 ? tick : (m_scheduler.CurrentTick() > 0 ? m_scheduler.CurrentTick() - 1 : 0);
		std::lock_guard lock(g_gst2_lock);
		for (uint64_t page = pages_begin; page < pages_end; page += TRACKER_PAGE_SIZE) {
			auto& s = g_page_saved[page];
			s = std::max(s, saved);
		}
	}
	m_memory_tracker.UnmarkRegionAsGpuModified(pages_begin, pages_end - pages_begin);
	if (is_write) {
		m_memory_tracker.MarkRegionAsCpuModified(vaddr, size);
	}
}

// [rb-inflight-ahead] (Claude 07/12) levier APS5_RB_INFLIGHT_AHEAD, 0 par defaut. RAPPORT-RBLAZY-V2 :
// ~130 fautes/s sur 0x2609a0000..0x260ac0000, chacune lisant 1 octet (needed == 0 : la page n'est plus
// GPU-modifiee mais un readback y est EN VOL), chacune payant ~0,5-1,5 ms d'aller-retour pour le meme tick.
// A 1 : la lecture s'etend aux pages suivantes du meme tampon couvertes par un readback en vol <= ce tick
// (ou GPU-modifiees avec une ecriture <= ce tick), 256 Kio max : une attente libere toute l'etendue.
// [rb-window] (Claude 07/12) levier APS5_RB_WINDOW, 0 par defaut. Portage de l'idee de ArchGPU
// (ref-65433d2 bufferCache.cpp BeginGuestReadback : fenetre alignee de 512 Kio). RAPPORT-RBLAZY-V2 :
// les fautes de lecture invitee tombent une page sur 2 a 8 dans ~1,2 Mo ; notre read-ahead s'arrete au
// premier trou -> une attente (~0,5-1,5 ms) par page. A 1 : une faute lit TOUTE la fenetre de 512 Kio
// alignee (bornee au tampon) qui contient des octets GPU-modifies ou un readback en vol, trous compris :
// une seule copie et une seule attente liberent toutes les pages de la fenetre.
// Gardes (sinon chemin d'origine) : aucune image GPU-ecrite ni ecriture en attente dans la fenetre.
static bool RbWindowOn() {
	static const bool on = [] {
		const char* value = std::getenv("APS5_RB_WINDOW");
		return value != nullptr && std::atoi(value) != 0;
	}();
	return on;
}

// [rb-window] compteur : combien de fenetres et leur taille moyenne (une ligne toutes les 2000).
static void RbWindowNote(uint64_t bytes) {
	static std::atomic<uint64_t> s_n {0};
	static std::atomic<uint64_t> s_bytes {0};
	s_bytes.fetch_add(bytes, std::memory_order_relaxed);
	const auto n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((n % 2000) == 0) {
		std::fprintf(stderr, "[rb-window] fenetres=%llu taille_moy=%llu o\n", static_cast<unsigned long long>(n),
		             static_cast<unsigned long long>(s_bytes.load(std::memory_order_relaxed) / n));
		std::fflush(stderr);
	}
}

// [rb-narrow] levier APS5_RB_NARROW (0 par defaut) + compteur : une ligne toutes les 2000 tentatives.
}   // namespace Libs::Graphics
extern int g_aps5_acb_narrow;
namespace Libs::Graphics {
static bool RbNarrowOn() {
	if (CommandScheduler::AcbMode() != 0) return g_aps5_acb_narrow != 0;   // [acb-q]
	static const bool on = [] {
		const char* value = std::getenv("APS5_RB_NARROW");
		return value != nullptr && std::atoi(value) != 0;
	}();
	return on;
}
static void RbNarrowNote(int issue) {   // 0 = deja etroit, 1 = readback en vol, 2 = refus file, 3 = file OK
	static std::atomic<uint64_t> s_n[4] {};
	s_n[issue].fetch_add(1, std::memory_order_relaxed);
	const auto total = s_n[0].load(std::memory_order_relaxed) + s_n[1].load(std::memory_order_relaxed) +
	                   s_n[2].load(std::memory_order_relaxed) + s_n[3].load(std::memory_order_relaxed);
	if ((total % 2000) == 0) {
		std::fprintf(stderr, "[rb-narrow] tentatives=%llu deja_etroit=%llu en_vol=%llu refus=%llu file_ok=%llu\n",
		             static_cast<unsigned long long>(total),
		             static_cast<unsigned long long>(s_n[0].load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(s_n[1].load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(s_n[2].load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(s_n[3].load(std::memory_order_relaxed)));
		std::fflush(stderr);
	}
}

static bool RbInflightAheadOn() {
	static const bool on = [] {
		const char* value = std::getenv("APS5_RB_INFLIGHT_AHEAD");
		return value != nullptr && std::atoi(value) != 0;
	}();
	return on;
}

// [s26] levier APS5_S26_TRACE=1 : chaque faute de lecture invitee traitee SUR LE FIL GPU (site 26,
// Faults.cpp), armee apres 170 s. Une ligne brute par faute (plafond 3 000), top 10 pages et top 10
// rips toutes les 500 fautes. Ticks : derniere ecriture GPU de la page, courant, soumis.
void BufferCache::Aps5S26Note(uint64_t vaddr, uint64_t size, uint64_t page) {
	static const bool on = [] {
		const char* v = std::getenv("APS5_S26_TRACE");
		return v != nullptr && v[0] == '1';
	}();
	if (!on) { return; }
	static const ULONGLONG t0 = GetTickCount64();
	static std::atomic<uint64_t> n {0};
	if (GetTickCount64() - t0 < 170000ull) { return; }   // armee apres 170 s de run
	const uint64_t k = n.fetch_add(1, std::memory_order_relaxed) + 1;
	if (k == 1) {
		std::fprintf(stderr, "[s26] trace armee apres 170 s (levier APS5_S26_TRACE=1)\n");
		std::fflush(stderr);
	}
	const uint64_t tick_page = m_write_ticks.Latest(page, page + TRACKER_PAGE_SIZE);
	const uint64_t cur       = m_scheduler.CurrentTick();
	const uint64_t sub       = m_scheduler.SubmittedTick();
	uint64_t buf_addr = 0, buf_size = 0;
	const BufferId id = FindBuffer(page, TRACKER_PAGE_SIZE);
	if (!IsBufferInvalid(id)) {
		const Buffer& owner = m_slot_buffers[id];
		buf_addr = owner.CpuAddress();
		buf_size = owner.Size();
	}
	const uint64_t rip = t_fault_rip;
	char rip_txt[96] = "?";
	{
		HMODULE mod = nullptr;
		char    name[MAX_PATH] = "?";
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
		                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                       reinterpret_cast<LPCSTR>(static_cast<std::uintptr_t>(rip)), &mod) &&
		    mod != nullptr) {
			GetModuleFileNameA(mod, name, sizeof(name));
			const char* base = std::strrchr(name, '\\');
			std::snprintf(rip_txt, sizeof(rip_txt), "%s+0x%llx", base != nullptr ? base + 1 : name,
			              static_cast<unsigned long long>(rip - reinterpret_cast<std::uint64_t>(mod)));
		}
	}
	if (k <= 3000) {
		std::fprintf(stderr,
		             "[s26] n=%llu vaddr=%llx page=%llx taille=%llu rip=%s tick_page=%llu cur=%llu "
		             "soumis=%llu tampon=%llx+%llx fil=%lu\n",
		             static_cast<unsigned long long>(k), static_cast<unsigned long long>(vaddr),
		             static_cast<unsigned long long>(page), static_cast<unsigned long long>(size), rip_txt,
		             static_cast<unsigned long long>(tick_page), static_cast<unsigned long long>(cur),
		             static_cast<unsigned long long>(sub), static_cast<unsigned long long>(buf_addr),
		             static_cast<unsigned long long>(buf_size), GetCurrentThreadId());
		std::fflush(stderr);
	}
	struct Slot { uint64_t key = 0, cnt = 0; };
	static Slot pages[10];
	static Slot rips[10];
	const auto bump = [](Slot* table, uint64_t key) {
		int libre = -1;
		for (int i = 0; i < 10; i++) {
			if (table[i].key == key) { table[i].cnt++; return; }
			if (table[i].key == 0 && libre < 0) { libre = i; }
		}
		if (libre >= 0) { table[libre].key = key; table[libre].cnt = 1; return; }
		int mini = 0;
		for (int i = 1; i < 10; i++) { if (table[i].cnt < table[mini].cnt) { mini = i; } }
		table[mini].key = key; table[mini].cnt = 1;
	};
	bump(pages, page);
	bump(rips, rip);
	if ((k % 500) == 0) {
		std::fprintf(stderr, "[s26-top] fautes=%llu\n", static_cast<unsigned long long>(k));
		for (int i = 0; i < 10; i++) {
			if (pages[i].key != 0) {
				std::fprintf(stderr, "[s26-top] page=%llx n=%llu\n",
				             static_cast<unsigned long long>(pages[i].key),
				             static_cast<unsigned long long>(pages[i].cnt));
			}
			if (rips[i].key != 0) {
				std::fprintf(stderr, "[s26-top] rip=%llx n=%llu\n",
				             static_cast<unsigned long long>(rips[i].key),
				             static_cast<unsigned long long>(rips[i].cnt));
			}
		}
		std::fflush(stderr);
	}
}

uint64_t BufferCache::ReadAheadSize(const Buffer& buffer, uint64_t vaddr, uint64_t size) const {
	static constexpr uint64_t MaxReadAhead = 256 * 1024;
	const auto                faulting_begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto                faulting_end   = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	const auto                limit =
	    std::min(buffer.CpuAddress() + buffer.Size(), faulting_end + MaxReadAhead);
	const auto latest_write = [&](uint64_t begin, uint64_t end) {
		uint64_t latest = 0;
		m_gpu_modified_ranges.ForEachInRange(begin, end - begin, [&](uint64_t first, uint64_t last) {
			latest = std::max(latest, m_write_ticks.Latest(first, last));
			for (const auto& [pending, bytes]: m_pending_writes) {
				if (pending < last && first < pending + bytes) {
					latest = UINT64_MAX;
				}
			}
		});
		return latest;
	};
	const auto needed = latest_write(faulting_begin, faulting_end);
	if (needed == 0) {
		if (RbInflightAheadOn()) {   // [rb-inflight-ahead] voir l'en-tete du levier
			const auto inflight = InFlightReadbackTick(faulting_begin, faulting_end);
			if (inflight != 0) {
				auto ahead_end    = faulting_end;
				auto ahead_cursor = faulting_end;
				while (ahead_cursor + TRACKER_PAGE_SIZE <= limit &&
				       !m_texture_cache.IsRegionGpuModified(ahead_cursor, TRACKER_PAGE_SIZE)) {
					const auto page_end = ahead_cursor + TRACKER_PAGE_SIZE;
					if (m_gpu_modified_ranges.Intersects(ahead_cursor, TRACKER_PAGE_SIZE)) {
						const auto written = latest_write(ahead_cursor, page_end);
						if (written == 0 || written > inflight) {
							break;
						}
					} else {
						const auto page_inflight = InFlightReadbackTick(ahead_cursor, page_end);
						if (page_inflight == 0 || page_inflight > inflight) {
							break;
						}
					}
					ahead_cursor = page_end;
					ahead_end    = page_end;
				}
				if (ahead_end > faulting_end) {
					return ahead_end - vaddr;
				}
			}
		}
		return size;
	}
	const auto current = m_scheduler.CurrentTick();
	const auto bound   = needed >= current ? UINT64_MAX : current - 1;
	auto end    = faulting_end;
	auto cursor = faulting_end;
	while (cursor + TRACKER_PAGE_SIZE <= limit &&
	       !m_texture_cache.IsRegionGpuModified(cursor, TRACKER_PAGE_SIZE)) {
		if (!m_gpu_modified_ranges.Intersects(cursor, TRACKER_PAGE_SIZE)) {
			cursor += TRACKER_PAGE_SIZE;
			continue;
		}
		const auto tick = latest_write(cursor, cursor + TRACKER_PAGE_SIZE);
		if (tick == 0 || tick > bound) {
			break;
		}
		cursor += TRACKER_PAGE_SIZE;
		end = cursor;
	}
	return end > faulting_end ? end - vaddr : size;
}

// [rb-attrib] levier 45 : qui possede la page fautive (s26). Une seule ligne par page, jamais deux.
void BufferCache::Aps5RbOwnerNote(uint64_t page, uint64_t vaddr, uint64_t size) {
	static std::atomic<uint64_t> s_vues[64] {};
	// Plafond : une fois les 64 entrees pleines, chaque nouvelle page imprimait a chaque faute (227 000
	// lignes en 7 min dans serie-mc, ce qui coute des fps). Au-dela de 400 lignes : plus rien, sauf la
	// page 0x248f87000 (une fois, par les 64 entrees).
	static std::atomic<uint32_t> s_lignes {0};
	if (s_lignes.load(std::memory_order_relaxed) >= 400 && (page >> 12) != 0x248f87u) { return; }
	s_lignes.fetch_add(1, std::memory_order_relaxed);
	for (auto& seen: s_vues) {
		if (seen.load(std::memory_order_relaxed) == page && page != 0) { return; }
	}
	for (auto& seen: s_vues) {
		uint64_t libre = 0;
		if (seen.compare_exchange_strong(libre, page, std::memory_order_relaxed)) { break; }
	}
	const auto* owner = m_page_table.Find(page >> PageTable::kPageBits);
	Buffer*     buffer = owner != nullptr ? m_slot_buffers.try_get(*owner) : nullptr;
	const char* usage  = "aucun";
	const char* createur = owner != nullptr ? "inconnu" : "aucun";
	uint64_t    debut    = 0;
	uint64_t    taille   = 0;
	int         mappe    = -1;
	int         devlocal = -1;
	if (buffer != nullptr) {
		switch (buffer->Usage()) {
			case MemoryUsage::DeviceLocal: usage = "device-local"; break;
			case MemoryUsage::Upload: usage = "upload"; break;
			case MemoryUsage::Download: usage = "download"; break;
			case MemoryUsage::Stream: usage = "stream"; break;
		}
		debut  = buffer->CpuAddress();
		taille = buffer->Size();
		mappe  = buffer->Mapped().empty() ? 0 : 1;
#if defined(ARCHPC_ARCH)
		devlocal = buffer->IsDeviceLocal() ? 1 : 0;
#endif
		const auto tag = m_rb_owner_tag.find(debut);
		if (tag != m_rb_owner_tag.end()) {
			createur = tag->second == 1 ? "CreateBuffer" : tag->second == 2 ? "fragmentation" : "interne";
		}
	}
	std::fprintf(stderr,
	             "[rb-owner] page=%llx vaddr=%llx size=%llx usage=%s debut=%llx taille=%llx fin=%llx mappe=%d "
	             "devlocal=%d createur=%s t=%.1f s\n",
	             static_cast<unsigned long long>(page), static_cast<unsigned long long>(vaddr),
	             static_cast<unsigned long long>(size), usage, static_cast<unsigned long long>(debut),
	             static_cast<unsigned long long>(taille), static_cast<unsigned long long>(debut + taille),
	             mappe, devlocal, createur, static_cast<double>(Aps5FpNow()) / 1000000.0);
	std::fflush(stderr);
}

BufferId BufferCache::FindBuffer(uint64_t vaddr, uint64_t size) {
	if (vaddr == 0) {
		return NULL_BUFFER_ID;
	}
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid buffer discovery request\n");
	}
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner) {
		auto& buffer = m_slot_buffers[*owner];
		if (buffer.IsInBounds(vaddr, size)) {
			return *owner;
		}
	}
	return CreateBuffer(vaddr, size);
}

void BufferCache::CacheFaultedMemory(uint64_t vaddr, uint64_t size) {
	for (size_t i = 0; i < StaleRingSize; i++) {
		const auto address = m_stale_ring[i * 2].load(std::memory_order_relaxed);
		const auto length  = m_stale_ring[i * 2 + 1].load(std::memory_order_relaxed);
		if (length != 0 && address < vaddr + size && vaddr < address + length) {
			Common::HackNotice::Report(
			    "buffer released by age reached again by a device-address fault",
			    "BufferCache::CacheFaultedMemory", 0, 0,
			    "a shader read that memory before the buffer existed again (first read may be zero)");
			break;
		}
	}
	if (const auto id = FindBuffer(vaddr, size)) {
		m_slot_buffers[id].device_address_pinned = true;
	}
}

BufferCache::OverlapResult BufferCache::ResolveOverlaps(uint64_t vaddr, uint64_t size) {
	static constexpr int      StreamLeapThreshold = 16;
	static constexpr uint64_t StreamLeapSize      = CACHING_PAGESIZE * 128;

	auto       begin      = vaddr;
	auto       end        = vaddr + size;
	const auto find_first = [&](uint64_t address) {
		auto first = m_buffers.lower_bound(address);
		if (first != m_buffers.begin()) {
			const auto  previous = std::prev(first);
			const auto& buffer   = m_slot_buffers[previous->second];
			if (buffer.CpuAddress() + buffer.Size() > address) {
				first = previous;
			}
		}
		return first;
	};
	auto first           = find_first(begin);
	auto last            = first;
	int  stream_score    = 0;
	bool has_stream_leap = false;
	for (; last != m_buffers.end() && last->first < end; ++last) {
		const auto& buffer        = m_slot_buffers[last->second];
		const auto  buffer_begin  = buffer.CpuAddress();
		const auto  buffer_end    = buffer_begin + buffer.Size();
		const bool  expands_left  = buffer_begin < begin;
		const bool  expands_right = buffer_end > end;
		begin                     = std::min(begin, buffer_begin);
		end                       = std::max(end, buffer_end);
		if (!has_stream_leap && (stream_score += buffer.StreamScore()) > StreamLeapThreshold) {
			has_stream_leap = true;
			if (expands_left) {
				end += std::min(StreamLeapSize, (vaddr < LOWER_ADDRESS_SIZE ? LOWER_ADDRESS_SIZE
				                                       : LibKernel::Memory::kExtendedMemoryBase +
				                                             LibKernel::Memory::kExtendedMemorySize) - end);
			}
			if (expands_right) {
				const auto minimum = vaddr < LOWER_ADDRESS_SIZE
				                         ? CACHING_PAGESIZE * 2
				                         : LibKernel::Memory::kExtendedMemoryBase;
				if (begin > minimum) {
					begin -= std::min(StreamLeapSize, begin - minimum);
				}
				first = find_first(begin);
				begin = std::min(begin, first->first);
			}
		}
	}
	return {first, last, begin, end, has_stream_leap};
}

void BufferCache::JoinOverlap(BufferId new_id, BufferId overlap_id, bool accumulate_stream_score) {
	auto& new_buffer = m_slot_buffers[new_id];
	auto& overlap    = m_slot_buffers[overlap_id];
	if (accumulate_stream_score) {
		new_buffer.IncreaseStreamScore(overlap.StreamScore() + 1);
	}
	new_buffer.device_address_pinned |= overlap.device_address_pinned;
	new_buffer.CopyFrom(m_scheduler.Current(), overlap, 0,
	                    overlap.CpuAddress() - new_buffer.CpuAddress(), overlap.Size());
	NoteWrite(overlap.CpuAddress(), overlap.Size());
	DeleteBuffer(overlap_id);
}

BufferId BufferCache::CreateBuffer(uint64_t vaddr, uint64_t size) {
	const auto end = Common::AlignUp(vaddr + size, CACHING_PAGESIZE);
	vaddr = Common::AlignDown(vaddr, CACHING_PAGESIZE);
	size               = end - vaddr;
	const auto overlap = ResolveOverlaps(vaddr, size);

	const auto id = m_slot_buffers.insert(
	    m_graphics, m_scheduler, MemoryUsage::DeviceLocal, overlap.begin,
	    AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress, overlap.end - overlap.begin);
	const auto& buffer = m_slot_buffers[id];
	SetVulkanObjectNameF(m_graphics.device, buffer.Handle(),
	                     "Arch.GameBuffer[guest=0x{:016x} size=0x{:x}]", overlap.begin,
	                     overlap.end - overlap.begin);
	for (auto it = overlap.first; it != overlap.last;) {
		const auto old_id = (it++)->second;
		JoinOverlap(id, old_id, !overlap.has_stream_leap);
	}
	Aps5RbOwnerTag(buffer.CpuAddress(), 1);   // [rb-attrib] createur : CreateBuffer (defaut de page)
	RbV2::Proprietaire(buffer.CpuAddress(), buffer.Size(), "creation");
	Register(id);
	return id;
}

bool BufferCache::NoImageStartsAt(uint64_t vaddr) const noexcept {
	TextureCache::ImagePageTable::PageRange pages {};
	return TextureCache::ImagePageTable::TryGetPageRange(vaddr, 1, pages) &&
	       !m_texture_cache.m_registered_pages.Any(pages.first, pages.last_exclusive);
}

bool BufferCache::SynchronizeBuffer(Buffer& buffer, uint64_t vaddr, uint64_t size, bool is_written,
                                    bool is_texel_buffer) {
	if (!is_written && !m_memory_tracker.IsRegionCpuModified(vaddr, size)) {
		if (is_texel_buffer && !NoImageStartsAt(vaddr)) {
			return SynchronizeBufferFromImage(buffer, vaddr, size);
		}
		return false;
	}
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size = 0;
	vk::Buffer                  source;
	const MemoryTracker::UploadScope upload_scope;
	m_memory_tracker.ForEachUploadRange(
	    vaddr, size, is_written,
	    [&](uint64_t address, uint64_t bytes) noexcept {
		    copies.emplace_back(total_size, buffer.Offset(address), bytes);
		    total_size += bytes;
		    NoteUpload(address, bytes);
	    },
	    [&]() noexcept { source = UploadCopies(buffer, copies, total_size); }, m_device_sync_pass);
	RecordBufferUpload(buffer, copies, source);
	if (is_texel_buffer && !is_written && !NoImageStartsAt(vaddr)) {
		return SynchronizeBufferFromImage(buffer, vaddr, size);
	}
	return false;
}

void BufferCache::RecordBufferUpload(Buffer& buffer, std::span<const vk::BufferCopy> copies,
                                     vk::Buffer source) {
	if (source && m_upload_batching && source == m_staging_buffer.Handle()) {
		m_upload_batch_buffers.push_back(
		    {buffer.Handle(), buffer.BufferDeviceAddress(), static_cast<uint32_t>(copies.size())});
		m_upload_batch_copies.insert(m_upload_batch_copies.end(), copies.begin(), copies.end());
	} else if (source) {
		auto& command = m_scheduler.Current();
		command.EndRendering();
		const auto native = command.Handle();
		vk::BufferMemoryBarrier before {};
		before.srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite |
		                       vk::AccessFlagBits::eTransferRead |
		                       vk::AccessFlagBits::eTransferWrite;
		before.dstAccessMask       = vk::AccessFlagBits::eTransferWrite;
		before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.buffer              = buffer.Handle();
		before.offset              = 0;
		before.size                = buffer.Size();
		native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
		                       vk::PipelineStageFlagBits::eTransfer,
		                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &before, 0, nullptr);
		native.copyBuffer(source, buffer.Handle(), static_cast<uint32_t>(copies.size()),
		                  copies.data());
		auto after          = before;
		after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
		native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
		                       vk::PipelineStageFlagBits::eAllCommands,
		                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &after, 0, nullptr);
	}
}

void BufferCache::SynchronizeBuffers(std::span<Buffer* const>                       buffers,
                                     std::span<const std::pair<uint64_t, uint64_t>> ranges) {
	if (m_span_copies.size() < buffers.size()) {
		m_span_copies.resize(buffers.size());
	}
	m_span_sizes.assign(buffers.size(), 0);
	for (size_t index = 0; index < buffers.size(); index++) {
		m_span_copies[index].clear();
	}
	const MemoryTracker::UploadScope upload_scope;
	m_memory_tracker.ForEachUploadRanges(
	    ranges,
	    [&](size_t index, uint64_t address, uint64_t bytes) noexcept {
		    m_span_copies[index].emplace_back(m_span_sizes[index], buffers[index]->Offset(address),
		                                      bytes);
		    m_span_sizes[index] += bytes;
		    NoteUpload(address, bytes);
	    },
	    [&]() noexcept {
		    for (size_t index = 0; index < buffers.size(); index++) {
			    const auto source =
			        UploadCopies(*buffers[index], m_span_copies[index], m_span_sizes[index]);
			    RecordBufferUpload(*buffers[index], m_span_copies[index], source);
		    }
	    },
	    m_device_sync_pass);
}

vk::Buffer BufferCache::UploadCopies(Buffer& buffer, std::span<vk::BufferCopy> copies,
                                     uint64_t total_size) {
	if (copies.empty()) {
		return nullptr;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferUploadBytes, total_size);

	auto*      host_copies = m_scheduler.HostCopies();
	const auto ring        = m_staging_buffer.Mapped();
	const bool hand_over   = host_copies != nullptr && m_staging_buffer.IsCoherent() &&
	                         GuestGpu::IsGpuThread();
	const auto source = UploadMemory(m_graphics, m_scheduler, m_staging_buffer, total_size, 16,
	    vk::BufferUsageFlagBits::eTransferSrc, [&](uint8_t* mapped, uint64_t base_offset) {
		const bool in_ring =
		    hand_over && mapped >= ring.data() && mapped < ring.data() + ring.size();
		if (auto& deferred = MemoryTracker::DeferredProtects(); !deferred.empty()) {
			bool queued = in_ring;
			for (const auto& copy: copies) {
				queued = queued && LibKernel::Memory::FindBackingPointer(buffer.CpuAddress() + copy.dstOffset, copy.size) != nullptr;
			}
			for (const auto& item: deferred) {
				if (queued) {
					host_copies->Call(
					    [](void* manager, uint64_t address, uint64_t size) {
						    static_cast<RegionManager*>(manager)->ApplyDeferredProtection(address, size);
					    },
					    item.manager, item.address, item.size);
				} else {
					item.manager->ApplyDeferredProtection(item.address, item.size);
				}
			}
			deferred.clear();
			if (queued) m_protect_jobs = host_copies->Flush();
		}
		for (auto& copy: copies) {
			const auto  address = buffer.CpuAddress() + copy.dstOffset;
			const void* backing =
			    in_ring ? LibKernel::Memory::FindBackingPointer(address, copy.size) : nullptr;
			if (backing != nullptr) {
				host_copies->Copy(mapped + copy.srcOffset, backing, copy.size);
			} else {
				if (m_protect_jobs != 0 && host_copies != nullptr) {
					host_copies->WaitFor(m_protect_jobs);
					m_protect_jobs = 0;
				}
				if (!LibKernel::Memory::CopySparseMemory(address, mapped + copy.srcOffset, copy.size)) {
					EXIT("BufferCache: failed to read sparse guest buffer memory\n");
				}
			}
			copy.srcOffset += base_offset;
		}
	}, !m_upload_batching);
	return source.first->Handle();
}

void BufferCache::StreamGuestData(uint8_t* destination, uint64_t vaddr, uint64_t size) {
	auto* copies = m_scheduler.HostCopies();
	if (copies != nullptr && m_stream_buffer.IsCoherent() && GuestGpu::IsGpuThread()) {
		if (const void* source = Libs::LibKernel::Memory::FindBackingPointer(vaddr, size)) {
			if (m_stream_in_place) {
				copies->CopyInline(destination, source, size);
			} else {
				copies->Copy(destination, source, size);
			}
			return;
		}
	}
	if (!LibKernel::Memory::TryReadBacking(vaddr, destination, size) &&
	    !LibKernel::Memory::CopySparseMemory(vaddr, destination, size)) {
		EXIT("BufferCache: failed to read sparse guest buffer memory at 0x%" PRIx64 " size 0x%" PRIx64
		     "\n",
		     vaddr, size);
	}
}

std::optional<uint64_t> BufferCache::StreamGuestRange(uint64_t vaddr, uint64_t size) {
	if (size == 0 || m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		return std::nullopt;
	}
	const uint64_t base   = vaddr & ~uint64_t {255};
	const uint64_t bytes  = vaddr + size - base;
	const void*    source = Libs::LibKernel::Memory::FindBackingPointer(base, bytes);
	if (source == nullptr) {
		return std::nullopt;
	}
	auto [mapped, offset] = m_stream_buffer.Map(bytes, 256, false);
	if (mapped == nullptr) {
		return std::nullopt;
	}
	auto* copies = m_scheduler.HostCopies();
	if (copies != nullptr && m_stream_buffer.IsCoherent() && GuestGpu::IsGpuThread()) {
		if (m_stream_in_place) {
			copies->CopyInline(mapped, source, bytes);
		} else {
			copies->Copy(mapped, source, bytes);
		}
	} else {
		std::memcpy(mapped, source, bytes);
	}
	m_stream_buffer.Commit();
	return offset + (vaddr - base);
}

std::optional<uint64_t> BufferCache::FindStreamCopy(uint64_t vaddr, uint64_t size) {
	if (m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		return std::nullopt;
	}
	const auto& stream = (*m_stream_memo)[((vaddr ^ (size << 40u)) * 0x9e3779b97f4a7c15ull >> 32u) % StreamMemoSlots];
	if (stream.vaddr == vaddr && stream.size == size &&
	    stream.window == m_scheduler.Context().GetRenderExecutor().DrawWindow() &&
	    stream.lap == m_stream_buffer.Lap() && stream.write_generation == m_gpu_write_generation) {
		return stream.offset;
	}
	return std::nullopt;
}

void BufferCache::NoteStreamCopy(uint64_t vaddr, uint64_t size, uint64_t offset) {
	(*m_stream_memo)[((vaddr ^ (size << 40u)) * 0x9e3779b97f4a7c15ull >> 32u) % StreamMemoSlots] = {
	    .vaddr            = vaddr,
	    .size             = size,
	    .window           = m_scheduler.Context().GetRenderExecutor().DrawWindow(),
	    .lap              = m_stream_buffer.Lap(),
	    .write_generation = m_gpu_write_generation,
	    .offset           = offset};
}

StreamBuffer& BufferCache::GetTableUploadBuffer() {
	if (!m_table_upload) {
		m_table_upload = std::make_unique<StreamBuffer>(m_graphics, m_scheduler, MemoryUsage::Stream, 32 * MiB);
	}
	return *m_table_upload;
}

vk::DeviceAddress BufferCache::TableUpload(const void* data, uint64_t size) {
	if (!m_table_upload) {
		m_table_upload = std::make_unique<StreamBuffer>(m_graphics, m_scheduler, MemoryUsage::Stream, 32 * MiB);
	}
	return m_table_upload->BufferDeviceAddress() + m_table_upload->Copy(data, size, 16);
}

uint64_t BufferCache::StreamUpload(const void* data, uint64_t size, uint64_t alignment) {
	auto* copies = m_scheduler.HostCopies();
	if (copies == nullptr || !m_stream_buffer.IsCoherent() || !GuestGpu::IsGpuThread()) {
		return m_stream_buffer.Copy(data, size, alignment);
	}
	const auto [mapped, offset] = m_stream_buffer.Map(size, alignment);
	EXIT_IF(mapped == nullptr);
	copies->CopyInline(mapped, data, size);
	m_stream_buffer.Commit();
	return offset;
}

namespace {

// [G3a] Levier 33 (tune "write-memo") : mesure du memo d'ecriture deja present (WrittenMemo) et
// variante de condition amont (65433d2, bufferCache.cpp:2248-2255). 0 = chemin d'origine au bit pres,
// 1 = compteurs seuls, 2 = condition amont (l'epoque CPU globale n'entre plus dans la cle).
constexpr int kWriteMemoSlot = 33;
extern "C" int Aps5TuneGet(int slot);
std::atomic<uint64_t> g_write_memo_hit {0};
std::atomic<uint64_t> g_write_memo_miss {0};
std::atomic<int64_t>  g_write_memo_stamp {0};

void WriteMemoCount(bool hit, int mode) {
	(hit ? g_write_memo_hit : g_write_memo_miss).fetch_add(1, std::memory_order_relaxed);
	const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::steady_clock::now().time_since_epoch())
	                        .count();
	int64_t last = g_write_memo_stamp.load(std::memory_order_relaxed);
	if (now - last >= 10000 && g_write_memo_stamp.compare_exchange_strong(last, now)) {
		char line[160];
		std::snprintf(line, sizeof(line), "[write-memo] mode=%d hit=%llu miss=%llu\n", mode,
		              static_cast<unsigned long long>(g_write_memo_hit.exchange(0)),
		              static_cast<unsigned long long>(g_write_memo_miss.exchange(0)));
		std::fputs(line, stderr);
		std::fflush(stderr);   // [G4] idem [batch-draw] : stdout bufferise perdrait tout
	}
}

} // namespace

}   // namespace Libs::Graphics
extern uint64_t g_aps5_acb_op_cs;
extern uint32_t g_aps5_acb_op_info;
extern uint64_t g_aps5_acb_recopie_max;
namespace Libs::Graphics { extern int g_aps5_acb_prive; }
extern int      g_aps5_acb_recopie;
extern bool     g_aps5_acb_sonde;
namespace Libs::Graphics {
static std::unordered_map<uint64_t, uint64_t> g_acb_ecrivain;   // [acb-q-dep] page -> dernier shader ecrivain
static void AcbEcr(bool ecrit, bool async, uint64_t vaddr, uint64_t size) {   // fil d'execution seulement
	struct Acc { uint64_t n = 0, octets = 0, lo = UINT64_MAX, hi = 0; };
	static std::map<std::tuple<uint64_t, uint32_t, bool, bool>, Acc> t;
	static uint64_t next = 0;
	auto& a = t[{g_aps5_acb_op_cs, g_aps5_acb_op_info, ecrit, async}];
	a.n++;
	a.octets += size;
	a.lo = std::min(a.lo, vaddr);
	a.hi = std::max(a.hi, vaddr + size);
	const uint64_t now = Aps5RbTNowNs();
	if (now < next) return;
	if (next != 0) {
		std::vector<std::pair<std::tuple<uint64_t, uint32_t, bool, bool>, Acc>> tri(t.begin(), t.end());
		std::sort(tri.begin(), tri.end(), [](const auto& x, const auto& y) { return x.second.n > y.second.n; });
		for (size_t i = 0; i < tri.size() && i < 16; i++) {
			const auto& [k, v] = tri[i];
			std::fprintf(stderr, "[acb-q-ecr] 10s %s cs=%llx file_jeu=%x op=%u file_vk=%s n=%llu moy=%llu o plage=%llx..%llx\n", std::get<2>(k) ? "ECRIT" : "lit  ",
			             (unsigned long long)std::get<0>(k), std::get<1>(k) >> 8u, std::get<1>(k) & 0xffu, std::get<3>(k) ? "async" : "gfx",
			             (unsigned long long)v.n, (unsigned long long)(v.octets / v.n), (unsigned long long)v.lo, (unsigned long long)v.hi);
		}
		std::fflush(stderr);
		t.clear();
	}
	next = now + 10'000'000'000ull;
}
std::pair<Buffer*, uint64_t> BufferCache::ObtainBuffer(uint64_t vaddr, uint64_t size,
                                                       bool is_written, bool is_texel_buffer,
                                                       BufferId id) {
	EXIT_IF(!(GuestRange {vaddr, size}.Valid()));
	if (Passes::Actif() && std::this_thread::get_id() == Passes::g_fil) Passes::Tampon(vaddr, size, is_written);   // [passes]
	if (is_written) ++s_tresse_ecritures;
	if (m_scheduler.AcbOpen()) {   // [acb-q]
		if (g_aps5_acb_prive != 0 && !is_written && !is_texel_buffer) {   // [acb-prive]
			if (const auto offset = AcbPrive(vaddr, size)) { return {&m_stream_buffer, *offset}; }
		}
		AcbNeedRange(vaddr, size, is_written);
		if (is_written) { AcbAttendreLecteurs(vaddr, size); }   // [acb-lect]
	} else if (!m_acb_ecrites.empty() && !is_written) {
		AcbLecteur(vaddr, size);
	}
	if (g_aps5_acb_sonde && vaddr < 0x260ac0000ull && vaddr + size > 0x2609a0000ull) {   // [acb-q-ecr]
		AcbEcr(is_written, m_scheduler.AcbOpen(), vaddr, size);
	}
	if (g_aps5_acb_sonde && is_written && size != 0 && size <= 0x40000) {   // [acb-q-dep]
		for (uint64_t p = vaddr >> 12u; p <= (vaddr + size - 1) >> 12u; p++) { g_acb_ecrivain[p] = g_aps5_acb_op_cs; }
	}
	// [a1-obtain] demande d ecriture sur nos plages : on journalise l appelant reel.
	if (is_written && Aps5A1On() != 0 && A1Trace::RecouvrePlages(vaddr, size)) {
		Aps5A1NoteObtain(vaddr, size);
	}
	// [rb-v2] (b) ecrivains GPU vus par ObtainBuffer(is_written)
	if (is_written && RbV2::Dedans(vaddr, size) && RbV2::Arme()) {
		void* bt[3] = {};
		RtlCaptureStackBackTrace(1, 3, bt, nullptr);
		RbV2::Ecrivain(vaddr, size, "obtain", bt);
	}

	const bool  small_read = !is_written && size <= CACHING_PAGESIZE;
	StreamMemo* stream     = nullptr;
	uint64_t    window     = 0;
	if (small_read && !m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		window = m_scheduler.Context().GetRenderExecutor().DrawWindow();
		stream = &(*m_stream_memo)[((vaddr ^ (size << 40u)) * 0x9e3779b97f4a7c15ull >> 32u) %
		                           StreamMemoSlots];
		if (stream->vaddr == vaddr && stream->size == size && stream->window == window &&
		    stream->lap == m_stream_buffer.Lap() &&
		    stream->write_generation == m_gpu_write_generation) {
			return {&m_stream_buffer, stream->offset};
		}
	}

	const bool  plain_read = !is_written;
	ObtainMemo* memo       = nullptr;
	uint64_t    cpu_epoch  = 0;
	const auto  page       = vaddr >> CACHING_PAGEBITS;
	const bool  in_page    = plain_read && size != 0 &&
	                         ((vaddr + size - 1) >> CACHING_PAGEBITS) == page;
	PageMemo*   page_memo  = nullptr;
	uint32_t    page_bits  = 0;
	if (plain_read) {
		cpu_epoch = CpuDirtyEpoch(vaddr, size);
		if (in_page) {
			page_memo = &(*m_page_memo)[(page * 0x9e3779b97f4a7c15ull >> 32u) % PageMemoSlots];
			const auto first = (vaddr & (CACHING_PAGESIZE - 1)) / TRACKER_PAGE_SIZE;
			const auto last  = ((vaddr + size - 1) & (CACHING_PAGESIZE - 1)) / TRACKER_PAGE_SIZE;
			page_bits        = ((2u << last) - 1u) & ~((1u << first) - 1u);
			if (page_memo->page == page && page_memo->buffer_epoch == m_buffer_set_epoch &&
			    page_memo->cpu_epoch == cpu_epoch && (page_memo->clean & page_bits) == page_bits &&
			    (!is_texel_buffer || NoImageStartsAt(vaddr))) {
				auto& buffer = m_slot_buffers[page_memo->id];
				TouchBuffer(buffer);
				return {&buffer, vaddr - page_memo->buffer_address};
			}
		} else {
			const auto hash = (vaddr ^ (size << 40u)) * 0x9e3779b97f4a7c15ull;
			memo            = &(*m_obtain_memo)[(hash >> 32u) % ObtainMemoSlots];
			if (memo->vaddr == vaddr && memo->size == size && memo->texel == is_texel_buffer &&
			    memo->buffer_epoch == m_buffer_set_epoch && memo->cpu_epoch == cpu_epoch &&
			    (!is_texel_buffer || NoImageStartsAt(vaddr))) {
				auto& buffer = m_slot_buffers[memo->id];
				TouchBuffer(buffer);
				return {&buffer, memo->offset};
			}
		}
	}

	if (stream != nullptr && m_memory_tracker.IsRegionCpuModified(vaddr, size)) {
		const auto alignment = std::max<uint64_t>(
		    m_graphics.physical_device_properties.limits.minUniformBufferOffsetAlignment, 1);
		auto [mapped, offset] = m_stream_buffer.Map(size, alignment, false);
		if (mapped != nullptr) {
			StreamGuestData(mapped, vaddr, size);
			m_stream_buffer.Commit();
			*stream = {.vaddr            = vaddr,
			           .size             = size,
			           .window           = window,
			           .lap              = m_stream_buffer.Lap(),
			           .write_generation = m_gpu_write_generation,
			           .offset           = offset};
			return {&m_stream_buffer, offset};
		}
	}

	if (IsBufferInvalid(id) || !m_slot_buffers[id].IsInBounds(vaddr, size)) {
		id = FindBuffer(vaddr, size);
	}
	WrittenMemo* written = nullptr;
	uint64_t     written_cpu_epoch = 0;
	uint64_t     written_gpu_epoch = 0;
	if (is_written) {
		const auto hash      = (vaddr ^ (size << 40u)) * 0x9e3779b97f4a7c15ull;
		const int  memo_mode = Aps5TuneGet(kWriteMemoSlot); // [G3a] 0 = origine
		written              = &(*m_written_memo)[(hash >> 32u) % WrittenMemoSlots];
		written_cpu_epoch    = RegionManager::CpuDirtyEpoch();
		written_gpu_epoch    = RegionManager::GpuCleanEpoch();
		const bool cpu_ok    = memo_mode == 2 || written->cpu_epoch == written_cpu_epoch;
		if (written->vaddr == vaddr && written->size == size &&
		    written->buffer_epoch == m_buffer_set_epoch && cpu_ok &&
		    written->gpu_epoch == written_gpu_epoch &&
		    (IsBufferInvalid(id) || id == written->id)) {
			if (memo_mode != 0) {
				WriteMemoCount(true, memo_mode);
			}
			auto& buffer = m_slot_buffers[written->id];
			TouchBuffer(buffer);
			m_gpu_write_generation++;
			if (m_gpu_modified_ranges.Add(vaddr, size)) {
				A1Trace::Src _a1_src("obtain-memo");
				NoteGpuModifiedChange(vaddr, size, true);
			}
			Aps5ClearCpLabels(vaddr, size);
			ForgetColorMetadataChecks(vaddr, size);
			NoteWrite(vaddr, size);
			return {&buffer, buffer.Offset(vaddr)};
		}
		if (memo_mode != 0) {
			WriteMemoCount(false, memo_mode);
		}
	}

	auto& buffer = m_slot_buffers[id];
	TouchBuffer(buffer);
	(void)SynchronizeBuffer(buffer, vaddr, size, is_written, is_texel_buffer);
	if (written != nullptr) {
		*written = {.vaddr        = vaddr,
		            .size         = size,
		            .buffer_epoch = m_buffer_set_epoch,
		            .cpu_epoch    = written_cpu_epoch,
		            .gpu_epoch    = written_gpu_epoch,
		            .id           = id};
	}
	if (page_memo != nullptr && (!is_texel_buffer || NoImageStartsAt(vaddr))) {
		const auto page_address = page << CACHING_PAGEBITS;
		if (page_memo->page == page && page_memo->buffer_epoch == m_buffer_set_epoch &&
		    page_memo->cpu_epoch == cpu_epoch && page_memo->id == id) {
			page_memo->clean |= page_bits;
		} else if (buffer.IsInBounds(page_address, CACHING_PAGESIZE)) {
			const bool all_clean =
			    !m_memory_tracker.IsRegionCpuModified(page_address, CACHING_PAGESIZE);
			*page_memo = {.page           = page,
			              .buffer_epoch   = m_buffer_set_epoch,
			              .cpu_epoch      = cpu_epoch,
			              .buffer_address = buffer.CpuAddress(),
			              .id             = id,
			              .clean          = all_clean ? AllPageBits : page_bits};
		}
	} else if (memo != nullptr && (!is_texel_buffer || NoImageStartsAt(vaddr))) {
		*memo = {.vaddr        = vaddr,
		         .size         = size,
		         .buffer_epoch = m_buffer_set_epoch,
		         .cpu_epoch    = cpu_epoch,
		         .offset       = buffer.Offset(vaddr),
		         .id           = id,
		         .texel        = is_texel_buffer};
	}
	if (is_written) {
		m_gpu_write_generation++;
		if (m_gpu_modified_ranges.Add(vaddr, size)) {
			A1Trace::Src _a1_src("obtain");
			NoteGpuModifiedChange(vaddr, size, true);
		}
		Aps5ClearCpLabels(vaddr, size);
		ForgetColorMetadataChecks(vaddr, size);
		NoteWrite(vaddr, size);
	}
	return {&buffer, buffer.Offset(vaddr)};
}

void BufferCache::PrepareDeviceAddressRead(uint64_t vaddr, uint64_t size) {
	if (vaddr == 0 || size == 0) {
		return;
	}
	if (m_scheduler.AcbOpen()) { AcbNeedRange(vaddr, size); }   // [acb-q]
	auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
	TouchBuffer(buffer);
	(void)SynchronizeBuffer(buffer, vaddr, size, false, false);
}

static bool AsyncImageStaging() {
	static const bool enabled = [] {
		if (const char* value = std::getenv("ARCH_ASYNC_IMAGE_STAGING"); value != nullptr && value[0] != '\0')
			return value[0] != '0';
		return ::Loader::DemonsSoulsTitle::IsSupportedGame();
	}();
	return enabled;
}

std::pair<Buffer*, uint64_t> BufferCache::ObtainBufferForImage(uint64_t vaddr, uint64_t size) {
	if (m_scheduler.AcbOpen()) { AcbNeedRange(vaddr, size); }   // [acb-q]
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner) {
		auto& buffer = m_slot_buffers[*owner];
		if (buffer.IsInBounds(vaddr, size)) {
			TouchBuffer(buffer);
			(void)SynchronizeBuffer(buffer, vaddr, size, false, false);
			return {&buffer, buffer.Offset(vaddr)};
		}
	}
	if (IsRegionGpuModified(vaddr, size)) {
		return ObtainBuffer(vaddr, size, false, false);
	}

	auto*      host_copies = m_scheduler.HostCopies();
	const auto ring        = m_staging_buffer.Mapped();
	const bool hand_over   = host_copies != nullptr && m_staging_buffer.IsCoherent() && GuestGpu::IsGpuThread() &&
	                         AsyncImageStaging();
	return UploadMemory(m_graphics, m_scheduler, m_staging_buffer, size, 16,
	    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eStorageBuffer,
	    [&](uint8_t* mapped, uint64_t) {
		if (hand_over && mapped >= ring.data() && mapped < ring.data() + ring.size()) {
			if (const void* backing = Libs::LibKernel::Memory::FindBackingPointer(vaddr, size)) {
				host_copies->Copy(mapped, backing, size);
				(void)host_copies->Flush();
				return;
			}
			thread_local std::vector<std::pair<const uint8_t*, uint64_t>> pieces;
			if (Libs::LibKernel::Memory::TryGetSparseBackingPieces(vaddr, size, pieces)) {
				uint64_t offset = 0;
				for (const auto& [piece, bytes]: pieces) {
					if (piece != nullptr) {
						host_copies->Copy(mapped + offset, piece, bytes);
					} else {
						host_copies->Call([](void*, uint64_t destination, uint64_t count) {
							std::memset(reinterpret_cast<void*>(destination), 0, count);
						}, nullptr, reinterpret_cast<uint64_t>(mapped + offset), bytes);
					}
					offset += bytes;
				}
				(void)host_copies->Flush();
				return;
			}
		}
		if (!Libs::LibKernel::Memory::TryReadSparseBacking(vaddr, mapped, size) &&
		    !Libs::LibKernel::Memory::CopySparseMemory(vaddr, mapped, size)) {
			EXIT("BufferCache: failed to read mapped guest image backing\n");
		}
	});
}

void BufferCache::DrainHostCopies() {
	if (auto* copies = m_scheduler.HostCopies(); copies != nullptr && GuestGpu::IsGpuThread()) {
		copies->Drain();
	}
}

void BufferCache::FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds) {
	m_gpu_write_generation++;
	if ((vaddr & 3u) != 0 || size == 0 || (size & 3u) != 0 || size > UINT64_MAX - vaddr) {
		EXIT("BufferCache: fill range must be dword aligned\n");
	}
	if (is_gds) {
		if (vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - vaddr) {
			EXIT("BufferCache: GDS fill range is out of bounds\n");
		}
		m_gds_buffer.Fill(vaddr, size, value);
		return;
	}
	if (vaddr == 0) {
		EXIT("BufferCache: invalid fill memory address\n");
	}
	(void)m_texture_cache.ClearMeta(vaddr);
	if (!IsRegionGpuModified(vaddr, size)) {
		InvalidateMemory(vaddr, size);
		m_texture_cache.InvalidateMemory(vaddr, size);
		DrainHostCopies();
		auto* destination = reinterpret_cast<uint32_t*>(vaddr);
		std::fill(destination, destination + size / sizeof(uint32_t), value);
		LibKernel::Memory::NoteEmulatorWrite(vaddr, size);
		return;
	}

	m_texture_cache.InvalidateMemoryFromGPU(vaddr, size);
	auto [dst, dst_offset] = ObtainBuffer(vaddr, size, true, true);
	dst->Fill(dst_offset, size, value);
}

bool BufferCache::ReplicateBuffer(uint64_t destination, uint64_t count, uint64_t source,
                                  uint64_t pattern) {
	const auto size = count * sizeof(uint32_t);
	const auto from = pattern * sizeof(uint32_t);
	if (destination == 0 || source == 0 || ((destination | source) & 3u) != 0 || count == 0 ||
	    pattern == 0 || (destination < source + from && source < destination + size) ||
	    m_texture_cache.FindImageFromRange(source, from)) {
		return false;
	}
	// [repli-double] (Claude, 22/12) Deux etats stables pour la meme recopie : si la page visee porte deja des octets ecrits par la
	// carte, on recopiait sur la carte, ce qui la gardait dans cet etat image apres image ; la visibilite calculee par le processeur
	// etait alors refusee ("carte matrice") et le jeu attendait la carte (44 contre 34 images/s face au chateau). Quand la source est
	// connue du processeur, ecrire les memes octets des deux cotes remet la zone dans le bon etat.
	if (const bool cible = IsRegionGpuModified(destination, size); cible || IsRegionGpuModified(source, from)) {
		static const bool double_actif = [] { const char* v = std::getenv("ARCHSTONE_REPLI_DOUBLE"); return v == nullptr || v[0] != '0'; }();
		static thread_local std::vector<uint8_t> octets_source;
		static std::atomic<uint64_t> doubles {0}, source_carte {0}, refus {0};
		if (!double_actif || size > 65536 || !GuestGpu::IsGpuThread()) return false;
		octets_source.resize(size);
		const auto debut = std::min(size, from);
		const bool lue   = LibKernel::Memory::TryReadGpuCleanBacking(source, octets_source.data(), debut);
		bool       fait  = false;
		if (lue) {
			for (uint64_t ecrit = debut; ecrit < size;) {
				const auto part = std::min(ecrit, size - ecrit);
				std::memcpy(octets_source.data() + ecrit, octets_source.data(), part);
				ecrit += part;
			}
			(void)m_texture_cache.ClearMeta(destination);
			DrainHostCopies();
			fait = cible ? WriteAroundGpuWrites(destination, octets_source.data(), size, 65536) : WriteThroughClean(destination, octets_source.data(), size);
		}
		const auto n = (fait ? doubles : lue ? refus : source_carte).fetch_add(1, std::memory_order_relaxed) + 1;
		if (fait && (n <= 3 || n % 50000 == 0)) {
			std::fprintf(stderr, "[repli-double] faits=%llu source_carte=%llu refus=%llu cible=%llx+%llx\n", static_cast<unsigned long long>(n),
			             static_cast<unsigned long long>(source_carte.load()), static_cast<unsigned long long>(refus.load()),
			             static_cast<unsigned long long>(destination), static_cast<unsigned long long>(size));
		}
		return fait;
	}
	m_gpu_write_generation++;
	(void)m_texture_cache.ClearMeta(destination);
	static std::atomic<uint64_t> directs {0}, anciens {0}, octets {0};
	if (size <= 65536 && GuestGpu::IsGpuThread()) {   // [repli-direct]
		static thread_local std::vector<uint8_t> copie;
		copie.resize(size);
		const auto debut = std::min(size, from);
		DrainHostCopies();
		std::memcpy(copie.data(), reinterpret_cast<const void*>(source), debut);
		for (uint64_t ecrit = debut; ecrit < size;) {
			const auto part = std::min(ecrit, size - ecrit);
			std::memcpy(copie.data() + ecrit, copie.data(), part);
			ecrit += part;
		}
		if (WriteThroughClean(destination, copie.data(), size)) {
			octets.fetch_add(size, std::memory_order_relaxed);
			if (const auto n = directs.fetch_add(1, std::memory_order_relaxed) + 1; n == 1 || n % 50000 == 0) {
				std::fprintf(stderr, "[repli-direct] directs=%llu anciens=%llu octets/recopie=%llu\n", static_cast<unsigned long long>(n),
				             static_cast<unsigned long long>(anciens.load()), static_cast<unsigned long long>(octets.load() / n));
			}
			return true;
		}
	}
	if (const auto n = anciens.fetch_add(1, std::memory_order_relaxed) + 1; n % 50000 == 0) {
		std::fprintf(stderr, "[repli-direct] anciens=%llu directs=%llu taille=%llu\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(directs.load()),
		             static_cast<unsigned long long>(size));
	}
	InvalidateMemory(destination, size);
	m_texture_cache.InvalidateMemory(destination, size);
	DrainHostCopies();
	auto*      target = reinterpret_cast<uint8_t*>(destination);
	const auto first  = std::min(size, from);
	std::memcpy(target, reinterpret_cast<const void*>(source), first);
	for (uint64_t written = first; written < size;) {
		const auto chunk = std::min(written, size - written);
		std::memcpy(target + written, target, chunk);
		written += chunk;
	}
	LibKernel::Memory::NoteEmulatorWrite(destination, size);
	return true;
}

void BufferCache::CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
                             bool src_gds) {
	m_gpu_write_generation++;
	const bool dst_memory = !dst_gds;
	const bool src_memory = !src_gds;
	if ((dst_memory && dst_vaddr == 0) || (src_memory && src_vaddr == 0) || size == 0 ||
	    ((dst_gds || src_gds) && ((dst_vaddr | src_vaddr | size) & 3u) != 0) ||
	    size > UINT64_MAX - dst_vaddr || size > UINT64_MAX - src_vaddr || (dst_gds && src_gds) ||
	    (dst_gds && (dst_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - dst_vaddr)) ||
	    (src_gds && (src_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - src_vaddr))) {
		EXIT("BufferCache: invalid copy range, src=0x%016" PRIx64 " dst=0x%016" PRIx64
		     " size=0x%016" PRIx64 " src_gds=%d dst_gds=%d\n",
		     src_vaddr, dst_vaddr, size, static_cast<int>(src_gds), static_cast<int>(dst_gds));
	}
	if (src_memory && dst_memory && !IsRegionRegistered(dst_vaddr, size) &&
	    m_texture_cache.CopyToImage(dst_vaddr, src_vaddr, size)) {
		return;
	}
	if (src_memory && dst_memory && !IsRegionGpuModified(dst_vaddr, size) &&
	    !IsRegionGpuModified(src_vaddr, size) && !m_texture_cache.FindImageFromRange(src_vaddr, size)) {
		DrainHostCopies();
		std::memcpy(reinterpret_cast<void*>(dst_vaddr), reinterpret_cast<const void*>(src_vaddr),
		            size);
		LibKernel::Memory::NoteEmulatorWrite(dst_vaddr, size);
		return;
	}

	auto& command = m_scheduler.Current();
	if (dst_memory) {
		m_texture_cache.InvalidateMemoryFromGPU(dst_vaddr, size);
	}
	const auto src_id      = src_memory ? FindBuffer(src_vaddr, size) : BufferId {};
	const auto dst_id      = dst_memory ? FindBuffer(dst_vaddr, size) : BufferId {};
	auto [src, src_offset] = src_memory ? ObtainBuffer(src_vaddr, size, false, true, src_id)
	                                    : std::pair {&m_gds_buffer, src_vaddr};
	auto [dst, dst_offset] = dst_memory ? ObtainBuffer(dst_vaddr, size, true, true, dst_id)
	                                    : std::pair {&m_gds_buffer, dst_vaddr};
	dst->CopyFrom(command, *src, src_offset, dst_offset, size);
}

// [acb-q-dep] dernier shader ecrivain par page de 4 Kio (fil d'execution) et tableau des dependances prises

extern uint64_t g_aps5_acb_zones[4][2];   // [acb-zone] graphicsRun.cpp (fil d'execution)
extern int      g_aps5_acb_nzones;
extern int      g_aps5_acb_lecteurs;
extern uint64_t g_aps5_acb_borne;   // [acb-borne] graphicsRun.cpp
static void AcbDep(int envoi, uint64_t vaddr, uint64_t size, uint64_t ecrivain = 0) {
	if (!g_aps5_acb_sonde) { return; }
	static std::map<std::tuple<uint64_t, int, uint64_t, uint64_t>, uint32_t> t;
	static uint64_t next = 0;
	if (envoi == 0) {
		for (uint64_t p = vaddr >> 12u, n = 0; p <= (vaddr + size - 1) >> 12u && n < 64; p++, n++) {
			if (const auto it = g_acb_ecrivain.find(p); it != g_acb_ecrivain.end()) { ecrivain = it->second; break; }
		}
	}
	t[{g_aps5_acb_op_cs, envoi, ecrivain, size > 0x100000 ? 0 : vaddr >> 16u}]++;
	const uint64_t now = Aps5RbTNowNs();
	if (now < next) return;
	if (next != 0) {
		std::vector<std::pair<std::tuple<uint64_t, int, uint64_t, uint64_t>, uint32_t>> tri(t.begin(), t.end());
		std::sort(tri.begin(), tri.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
		for (size_t i = 0; i < tri.size() && i < 24; i++) {
			const auto& [k, n] = tri[i];
			std::fprintf(stderr, "[acb-q-dep] 10s n=%u cs=%llx attend %s page64K=%llx0000 ecrivain=%llx\n", n, (unsigned long long)std::get<0>(k),
			             std::get<1>(k) == 2 ? "IMAGE" : std::get<1>(k) == 1 ? "ENVOI" : "ecriture", (unsigned long long)std::get<3>(k), (unsigned long long)std::get<2>(k));
		}
		std::fflush(stderr);
		t.clear();
	}
	next = now + 10'000'000'000ull;
}

}   // namespace Libs::Graphics
void Aps5AcbDepImage(uint64_t adresse, uint64_t ecrivain) { Libs::Graphics::AcbDep(2, adresse, 1, ecrivain); }
namespace Libs::Graphics {
// [acb-prive] quoi : 0 = servi en prive, 1 = refus (carte), 2 = refus (taille), 3 = envoi dans le tampon partage depuis la 2e file
static void AcbPriveNote(int quoi, uint64_t octets) {
	static std::map<uint64_t, std::array<uint64_t, 8>> t;
	static uint64_t next = 0;
	auto& c = t[g_aps5_acb_op_cs];
	c[quoi * 2]++;
	c[quoi * 2 + 1] += octets;
	const uint64_t now = Aps5RbTNowNs();
	if (now < next) { return; }
	if (next != 0) {
		for (const auto& [cs, v]: t) {
			std::fprintf(stderr, "[acb-prive] 10s mode=%d cs=%llx prive=%llu/%lluKo refus_carte=%llu refus_taille=%llu ENVOI_PARTAGE=%llu/%lluKo\n", g_aps5_acb_prive,
			             (unsigned long long)cs, (unsigned long long)v[0], (unsigned long long)v[1] >> 10u, (unsigned long long)v[2], (unsigned long long)v[4],
			             (unsigned long long)v[6], (unsigned long long)v[7] >> 10u);
		}
		std::fflush(stderr);
		t.clear();
	}
	next = now + 10'000'000'000ull;
}
bool BufferCache::AcbPriveVoulu(uint64_t vaddr, uint64_t size) {
	if (g_aps5_acb_prive == 0 || size == 0) { return false; }
	const uint64_t borne = std::min<uint64_t>(size, 0x1000000ull);
	bool           neuf  = m_memory_tracker.IsRegionCpuModified(vaddr, borne);
	if (!neuf) {
		m_upload_ticks.ForEachAbove(vaddr, vaddr + borne, [&] { return m_scheduler.GetMasterSemaphore().KnownGpuTick(); },
		                            [&](uint64_t tick) { neuf |= m_scheduler.AcbPending(tick); });
	}
	return neuf;
}
std::optional<uint64_t> BufferCache::AcbPrive(uint64_t vaddr, uint64_t size) {
	if (size == 0) { return std::nullopt; }
	bool neuf = m_memory_tracker.IsRegionCpuModified(vaddr, std::min<uint64_t>(size, 0x1000000ull));
	if (!neuf) {
		m_upload_ticks.ForEachAbove(vaddr, vaddr + std::min<uint64_t>(size, 0x1000000ull), [&] { return m_scheduler.GetMasterSemaphore().KnownGpuTick(); },
		                            [&](uint64_t tick) { neuf |= m_scheduler.AcbPending(tick); });
	}
	if (!neuf) { return std::nullopt; }   // deja dans le tampon partage, envoi fini
	if (size > 0x40000ull) { AcbPriveNote(2, size); return std::nullopt; }
	const auto offset = StreamGuestRange(vaddr, size);
	AcbPriveNote(offset ? 0 : 1, size);
	return offset;
}

// [acb-lect] la file graphique lit des pages que la 2e file ecrit : noter le tick.
void BufferCache::AcbLecteur(uint64_t vaddr, uint64_t size) {
	if (size == 0 || size > 0x1000000ull || vaddr + size > (1ull << 40u)) { return; }
	for (uint64_t b = vaddr >> 16u; b <= (vaddr + size - 1) >> 16u; b++) {
		if ((m_acb_ecrites[b >> 6u] >> (b & 63u)) & 1u) { m_acb_lectures.Assign(vaddr, vaddr + size, m_scheduler.CurrentTick()); return; }
	}
}
// [acb-lect] la 2e file va ecrire : les lecteurs graphiques plus anciens doivent avoir fini (ils verraient la valeur suivante).
void BufferCache::AcbAttendreLecteurs(uint64_t vaddr, uint64_t size) {
	if (size == 0 || size > 0x1000000ull || vaddr + size > (1ull << 40u)) { return; }
	if (m_acb_ecrites.empty()) { m_acb_ecrites.assign(1u << 18u, 0); m_acb_lectures.AcbBlocks(); }
	for (uint64_t b = vaddr >> 16u; b <= (vaddr + size - 1) >> 16u; b++) { m_acb_ecrites[b >> 6u] |= 1ull << (b & 63u); }
	uint64_t pire = 0;
	m_acb_lectures.ForEachAbove(vaddr, vaddr + size, [&] { return m_scheduler.GetMasterSemaphore().KnownGpuTick(); }, [&](uint64_t tick) {
		if (m_scheduler.AcbPending(tick)) { pire = std::max(pire, tick); }
	});
	static std::map<uint64_t, std::array<uint64_t, 2>> t;   // cs -> {ecritures, avec lecteur en attente}
	static uint64_t next = 0;
	auto& c = t[g_aps5_acb_op_cs];
	c[0]++;
	if (pire != 0) {
		c[1]++;
		if (g_aps5_acb_lecteurs != 0) { m_scheduler.AcbNeed(pire, CommandScheduler::AcbWhy::Other); }
	}
	if (const uint64_t now = Aps5RbTNowNs(); now >= next) {
		if (next != 0) {
			std::fprintf(stderr, "[acb-lect] 10s mode=%d", g_aps5_acb_lecteurs);
			for (const auto& [cs, v]: t) { std::fprintf(stderr, " | cs=%llx ecritures=%llu lecteur_en_attente=%llu", (unsigned long long)cs, (unsigned long long)v[0], (unsigned long long)v[1]); }
			std::fprintf(stderr, "\n");
			std::fflush(stderr);
		}
		t.clear();
		next = now + 10'000'000'000ull;
	}
}

// [acb-q] un tick async qui touche [vaddr, vaddr+size) attend les ticks graphiques qui l'ont ecrit ou televerse.
void BufferCache::AcbNeedRange(uint64_t vaddr, uint64_t size, bool ecrit) {
	if (g_aps5_acb_borne != 0 && size > 0x10000000ull) { size = g_aps5_acb_borne << 10u; }   // [acb-borne]
	// un tick deja fini ou deja attendu n'apporte rien (AcbNeed le rejette) : sauter les blocs entiers en dessous
	const auto seuil = [&] { return std::max(m_scheduler.AcbNeeded(), m_scheduler.GetMasterSemaphore().KnownGpuTick()); };
	const uint64_t avant = m_scheduler.AcbNeeded();
	m_write_ticks.ForEachAbove(vaddr, vaddr + size, seuil, [&](uint64_t tick) { m_scheduler.AcbNeed(tick, CommandScheduler::AcbWhy::Write); });
	const uint64_t milieu = m_scheduler.AcbNeeded();
	if (milieu != avant) {
		AcbDep(0, vaddr, size);
		if (g_aps5_acb_sonde) {   // [acb-q-plage]
			static std::map<std::tuple<uint64_t, uint64_t, uint64_t, uint64_t, uint64_t>, uint32_t> t;
			static uint64_t next = 0;
			int n = 0;
			m_write_ticks.ForEachAbove(vaddr, vaddr + size, [&] { return m_scheduler.GetMasterSemaphore().KnownGpuTick(); }, [&](uint64_t tick, uint64_t lo, uint64_t hi) {
				if (m_scheduler.AcbIsTick(tick) || m_scheduler.GetMasterSemaphore().KnownGpuTick() >= tick || n++ >= 12) { return; }
				const auto it = g_acb_ecrivain.find(lo >> 12u);
				t[{g_aps5_acb_op_cs, vaddr, size, lo & ~0xfffull, it != g_acb_ecrivain.end() ? it->second : 0}]++;
				(void)hi;
			});
			const uint64_t now = Aps5RbTNowNs();
			if (now >= next) {
				std::vector<std::pair<uint32_t, std::tuple<uint64_t, uint64_t, uint64_t, uint64_t, uint64_t>>> tri;
				for (const auto& [k, v]: t) { tri.emplace_back(v, k); }
				std::sort(tri.rbegin(), tri.rend());
				for (size_t i = 0; i < tri.size() && i < 24; i++) {
					const auto& [cs, v, s, l, e] = tri[i].second;
					std::fprintf(stderr, "[acb-q-plage] n=%u cs=%llx plage=%llx+%llx ecrit=%llx par %llx\n", tri[i].first, (unsigned long long)cs,
					             (unsigned long long)v, (unsigned long long)s, (unsigned long long)l, (unsigned long long)e);
				}
				std::fflush(stderr);
				t.clear(); next = now + 10'000'000'000ull;
			}
		}
	}
	static const bool recopie = [] {
		const char* v = std::getenv("APS5_ACB_RECOPIE");
		return v != nullptr && std::atoi(v) != 0;
	}();
	if (!(g_aps5_acb_recopie >= 0 ? g_aps5_acb_recopie != 0 : recopie)) {
		m_upload_ticks.ForEachAbove(vaddr, vaddr + size, seuil, [&](uint64_t tick) { m_scheduler.AcbNeed(tick, CommandScheduler::AcbWhy::Upload); });
	} else {
		uint64_t pire = 0;
		m_acb_plages.clear();
		m_upload_ticks.ForEachAbove(vaddr, vaddr + size, seuil, [&](uint64_t tick, uint64_t lo, uint64_t hi) {
			if (!m_scheduler.AcbPending(tick)) { return; }
			pire = std::max(pire, tick);
			m_acb_plages.emplace_back(lo, hi);
		});
		if (pire != 0 && (ecrit || !AcbRecopie(m_acb_plages)))   // [acb-ecrase]
		 { m_scheduler.AcbNeed(pire, CommandScheduler::AcbWhy::Upload); }
	}
	if (m_scheduler.AcbNeeded() != milieu) {
		AcbDep(1, vaddr, size);
		static uint64_t s_next = 0;   // [acb-gros]
		if (const uint64_t now = Aps5RbTNowNs(); g_aps5_acb_sonde && size > 0x100000ull && now >= s_next) {
			s_next = now + 2'000'000'000ull;
			std::fprintf(stderr, "[acb-gros] cs=%llx lie=%llx+%llx ecrit=%d en attente :", (unsigned long long)g_aps5_acb_op_cs, (unsigned long long)vaddr, (unsigned long long)size, ecrit ? 1 : 0);
			int n = 0;
			m_upload_ticks.ForEachAbove(vaddr, vaddr + size, [&] { return m_scheduler.GetMasterSemaphore().KnownGpuTick(); }, [&](uint64_t tick, uint64_t lo, uint64_t hi) {
				if (m_scheduler.AcbIsTick(tick) || m_scheduler.GetMasterSemaphore().KnownGpuTick() >= tick) { return; }
				if (n++ < 10) { std::fprintf(stderr, " %llx+%llx", (unsigned long long)lo, (unsigned long long)(hi - lo)); }
			});
			std::fprintf(stderr, " (%d morceaux)\n", n);
			std::fflush(stderr);
		}
	}
}

bool BufferCache::AcbRecopie(std::span<const std::pair<uint64_t, uint64_t>> plages) {
	static uint64_t s_ok = 0, s_octets = 0, s_deja = 0, s_refus[4] {}, s_next = 0;
	const auto      rapport = [&] {
		const uint64_t now = Aps5RbTNowNs();
		if (now < s_next) { return; }
		if (s_next != 0) {
			std::fprintf(stderr, "[acb-q-recopie] 10s ok=%llu octets=%llu deja=%llu modif_cpu_ok/refus(taille=%llu cpu_ok=%llu carte=%llu tampon=%llu)\n",
			             (unsigned long long)s_ok, (unsigned long long)s_octets, (unsigned long long)s_deja, (unsigned long long)s_refus[0],
			             (unsigned long long)s_refus[1], (unsigned long long)s_refus[2], (unsigned long long)s_refus[3]);
			std::fflush(stderr);
		}
		s_ok = s_octets = s_deja = s_refus[0] = s_refus[1] = s_refus[2] = s_refus[3] = 0;
		s_next = now + 10'000'000'000ull;
	};
	rapport();
	if (m_acb_recopie_tick != m_scheduler.CurrentTick()) {
		m_acb_recopie_tick = m_scheduler.CurrentTick();
		m_acb_recopiees.clear();
	}
	uint64_t total = 0;
	for (const auto& [lo, hi]: plages) { total += hi - lo; }
	if (total > g_aps5_acb_recopie_max || plages.size() > 100000) {
		static uint64_t s_pire = 0;
		if (total > s_pire) { s_pire = total; std::fprintf(stderr, "[acb-q-recopie] refus taille : %llu octets en %zu plages cs=%llx\n", (unsigned long long)total, plages.size(), (unsigned long long)g_aps5_acb_op_cs); }
		s_refus[0]++;
		return false;
	}
	for (const auto& [lo, hi]: plages) {
		const uint64_t pa = Common::AlignDown(lo, TRACKER_PAGE_SIZE);
		const uint64_t pb = Common::AlignUp(hi, TRACKER_PAGE_SIZE);
		if (m_gpu_modified_ranges.Intersects(pa, pb - pa) || m_memory_tracker.IsRegionGpuModified(pa, pb - pa)) { s_refus[2]++; return false; }
		const auto* owner = m_page_table.Find(lo >> PageTable::kPageBits);
		if (owner == nullptr || !*owner || !m_slot_buffers[*owner].IsInBounds(lo, hi - lo)) { s_refus[3]++; return false; }
	}
	for (const auto& [lo, hi]: plages) {
		if (m_memory_tracker.IsRegionCpuModified(lo, hi - lo)) {
			s_refus[1]++;   // ici : plages modifiees entre-temps (recopiees puis redeclarees)
			m_acb_remarques.emplace_back(Common::AlignDown(lo, TRACKER_PAGE_SIZE), Common::AlignUp(hi, TRACKER_PAGE_SIZE));
		}
		auto it = m_acb_recopiees.upper_bound(lo);
		if (it != m_acb_recopiees.begin() && std::prev(it)->second >= hi) { s_deja++; continue; }
		auto&                         buffer = m_slot_buffers[*m_page_table.Find(lo >> PageTable::kPageBits)];
		std::array<vk::BufferCopy, 1> copie {vk::BufferCopy {0, buffer.Offset(lo), hi - lo}};
		const auto                    source = UploadCopies(buffer, copie, hi - lo);
		RecordBufferUpload(buffer, copie, source);
		auto& fin = m_acb_recopiees[lo];
		fin       = std::max(fin, hi);
		s_ok++;
		s_octets += hi - lo;
	}
	return true;
}

void BufferCache::AcbRemarquer() {
	if (m_acb_remarques.empty() || m_scheduler.AcbOpen()) { return; }
	std::sort(m_acb_remarques.begin(), m_acb_remarques.end());
	uint64_t fin = 0;
	for (const auto& [lo, hi]: m_acb_remarques) {
		const uint64_t debut = std::max(lo, fin);
		if (debut >= hi) { continue; }
		fin = hi;
		for (uint64_t p = debut; p < hi; p += TRACKER_PAGE_SIZE) {   // page par page : jamais CPU et carte a la fois
			if (m_gpu_modified_ranges.Intersects(p, TRACKER_PAGE_SIZE) || m_memory_tracker.IsRegionGpuModified(p, TRACKER_PAGE_SIZE)) {
				static uint64_t s_n = 0;
				if ((s_n++ % 1000) == 0) { std::fprintf(stderr, "[acb-q-recopie] page re-ecrite par la carte, non redeclaree : n=%llu\n", (unsigned long long)s_n); }
				continue;
			}
			m_memory_tracker.MarkRegionAsCpuModified(p, TRACKER_PAGE_SIZE);
		}
	}
	m_acb_remarques.clear();
}

void BufferCache::AcbNoteUpload(uint64_t address, uint64_t bytes) noexcept {
	bool dedans = false;
	for (int i = 0; i < g_aps5_acb_nzones; i++) { dedans |= address < g_aps5_acb_zones[i][1] && address + bytes > g_aps5_acb_zones[i][0]; }
	if (dedans && !m_scheduler.AcbOpen()) {
		static uint64_t s_n = 0;   // [acb-zone] envoi graphique restant dans la zone (plage liee explicitement)
		if ((s_n++ % 500) == 0) {
			std::fprintf(stderr, "[acb-zone] ENVOI GRAPHIQUE restant n=%llu cs=%llx op=%x %llx+%llx\n", (unsigned long long)s_n, (unsigned long long)g_aps5_acb_op_cs,
			             g_aps5_acb_op_info, (unsigned long long)address, (unsigned long long)bytes);
		}
	}
	if (m_scheduler.AcbOpen()) { AcbPriveNote(3, bytes); }   // [acb-prive]
	if (m_graphics.acb_queue && m_scheduler.AcbOpen()) {   // un televersement graphique plus ancien encore en attente reste la reference
		bool attente = false;
		m_upload_ticks.ForEach(address, address + bytes, [&](uint64_t tick) { attente |= tick < m_scheduler.CurrentTick() && !m_scheduler.AcbIsTick(tick) && !m_scheduler.IsFree(tick); });
		if (attente) { return; }
	}
	if (m_graphics.acb_queue) { m_upload_ticks.Assign(address, address + bytes, m_scheduler.CurrentTick()); }
}

void BufferCache::WriteTicks::Assign(uint64_t begin, uint64_t end, uint64_t tick) {
	if (begin >= end) {
		return;
	}
	auto& recent = m_recent[((begin ^ (end << 24u)) * 0x9e3779b97f4a7c15ull) >> 56u];
	if (recent.begin == begin && recent.end == end && recent.tick == tick) {
		return;
	}
	recent = {begin, end, tick};
	AcbMark(begin, end, tick);   // [acb-q]
	m_ranges.Assign(begin, end, tick);   // [nuit]
}

uint64_t BufferCache::WriteTicks::Latest(uint64_t begin, uint64_t end) const {
	uint64_t latest = 0;
	uint64_t cursor = begin;
	for (auto o = m_ranges.Depart(begin); !m_ranges.Fini(o) && m_ranges.Debut(o) < end && cursor < end; m_ranges.Suivant(o)) {
		if (m_ranges.Fin(o) <= cursor) {
			continue;
		}
		if (m_ranges.Debut(o) > cursor) {
			return UINT64_MAX;
		}
		latest = std::max(latest, m_ranges.Tick(o));
		cursor = m_ranges.Fin(o);
	}
	return cursor >= end ? latest : UINT64_MAX;
}

// [guest-stale v2] plus grand tick engage sur [begin,end), trous ignores (0 = aucune ecriture engagee).
uint64_t BufferCache::WriteTicks::MaxIgnoringGaps(uint64_t begin, uint64_t end) const {
	uint64_t latest = 0;
	for (auto o = m_ranges.Depart(begin); !m_ranges.Fini(o) && m_ranges.Debut(o) < end; m_ranges.Suivant(o)) {
		if (m_ranges.Fin(o) > begin) {
			latest = std::max(latest, m_ranges.Tick(o));
		}
	}
	return latest;
}

void BufferCache::NoteReadbackWait(uint64_t begin, uint64_t end, bool device_address,
                                   bool drained) {
	const auto count = ++m_readback_count;
	if (device_address && (drained || m_device_address_hot != 0)) {
		m_device_address_hot = count;
	}
	std::erase_if(m_readback_hot, [count](const HotReadback& hot) {
		return count - hot.last_hit >= HotReadbackLifetime;
	});
	begin = Common::AlignDown(begin, TRACKER_PAGE_SIZE);
	end   = Common::AlignUp(end, TRACKER_PAGE_SIZE);
	for (auto& hot: m_readback_hot) {
		if (begin < hot.end && hot.begin < end) {
			hot.begin    = std::min(hot.begin, begin);
			hot.end      = std::max(hot.end, end);
			hot.last_hit = count;
			return;
		}
	}
	if (drained && !device_address) {
		if (m_readback_hot.size() == MaxHotReadbacks) {
			m_readback_hot.erase(std::ranges::min_element(m_readback_hot, {}, &HotReadback::last_hit));
		}
		m_readback_hot.push_back({begin, end, count});
	}
}

bool BufferCache::TakeFlushRequest() {
	if (!m_flush_requested) {
		return false;
	}
	if (m_flush_deferred_tick != 0 && m_scheduler.CurrentTick() != m_flush_deferred_tick) {
		m_flush_requested     = false;
		m_flush_deferred_tick = 0;
		return false;
	}
	const auto now = std::chrono::steady_clock::now();
	if (now - m_last_requested_flush < MinRequestedFlushInterval) {
		m_flush_deferred_tick = m_scheduler.CurrentTick();
		return false;
	}
	m_last_requested_flush = now;
	m_flush_requested      = false;
	m_flush_deferred_tick  = 0;
	return true;
}

bool BufferCache::CommitWriteTicks() {
	if (Aps5GpuPaceOn()) {   // [gpu-pace] menage + soumission des copies dont le tick vient d'etre soumis
		PaceSweep();
	}
	if (m_pending_writes.empty() && !m_device_address_pending) {
		return TakeFlushRequest();
	}
	const auto tick = m_scheduler.CurrentTick();
	for (const auto& [vaddr, size]: m_pending_writes) {
		m_write_ticks.Assign(vaddr, vaddr + size, tick);
	}
	if (GuestStaleMode() == 2) {   // [guest-stale v2] reproteger les pages servies sans attente
		std::vector<std::pair<uint64_t, uint64_t>> again;
		{
			std::lock_guard lock(g_gst2_lock);
			if (!g_stale_pages.empty()) {
				for (const auto& [vaddr, size]: m_pending_writes) {
					for (uint64_t page = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE); page < vaddr + size; page += TRACKER_PAGE_SIZE) {
						if (g_stale_pages.erase(page) != 0) again.emplace_back(vaddr, size);
					}
				}
			}
		}
		for (const auto& [vaddr, size]: again) NoteGpuWrites(vaddr, size);
	}
	if (!m_mirror_lines.empty()) {
		for (const auto& [vaddr, size]: m_pending_writes) {
			MarkMirrorLinesWritten(vaddr, size, tick);
		}
	}
	m_pending_writes.clear();
	if (m_device_address_pending) {
		m_device_address_pending = false;
		m_device_address_tick    = tick;
	}
	return TakeFlushRequest();
}

void BufferCache::MarkMirrorLinesWritten(uint64_t vaddr, uint64_t size, uint64_t tick) {
	const auto end = size > UINT64_MAX - vaddr ? UINT64_MAX : vaddr + size;
	for (auto it = m_mirror_lines.lower_bound(Common::AlignDown(vaddr, MirrorLineSize));
	     it != m_mirror_lines.end() && it->first < end; ++it) {
		auto& line = it->second;
		line.tick  = 0;
		if (m_mirror_uses - line.last_use < MirrorFlushLifetime) {
			m_flush_requested = true;
		}
		if (line.dirty_tick != tick) {
			line.dirty_tick = tick;
			m_mirror_dirty.push_back(it->first);
		}
	}
}

void BufferCache::AddMirrorLine(uint64_t line) {
	if (m_mirror_free_slots.empty()) {
		if (m_mirror_lines.size() < MaxMirrorLines) {
			m_mirror_free_slots.push_back(static_cast<uint32_t>(m_mirror_lines.size()));
		} else {
			std::vector<uint64_t> uses;
			uses.reserve(m_mirror_lines.size());
			for (const auto& [address, entry]: m_mirror_lines) {
				uses.push_back(entry.last_use);
			}
			std::nth_element(uses.begin(), uses.begin() + uses.size() / 2, uses.end());
			const auto oldest = uses[uses.size() / 2];
			for (auto it = m_mirror_lines.begin(); it != m_mirror_lines.end();) {
				if (it->second.last_use <= oldest) {
					m_mirror_free_slots.push_back(it->second.slot);
					it = m_mirror_lines.erase(it);
				} else {
					++it;
				}
			}
		}
	}
	MirrorLine entry;
	entry.slot = m_mirror_free_slots.back();
	m_mirror_free_slots.pop_back();
	entry.last_use = ++m_mirror_uses;
	entry.dirty_tick = m_scheduler.CurrentTick();
	m_mirror_lines.emplace(line, entry);
	m_mirror_dirty.push_back(line);
}

extern int g_aps5_srt_miroir;   // [srt-miroir] graphicsRun.cpp
static void SrtMiroir(int quoi) {   // 0 = attente evitee, 1 = attendue et identique, 2 = attendue et differente
	static uint64_t n[3] {}, next = 0;
	n[quoi]++;
	if (const uint64_t now = Aps5RbTNowNs(); now >= next) {
		next = now + 10'000'000'000ull;
		std::fprintf(stderr, "[srt-miroir] evitees=%llu attendues: identiques=%llu differentes=%llu\n", (unsigned long long)n[0], (unsigned long long)n[1], (unsigned long long)n[2]);
		std::fflush(stderr);
	}
}
bool BufferCache::TryReadMirroredGpuWrites(uint64_t vaddr, void* data, uint64_t size) {
	if (CompteTuiles::Lire(vaddr, data, size)) {   // [compte] la copie du processeur suit, pour les lectures anticipees
		Libs::LibKernel::Memory::WriteBacking(vaddr, data, size);
		return true;
	}
	if (size == 0 || size > MirrorMaxRead || m_device_address_pending ||
	    !GuestGpu::IsGpuThread()) {
		return false;
	}
	if (InFlightReadbackTick(vaddr, vaddr + size) != 0) {
		return false;
	}
	for (const auto& [address, bytes]: m_pending_writes) {
		if (address < vaddr + size && vaddr < address + bytes) {
			return false;
		}
	}
	uint64_t needed  = m_device_address_tick;
	bool     unknown = false;
	m_gpu_modified_ranges.ForEachInRange(vaddr, size, [&](uint64_t start, uint64_t end) {
		const auto latest = m_write_ticks.Latest(start, end);
		unknown |= latest == UINT64_MAX;
		needed = std::max(needed, latest);
	});
	if (unknown) {
		return false;
	}
	const auto first = Common::AlignDown(vaddr, MirrorLineSize);
	const auto last  = Common::AlignUp(vaddr + size, MirrorLineSize);
	uint64_t   wait  = 0;
	bool       held  = true;
	std::array<uint32_t, MirrorMaxRead / MirrorLineSize + 1> slots {};
	for (auto line = first; line < last; line += MirrorLineSize) {
		const auto it = m_mirror_lines.find(line);
		if (it == m_mirror_lines.end()) {
			AddMirrorLine(line);
			held = false;
			continue;
		}
		auto& entry    = it->second;
		entry.last_use = ++m_mirror_uses;
		slots[(line - first) / MirrorLineSize] = entry.slot;
		if (entry.tick == 0 || entry.tick < needed) {
			held = false;
			if (entry.dirty_tick != m_scheduler.CurrentTick()) {
				entry.dirty_tick = m_scheduler.CurrentTick();
				m_mirror_dirty.push_back(line);
			}
		}
		wait = std::max(wait, entry.tick);
	}
	if (!held || wait >= m_scheduler.CurrentTick()) {
		return false;
	}
	const bool srt_attend = g_aps5_srt_miroir != 0 && size == 4 && !m_scheduler.GetMasterSemaphore().IsFree(wait);   // [srt-miroir]
	if (srt_attend && g_aps5_srt_miroir == 1) { SrtMiroir(0); return false; }
	uint32_t srt_avant = 0;
	if (srt_attend) { (void)Libs::LibKernel::Memory::TryReadBacking(vaddr, &srt_avant, 4); }
	m_scheduler.GetMasterSemaphore().Wait(wait);
	m_mirror_flush_use = m_mirror_uses;
	m_scheduler.WaitPriorityOperations(needed);
	if (!Libs::LibKernel::Memory::TryReadBacking(vaddr, data, size)) {
		return false;
	}
	const auto* mapped = m_mirror->Mapped().data();
	m_gpu_modified_ranges.ForEachInRange(vaddr, size, [&](uint64_t start, uint64_t end) {
		while (start < end) {
			const auto line   = Common::AlignDown(start, MirrorLineSize);
			const auto chunk  = std::min(end, line + MirrorLineSize) - start;
			const auto slot   = slots[(line - first) / MirrorLineSize];
			const auto offset = uint64_t {slot} * MirrorLineSize + (start - line);
			m_mirror->Invalidate(offset, chunk);
			std::memcpy(static_cast<uint8_t*>(data) + (start - vaddr), mapped + offset, chunk);
			Libs::LibKernel::Memory::WriteBacking(start, mapped + offset, chunk);
			start += chunk;
		}
	});
	if (srt_attend) { SrtMiroir(std::memcmp(data, &srt_avant, 4) == 0 ? 1 : 2); }   // [srt-miroir]
	if (m_gpu_modified_ranges.Subtract(vaddr, size)) {
		NoteGpuModifiedChange(vaddr, size, false);
	}
	return true;
}

void BufferCache::RecordMirrorCopies(CommandBuffer& command) {
	if (m_mirror_dirty.empty() || !GuestGpu::IsGpuThread()) {
		return;
	}
	m_scheduler.AcbNeedAll(CommandScheduler::AcbWhy::Mirror);   // [acb-q]
	if (!m_mirror) {
		m_mirror = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
		                                    vk::BufferUsageFlagBits::eTransferDst,
		                                    uint64_t {MaxMirrorLines} * MirrorLineSize);
	}
	std::sort(m_mirror_dirty.begin(), m_mirror_dirty.end());
	m_mirror_dirty.erase(std::unique(m_mirror_dirty.begin(), m_mirror_dirty.end()),
	                     m_mirror_dirty.end());
	const auto tick = m_scheduler.CurrentTick();
	command.EndRendering();
	const auto native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, {}, 1, &before, 0, nullptr, 0,
	                       nullptr);
	std::vector<vk::BufferCopy> copies;
	const Buffer*               source = nullptr;
	const auto                  flush  = [&] {
		if (!copies.empty()) {
			native.copyBuffer(source->Handle(), m_mirror->Handle(),
			                  static_cast<uint32_t>(copies.size()), copies.data());
			copies.clear();
		}
	};
	for (const auto line: m_mirror_dirty) {
		const auto it = m_mirror_lines.find(line);
		if (it == m_mirror_lines.end()) {
			continue;
		}
		const auto* owner = m_page_table.Find(line >> PageTable::kPageBits);
		if (owner == nullptr || !*owner) {
			continue;
		}
		const auto& buffer = m_slot_buffers[*owner];
		if (buffer.is_deleted || !buffer.IsInBounds(line, MirrorLineSize)) {
			continue;
		}
		if (&buffer != source) {
			flush();
			source = &buffer;
		}
		copies.push_back({buffer.Offset(line), uint64_t {it->second.slot} * MirrorLineSize,
		                  MirrorLineSize});
		it->second.tick = tick;
	}
	flush();
	m_mirror_dirty.clear();
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
	                       {}, 1, &after, 0, nullptr, 0, nullptr);
}

bool BufferCache::DownloadOnReadbackQueue(Buffer& buffer, std::span<const vk::BufferCopy> copies,
                                          uint64_t total_size) {
	if (!m_graphics.readback_queue || m_device_address_pending) {
		return false;
	}
	const auto buffer_address = buffer.CpuAddress();
	uint64_t needed = m_device_address_tick;
	const auto readback_begin = buffer_address + copies.front().srcOffset;
	const auto readback_end   = buffer_address + copies.back().srcOffset + copies.back().size;
	for (const auto& copy: copies) {
		const auto begin = buffer_address + copy.srcOffset;
		const auto end   = begin + copy.size;
		for (const auto& [vaddr, size]: m_pending_writes) {
			if (vaddr < end && begin < vaddr + size) {
				NoteReadbackWait(readback_begin, readback_end, false, true);
				return false;
			}
		}
		needed = std::max(needed, m_write_ticks.Latest(begin, end));
	}
	const bool device_address = needed != 0 && needed == m_device_address_tick;
	if (needed >= m_scheduler.CurrentTick()) {
		NoteReadbackWait(readback_begin, readback_end, device_address, true);
		return false;
	}
	NoteReadbackWait(readback_begin, readback_end, device_address, false);
	while (m_scheduler.SubmittedTick() < needed) {
		Common::SpinPause();
	}
	auto& device = m_graphics.device;
	if (!m_readback.pool) {
		vk::CommandPoolCreateInfo pool_info {};
		pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer |
		                             vk::CommandPoolCreateFlagBits::eTransient;
		pool_info.queueFamilyIndex = m_graphics.readback_family;
		vk::CommandBufferAllocateInfo allocate {};
		allocate.level              = vk::CommandBufferLevel::ePrimary;
		allocate.commandBufferCount = 1;
		const vk::FenceCreateInfo fence_info {};
		if (device.createCommandPool(&pool_info, nullptr, &m_readback.pool) != vk::Result::eSuccess ||
		    (allocate.commandPool = m_readback.pool,
		     device.allocateCommandBuffers(&allocate, &m_readback.command) != vk::Result::eSuccess) ||
		    device.createFence(&fence_info, nullptr, &m_readback.fence) != vk::Result::eSuccess) {
			EXIT("BufferCache: could not create the readback queue resources\n");
		}
	}
	if (!m_readback.staging || m_readback.staging->Size() < total_size) {
		m_readback.staging = std::make_unique<Buffer>(
		    m_graphics, m_scheduler, MemoryUsage::Download, 0,
		    vk::BufferUsageFlagBits::eTransferDst,
		    std::max<uint64_t>(Common::AlignUp(total_size, 1024 * 1024), 4 * MiB));
	}
	auto&                       staging = *m_readback.staging;
	const auto command = m_readback.command;
	(void)command.reset({});
	vk::CommandBufferBeginInfo begin_info {};
	begin_info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
	(void)command.begin(&begin_info);
	command.copyBuffer(buffer.Handle(), staging.Handle(), static_cast<uint32_t>(copies.size()),
	                   copies.data());
	vk::BufferMemoryBarrier after {};
	after.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask       = vk::AccessFlagBits::eHostRead;
	after.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	after.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	after.buffer              = staging.Handle();
	after.offset              = 0;
	after.size                = total_size;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
	                        {}, 0, nullptr, 1, &after, 0, nullptr);
	(void)command.end();
	const auto                      semaphore = m_scheduler.GetMasterSemaphore().Handle();
	const vk::PipelineStageFlags    wait_stage = vk::PipelineStageFlagBits::eTransfer;
	vk::TimelineSemaphoreSubmitInfo timeline {};
	timeline.waitSemaphoreValueCount = 1;
	timeline.pWaitSemaphoreValues    = &needed;
	vk::SubmitInfo submit {};
	submit.pNext              = &timeline;
	submit.waitSemaphoreCount = 1;
	submit.pWaitSemaphores    = &semaphore;
	submit.pWaitDstStageMask  = &wait_stage;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers    = &command;
	{
		std::unique_lock<std::mutex> pace_queue_lock(g_pace_queue_mutex, std::defer_lock);   // [gpu-pace]
		if (Aps5GpuPaceOn() || CommandScheduler::AcbMode() != 0) {
			pace_queue_lock.lock();
		}
		if (m_graphics.readback_queue.submit(1, &submit, m_readback.fence) != vk::Result::eSuccess) {
			EXIT("BufferCache: readback queue submission failed\n");
		}
	}
	for (;;) {
		const auto status = device.getFenceStatus(m_readback.fence);
		if (status == vk::Result::eSuccess) {
			break;
		}
		if (status != vk::Result::eNotReady) {
			EXIT("BufferCache: readback queue wait failed: %s\n", vk::to_string(status).c_str());
		}
		Common::SpinPause();
	}
	(void)device.resetFences(1, &m_readback.fence);
	m_scheduler.WaitPriorityOperations(needed);
	staging.Invalidate(0, total_size);
	const auto* mapped = staging.Mapped().data();
	for (const auto& copy: copies) {
		Libs::LibKernel::Memory::WriteBacking(buffer_address + copy.srcOffset,
		                                      mapped + copy.dstOffset, copy.size);
	}
	return true;
}

bool BufferCache::IsRegionRegistered(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid registered-region query\n");
	}
	const auto candidate = m_buffers.lower_bound(vaddr + size);
	if (candidate == m_buffers.begin()) {
		return false;
	}
	const auto& [address, id] = *std::prev(candidate);
	return address + m_slot_buffers[id].Size() > vaddr;
}

void BufferCache::MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0) {
			m_checked_color_metadata[slot].Add(vaddr, size);
		}
	}
}

bool BufferCache::IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0 && !m_checked_color_metadata[slot].Contains(vaddr, size)) {
			return false;
		}
	}
	return true;
}

void BufferCache::ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size) {
	for (auto& checked: m_checked_color_metadata) {
		checked.Subtract(vaddr, size);
	}
	m_texture_cache.NoteMetadataWrite(vaddr, size);
}

bool BufferCache::IsRegionGpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionGpuModified(vaddr, size);
}

bool BufferCache::WriteAroundGpuWrites(uint64_t vaddr, const void* data, uint64_t size, uint64_t max_bytes) {
	if (size == 0 || size > max_bytes || (vaddr & 3u) != 0 || (size & 3u) != 0 ||
	    !GuestRange {vaddr, size}.Valid() || !m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		return false;
	}
	Buffer*    buffer = nullptr;
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner && m_slot_buffers[*owner].IsInBounds(vaddr, size)) {
		buffer = &m_slot_buffers[*owner];
	} else if (IsRegionRegistered(vaddr, size)) {
		return false;
	}
	if (buffer == nullptr && HasGpuDirtyBytes(vaddr, size)) {
		return false;
	}
	if (!Libs::LibKernel::Memory::TryWriteBacking(vaddr, data, size)) {
		return false;
	}
	if (buffer == nullptr) {
		return true;
	}
	auto&      stream  = GetUtilityBuffer(MemoryUsage::Stream);
	const auto offset  = StreamUpload(data, size, 4);
	auto&      command = m_scheduler.Current();
	command.EndRendering();
	const auto native = command.Handle();
	vk::BufferMemoryBarrier before {};
	before.srcAccessMask       = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask       = vk::AccessFlagBits::eTransferWrite;
	before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.buffer              = buffer->Handle();
	before.offset              = buffer->Offset(vaddr);
	before.size                = size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
	                       0, nullptr, 1, &before, 0, nullptr);
	const vk::BufferCopy copy {offset, buffer->Offset(vaddr), size};
	native.copyBuffer(stream.Handle(), buffer->Handle(), 1, &copy);
	NoteWrite(vaddr, size);
	auto after          = before;
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands,
	                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &after, 0, nullptr);
	m_gpu_write_generation++;
	if (m_inflight_readbacks.empty() || InFlightReadbackTick(vaddr, vaddr + size) == 0) {
		if (m_gpu_modified_ranges.Subtract(vaddr, size)) {
			NoteGpuModifiedChange(vaddr, size, false);
		}
	}
	return true;
}

// [repli-direct] (Claude, 22/12) Recopie faite pour le jeu dans une zone propre des deux cotes : ecrire la memoire du jeu par notre
// seconde vue et la meme chose dans le tampon de la carte, au lieu de deproteger la page, la salir, puis la renvoyer et la reproteger.
// Memes octets des deux cotes qu'avant. ARCHSTONE_REPLI_DIRECT=0 : ancien chemin.
bool BufferCache::WriteThroughClean(uint64_t vaddr, const void* data, uint64_t size) {
	static const bool actif = [] { const char* v = std::getenv("ARCHSTONE_REPLI_DIRECT"); return v == nullptr || v[0] != '0'; }();
	constexpr uint64_t MaxBytes = 65536;
	if (!actif || size == 0 || size > MaxBytes || (vaddr & 3u) != 0 || (size & 3u) != 0 ||
	    !GuestRange {vaddr, size}.Valid() || m_memory_tracker.IsRegionGpuModified(vaddr, size) || IsRegionCpuModified(vaddr, size)) {
		return false;
	}
	Buffer*    buffer = nullptr;
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner && m_slot_buffers[*owner].IsInBounds(vaddr, size)) {
		buffer = &m_slot_buffers[*owner];
	}
	if (buffer == nullptr || (!m_inflight_readbacks.empty() && InFlightReadbackTick(vaddr, vaddr + size) != 0)) {
		return false;
	}
	if (!Libs::LibKernel::Memory::TryWriteBacking(vaddr, data, size)) {
		return false;
	}
	auto&      stream  = GetUtilityBuffer(MemoryUsage::Stream);
	const auto offset  = StreamUpload(data, size, 4);
	auto&      command = m_scheduler.Current();
	command.EndRendering();
	const auto native = command.Handle();
	vk::BufferMemoryBarrier before {};
	before.srcAccessMask       = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask       = vk::AccessFlagBits::eTransferWrite;
	before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.buffer              = buffer->Handle();
	before.offset              = buffer->Offset(vaddr);
	before.size                = size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
	                       0, nullptr, 1, &before, 0, nullptr);
	const vk::BufferCopy copy {offset, buffer->Offset(vaddr), size};
	native.copyBuffer(stream.Handle(), buffer->Handle(), 1, &copy);
	NoteWrite(vaddr, size);
	auto after          = before;
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands,
	                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &after, 0, nullptr);
	m_gpu_write_generation++;
	if (m_inflight_readbacks.empty() || InFlightReadbackTick(vaddr, vaddr + size) == 0) {
		if (m_gpu_modified_ranges.Subtract(vaddr, size)) {
			NoteGpuModifiedChange(vaddr, size, false);
		}
	}
	return true;
}

bool BufferCache::HasGpuDirtyBytes(uint64_t vaddr, uint64_t size) {
	constexpr uint64_t PageSize = 4096;
	const auto         page     = vaddr / PageSize;
	if (!m_inflight_readbacks.empty() && size != 0 &&
	    InFlightReadbackTick(vaddr, vaddr + size) != 0) {
		return true;
	}
	if (size == 0 || (vaddr + size - 1) / PageSize != page) {
		return m_gpu_modified_ranges.Intersects(vaddr, size);
	}
	auto& mask = m_dirty_masks[page % m_dirty_masks.size()];
	if (mask.page != page) {
		mask.page = page;
		mask.bits.fill(0);
		const auto base = page * PageSize;
		m_gpu_modified_ranges.ForEachInRange(base, PageSize, [&](uint64_t start, uint64_t end) {
			const auto low  = std::max(start, base) - base;
			const auto high = std::min(end, base + PageSize) - base - 1;
			for (auto word = low / 64; word <= high / 64; word++) {
				const auto from = word == low / 64 ? low % 64 : 0;
				const auto to   = word == high / 64 ? high % 64 : 63;
				mask.bits[word] |= (~uint64_t {0} >> (63 - to)) & (~uint64_t {0} << from);
			}
		});
	}
	const auto first = vaddr % PageSize;
	const auto last  = first + size - 1;
	for (auto word = first / 64; word <= last / 64; word++) {
		const auto low  = word == first / 64 ? first % 64 : 0;
		const auto high = word == last / 64 ? last % 64 : 63;
		const auto bits = (~uint64_t {0} >> (63 - high)) & (~uint64_t {0} << low);
		if ((mask.bits[word] & bits) != 0) {
			return true;
		}
	}
	return false;
}

extern "C" void Aps5A1NoteSale(uint64_t vaddr, uint64_t size, const char* source,
                                const char* ou);

void BufferCache::NoteGpuModifiedChange(uint64_t vaddr, uint64_t size, bool dirty) {
	constexpr uint64_t PageSize = 4096;
	if (size == 0) {
		return;
	}
	// [a1-sale] qui remet la page de la cible en etat GPU-sale, et depuis ou.
	if (dirty && Aps5A1On() != 0 && A1Trace::RecouvreCible(vaddr, size)) {
		char ou[128] {};
		A1Trace::ModOffset(__builtin_return_address(0), ou, sizeof(ou));
		{
			void* bt[3] = {};
			RtlCaptureStackBackTrace(1, 3, bt, nullptr);
			RbV2::Ecrivain(vaddr, size, "notegpuchange", bt);
		}
		Aps5A1NoteSale(vaddr, size, A1Trace::SourceCourante(), ou);
	}
	const auto first = vaddr / PageSize;
	const auto last  = (vaddr + size - 1) / PageSize;
	const auto apply = [&](DirtyPageMask& mask) {
		const auto base = mask.page * PageSize;
		const auto low  = std::max(vaddr, base) - base;
		const auto high = std::min(vaddr + size, base + PageSize) - base - 1;
		for (auto word = low / 64; word <= high / 64; word++) {
			const auto from = word == low / 64 ? low % 64 : 0;
			const auto to   = word == high / 64 ? high % 64 : 63;
			const auto bits = (~uint64_t {0} >> (63 - to)) & (~uint64_t {0} << from);
			mask.bits[word] = dirty ? mask.bits[word] | bits : mask.bits[word] & ~bits;
		}
	};
	if (last - first >= m_dirty_masks.size()) {
		for (auto& mask: m_dirty_masks) {
			if (mask.page >= first && mask.page <= last) {
				apply(mask);
			}
		}
		return;
	}
	for (auto page = first; page <= last; page++) {
		auto& mask = m_dirty_masks[page % m_dirty_masks.size()];
		if (mask.page == page) {
			apply(mask);
		}
	}
}

bool BufferCache::HasOnlyGpuDirtyBytes(uint64_t vaddr, uint64_t size) {
	return m_gpu_modified_ranges.Contains(vaddr, size);
}

bool BufferCache::IsRegionCpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionCpuModified(vaddr, size);
}

void BufferCache::CollectStaleBuffers(uint64_t tick) {
	static constexpr uint64_t StaleAge      = 2048;
	static constexpr uint64_t StalePeriod   = 8;
	static constexpr size_t   StaleVisitMax = 64;
	static constexpr size_t   StaleFreeMax  = 16;
	if (tick < StaleAge || tick % StalePeriod != 0) {
		return;
	}
	std::vector<BufferId> stale;
	std::vector<BufferId> kept;
	m_lru_cache.ForEachItemBelow(tick - StaleAge, [&](BufferId id) {
		const auto& buffer = m_slot_buffers[id];
		const bool  keep   = buffer.device_address_pinned ||
		                  m_gpu_modified_ranges.Intersects(buffer.CpuAddress(), buffer.Size()) ||
		                  m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size());
		(keep ? kept : stale).push_back(id);
		return stale.size() == StaleFreeMax || stale.size() + kept.size() == StaleVisitMax;
	});
	for (const auto id: kept) {
		m_lru_cache.Touch(m_slot_buffers[id].lru_id, tick);
	}
	for (const auto id: stale) {
		const auto& buffer = m_slot_buffers[id];
		const auto slot =
		    (m_stale_ring_next.fetch_add(1, std::memory_order_relaxed) % StaleRingSize) * 2;
		m_stale_ring[slot].store(buffer.CpuAddress(), std::memory_order_relaxed);
		m_stale_ring[slot + 1].store(buffer.Size(), std::memory_order_relaxed);
		m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
		if (m_record_released) {
			m_released_ranges.Add(buffer.CpuAddress(), buffer.Size());
		}
		DeleteBuffer(id);
	}
}

uint64_t BufferCache::DeleteUnmappedBuffers(uint64_t vaddr, uint64_t size) {
	if (size == 0 || UINT64_MAX - vaddr < size) return 0;
	const auto            end = vaddr + size;
	std::vector<BufferId> ids;
	uint64_t              bytes = 0;
	for (auto it = m_buffers.lower_bound(vaddr); it != m_buffers.end() && it->first < end; ++it) {
		const auto& buffer = m_slot_buffers[it->second];
		if (buffer.is_deleted || buffer.CpuAddress() + buffer.Size() > end ||
		    m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size()))
			continue;
		ids.push_back(it->second);
	}
	for (const auto id: ids) {
		auto& buffer = m_slot_buffers[id];
		bytes += buffer.Size();
		m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
		DeleteBuffer(id);
	}
	return bytes;
}

uint64_t BufferCache::SplitUnmappedBuffers(uint64_t vaddr, uint64_t size, FreeBlocksQuery free_blocks,
                                           FreeBlockSplits* splits) {
	if (m_resources == nullptr || size == 0 || UINT64_MAX - vaddr < size) return 0;
	const auto            end = vaddr + size;
	std::vector<BufferId> candidates;
	uint64_t              cut = 0, lowest = vaddr, highest = end;
	auto                  it = m_buffers.lower_bound(vaddr);
	if (it != m_buffers.begin()) {
		const auto& buffer = m_slot_buffers[std::prev(it)->second];
		if (buffer.CpuAddress() + buffer.Size() > vaddr) candidates.push_back(std::prev(it)->second);
	}
	for (; it != m_buffers.end() && it->first < end; ++it) {
		const auto& buffer = m_slot_buffers[it->second];
		if (buffer.CpuAddress() + buffer.Size() > end) candidates.push_back(it->second);
	}
	for (const auto id: candidates) {
		lowest  = std::min(lowest, m_slot_buffers[id].CpuAddress());
		highest = std::max(highest, m_slot_buffers[id].CpuAddress() + m_slot_buffers[id].Size());
	}
	constexpr uint64_t Gap = CACHING_PAGESIZE * 4;
	constexpr uint64_t                         MinFreeBlockSplit = uint64_t {1} << 20u;
	std::vector<std::pair<uint64_t, uint64_t>> free_list;
	bool                                       listed = false, have_list = false;
	for (const auto id: candidates) {
		const auto& old = m_slot_buffers[id];
		if (old.is_deleted) continue;
		const auto begin = old.CpuAddress(), stop = begin + old.Size();
		RangeSet   mapped;
		m_resources->MappedRanges(begin, stop - begin, mapped);
		mapped.Subtract(vaddr, size);
		std::vector<std::pair<uint64_t, uint64_t>> pieces;
		uint64_t                                   kept = 0;
		const auto                                 cut_pieces = [&] {
			pieces.clear();
			mapped.ForEach([&](uint64_t from, uint64_t to) {
				from = std::max(begin, from & ~(CACHING_PAGESIZE - 1));
				to   = std::min(stop, (to + CACHING_PAGESIZE - 1) & ~(CACHING_PAGESIZE - 1));
				if (!pieces.empty() && from <= pieces.back().second + Gap) {
					pieces.back().second = std::max(pieces.back().second, to);
				} else if (from < to) {
					pieces.emplace_back(from, to);
				}
			});
			kept = 0;
			for (const auto& [from, to]: pieces) kept += to - from;
		};
		cut_pieces();
		bool over_free_blocks = false;
		if (kept * 2 > stop - begin) {
			if (free_blocks == nullptr || stop - begin < MinFreeBlockSplit) continue;
			if (!std::exchange(listed, true)) {
				have_list = free_blocks(lowest, highest, &free_list);
				if (splits != nullptr) splits->lists++;
			}
			if (!have_list) continue;
			std::vector<std::pair<uint64_t, uint64_t>> over;
			for (const auto& [address, bytes]: free_list) {
				const auto from = std::max(begin, address), to = std::min(stop, address + bytes);
				if (from < to) over.emplace_back(from, to - from);
			}
			if (over.empty()) continue;
			for (const auto& [address, bytes]: over) mapped.Subtract(address, bytes);
			cut_pieces();
			if (kept * 2 > stop - begin) continue;
			for (const auto& [address, bytes]: over) InvalidateMemory(address, bytes);
			if (m_slot_buffers[id].is_deleted) continue;
			over_free_blocks = true;
		}
		bool     owned_outside = false;
		uint64_t at            = begin;
		for (const auto& [from, to]: pieces) {
			owned_outside = owned_outside || (from > at && m_gpu_modified_ranges.Intersects(at, from - at));
			at            = to;
		}
		if (owned_outside || (stop > at && m_gpu_modified_ranges.Intersects(at, stop - at))) continue;
		std::vector<BufferId> ids;
		for (const auto& [from, to]: pieces) {
			ids.push_back(m_slot_buffers.insert(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, from,
			                                    AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress, to - from));
			Aps5RbOwnerTag(from, 2);   // [rb-attrib] createur : fragmentation d un tampon existant
	RbV2::Proprietaire(from, 0x1000, "agrandissement");
		}
		const auto& source = m_slot_buffers[id];
		for (size_t i = 0; i < ids.size(); ++i) {
			auto&      piece      = m_slot_buffers[ids[i]];
			const auto [from, to] = pieces[i];
			piece.device_address_pinned |= source.device_address_pinned;
			SetVulkanObjectNameF(m_graphics.device, piece.Handle(), "Arch.GameBuffer[guest=0x{:016x} size=0x{:x}]", from,
			                     to - from);
			piece.CopyFrom(m_scheduler.Current(), source, from - begin, 0, to - from);
			NoteWrite(from, to - from);
		}
		cut += stop - begin - kept;
		if (over_free_blocks && splits != nullptr) splits->cut += stop - begin - kept;
		DeleteBuffer(id);
		for (const auto piece: ids) Register(piece);
	}
	return cut;
}

uint64_t BufferCache::DropFreedRange(uint64_t vaddr, uint64_t size, bool read_back, FreeBlocksQuery free_blocks,
                                     FreeBlockSplits* splits) {
	if (size == 0 || UINT64_MAX - vaddr < size || !IsRegionRegistered(vaddr, size)) return 0;
	if (read_back) {
		InvalidateMemory(vaddr, size);
	} else {
		DiscardGpuWrites(vaddr, size);
	}
	const auto deleted = DeleteUnmappedBuffers(vaddr, size);
	return deleted + SplitUnmappedBuffers(vaddr, size, free_blocks, splits);
}

void BufferCache::CollectMappedRegisteredRanges(const RangeSet& mapped, uint64_t begin, uint64_t end,
                                                std::vector<std::pair<uint64_t, uint64_t>>& ranges) const {
	ranges.clear();
	auto it = m_buffers.upper_bound(begin);
	if (it != m_buffers.begin()) --it;
	for (; it != m_buffers.end() && it->first < end; ++it) {
		const auto first = std::max(it->first, begin), last = std::min(it->first + m_slot_buffers[it->second].Size(), end);
		if (first >= last) continue;
		mapped.ForEachInRange(first, last - first, [&](uint64_t from, uint64_t to) {
			if (!ranges.empty() && ranges.back().first + ranges.back().second == from)
				ranges.back().second += to - from;
			else ranges.emplace_back(from, to - from);
		});
	}
}

bool BufferCache::TakeRegistrationSpans(std::vector<GuestRange>& spans) {
	spans.insert(spans.end(), m_registration_spans.begin(), m_registration_spans.end());
	m_registration_spans.clear();
	return !std::exchange(m_registration_spans_lost, false);
}

void BufferCache::SynchronizeRegionRequest(SyncRegionRequest& request) {
	const auto epoch = CpuModificationEpoch(request.address, request.size);
	const auto registered = RegionRegistrationEpoch(request.address);
	if (epoch != 0 && request.cpu_epoch == epoch && request.registration_epoch == registered) {
		return;
	}
	SynchronizeBuffersInRange(request.address, request.size);
	request.cpu_epoch = 0;
	if (epoch != 0 && RegionRegistrationEpoch(request.address) == registered &&
	    CpuModificationEpoch(request.address, request.size) == epoch) {
		request.cpu_epoch          = epoch;
		request.registration_epoch = registered;
	}
}

void BufferCache::EnsureBdaReadable(std::span<const GuestRange> ranges) {
	constexpr uint64_t HeadBytes = uint64_t {64} << 10u;
	const auto         held      = [this](uint64_t page) {
        const auto* owner = m_page_table.Find(page);
        return owner != nullptr && *owner;
	};
	for (const auto& range: ranges) {
		const auto last = (range.address + std::min(range.size, HeadBytes) - 1) >> PageTable::kPageBits;
		for (auto page = range.address >> PageTable::kPageBits; page <= last;) {
			if (held(page)) {
				++page;
				continue;
			}
			auto end = page + 1;
			while (end <= last && !held(end)) ++end;
			const auto begin = page << PageTable::kPageBits, bytes = (end - page) << PageTable::kPageBits;
			if (m_resources != nullptr && m_resources->IsMapped(begin, bytes) && LibKernel::Memory::IsFullyMapped(begin, bytes)) {
				auto& buffer = m_slot_buffers[FindBuffer(begin, bytes)];
				TouchBuffer(buffer);
				(void)SynchronizeBuffer(buffer, begin, bytes, false, false);
			}
			page = end;
		}
	}
}

void BufferCache::RunGarbageCollector() {
	const auto tick = m_gc_tick++;
	CollectStaleBuffers(tick);
	if (m_graphics.CanReportMemoryUsage()) {
		m_total_used_memory = m_graphics.GetDeviceMemoryUsage();
	}
	if (m_total_used_memory < m_trigger_gc_memory) {
		return;
	}

	const bool     aggressive = m_total_used_memory >= m_critical_gc_memory;
	const uint64_t age        = std::min<uint64_t>(aggressive ? 80 : 160, tick);
	const size_t   limit      = aggressive ? 64 : 32;

	std::vector<BufferId> dirty_buffers;
	size_t                retire_count = 0;
	m_lru_cache.ForEachItemBelow(tick - age, [&](BufferId id) {
		auto& buffer = m_slot_buffers[id];
		m_memory_tracker.ValidateGpuDirtyOwnership(m_gpu_modified_ranges, buffer.CpuAddress(),
		                                           buffer.Size(), "garbage collection");
		const bool dirty = m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size());
		if (dirty && !aggressive) {
			return false;
		}
		if (dirty) {
			EXIT_NOT_IMPLEMENTED(
			    !DownloadBufferMemory<true>(buffer, buffer.CpuAddress(), buffer.Size()) &&
			    InFlightReadbackTick(buffer.CpuAddress(), buffer.CpuAddress() + buffer.Size()) == 0);
			dirty_buffers.push_back(id);
		} else {
			m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
			if (m_record_released) {
				m_released_ranges.Add(buffer.CpuAddress(), buffer.Size());
			}
			DeleteBuffer(id);
			Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferEvictions);
		}
		return ++retire_count == limit;
	});
	if (dirty_buffers.empty()) {
		return;
	}

	const auto completion_tick = m_scheduler.CurrentTick();
	{
		Common::WaitSiteScope wait_site(7);   // [wait-site] levier 44
		m_scheduler.Wait(completion_tick);
		m_scheduler.WaitPriorityOperations(completion_tick);
	}
	for (const auto id: dirty_buffers) {
		auto& buffer = m_slot_buffers[id];
		m_memory_tracker.UnmarkRegionAsGpuModified(buffer.CpuAddress(), buffer.Size());
		m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
		if (m_record_released) {
			m_released_ranges.Add(buffer.CpuAddress(), buffer.Size());
		}
		Unregister(id);
		m_slot_buffers.erase(id);
	}
}

void BufferCache::ProcessFaultBuffer() {
	m_fault_manager.ProcessFaultBuffer();
}

void BufferCache::ProcessUseBuffer() {
	m_fault_manager.ProcessUseBuffer([this](std::span<const uint64_t> pages) {
		for (const auto page: pages) {
			const auto* owner = m_page_table.Find(page >> PageTable::kPageBits);
			if (owner != nullptr && *owner) {
				TouchBuffer(m_slot_buffers[*owner]);
			}
		}
	});
}

void BufferCache::NoteGpuWrites(uint64_t vaddr, uint64_t size) {
	if (RbV2::Dedans(vaddr, size) && RbV2::Arme()) {
		void* bt[3] = {};
		RtlCaptureStackBackTrace(1, 3, bt, nullptr);
		RbV2::Ecrivain(vaddr, size, "notegpuwrites", bt);
	}
	m_gpu_write_generation++;
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid GPU write range\n");
	}
	const auto end = vaddr + size;
	auto       it  = m_buffers.upper_bound(vaddr);
	if (it != m_buffers.begin()) {
		--it;
	}
	for (; it != m_buffers.end() && it->first < end; ++it) {
		const auto& buffer = m_slot_buffers[it->second];
		const auto  start  = std::max(buffer.CpuAddress(), vaddr);
		const auto  finish = std::min(buffer.CpuAddress() + buffer.Size(), end);
		if (start >= finish) {
			continue;
		}
		TouchBuffer(buffer);
		NoteWrite(start, finish - start);
		m_memory_tracker.MarkRegionAsGpuModifiedUnlessCpuDirty(
		    start, finish - start, [&](uint64_t page, uint64_t bytes) {
			    const auto first = std::max(page, start);
			    const auto last  = std::min(page + bytes, finish);
			    if (m_gpu_modified_ranges.Add(first, last - first)) {
				    A1Trace::Src _a1_src("notegpuwrites");
				    NoteGpuModifiedChange(first, last - first, true);
			    }
		    });
	}
}

namespace {
bool Aps5CpLabelsOn() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_CP_LABELS");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}
}  // namespace

void BufferCache::NoteCpLabel(uint64_t vaddr, uint64_t size) {
	if (!Aps5CpLabelsOn() || size == 0 || size > 8) {
		return;
	}
	// Mots entiers de 4 octets ; plafond pour qu'un WriteData dans un grand tableau ne gonfle pas l'ensemble.
	const uint64_t begin = vaddr & ~uint64_t {3};
	const uint64_t end   = (vaddr + size + 3) & ~uint64_t {3};
	if (m_cp_labels.Intersects(begin, end - begin) && m_cp_labels.Contains(begin, end - begin)) {
		return;
	}
	if (m_cp_label_count >= 4096) {
		return;
	}
	m_cp_label_count++;
	(void)m_cp_labels.Add(begin, end - begin);
	if (m_cp_label_count <= 16 || (m_cp_label_count % 256) == 0) {
		std::fprintf(stderr, "[cp-labels] mot=%llx taille=%llu n=%u\n", static_cast<unsigned long long>(begin),
		             static_cast<unsigned long long>(end - begin), m_cp_label_count);
		std::fflush(stderr);
	}
}

void BufferCache::Aps5ClearCpLabels(uint64_t vaddr, uint64_t size) {
	if (!Aps5CpLabelsOn() || m_cp_label_count == 0 || size == 0 || !m_cp_labels.Intersects(vaddr, size)) {
		return;
	}
	static std::atomic<uint64_t> s_retires {0};
	m_cp_labels.ForEachInRange(vaddr, size, [&](uint64_t first, uint64_t last) {
		const auto begin = std::max(first, vaddr);
		const auto end   = std::min(last, vaddr + size);
		if (begin >= end) {
			return;
		}
		if (m_gpu_modified_ranges.Subtract(begin, end - begin)) {
			NoteGpuModifiedChange(begin, end - begin, false);
		}
		const auto n = s_retires.fetch_add(1, std::memory_order_relaxed) + 1;
		if (n <= 8 || (n % 100000) == 0) {
			std::fprintf(stderr, "[cp-labels] retire mot=%llx taille=%llu du marquage de %llx+%llx n=%llu\n",
			             static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end - begin),
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size),
			             static_cast<unsigned long long>(n));
			std::fflush(stderr);
		}
	});
}

void BufferCache::FlushUploadBatch() {
	m_upload_batching = false;
	if (m_upload_batch_buffers.empty()) {
		return;
	}
	EXIT_IF(m_scheduler.CurrentTick() != m_upload_batch_tick);
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto native = command.Handle();
	if (m_upload_batch_buffers.size() > 1 && ScatterUploadBatch(native)) {
		m_upload_batch_buffers.clear();
		m_upload_batch_copies.clear();
		return;
	}
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite |
	                       vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion, 1,
	                       &before, 0, nullptr, 0, nullptr);
	const auto staging = m_staging_buffer.Handle();
	size_t     first   = 0;
	for (const auto& batch: m_upload_batch_buffers) {
		native.copyBuffer(staging, batch.buffer, batch.count, m_upload_batch_copies.data() + first);
		first += batch.count;
	}
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands, vk::DependencyFlagBits::eByRegion,
	                       1, &after, 0, nullptr, 0, nullptr);
	m_upload_batch_buffers.clear();
	m_upload_batch_copies.clear();
}

bool BufferCache::ScatterUploadBatch(const CommandRecorder& native) {
	struct Job {
		uint64_t source;
		uint64_t destination;
		uint32_t size;
		uint32_t pad0;
		uint64_t pad1;
	};
	static_assert(sizeof(Job) == 32);
	constexpr uint64_t ScatterJobBytes = 4 * 1024;
	constexpr uint32_t MaxJobs         = 65535;
	const auto         staging         = m_staging_buffer.BufferDeviceAddress();
	uint64_t           job_count = 0;
	size_t             first     = 0;
	for (const auto& batch: m_upload_batch_buffers) {
		if (batch.address == 0 || staging == 0) {
			return false;
		}
		for (uint32_t i = 0; i < batch.count; i++) {
			const auto& copy = m_upload_batch_copies[first + i];
			if (((copy.srcOffset | copy.dstOffset | copy.size) & 3u) != 0) {
				return false;
			}
			job_count += (copy.size + ScatterJobBytes - 1) / ScatterJobBytes;
		}
		first += batch.count;
	}
	if (job_count == 0 || job_count > MaxJobs) {
		return false;
	}
	const auto bytes            = job_count * sizeof(Job);
	const auto [mapped, offset] = m_staging_buffer.Map(bytes, 16, false);
	if (mapped == nullptr) {
		return false;
	}
	uint8_t* job = mapped;
	first        = 0;
	for (const auto& batch: m_upload_batch_buffers) {
		for (uint32_t i = 0; i < batch.count; i++) {
			const auto& copy = m_upload_batch_copies[first + i];
			for (uint64_t done = 0; done < copy.size; done += ScatterJobBytes) {
				const Job value {staging + copy.srcOffset + done, batch.address + copy.dstOffset + done,
				                 static_cast<uint32_t>(std::min(ScatterJobBytes, copy.size - done)), 0, 0};
				std::memcpy(job, &value, sizeof(value));
				job += sizeof(value);
			}
		}
		first += batch.count;
	}
	m_staging_buffer.Commit();
	if (!m_scatter_pipeline) {
		const auto                   device = m_graphics.device;
		const vk::PushConstantRange  push {vk::ShaderStageFlagBits::eCompute, 0, 16};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(device.createPipelineLayout(&layout_info, nullptr, &m_scatter_layout),
		                     "create buffer scatter pipeline layout");
		const auto                        module = CompileSPV(BUFFER_SCATTER_SPV, device);
		vk::PipelineShaderStageCreateInfo stage {};
		stage.stage  = vk::ShaderStageFlagBits::eCompute;
		stage.module = module;
		stage.pName  = "main";
		vk::ComputePipelineCreateInfo pipeline_info {};
		pipeline_info.stage  = stage;
		pipeline_info.layout = m_scatter_layout;
		const auto result    = device.createComputePipelines(nullptr, 1, &pipeline_info, nullptr, &m_scatter_pipeline);
		device.destroyShaderModule(module, nullptr);
		RequireVulkanSuccess(result, "create buffer scatter pipeline");
		SetVulkanObjectNameF(device, m_scatter_pipeline, "Arch.BufferScatter");
	}
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eComputeShader, vk::DependencyFlagBits::eByRegion, 1,
	                       &before, 0, nullptr, 0, nullptr);
	struct Push {
		uint64_t jobs;
		uint32_t job_count;
		uint32_t pad;
	} push {staging + offset, static_cast<uint32_t>(job_count), 0};
	native.bindPipeline(vk::PipelineBindPoint::eCompute, m_scatter_pipeline);
	native.pushConstants(m_scatter_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
	native.dispatch(push.job_count, 1, 1);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                       vk::PipelineStageFlagBits::eAllCommands, vk::DependencyFlagBits::eByRegion,
	                       1, &after, 0, nullptr, 0, nullptr);
	return true;
}

struct BufferCache::UploadBatch {
	BufferCache& cache;
	explicit UploadBatch(BufferCache& owner): cache(owner) {
		cache.m_upload_batching   = true;
		cache.m_upload_batch_tick = cache.m_scheduler.CurrentTick();
	}
	~UploadBatch() { cache.FlushUploadBatch(); }
	UploadBatch(const UploadBatch&)            = delete;
	UploadBatch& operator=(const UploadBatch&) = delete;
};

void BufferCache::SynchronizeBuffersInSpans(std::span<const std::pair<uint64_t, uint64_t>> spans) {
	const UploadBatch batch {*this};
	m_sync_spans.assign(spans.begin(), spans.end());
	std::ranges::sort(m_sync_spans);
	size_t merged = 0;
	for (const auto& span: m_sync_spans) {
		if (merged != 0 && span.first <= m_sync_spans[merged - 1].second) {
			m_sync_spans[merged - 1].second = std::max(m_sync_spans[merged - 1].second, span.second);
		} else {
			m_sync_spans[merged++] = span;
		}
	}
	m_sync_spans.resize(merged);
	m_span_buffers.clear();
	m_span_ranges.clear();
	RegionBits dirty;
	uint64_t   dirty_region = UINT64_MAX;
	bool       region_dirty = false;
	for (const auto& [first, last]: m_sync_spans) {
		for (auto at = first; at < last;) {
			const auto index = at / TRACKER_REGION_SIZE;
			const auto base  = index * TRACKER_REGION_SIZE;
			const auto end   = std::min(last, base + TRACKER_REGION_SIZE);
			if (index != dirty_region) {
				dirty_region = index;
				region_dirty = m_memory_tracker.CopyRegionCpuDirty(index, dirty);
			}
			const auto end_page = (end - base + TRACKER_PAGE_SIZE - 1) / TRACKER_PAGE_SIZE;
			for (auto page = (at - base) / TRACKER_PAGE_SIZE; region_dirty && page < end_page;) {
				const auto [run, after] = dirty.FirstRangeFrom(page);
				if (run >= end_page) {
					break;
				}
				const auto begin  = std::max(base + run * TRACKER_PAGE_SIZE, at);
				const auto finish = std::min(base + std::min<uint64_t>(after, end_page) * TRACKER_PAGE_SIZE, end);
				CollectSpanBuffers(begin, finish - begin, m_span_buffers, m_span_ranges);
				page = after;
			}
			at = end;
		}
	}
	if (!m_span_buffers.empty()) {
		SynchronizeBuffers(m_span_buffers, m_span_ranges);
	}
}

// [acb-zone] la passe a saute la zone : la region ne doit pas etre tenue pour synchronisee
void BufferCache::AcbZoneFin() {
	const auto n = m_acb_zone_sautes.exchange(0, std::memory_order_relaxed);
	if (n == 0) { return; }
	for (int i = 0; i < g_aps5_acb_nzones; i++) { ForceSynchronization(g_aps5_acb_zones[i][0], g_aps5_acb_zones[i][1] - g_aps5_acb_zones[i][0]); }
	static uint64_t s_total = 0, s_next = 0;
	s_total += n;
	if (const uint64_t now = Aps5RbTNowNs(); now >= s_next) {
		s_next = now + 10'000'000'000ull;
		std::fprintf(stderr, "[acb-zone] morceaux laisses a la 2e file=%llu\n", (unsigned long long)s_total);
	}
}

void BufferCache::GrowRegionTables(uint64_t region) {
	if (region < m_region_buffer_count.size()) {
		return;
	}
	const auto words = region / 64 + 1;
	m_region_buffer_count.resize(words * 64, 0);
	m_synced_region_epochs.resize(words * 64, 0);
	m_buffer_region_bits.resize(words, 0);
	m_forced_region_bits.resize(words, 0);
	m_region_forces.resize(words * 64, 0);
}

void BufferCache::NoteBufferRegions(const Buffer& buffer, bool insert) {
	const auto first = buffer.CpuAddress() / TRACKER_REGION_SIZE;
	const auto last  = (buffer.CpuAddress() + buffer.Size() - 1) / TRACKER_REGION_SIZE;
	GrowRegionTables(last);
	for (auto index = first; index <= last; index++) {
		const auto bit = uint64_t {1} << (index % 64);
		if (insert) {
			m_region_buffer_count[index]++;
			m_buffer_region_bits[index / 64] |= bit;
			m_forced_region_bits[index / 64] |= bit;
			m_region_forces[index]++;
		} else {
			EXIT_IF(m_region_buffer_count[index] == 0);
			if (--m_region_buffer_count[index] == 0) {
				m_buffer_region_bits[index / 64] &= ~bit;
			}
		}
	}
}

void BufferCache::ForceSynchronization(uint64_t vaddr, uint64_t size) {
	if (size == 0 || m_buffer_region_bits.empty()) {
		return;
	}
	const auto first = vaddr / TRACKER_REGION_SIZE;
	const auto last  = std::min<uint64_t>((vaddr + size - 1) / TRACKER_REGION_SIZE, m_region_buffer_count.size() - 1);
	for (auto index = first; index <= last; index++) {
		m_forced_region_bits[index / 64] |= uint64_t {1} << (index % 64);
		m_region_forces[index]++;
	}
}

void BufferCache::AddToSet(RangeSet& set, SetRegions& state, uint64_t address, uint64_t size) {
	const bool covered = state.version == set.Version();
	if (!set.Add(address, size)) {
		return;
	}
	const auto end = address + size;
	for (auto index = address / TRACKER_REGION_SIZE; index <= (end - 1) / TRACKER_REGION_SIZE; index++) {
		if (index < state.regions.size()) {
			state.regions[index] = {};
		}
	}
	if (!covered) {
		return;
	}
	for (auto at = address; at < end;) {
		const auto index    = at / TRACKER_REGION_SIZE;
		const auto base     = index * TRACKER_REGION_SIZE;
		const auto stop     = std::min(end, base + TRACKER_REGION_SIZE);
		const auto found    = std::ranges::lower_bound(state.covered, index);
		const auto position = static_cast<size_t>(found - state.covered.begin());
		if (found == state.covered.end()) {
			state.covered.push_back(index);
			state.covered_pages.emplace_back();
		} else if (*found != index) {
			return;
		}
		state.covered_pages[position].SetRange((at - base) / TRACKER_PAGE_SIZE,
		                                       (stop - base + TRACKER_PAGE_SIZE - 1) / TRACKER_PAGE_SIZE);
		at = stop;
	}
	state.version = set.Version();
}

void BufferCache::SynchronizeBuffersInSet(const RangeSet& set, SetRegions& state) {
	const UploadBatch batch {*this};
	const auto sync = ++m_device_syncs;
	m_device_sync_pass = sync;
	struct EndPass {
		BufferCache& cache;
		~EndPass() {
			cache.m_device_sync_pass = 0;
			cache.m_kept_pages       = cache.m_memory_tracker.TakeKeptPages() || cache.m_kept_pages;
		}
	} end_pass {*this};
	auto& regions = state.regions;
	if (regions.size() < m_region_buffer_count.size()) {
		regions.resize(m_region_buffer_count.size());
	}
	if (state.version != set.Version()) {
		state.version = set.Version();
		state.covered.clear();
		state.covered_pages.clear();
		set.ForEach([&](uint64_t begin, uint64_t end) {
			for (auto at = begin; at < end;) {
				const auto index = at / TRACKER_REGION_SIZE;
				const auto base  = index * TRACKER_REGION_SIZE;
				const auto stop  = std::min(end, base + TRACKER_REGION_SIZE);
				if (state.covered.empty() || state.covered.back() != index) {
					state.covered.push_back(index);
					state.covered_pages.emplace_back();
				}
				state.covered_pages.back().SetRange((at - base) / TRACKER_PAGE_SIZE,
				                                    (stop - base + TRACKER_PAGE_SIZE - 1) / TRACKER_PAGE_SIZE);
				at = stop;
			}
		});
	}
	m_set_visits.clear();
	size_t covered = 0;
	for (size_t word = 0; word < m_buffer_region_bits.size(); word++) {
		for (auto bits = m_buffer_region_bits[word]; bits != 0; bits &= bits - 1) {
			const auto index = word * 64 + static_cast<uint64_t>(std::countr_zero(bits));
			while (covered < state.covered.size() && state.covered[covered] < index) {
				covered++;
			}
			if (covered != state.covered.size() && state.covered[covered] == index) {
				m_set_visits.emplace_back(index, covered);
			}
		}
	}
	const auto visit = [&](const std::pair<uint64_t, size_t>& region, SetChunk& chunk) {
		const auto index = region.first;
		const auto epoch  = m_memory_tracker.RegionCpuDirtyEpoch(index);
		const auto forces = m_region_forces[index] + 1;
		auto&      synced = regions[index];
		const auto kept   = m_memory_tracker.RegionKeptSync(index);
		if (synced.second == forces && (epoch == 0 || synced.first == epoch) &&
		    (kept == 0 || kept < state.pass)) {
			return;
		}
		RegionBits dirty;
		if (m_memory_tracker.CopyRegionCpuDirty(index, dirty)) {
			dirty &= state.covered_pages[region.second];
			const auto base = index * TRACKER_REGION_SIZE;
			for (size_t page = 0; page < TRACKER_REGION_PAGES;) {
				const auto [first, after] = dirty.FirstRangeFrom(page);
				if (first >= TRACKER_REGION_PAGES) {
					break;
				}
				set.ForEachInRange(base + first * TRACKER_PAGE_SIZE, (after - first) * TRACKER_PAGE_SIZE,
				                   [&](uint64_t start, uint64_t end) {
					                   CollectSpanBuffers(start, end - start, chunk.buffers, chunk.ranges);
				                   });
				page = after;
			}
		}
		synced = {epoch, forces};
	};
	constexpr uint32_t Grain  = 8;
	const auto         count  = static_cast<uint32_t>(m_set_visits.size());
	const auto         chunks = (count + Grain - 1) / Grain;
	if (m_set_chunks.size() < chunks) {
		m_set_chunks.resize(chunks);
	}
	GetExecHelpers().ParallelFor(count, Grain, [&](uint32_t begin, uint32_t end) {
		auto& chunk = m_set_chunks[begin / Grain];
		chunk.buffers.clear();
		chunk.ranges.clear();
		for (auto visited = begin; visited < end; visited++) {
			visit(m_set_visits[visited], chunk);
		}
	});
	m_span_buffers.clear();
	m_span_ranges.clear();
	for (uint32_t chunk = 0; chunk < chunks; chunk++) {
		const auto& collected = m_set_chunks[chunk];
		m_span_buffers.insert(m_span_buffers.end(), collected.buffers.begin(), collected.buffers.end());
		m_span_ranges.insert(m_span_ranges.end(), collected.ranges.begin(), collected.ranges.end());
	}
	if (!m_span_buffers.empty()) {
		SynchronizeBuffers(m_span_buffers, m_span_ranges);
	}
	state.pass = sync;
	AcbZoneFin();   // [acb-zone]
}

void BufferCache::SynchronizeBuffersInRanges(const RangeSet& ranges, bool all) {
	const UploadBatch batch {*this};
	const auto sync    = ++m_device_syncs;
	m_device_sync_pass = sync;
	(void)m_memory_tracker.TakeKeptPages();
	struct EndPass {
		BufferCache& cache;
		~EndPass() {
			cache.m_device_sync_pass = 0;
			cache.m_kept_pages       = cache.m_memory_tracker.TakeKeptPages();
		}
	} end_pass {*this};
	m_sync_regions.clear();
	for (size_t word = 0; word < m_buffer_region_bits.size(); word++) {
		const auto forced = m_forced_region_bits[word];
		m_forced_region_bits[word] = 0;
		for (auto bits = m_buffer_region_bits[word]; bits != 0; bits &= bits - 1) {
			const auto index = word * 64 + static_cast<uint64_t>(std::countr_zero(bits));
			const auto epoch = m_memory_tracker.RegionCpuDirtyEpoch(index);
			const auto kept = m_memory_tracker.RegionKeptSync(index);
			if (!all && (forced & (uint64_t {1} << (index % 64))) == 0 &&
			    (epoch == 0 || m_synced_region_epochs[index] == epoch) &&
			    (kept == 0 || kept < m_device_full_pass)) {
				continue;
			}
			m_sync_regions.emplace_back(index, epoch);
		}
	}
	for (const auto& [index, epoch]: m_sync_regions) {
		ranges.ForEachInRange(index * TRACKER_REGION_SIZE, TRACKER_REGION_SIZE,
		                      [this](uint64_t start, uint64_t end) {
			                      SynchronizeBuffersInRange(start, end - start);
		                      });
		m_synced_region_epochs[index] = epoch;
	}
	m_device_full_pass = sync;
	AcbZoneFin();   // [acb-zone]
}

void BufferCache::SynchronizeBuffersInRange(uint64_t vaddr, uint64_t size) {
	constexpr uint64_t MaxGap = 32 * TRACKER_PAGE_SIZE;
	m_memory_tracker.ForEachCpuDirtySpan(vaddr, size, MaxGap, [&](uint64_t span, uint64_t bytes) {
		m_span_buffers.clear();
		m_span_ranges.clear();
		CollectSpanBuffers(span, bytes, m_span_buffers, m_span_ranges);
		if (m_span_buffers.size() == 1) {
			(void)SynchronizeBuffer(*m_span_buffers[0], m_span_ranges[0].first,
			                        m_span_ranges[0].second, false, false);
		} else if (!m_span_buffers.empty()) {
			SynchronizeBuffers(m_span_buffers, m_span_ranges);
		}
	});
}

void BufferCache::CollectSpanBuffers(uint64_t span, uint64_t bytes, std::vector<Buffer*>& buffers,
                                     std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
	const auto end = span + bytes;
	for (int i = 0; i < g_aps5_acb_nzones; i++) {   // [acb-zone]
		const auto lo = g_aps5_acb_zones[i][0], hi = g_aps5_acb_zones[i][1];
		if (span >= hi || end <= lo || m_scheduler.AcbOpen()) { continue; }
		m_acb_zone_sautes.fetch_add(1, std::memory_order_relaxed);
		if (span < lo) { CollectSpanBuffers(span, lo - span, buffers, ranges); }
		if (end > hi) { CollectSpanBuffers(hi, end - hi, buffers, ranges); }
		return;
	}
	auto       it  = m_buffers.upper_bound(span);
	if (it != m_buffers.begin()) {
		--it;
	}
	for (; it != m_buffers.end() && it->first < end; ++it) {
		auto&      buffer = m_slot_buffers[it->second];
		const auto start  = std::max(buffer.CpuAddress(), span);
		const auto finish = std::min(buffer.CpuAddress() + buffer.Size(), end);
		if (start < finish) {
			buffers.push_back(&buffer);
			ranges.emplace_back(start, finish - start);
		}
	}
}

}
