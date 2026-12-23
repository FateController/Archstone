#ifndef APS5_RESIDENT_CTR_H
#define APS5_RESIDENT_CTR_H

// Compteurs partages resident <-> partage (levier 31 resident-keep) et etat du levier.
//
// Pourquoi une section nommee : les deux sites a instrumenter sont dans libc.prx
// (GuestArena::WindowsMappings::demote / evict) et l'impression doit sortir depuis
// libSceAgcDriver (seul PRX dont stderr atteint le log du jeu). Aucun symbole ne peut etre
// reference d'un module a l'autre (barriere 7) : on passe donc par un bloc de memoire partagee
// cree sous un nom fixe. libc ecrit, AgcDriver lit, imprime et publie la valeur du levier.

#include <windows.h>

#include <cstdint>

struct Aps5ResidentBlock {
	volatile LONG64 frame;          // avance a chaque image (ecrit par AgcDriver)
	volatile LONG64 lever;          // valeur du reglage resident-keep (ecrite par AgcDriver)
	volatile LONG64 demoteCalls;
	volatile LONG64 demoteBytes;
	volatile LONG64 demoteKept;     // demote evites par l'hysteresis
	volatile LONG64 evictCalls;
	volatile LONG64 evictBytes;
	volatile LONG64 evictKept;
	volatile LONG64 roundTrips;     // suites re-promues moins de 60 images apres un demote
	volatile LONG64 callerAddr[8];
	volatile LONG64 callerCount[8];
	volatile LONG64 outerAddr[8];    // appelant de l appelant (niveau 1 : hors de Map)
	volatile LONG64 outerCount[8];
	volatile LONG64 siteCalls[8];    // compteur par site VirtualProtect de WindowsMappings (1..7)
	volatile LONG64 siteBytes[8];
	volatile LONG64 siteCaller[8];   // appelant (niveau 1) du site
	volatile LONG64 ceiling;         // levier 33 map-ceiling : saute les re-protections de WindowsMappings
	volatile LONG64 ceilingSkips;
	volatile LONG64 ceilingTrue;     // nb de fois ou Ceiling() a VRAIMENT renvoye vrai (levee du doute rkM)
	volatile LONG64 viewsCount;      // structures suivies : ce qui grossit eventuellement
	volatile LONG64 runsCount;
	volatile LONG64 indexCount;
	// Ajouts en FIN de structure : les decalages des champs precedents ne bougent pas.
	volatile LONG64 ceilingLevel;    // niveau APS5_MAP_CEILING tel que LU PAR LIBC (l env a bien atteint ce module)
	volatile LONG64 ceilingArmed;    // 1 quand le plafond est arme par le TEMPS (> 140 s depuis le premier appel)
	volatile LONG64 ceilingFirstMs;  // GetTickCount64() du premier appel a Ceiling(), cote libc
};

namespace Aps5Resident {

inline constexpr const char* kMappingName = "Local\\APS5ResidentCtr_v1";

// Marqueur ASCII present dans les OCTETS du PRX : preuve que ce fichier EST compile dans le module
// (l'echec precedent, build 'brk16', avait un libc.prx au sha INCHANGE). Aucun effet a l'execution.
__attribute__((used)) static const char kCeilingMarker[] =
    "aps5-ceiling v6 : APS5_MAP_CEILING lu par libc + armement TEMPS 140 s GetTickCount64";

// Armement par le TEMPS, jamais par le compteur d'images : le compteur vit dans AgcDriver et la copie
// de libc le lit a 0 (mesure : sautes=0 alors que frame=5220 cote AgcDriver). 140 s = apres la
// precompilation des shaders, avant la premiere zone jouable.
inline constexpr ULONGLONG kCeilingArmMs = 140000ULL;

// Pointeur deja publie, SANS creation : jamais de CreateFileMappingA sur le chemin chaud de Map()
// (cause du gel d initialisation observee avec les builds 0152DAC7/05D7ADE3/0677CDB4/50FDD9BA).
// Publication a la CHARGE du module : chaque PRX (libc, libkernel, AgcDriver) a sa propre copie des
// statiques inline ; sans cette initialisation, la copie de libc restait a nullptr et ne voyait donc
// ni le levier ni le compteur (mesure rkM : sautes=0 alors que frame=5220 et ceiling=1 cote AgcDriver).
inline Aps5ResidentBlock* Block();   // declaration anticipee

inline int PublishOnLoad() {
	(void) Block();
	return 0;
}

inline Aps5ResidentBlock*& CachedRef() {
	static Aps5ResidentBlock* cached = nullptr;
	return cached;
}

inline Aps5ResidentBlock* Cached() {
	return CachedRef();
}

inline void Publish(Aps5ResidentBlock* block) {
	// ecrit par la creation cote AgcDriver
	static Aps5ResidentBlock* published = nullptr;
}

inline Aps5ResidentBlock* Block() {
	static Aps5ResidentBlock* block = [] () -> Aps5ResidentBlock* {
		const auto handle = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
		                                       static_cast<DWORD>(sizeof(Aps5ResidentBlock)), kMappingName);
		if (handle == nullptr) { return nullptr; }
		auto* view = static_cast<Aps5ResidentBlock*>(MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0,
		                                                            sizeof(Aps5ResidentBlock)));
		CachedRef() = view;
		return view;
	}();
	return block;
}

inline void NoteCaller(Aps5ResidentBlock* block, std::uint64_t caller) {
	for (int slot = 0; slot < 8; ++slot) {
		const auto address = static_cast<std::uint64_t>(block->callerAddr[slot]);
		if (address == caller) {
			InterlockedIncrement64(&block->callerCount[slot]);
			return;
		}
		if (address == 0) {
			if (InterlockedCompareExchange64(&block->callerAddr[slot], static_cast<LONG64>(caller), 0) == 0) {
				InterlockedIncrement64(&block->callerCount[slot]);
				return;
			}
		}
	}
}

inline void NoteOuter(Aps5ResidentBlock* block, std::uint64_t caller) {
	if (caller == 0) { return; }
	for (int slot = 0; slot < 8; ++slot) {
		const auto address = static_cast<std::uint64_t>(block->outerAddr[slot]);
		if (address == caller) {
			InterlockedIncrement64(&block->outerCount[slot]);
			return;
		}
		if (address == 0) {
			if (InterlockedCompareExchange64(&block->outerAddr[slot], static_cast<LONG64>(caller), 0) == 0) {
				InterlockedIncrement64(&block->outerCount[slot]);
				return;
			}
		}
	}
}

inline void NoteDemote(std::uint64_t bytes, std::uint64_t caller) {
	auto* block = Block();
	if (block == nullptr) { return; }
	InterlockedIncrement64(&block->demoteCalls);
	InterlockedExchangeAdd64(&block->demoteBytes, static_cast<LONG64>(bytes));
	NoteCaller(block, caller);
}

inline void NoteEvict(std::uint64_t bytes, std::uint64_t caller) {
	auto* block = Block();
	if (block == nullptr) { return; }
	InterlockedIncrement64(&block->evictCalls);
	InterlockedExchangeAdd64(&block->evictBytes, static_cast<LONG64>(bytes));
	NoteCaller(block, caller);
}

// Levier lu dans l ENVIRONNEMENT (APS5_MAP_CEILING), une seule fois, au premier appel dans CE module :
// le fichier tune.txt etait invisible depuis libc (mesure rkM : sautes=0 alors que ceiling=1 cote AgcDriver).
// Le niveau est PUBLIE dans le bloc : AgcDriver peut imprimer le niveau que libc voit vraiment.
inline int CeilingEnvLevel() {
	static const int level = [] {
		const char* text = std::getenv("APS5_MAP_CEILING");
		const int value = text != nullptr ? std::atoi(text) : 0;
		if (auto* block = Block(); block != nullptr) { block->ceilingLevel = value; }
		return value;
	}();
	return level;
}

inline bool Ceiling() {
	const int level = CeilingEnvLevel();
	auto* block = Block();
	if (block == nullptr) { return false; }
	const ULONGLONG now = GetTickCount64();
	// Reference TEMPORELLE propre a CE module, posee au premier appel : aucun compteur d'images.
	static const ULONGLONG start = now;
	if (block->ceilingFirstMs == 0) { block->ceilingFirstMs = static_cast<LONG64>(start); }
	const bool armed = (now - start) > kCeilingArmMs;
	block->ceilingArmed = armed ? 1 : 0;
	if (level <= 0 || !armed) { return false; }
	// Compteur dans le bloc partage, incremente via Block() : visible meme si Cached() est nul dans ce module.
	InterlockedIncrement64(&block->ceilingTrue);
	return true;
}

inline void NoteCeilingSkip() {
	// Block(), jamais Cached() : la copie inline de Cached() peut ne jamais avoir ete posee dans ce module.
	auto* block = Block();
	if (block != nullptr) { InterlockedIncrement64(&block->ceilingSkips); }
}

// Le plafond remplace-t-il la protection demandee SUR CE SITE ? Renvoie la garde et compte les sautes
// REELLES : remplacer une page deja en PAGE_READWRITE n'est pas un saut.
inline bool CeilingReplaces(DWORD normal) {
	if (!Ceiling()) { return false; }
	if (normal != PAGE_READWRITE) { NoteCeilingSkip(); }
	return true;
}

inline void NoteSite(int site, std::uint64_t bytes, std::uint64_t caller) {
	auto* block = Block();
	if (block == nullptr || site < 0 || site > 7) { return; }
	InterlockedIncrement64(&block->siteCalls[site]);
	InterlockedExchangeAdd64(&block->siteBytes[site], static_cast<LONG64>(bytes));
	if (caller != 0) { InterlockedCompareExchange64(&block->siteCaller[site], static_cast<LONG64>(caller), 0); }
}

inline void NoteTracked(std::uint64_t views, std::uint64_t runs, std::uint64_t index) {
	auto* block = Block();
	if (block == nullptr) { return; }
	block->viewsCount = static_cast<LONG64>(views);
	block->runsCount  = static_cast<LONG64>(runs);
	block->indexCount = static_cast<LONG64>(index);
}

inline void NoteDemoteKept() {
	auto* block = Block();
	if (block == nullptr) { return; }
	InterlockedIncrement64(&block->demoteKept);
}

inline void NoteEvictKept() {
	auto* block = Block();
	if (block == nullptr) { return; }
	InterlockedIncrement64(&block->evictKept);
}

inline void NoteRoundTrip() {
	auto* block = Block();
	if (block == nullptr) { return; }
	InterlockedIncrement64(&block->roundTrips);
}

inline std::int64_t Frame() {
	auto* block = Block();
	return block != nullptr ? block->frame : 0;
}

inline bool Lever() {
	auto* block = Block();
	return block != nullptr && block->lever != 0;
}

namespace { const int kPublishOnLoad = Aps5Resident::PublishOnLoad(); }

}   // namespace Aps5Resident

#endif
