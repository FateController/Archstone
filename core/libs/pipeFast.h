// pipeFast.h - levier 37 "pipe-fast" : instrument + memo du poste pipe-state.
//
// CE QUE LE POSTE COUTE (mesure levier 35, image 2026-11-26-lev3536, APS5_PHASE_PROF=1)
//   pipe-state = 8,24 ms/img (36,8 % du temps CPU de l'image), 62 540 appels par fenetre de 10 s
//   (31 250 appels/s, ~200 appels par image, soit 2 par draw), 41,09 us par appel. C'est le
//   premier poste CPU mesure du port, devant fence-wait (4,77) et rb-lazy (4,69).
//
// CE QUE LA MESURE HORS JEU A ETABLI (bench.cpp, machine cible, clang du port)
//   Les composants "mecaniques" du chemin chaud ne pesent pas 41 us, ils pesent des dizaines de
//   nanosecondes : mutex+find+copie d'une entree de 144 o ~ 10 a 200 ns, XXH3 d'une cle d'etat de
//   384 o + find + memcmp ~ 22 ns, acquisition d'un verrou libre ~ 22 ns. Un verrou qui yield a
//   chaque ronde sous 8 concurrents coute 3,1 us en moyenne et 83 us en p99 (la variante
//   "rafale de pauses" essayee d'abord est PIRE : 6,9 us / 210 us, elle a ete retiree).
//   Conclusion : les 41 us ne sont pas du calcul de hash ni du lookup, ils sont dans la queue de
//   distribution -- traduction/compilation de shader faite sur le fil de draw quand un programme
//   n'est pas encore en cache, ou attente d'un module en cours de compilation. C'est ce que les
//   deux postes imbriques (kBuild, kWait) mesurent.
//
// CE QUE CE LEVIER CHANGE
//   1. memo par fil du lookup de la table des shaders (ShaderGetMappedData, shader.cpp) : la
//      fonction prend le mutex GLOBAL g_shader_map_mutex, fait un find dans une unordered_map et
//      rend l'entree PAR VALEUR, deux fois par draw (VS et PS) et jusqu'a quatre fois pour un
//      shader a appels. Le memo est valide par g_shader_map_generation (compteur deja publie par
//      ShaderMapUserData, seul ecrivain) : generation identique => l'entree est bit a bit celle
//      que rendrait le mutex.
//   2. decomposition du poste en quatre composants disjoints (prep / lock / lookup / pipe-key)
//      plus deux sous-parties de lookup (build / wait), pour que le prochain run ATTRIBUE les
//      41 us au lieu de les supposer.
//
// CE QU'IL NE FAIT PAS
//   - Il ne memoise PAS la resolution complete (ResolveGraphicsPrograms) : sa sortie depend de
//     lectures memoire invitee (tables d'attributs/vertex buffers, descripteurs de ressources
//     lus par SrtWalker dans MaterializeResources). Deux draws aux registres identiques peuvent
//     pointer des tables differentes, donc "memes registres" n'implique pas "meme sortie". Une
//     memoisation par cle d'etat y rendrait des ressources perimees (mesh/texture du draw
//     precedent) : c'est le piege que ce levier refuse.
//   - Il ne touche ni a la politique d'attente du verrou des programmes (mesuree perdante), ni
//     aux appels GetProgram, ni aux caches de pipeline (m_last_graphics_key fait deja le travail
//     pour GetGraphicsPipeline).
//
// COUT QUAND LE LEVIER EST A 0 : deux lectures (le pointeur de bloc, puis son champ `on`) par
// site instrumente, aucun appel QPC, aucun increment, aucune ligne imprimee. Meme contrat que
// phaseProf.h (levier 35).
//
// POURQUOI UN BLOC DE MEMOIRE PARTAGEE NOMMEE : les sites instrumentes sont compiles dans
// libarch_gpu.a (lie dans libSceAgcDriver) et l'imprimeur dans libSceAgcDriver. Aucun symbole ne
// traverse la frontiere (barriere 7, cf. phaseProf.h) : les hotes ecrivent dans
// "Local\\APS5PipeFast_v1", libSceAgcDriver (seul module dont stderr atteint le log du jeu)
// imprime. Si le coeur arch etait lie une seconde fois ailleurs, le bloc resterait partage.
#pragma once

#include <cstdint>

#if defined(_WIN32)
// NOMINMAX avant windows.h : ce header est inclus par des TU qui appellent std::min / std::max
// sans qualification (meme garde que phaseProf.h).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Aps5PipeFast {

// Composants du poste pipe-state. Les quatre premiers sont disjoints : prep (hors verrou) +
// lock (attente du verrou) + lookup (GetProgram sous verrou) + pipe-key (GetGraphicsPipeline)
// doivent sommer au plus a la phase pipe-state mesuree par le levier 35, jamais au-dela (verifie
// au rapport). kBuild et kWait sont des sous-parties de kLookup : affichees a part, jamais
// additionnees au total.
enum class Part : int {
	kPrep = 0,   // PrepareProgram VS et PS (ShaderGetMappedData + infos statiques)
	kLock,       // attente + prise de m_program_lock
	kLookup,     // GetProgram x2 : find du ProgramKey + materialisation + choix du module
	kPipeKey,    // GetGraphicsPipeline : construction de la cle + recherche/creation
	kBuild,      // dans kLookup : traduction du shader + CompileModule sur le fil de draw
	kWait,       // dans kLookup : WaitForCompile (module en cours de compilation)
	// levier 40 "pipe-mres" : ou passe reellement le temps de kLookup quand il n'y a RIEN a
	// compiler. Mesure de l'image a38 : build=0,00 et wait=0,00 ms/img, donc les 6,85 ms/img de
	// lookup sont entierement dans le chemin "module deja en cache". Trois sous-parties, toutes
	// dans kLookup, jamais additionnees au total :
	kMres,       // MaterializeResources : marche du SRT (ressources specialisees du draw)
	kMatch,      // MatchModule : choix du variant (push_data + specialization + function_code)
	kRelock,     // reprise de m_program_lock apres la fenetre deverrouillee
	kCount,
};

inline constexpr int kPartCount = static_cast<int>(Part::kCount);

// Les quatre premiers postes sont disjoints : leur somme est le temps de "pipe-state" mesure
// par le levier 35. kBuild et kWait sont des sous-parties de kLookup (imbriquees) : on les
// affiche a part, on ne les additionne pas.
inline constexpr int kTopCount = 4;

inline const char* PartName(Part part) noexcept {
	const int index = static_cast<int>(part);
	switch (index) {
		case 0: return "prep";
		case 1: return "lock";
		case 2: return "lookup";
		case 3: return "pipe-key";
		case 4: return "build";
		case 5: return "wait";
		case 6: return "mres";
		case 7: return "match";
		case 8: return "relock";
		default: return "?";
	}
}

#if defined(_WIN32)

// Champs ajoutes en FIN de structure uniquement (regle de residentCtr.h / phaseProf.h).
struct Block {
	volatile LONG64 on;                     // 1 = memo arme (publie par pipeFast.cpp)
	volatile LONG64 lever;                  // valeur brute du levier 37
	volatile LONG64 freq;                   // frequence QPC (ticks/s), 0 tant que le levier est a 0
	volatile LONG64 frame;                  // compteur d'images (avance par Frame())
	volatile LONG64 hits;                   // lookups servis par le memo
	volatile LONG64 misses;                 // lookups non servis (generation changee, slot froid)
	volatile LONG64 evites;                 // mutex + find evites (= hits)
	volatile LONG64 retries;                // GetGraphicsPipeline ayant rendu nullptr (draw rejoue)
	volatile LONG64 calls[kPartCount];      // appels chronometres, remis a zero a chaque rapport
	volatile LONG64 ticks[kPartCount];      // temps cumule en ticks QPC, remis a zero idem
	// levier 38 (pipe-async) : champs ajoutes en fin de structure, jamais inseres au milieu.
	volatile LONG64 async_on;               // 1 = levier 38 arme (publie par pipeFast.cpp)
	volatile LONG64 async_budget;           // rejets consecutifs autorises par programme (= valeur du levier)
	volatile LONG64 async_defer;            // draws rejetes : module absent, compilation demandee au pool
	volatile LONG64 async_queue;            // jobs deposes au pool de compilation par le levier 38
	volatile LONG64 async_reuse;            // rejets alors qu'un job etait deja en vol (aucun depot)
	volatile LONG64 async_fallback;         // budget epuise : retour au chemin synchrone d'origine
	volatile LONG64 async_jobs;             // jobs 38 executes par le pool (cote fil de compilation)
	volatile LONG64 async_ok;               // jobs 38 ayant produit un module
	volatile LONG64 async_ticks;            // temps cumule des jobs 38, en ticks QPC
};

inline constexpr const char* kMappingName = "Local\\APS5PipeFast_v1";

// Pointeur deja publie, SANS creation : le chemin chaud ne doit jamais appeler CreateFileMappingA.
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

inline void Hit() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->on != 0) {
		InterlockedIncrement64(&block->hits);
		InterlockedIncrement64(&block->evites);
	}
}

inline void Miss() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->on != 0) {
		InterlockedIncrement64(&block->misses);
	}
}

inline void Retry() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->on != 0) {
		InterlockedIncrement64(&block->retries);
	}
}

// Fin d'image : compteur d'images du rapport (ms/img). Appele une fois par image par le fil GPU,
// a cote de Aps5PhaseProf::Frame(). Inerte (une comparaison) quand LES DEUX leviers sont a 0 :
// le levier 38 a besoin du meme compteur d'images pour normaliser ses rejets par image.
inline void Frame() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && (block->on != 0 || block->async_on != 0)) {
		InterlockedIncrement64(&block->frame);
	}
}

// ---- levier 38 "pipe-async" --------------------------------------------------------------
// POURQUOI CE LEVIER EXISTE. La mesure hors jeu (bench.cpp, machine cible, clang du port) a
// chiffre les composants mecaniques du poste pipe-state : mutex + find + copie d'une entree de
// 144 o = 7 a 200 ns, XXH3 d'une cle de 384 o + find + memcmp = 22 ns, atomic_flag libre = 22 ns.
// Or pipe-state coute 41 us PAR APPEL : trois ordres de grandeur au-dessus. La moyenne est donc
// portee par une minorite d'appels tres chers, et les seuls candidats de cette taille sont
// TranslateProgram + CompileModule executes SUR LE FIL DE DRAW quand un programme n'est pas en
// cache, et WaitForCompile (attente active) quand un module est en cours de compilation ailleurs.
// (Les deux sous-postes kBuild et kWait du levier 37 mesurent exactement ces deux cas.)
//
// CE QU'IL FAIT. Aucun nouveau fil, aucune file nouvelle, aucune allocation nouvelle : le pool de
// compilation existe deja (QueueCompile + CompileWorker, six fils, m_jobs). Le levier 38 se
// contente de (1) deposer un job dans ce pool au lieu de compiler sur le fil de draw, (2) rendre
// nullptr pour que le draw soit rejoue a l'image suivante, module trouve en cache. L'attente
// active WaitForCompile est remplacee par le meme rejet : on ne tourne plus sur place.
// Le budget (valeur du levier) borne le nombre de rejets consecutifs par programme : au-dela, le
// chemin synchrone d'origine reprend la main, donc un programme que le pool ne sait pas compiler
// (shader a appels GPU, ressources non lisibles hors du fil de draw) ne peut jamais bloquer un
// draw plus de `budget` images.
inline constexpr int kAsyncBudgetMax = 8;   // plafond du budget de rejets (valeur du levier 38)

inline bool AsyncArmed() noexcept {
	Block* block = CachedRef();
	return block != nullptr && block->async_on != 0;
}

inline int AsyncBudget() noexcept {
	Block* block = CachedRef();
	if (block == nullptr || block->async_on == 0) {
		return 0;
	}
	return static_cast<int>(block->async_budget);
}

inline void NoteAsyncDefer() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->async_on != 0) {
		InterlockedIncrement64(&block->async_defer);
	}
}

inline void NoteAsyncQueue() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->async_on != 0) {
		InterlockedIncrement64(&block->async_queue);
	}
}

inline void NoteAsyncReuse() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->async_on != 0) {
		InterlockedIncrement64(&block->async_reuse);
	}
}

inline void NoteAsyncFallback() noexcept {
	Block* block = CachedRef();
	if (block != nullptr && block->async_on != 0) {
		InterlockedIncrement64(&block->async_fallback);
	}
}

// ---- levier 38 : la decision de l'accroche, hors du PipelineCache ------------------------
// Elle est ici, en fonction pure, pour deux raisons :
//   1. `DeferToCompilePool` n'a plus aucune condition en propre : il lit son etat (table de
//      budget, m_in_flight) et mappe cette decision. Une seule verite, un seul endroit a lire.
//   2. elle est verifiable SANS le jeu : liaison\levier38-fix-harness.cpp l'appelle avec un etat
//      factice et prouve que `diferees` s'incremente (le compteur imprime par [pipe-async]).
enum class DeferVerdict : int {
	kNoArm = 0,    // levier 0 ou traversee invitee : chemin d'origine, rien n'est touche
	kNoBudget,     // budget <= 0 : chemin d'origine
	kHasCalls,     // shader a appels GPU : jamais differe (le pool ne peut pas l'expanser)
	kExhausted,    // budget de rejets epuise pour ce programme : repli synchrone (compteur repli)
	kReuse,        // differe, job deja en vol : aucun depot
	kQueue,        // differe, job depose au pool existant
};

// true = "ce draw ne compile pas ici, il est rejoue a l'image suivante".
inline bool Defers(DeferVerdict verdict) noexcept {
	return verdict == DeferVerdict::kReuse || verdict == DeferVerdict::kQueue;
}

inline DeferVerdict DecideDefer(bool armed, int budget, bool guest_traversal, bool has_calls,
                                int used, bool in_flight) noexcept {
	if (!armed || guest_traversal) {
		return DeferVerdict::kNoArm;
	}
	if (budget <= 0) {
		return DeferVerdict::kNoBudget;
	}
	if (has_calls) {
		return DeferVerdict::kHasCalls;
	}
	if (used >= budget) {
		return DeferVerdict::kExhausted;
	}
	return in_flight ? DeferVerdict::kReuse : DeferVerdict::kQueue;
}

// Ecrit le verdict dans le bloc partage. C'est la seule fonction du levier 38 qui touche aux
// compteurs montres par [pipe-async] : le harnais l'appelle, donc un `diferees` qui monte dans
// le harnais prouve que le meme compteur monterait dans le jeu.
inline void NoteDeferVerdict(DeferVerdict verdict) noexcept {
	switch (verdict) {
		case DeferVerdict::kExhausted: return NoteAsyncFallback();
		case DeferVerdict::kReuse:
			NoteAsyncReuse();
			return NoteAsyncDefer();
		case DeferVerdict::kQueue:
			NoteAsyncQueue();
			return NoteAsyncDefer();
		default: return;
	}
}

// Cote fil de compilation : duree et resultat des SEULS jobs deposes par le levier 38
// (from_draw). Les jobs de l'instrumentation "ahead" ne polluent pas la moyenne.
class AsyncJobScope {
public:
	explicit AsyncJobScope(bool from_draw) noexcept {
		Block* block = CachedRef();
		if (!from_draw || block == nullptr || block->async_on == 0) {
			return;
		}
		QueryPerformanceCounter(&m_begin);
		m_chrono = true;
	}

	~AsyncJobScope() noexcept {
		if (!m_chrono) {
			return;
		}
		LARGE_INTEGER end {};
		QueryPerformanceCounter(&end);
		if (Block* block = CachedRef(); block != nullptr) {
			InterlockedExchangeAdd64(&block->async_ticks, end.QuadPart - m_begin.QuadPart);
			InterlockedIncrement64(&block->async_jobs);
		}
	}

	AsyncJobScope(const AsyncJobScope&)            = delete;
	AsyncJobScope& operator=(const AsyncJobScope&) = delete;

private:
	LARGE_INTEGER m_begin {};
	bool          m_chrono {false};
};

inline void NoteAsyncResult(bool from_draw, bool produced) noexcept {
	Block* block = CachedRef();
	if (from_draw && produced && block != nullptr && block->async_on != 0) {
		InterlockedIncrement64(&block->async_ok);
	}
}

class Scope {
public:
	explicit Scope(Part part) noexcept : m_part(part) {
		Block* block = CachedRef();
		if (block == nullptr || block->on == 0) {
			return;   // levier 0 : on sort ici, aucun appel a QueryPerformanceCounter
		}
		QueryPerformanceCounter(&m_begin);
		m_chrono = true;
	}

	~Scope() noexcept { Stop(); }

	void Stop() noexcept {
		if (!m_chrono) {
			return;
		}
		m_chrono = false;
		LARGE_INTEGER end {};
		QueryPerformanceCounter(&end);
		if (Block* block = CachedRef(); block != nullptr) {
			const auto index = static_cast<int>(m_part);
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

#else   // !_WIN32 : instrument inerte (le port ne tourne que sous Windows, ce garde-fou compile)

namespace detail {
struct Block {
	volatile std::int64_t on {0};
	volatile std::int64_t lever {0};
	volatile std::int64_t freq {0};
	volatile std::int64_t frame {0};
	volatile std::int64_t hits {0};
	volatile std::int64_t misses {0};
	volatile std::int64_t evites {0};
	volatile std::int64_t retries {0};
	volatile std::int64_t calls[kPartCount] {};
	volatile std::int64_t ticks[kPartCount] {};
	volatile std::int64_t async_on {0};
	volatile std::int64_t async_budget {0};
	volatile std::int64_t async_defer {0};
	volatile std::int64_t async_queue {0};
	volatile std::int64_t async_reuse {0};
	volatile std::int64_t async_fallback {0};
	volatile std::int64_t async_jobs {0};
	volatile std::int64_t async_ok {0};
	volatile std::int64_t async_ticks {0};
};
}   // namespace detail

inline bool           On() noexcept { return false; }
inline detail::Block* CachedRef() noexcept { return nullptr; }
inline detail::Block* Mapping() noexcept { return nullptr; }
inline void           Hit() noexcept {}
inline void           Miss() noexcept {}
inline void           Retry() noexcept {}
inline void           Frame() noexcept {}
inline constexpr int  kAsyncBudgetMax = 8;
inline bool           AsyncArmed() noexcept { return false; }
inline int            AsyncBudget() noexcept { return 0; }
inline void           NoteAsyncDefer() noexcept {}
inline void           NoteAsyncQueue() noexcept {}
inline void           NoteAsyncReuse() noexcept {}
inline void           NoteAsyncFallback() noexcept {}
inline void           NoteAsyncResult(bool, bool) noexcept {}
enum class DeferVerdict : int { kNoArm = 0, kNoBudget, kHasCalls, kExhausted, kReuse, kQueue };
inline bool           Defers(DeferVerdict) noexcept { return false; }
inline DeferVerdict   DecideDefer(bool, int, bool, bool, int, bool) noexcept {
	return DeferVerdict::kNoArm;
}
inline void NoteDeferVerdict(DeferVerdict) noexcept {}

class AsyncJobScope {
public:
	explicit AsyncJobScope(bool) noexcept {}
};

class Scope {
public:
	explicit Scope(Part) noexcept {}
	void Stop() noexcept {}
};

#endif

}   // namespace Aps5PipeFast
