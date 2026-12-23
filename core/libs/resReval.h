// resReval.h - levier 40 "res-reval" : pourquoi la resolution en avance echoue, et reprise
// sans re-materialisation quand l'etat invitee n'a pas bouge.
//
// Mesure de depart (liaison/resolve-fix.md, 60 s, build 083013) : `stale(1/2/3)=0/0/0` et
// `why(f/z/v/b)=0/0/6/0`. Autrement dit ProgramResolution::Revalidate() n'echoue JAMAIS sur un
// draw : il n'y a rien a revalider parce que, dans 50,2 % des cas (rgp(8) = 1 838 903, liaison/
// levier38-fix.md §7), la resolution en avance n'a rien produit du tout - elle abandonne dans
// PipelineCache::GetAhead sur un des cinq sites d'abandon. Le fil de draw repaie alors la marche
// complete : MaterializeResources + MatchModule, 235 us par entree, ~24 entrees par image
// ([pipe-fast-split] mres=6.85 ms/img, 8336 appels / 10 s).
//
// Ce header ne fait que compter : cinq sites d'abandon (motif 1..5, meme numerotation que
// g_aps5_ahead[1..5], qui n'etait jusqu'ici JAMAIS imprime), cinq sous-motifs du site 2
// (le site structurel : cle absente, resolution pleine, skip_dispatch, shader a appels, image
// heap), et la sante de la reprise (pub / ok / stale / gpu / addr).
//
// Pourquoi un bloc de memoire partagee nommee plutot qu'un symbole : les sites comptes vivent
// dans le module arch GPU (pipelineCache.cpp) et la ligne est imprimee par libSceAgcDriver
// (phaseProf.cpp), comme pour les leviers 31/35/37. Aucun symbole ne traverse les modules.
//
// Cout quand le levier est a 0 : un chargement de pointeur (CachedRef) et un test de `on`, puis
// sortie immediate. Aucun appel a QueryPerformanceCounter, aucune ligne imprimee.
#pragma once

#include <cstdint>
#include <cstdlib>

#if defined(_WIN32)
// NOMINMAX avant windows.h : ce header est inclus par pipelineCache.cpp, qui appelle std::min /
// std::max sans qualification. Garde inerte si windows.h est deja inclus dans le TU.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Aps5ResReval {

// Postes chronometres par la ligne [res-reval].
enum class Part : int {
	kExecMres = 0,   // MaterializeResources vu par le fil de draw (le poste de pipe-state)
	kPrefetch = 1,   // reprise d'un instantane deja materialise (Revalidate seule)
	kCount,
};

inline constexpr int kPartCount = static_cast<int>(Part::kCount);

// Sites d'abandon de PipelineCache::GetAhead. Meme numerotation que g_aps5_ahead[1..5].
enum class Site : int {
	kNone           = 0,
	kNoKey          = 1,   // cle absente du cache de programmes (compile mise en file)
	kStructural     = 2,   // exclusion structurelle : jamais resolvable en avance
	kMaterialize    = 3,   // MaterializeResources a echoue
	kVariant        = 4,   // variante specialisee absente du programme
	kFailedVariant  = 5,   // variante deja notee en echec
};

// Sous-motifs du site 2.
enum class Why2 : int {
	kNoKey = 0,   // m_program_cache.find() == end()
	kFull  = 1,   // ahead.stages == ProgramResolution::MaxStages
	kSkip  = 2,   // program.skip_dispatch
	kCall  = 3,   // program.call_source (shader a appels GPU)
	kHeap  = 4,   // une variante du programme utilise l'image heap
	kCount2,
};

inline constexpr int kWhy2Count = static_cast<int>(Why2::kCount2);

// Verdict de la reprise (TakePrefetch).
enum class Take : int {
	kOk    = 0,   // Revalidate() a tenu : la marche n'est pas refaite
	kStale = 1,   // Revalidate() a echoue : l'etat invitee a bouge, marche complete
	kGpu   = 2,   // refus : la lecture avait touche de la memoire ecrite par le GPU
	kAddr  = 3,   // refus : user_data / shader_base differents de ceux de l'instantane
	kCount3,
};

inline constexpr int kTakeCount = static_cast<int>(Take::kCount3);

#if defined(_WIN32)

struct Block {
	volatile LONG64 on;              // 1 = compteurs armes (publie par phaseProf.cpp)
	volatile LONG64 mode;            // valeur brute du levier 40 (1 = compteurs + reprise, 2 = compteurs seuls)
	volatile LONG64 essais;          // GetGraphicsProgramsAhead appelee
	volatile LONG64 ok;              // ... et a rendu vrai
	volatile LONG64 echecs;          // ... et a rendu faux
	volatile LONG64 motif[6];        // 1..5 = premier site d'abandon de la tentative (0 inutilise)
	volatile LONG64 m2[kWhy2Count];  // sous-motifs du site 2
	volatile LONG64 nocompile;       // site 4 abandonne SANS mise en file de compilation (permanent)
	volatile LONG64 pub;             // instantanes publies par GetAhead
	volatile LONG64 take[kTakeCount];
	volatile LONG64 calls[kPartCount];
	volatile LONG64 ticks[kPartCount];
};

inline constexpr const char* kMappingName = "Local\\APS5ResReval_v1";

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

inline int ModeOn() noexcept {
	Block* block = CachedRef();
	return (block != nullptr && block->on != 0) ? static_cast<int>(block->mode) : 0;
}

// La reprise n'est armee qu'au mode 1 : au mode 2 le levier ne fait que compter, ce qui donne le
// temoin exact du meme run (meme surcout de compteurs, marche complete).
inline bool Fix() noexcept {
	return ModeOn() == 1;
}

inline int& TlsSite() noexcept {
	static thread_local int site = 0;
	return site;
}

inline void BeginAttempt() noexcept {
	TlsSite() = 0;
}

// Enregistre le PREMIER site d'abandon de la tentative en cours (les sites se cumulent : une cle
// absente declenche le site 1 puis le site 2 dans le meme appel).
inline void NoteSite(int site) noexcept {
	if (!On()) {
		return;
	}
	int& first = TlsSite();
	if (first != 0) {
		return;
	}
	first = site;
}

inline void NoteSite(Site site) noexcept {
	NoteSite(static_cast<int>(site));
}

inline void NoteWhy2(Why2 why) noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->on == 0) {
		return;
	}
	const int index = static_cast<int>(why);
	if (index >= 0 && index < kWhy2Count) {
		InterlockedIncrement64(&block->m2[index]);
	}
}

inline void NoteNoCompile() noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->on == 0) {
		return;
	}
	InterlockedIncrement64(&block->nocompile);
}

inline void NotePublish() noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->on == 0) {
		return;
	}
	InterlockedIncrement64(&block->pub);
}

inline void NoteTake(Take take) noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->on == 0) {
		return;
	}
	const int index = static_cast<int>(take);
	if (index >= 0 && index < kTakeCount) {
		InterlockedIncrement64(&block->take[index]);
	}
}

// Verdict d'une tentative de resolution en avance. `motif` vient de TlsSite().
inline void NoteVerdict(bool resolved) noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->on == 0) {
		return;
	}
	InterlockedIncrement64(&block->essais);
	if (resolved) {
		InterlockedIncrement64(&block->ok);
		return;
	}
	InterlockedIncrement64(&block->echecs);
	const int site = TlsSite();
	if (site > 0 && site < 6) {
		InterlockedIncrement64(&block->motif[site]);
	}
}

class Scope {
public:
	explicit Scope(Part part) noexcept : m_part(part) {
		Block* block = CachedRef();
		if (block == nullptr || block->on == 0) {
			return;   // levier 0 : sortie ici, aucun appel a QueryPerformanceCounter
		}
		QueryPerformanceCounter(&m_begin);
		m_chrono = true;
	}

	~Scope() noexcept { Stop(); }

	// Idempotent, pour les sites ou seule une fraction de la fonction est a mesurer.
	void Stop() noexcept {
		if (!m_chrono) {
			return;
		}
		m_chrono = false;
		LARGE_INTEGER end {};
		QueryPerformanceCounter(&end);
		if (Block* block = CachedRef(); block != nullptr) {
			const int index = static_cast<int>(m_part);
			InterlockedExchangeAdd64(&block->ticks[index], end.QuadPart - m_begin.QuadPart);
			InterlockedIncrement64(&block->calls[index]);
		}
	}

	Scope(const Scope&)            = delete;
	Scope& operator=(const Scope&) = delete;

private:
	Part          m_part;
	LARGE_INTEGER m_begin {};
	bool          m_chrono {false};
};

#else

// Branche inerte : hors Windows le levier n'existe pas, tout est compile a vide.
inline bool On() noexcept { return false; }
inline int  ModeOn() noexcept { return 0; }
inline bool Fix() noexcept { return false; }
inline int& TlsSite() noexcept {
	static thread_local int site = 0;
	return site;
}
inline void BeginAttempt() noexcept {}
inline void NoteSite(int) noexcept {}
inline void NoteSite(Site) noexcept {}
inline void NoteWhy2(Why2) noexcept {}
inline void NoteNoCompile() noexcept {}
inline void NotePublish() noexcept {}
inline void NoteTake(Take) noexcept {}
inline void NoteVerdict(bool) noexcept {}

class Scope {
public:
	explicit Scope(Part) noexcept {}
	void Stop() noexcept {}
	Scope(const Scope&)            = delete;
	Scope& operator=(const Scope&) = delete;
};

#endif

}   // namespace Aps5ResReval
