// phaseProf.h - levier 35 "phase-prof" : ou part le temps CPU du port, par sous-systeme.
//
// Pourquoi cet instrument : le port est CPU-bound (31,7-33,7 fps median, GPU 52-55 %) et aucune
// mesure existante ne dit OU part le temps. Les leviers en place comptent des APPELS
// (vp-arch : 453 475 protections ; srt-noexc : 18 350 080 lectures ; gpuop-prof : 1 259 366 draws
// dont l'execution coute 1 us) mais aucun ne donne la DUREE par sous-systeme. phase-prof
// chronometre huit phases disjointes avec QueryPerformanceCounter (~100 ns de resolution,
// 2 appels par phase et par appel) et publie toutes les 10 s une ligne par phase triee par part
// decroissante, plus une ligne total.
//
// Cout quand le levier est a 0 : AUCUN appel a QueryPerformanceCounter. Chaque site instrumente
// ouvre un Scope dont le constructeur lit UNE fois le pointeur du bloc (CachedRef) et son champ
// `on`, puis sort immediatement (cf. Scope::Scope : `if (block == nullptr || block->on == 0)
// return;`). Le seul appel a la famille QPC hors levier 1 est QueryPerformanceFrequency, fait une
// seule fois au passage du levier a 1 (PhaseProf.cpp, Loop()).
//
// Pourquoi un bloc de memoire partagee nommee plutot qu'un symbole : les sites instrumentes
// vivent dans plusieurs modules (libSceAgcDriver et, si SrtWalker y est compile, le coeur arch).
// Aucun symbole ne peut etre reference d'un module a l'autre (barriere 7, cf. residentCtr.h du
// levier 31) : on passe par un bloc nomme, "Local\\APS5PhaseProf_v1". Les hotes ecrivent,
// libSceAgcDriver imprime (seul module dont stderr atteint le log du jeu).
//
// Imbrication : une phase ouverte dans une phase deja ouverte sur le meme fil n'est PAS
// chronometree (compteur de profondeur par fil). C'est ce qui garantit que la somme des phases est
// une somme et non un cumul imbrique : sur le chemin nominal le draw est emis dans une file et
// execute par le fil GPU, donc (a) ne contient jamais (b)(c)(g).
#pragma once

#include <cstdint>

#if defined(_WIN32)
// NOMINMAX avant windows.h : ce header est inclus par des TU (renderDraw, commandScheduler,
// bufferCache, SrtWalker) qui appellent std::min / std::max sans qualification. Sans ce garde,
// windows.h y introduirait les macros min/max et casserait la compilation. Le garde est inerte si
// windows.h est deja inclus ailleurs dans le TU.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "horlogeRapide.h"   // [horloge]
#endif

namespace Aps5PhaseProf {

enum class Phase : int {
	kDrawSubmit = 0,   // (a) soumission d'un draw cote shim, de l'entree guest au retour
	kPipeState,        // (b) validation / resolution d'etat de pipeline
	kResBind,          // (c) binding de ressources (descripteurs, vertex buffers)
	kSrtRead,          // (d) lecture SRT servie sans faute (chemin srt-noexc)
	kPageProt,         // (e) protections de pages (ProtectGuestHostMemory)
	kRbLazy,           // (f) attente rb-lazy (soumission naturelle au lieu d'un Flush)
	kGpuExec,          // (g) emission de la commande de draw cote host (exec)
	kFenceWait,        // (h) attente de fence / soumission forcee
	// [boucle-perf] v2 : phases ajoutees pour que 100 % du temps d'une image soit explique.
	// Elles se mesurent SANS imbrication (cf. Scope : un enfant est soustrait du parent), donc
	// on peut encadrer un bloc qui contient deja des phases sans les annuler.
	kOpExec,           // (i) execution d'une operation GPU, toutes sortes (le self exclut (b)(c)(g))
	kGcPass,           // (j) passe de GC par image (imageHeap, buffers, textures, fautes en attente)
	kGpuIdle,          // (k) fil GPU a vide : attente bloquante d'une operation a executer
	kPresent,          // (l) presentation / flip cote hote (acquisition, queue, retrait des slots)
	kFrameResid,       // (m) RESIDU : temps de l'image sur le fil de flip hors de toute phase
	kCount,
};

inline constexpr int kPhaseCount = static_cast<int>(Phase::kCount);

inline const char* PhaseName(Phase phase) noexcept {
	static const char* const kNames[kPhaseCount] = {
	    "draw-submit", "pipe-state", "res-bind", "srt-read",
	    "page-prot",   "rb-lazy",    "gpu-exec", "fence-wait",
	    "op-exec",     "gc-pass",    "gpu-idle", "present",
	    "frame-resid",
	};
	const int index = static_cast<int>(phase);
	return index >= 0 && index < kPhaseCount ? kNames[index] : "?";
}

#if defined(_WIN32)

// Champs ajoutes en FIN de structure uniquement : les decalages des champs existants ne bougent
// pas (regle deja appliquee a residentCtr.h).
struct Block {
	volatile LONG64 on;                    // 1 = mesure armee (publie par PhaseProf.cpp)
	volatile LONG64 lever;                 // valeur brute du levier 35
	volatile LONG64 freq;                  // frequence QPC (ticks/s), 0 tant que le levier est a 0
	volatile LONG64 frame;                 // compteur d'images du moteur (avance par Frame())
	volatile LONG64 calls[kPhaseCount];    // appels chronometres, remis a zero a chaque rapport
	volatile LONG64 ticks[kPhaseCount];    // temps cumule en ticks QPC, remis a zero idem
	volatile LONG64 frame_wall;            // [boucle-perf v2] duree murale des images du fil de flip
};

inline constexpr const char* kMappingName = "Local\\APS5PhaseProf_v1";

// Pointeur deja publie, SANS creation : le chemin chaud ne doit jamais appeler CreateFileMappingA.
// Le bloc est cree une seule fois au chargement du module imprimeur (PhaseProf.cpp, Bootstrap).
inline Block*& CachedRef() noexcept {
	static Block* cached = nullptr;
	return cached;
}

inline Block* Mapping() noexcept {
	Block*& cached = CachedRef();
	if (cached != nullptr) {
		return cached;
	}
	const auto handle = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
	                                       static_cast<DWORD>(sizeof(Block)), kMappingName);
	if (handle == nullptr) {
		return nullptr;
	}
	auto* view = static_cast<Block*>(
	    MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(sizeof(Block))));
	cached = view;
	return view;
}

inline bool On() noexcept {
	Block* block = CachedRef();
	return block != nullptr && block->on != 0;
}

// Profondeur d'imbrication par fil : une phase ouverte a l'interieur d'une autre n'est pas
// chronometree (sinon la somme des phases compterait deux fois le meme temps).
inline int& Depth() noexcept {
	static thread_local int depth = 0;
	return depth;
}

// [boucle-perf] v2 : comptabilite EXCLUSIVE. Chaque phase est chronometree meme imbriquee ; son
// temps propre (duree moins celle de ses enfants) est seul verse dans l'accumulateur. La somme des
// phases reste donc une somme, et on peut encadrer un bloc (l'image, l'execution d'une operation,
// la passe de GC) sans annuler les phases fines qu'il contient.
inline constexpr int kMaxDepth = 16;

struct ThreadState {
	int           depth {0};
	LARGE_INTEGER start[kMaxDepth] {};
	LONG64        child[kMaxDepth] {};
	bool          frame_open {false};
};

inline ThreadState& State() noexcept {
	static thread_local ThreadState state;
	return state;
}

class Scope {
public:
	explicit Scope(Phase phase) noexcept : m_phase(phase) {
		Block* block = CachedRef();
		if (block == nullptr || block->on == 0) {
			return;   // levier 0 : on sort ici, aucun appel a QueryPerformanceCounter
		}
		ThreadState& st = State();
		if (st.depth >= kMaxDepth) {
			return;   // file pleine : inerte plutot que de desequilibrer la pile
		}
		const int index = st.depth;
		st.child[index] = 0;
		st.start[index].QuadPart = static_cast<LONGLONG>(HorlogeRapide::Tops());   // [horloge]
		++st.depth;
		m_index = index;
		m_held  = true;
	}

	~Scope() noexcept { Stop(); }

	// Fermeture explicite, pour les sites ou la duree a mesurer est une seule instruction au
	// milieu d'une fonction dont la fin ne nous interesse pas. Idempotent.
	void Stop() noexcept {
		if (!m_held) {
			return;
		}
		m_held = false;
		ThreadState& st = State();
		LARGE_INTEGER end {};
		end.QuadPart = static_cast<LONGLONG>(HorlogeRapide::Tops());   // [horloge]
		const LONG64 duration = end.QuadPart - st.start[m_index].QuadPart;
		const LONG64 self     = duration - st.child[m_index];
		st.depth              = m_index;   // depile
		if (Block* block = CachedRef(); block != nullptr) {
			const auto index = static_cast<int>(m_phase);
			InterlockedExchangeAdd64(&block->ticks[index], self);
			InterlockedIncrement64(&block->calls[index]);
		}
		if (m_index > 0) {
			st.child[m_index - 1] += duration;   // le parent ne compte pas ce temps deux fois
		}
	}

	Scope(const Scope&)            = delete;
	Scope& operator=(const Scope&) = delete;

private:
	Phase m_phase;
	int   m_index {-1};
	bool  m_held {false};
};

// Pour les sites qui mesurent DEJA leur duree (rb-lazy en microsecondes) : aucune paire QPC
// supplementaire, on ne fait que verser la duree connue dans l'accumulateur de la phase.
inline void AddNanos(Phase phase, std::uint64_t ns) noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->on == 0) {
		return;
	}
	const auto freq = block->freq;
	if (freq <= 0) {
		return;
	}
	const auto ticks = static_cast<LONG64>((ns * static_cast<std::uint64_t>(freq)) / 1000000000ull);
	const auto index = static_cast<int>(phase);
	InterlockedExchangeAdd64(&block->ticks[index], ticks);
	InterlockedIncrement64(&block->calls[index]);
}

// Fin d'image : compteur d'images du rapport (ms/img et fps). Appele une fois par image par le
// fil GPU. Inerte (une comparaison) quand le levier est a 0.
inline void Frame() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->on != 0) {
		InterlockedIncrement64(&block->frame);
	}
}

// [boucle-perf v2] Ancre d'image AVEC fenetre : appelee au meme endroit que Frame() (fin d'image,
// fil de flip). Elle ferme l'image precedente (temps propre = duree murale moins tout ce qui a ete
// mesure dedans), verse ce residu dans kFrameResid, puis ouvre la suivante. `frame_wall` donne le
// denominateur : residu / frame_wall doit tendre vers 0 quand tout est explique.
inline void MarkFrame() noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->on == 0) {
		return;
	}
	ThreadState&  st = State();
	LARGE_INTEGER now {};
	QueryPerformanceCounter(&now);
	if (st.frame_open && st.depth == 1) {
		const LONG64 wall = now.QuadPart - st.start[0].QuadPart;
		InterlockedExchangeAdd64(&block->ticks[static_cast<int>(Phase::kFrameResid)],
		                         wall - st.child[0]);
		InterlockedIncrement64(&block->calls[static_cast<int>(Phase::kFrameResid)]);
		InterlockedExchangeAdd64(&block->frame_wall, wall);
		st.frame_open = true;
	} else if (!st.frame_open && st.depth == 0) {
		st.frame_open = true;
	} else {
		// Pile desequilibree au passage d'image (une phase ouverte a cheval) : on repart propre,
		// sans compter d'image fantome.
		st.depth      = 0;
		st.frame_open = false;
	}
	if (st.frame_open) {
		st.depth        = 1;
		st.child[0]     = 0;
		st.start[0]     = now;
	}
	InterlockedIncrement64(&block->frame);
}

#else   // !_WIN32 : instrument inerte (le port ne tourne que sous Windows, ce garde-fou compile)

namespace detail {
struct Block {
	volatile std::int64_t on {0};
	volatile std::int64_t lever {0};
	volatile std::int64_t freq {0};
	volatile std::int64_t frame {0};
	volatile std::int64_t calls[kPhaseCount] {};
	volatile std::int64_t ticks[kPhaseCount] {};
	volatile std::int64_t frame_wall {0};
};
}   // namespace detail

inline bool                    On() noexcept { return false; }
inline detail::Block*          CachedRef() noexcept { return nullptr; }
inline detail::Block*          Mapping() noexcept { return nullptr; }
inline int&                    Depth() noexcept {
	static thread_local int depth = 0;
	return depth;
}
inline void AddNanos(Phase, std::uint64_t) noexcept {}
inline void Frame() noexcept {}
inline void MarkFrame() noexcept {}

class Scope {
public:
	explicit Scope(Phase) noexcept {}
	void     Stop() noexcept {}
};

#endif

}   // namespace Aps5PhaseProf

#define APS5_PHASE_CAT2(a, b) a##b
#define APS5_PHASE_CAT(a, b) APS5_PHASE_CAT2(a, b)
#define APS5_PHASE_SCOPE(phase)                            \
	const ::Aps5PhaseProf::Scope APS5_PHASE_CAT(           \
	    aps5_phase_scope_, __COUNTER__)(::Aps5PhaseProf::Phase::phase)

// Variante nommee, pour les sites ou la mesure doit etre fermee par Stop() au milieu du bloc.
#define APS5_PHASE_SCOPE_NAMED(name, phase) \
	::Aps5PhaseProf::Scope name(::Aps5PhaseProf::Phase::phase)
