// Tune.cpp - levier APS5_TUNE_FILE : leviers modifies EN DIRECT pendant un run.
//
// Le fichier (liaison\tune.txt) contient des lignes "nom valeur". Un fil le relit toutes les
// 500 ms et met a jour des atomics lus par le code a chaque utilisation. But : faire un A/B
// dans UN SEUL run (60 s bras 0, 60 s bras 1, ...) au lieu de deux runs.
//
// Aucun fil n'est cree si APS5_TUNE_FILE est absent : cout nul.

#include "../../../../../arch/common/ThreadTag.hpp"
#include "../../../../../arch/common/hostSync.h"   // [K1] crochet de levier pour core/ArchstoneGPU
#include <windows.h>

#include "EvCount.hpp"

// [J2] levier 36 : patch a l'execution des deux sites d'attente de travail (ArchGPU
// loader/demonsSoulsIdle.cpp). Le fichier et le code sont dans IdlePatch.cpp.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

// 19 slots : 0..12 existants, 13 = dirty-ring (0 = comportement d'origine, inchange),
// 15 = vp-arch (0 = comportement d'origine, inchange). L'index 14 est laisse libre : il est
// reserve a rb-queue (levier du lot 14, suppose present a cote) et le nom "--" ne peut pas
// etre ecrit par erreur dans tune.txt. vp-arch prend 15 pour que sa numerotation ne bouge
// pas quand rb-queue arrivera. 17 = rb-false-dep (diagnostic de fausse dependance des
// readbacks, 0 = inerte). 18 = rr-local (A3 axe 1 : qui publie le telechargement GPU ->
// invite ; 0 = inerte, la publication reste au fil des operations differees). v2 : la
// revendication tient dans UN atomique 64 bits (generation en haut, etat en bas). 19 = fb-local
// (A3 axe 3 : l'invite tranche seule les lectures que la copie miroir peut servir, sans
// aller-retour ; 0 = inerte, tout passe par le fil de commande comme avant). 20 = res-patch
// (resolution interne de l'image invite, patch en memoire au chargement du PRX ; 0 = inerte,
// aucune lecture memoire, aucun journal). 21 = ev-count (qui cree les evenements noyau :
// detour d'entree de fonction (voie 1 = e9 rel32 sur le stub de kernel32, aucun octet de
// prologue copie ; voie 2 = prologue + trampoline), compteur par site appelant et par type ;
// 1 = detours, 2 = + NtCreateEvent, 3 = simulation (0 ecriture), 0 = inerte). 22 = mtx-win (parking des
// mutex invites par WaitOnAddress au lieu de winpthreads : plus aucun objet noyau sur le
// chemin de contention ; 0 = inerte, chemin d'origine inchange). La valeur de ce slot est
// tenue a jour ici pour Aps5TuneGet, mais c'est libkernel qui l'applique : Mutex.cpp relit
// le meme fichier par son nom, Tune.cpp n'etant pas lie dans libkernel.prx. 23 = mtx-destroy
// (mutex invites portes par un pthread_mutex_t a nous, detruit dans le destructeur ; 1 = natif
// + destroy dans le destructeur, 2 = + destroy explicite dans scePthreadMutexDestroy,
// 0 = inerte, chemin d'origine inchange ; applique par Mutex.cpp, relu dans le meme fichier).
constexpr int kSlots = 46;   // 45 = rb-attrib (levier 45)   // 44 = wait-site (levier 44)   // 40 = wait-native, 41 = spin-us, 42 = lock-srw, 43 = wait-dump (K1)   // 38 = restore-unwatched (portage du candidat 1 du rapport d'ecart), 39 = invalide-16k (candidat 2)   // 30 = no-prot-churn (levier 34), 31 = phase-prof (levier 35), 32 = prot-coalesce (levier 39), 37 = pipe-fast (levier 37)
// Slot du levier ev-count : Tune.cpp transmet tout changement a EvCount.cpp.
constexpr int kEvCountSlot = 21;

const char* const kNames[kSlots] = {"rearm-backoff", "srt-noexc", "ahead-skip", "submit-why", "rearm-hash", "readback-trace",
                                    "ceil-noreadback", "ceil-norearm", "rb-fast", "fault-prof", "rb-lazy", "rb-lazy-us",
                                    "vp-merge-prof", "dirty-ring", "idle-backoff", "vp-arch", "vp-diag",
                                    "rb-false-dep", "rr-local", "fb-local", "res-patch", "ev-count", "mtx-win", "mtx-destroy",
                                    "dirty-track", "gpuop-prof", "inv-coalesce", "hot-pages", "orphan-restore", "prot-origin",
                                    "no-prot-churn", "phase-prof",
                                    // 32 = prot-coalesce (levier 39), 33/34 = G3, 37 = pipe-fast (levier 37)
                                    "prot-coalesce", "write-memo", "batch-draw", "serve-flip-waits", "spin-backoff", "pipe-fast",       // 33/34 : G3 (write memo, groupement) ; 35 : J1 (portage 2face264) ; 36 : J2 (demonsSoulsIdle)
                                    // 38 = restore-unwatched, 39 = invalide-16k (portages ArchGPU, cf. liaison\ecart-arch-hostgpu.md)
                                    "restore-unwatched", "invalide-16k",
                                    // 40..43 = K1 (plomberie hote : attentes et verrous natifs)
                                    "wait-native", "spin-us", "lock-srw", "wait-dump", "wait-site",
                                    // 45 = rb-attrib (levier 45) : attribution des attentes s6 par site et par page
                                    "rb-attrib"};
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

std::atomic<int>  g_values[kSlots];
std::atomic<bool> g_started {false};
std::atomic<bool> g_ready {false};
uint64_t          g_t0 = 0;

uint64_t NowMs() {
	LARGE_INTEGER f = {};
	LARGE_INTEGER c = {};
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	if (g_t0 == 0) { g_t0 = static_cast<uint64_t>(c.QuadPart); }
	return static_cast<uint64_t>((c.QuadPart - static_cast<LONGLONG>(g_t0)) * 1000 / f.QuadPart);
}

// [lev34] no-prot-churn : APS5_NO_PROT_CHURN prime, sinon liaison\no-prot-churn.txt (0/1).
// Memes chemins candidats que le lanceur (cwd puis dossier de l'exe et ses deux parents).
int ReadLeverFile(const char* name) {
	char candidates[6][512] = {};
	int  count              = 0;
	std::snprintf(candidates[count++], 512, "liaison\\%s", name);
	std::snprintf(candidates[count++], 512, "..\\liaison\\%s", name);
	std::snprintf(candidates[count++], 512, "..\\..\\liaison\\%s", name);
	char exe[MAX_PATH] = {};
	if (GetModuleFileNameA(nullptr, exe, MAX_PATH) != 0) {
		if (char* slash = std::strrchr(exe, '\\'); slash != nullptr) {
			*slash = 0;
			std::snprintf(candidates[count++], 512, "%s\\liaison\\%s", exe, name);
			std::snprintf(candidates[count++], 512, "%s\\..\\liaison\\%s", exe, name);
			std::snprintf(candidates[count++], 512, "%s\\..\\..\\liaison\\%s", exe, name);
		}
	}
	for (int i = 0; i < count; i++) {
		std::ifstream file(candidates[i]);
		if (!file) { continue; }
		int value = -1;
		if ((file >> value)) { return value != 0 ? 1 : 0; }
	}
	return -1;
}

void Reload(const char* path) {
	std::ifstream file(path);
	if (!file) { return; }
	std::string line;
	while (std::getline(file, line)) {
		char name[64] = {};
		int  value    = 0;
		if (std::sscanf(line.c_str(), "%63s %d", name, &value) != 2) { continue; }
		for (int i = 0; i < kSlots; i++) {
			if (std::strcmp(name, kNames[i]) != 0) { continue; }
			const int old = g_values[i].exchange(value, std::memory_order_release);
			if (old != value) {
				std::fprintf(stderr, "[tune] %s=%d t=%llu ms (etait %d)\n", kNames[i], value,
				             static_cast<unsigned long long>(NowMs()), old);
				std::fflush(stderr);
				if (i == kEvCountSlot) { Aps5EvCountSetLevel(value); }
			}
		}
	}
}

void Loop(std::string path) {
	while (true) {
		Reload(path.c_str());
		Sleep(500);
	}
}

// ---------------------------------------------------------------------------
// res-patch (levier 20) : resolution interne de l'image invite.
//
// L'eboot 1.07 pose 3840x2160 dans le descripteur de rendu par une instruction a
// immediat 64 bits :
//   eboot.bin       VA 0x90ac3f   48 ba 00 0f 00 00 70 08 00 00   movabs rdx, 0x0000087000000f00
//   image relinkee  VA 0x0cef050  (memes octets, section .elf0 + 0x8ef050)
// soit (2160 << 32) | 3840. On remplace l'immediat, meme registre (rdx), meme largeur
// (64 bits) : (hauteur << 32) | largeur. Une seule adresse est touchee ; les autres copies
// de 3840x2160 relevees dans l'inventaire (liaison/res-patch.md) restent intactes.
//
// Reserve consignee dans la note (res-patch.md, section 0) : le meme descripteur recoit ses
// champs (w,h) d'une table par mode (0x250eb48 / 0x250eb5c) qui vaut deja 2560x1440 au
// mode 3. Si le moteur lit cette table et pas le champ +0x0c, ce levier sera sans effet :
// la cible serait alors le mode lui-meme, pas ce movabs. A trancher par un run.
//
// Le patch est applique au chargement de ce PRX (initialisation statique = DllMain), donc
// avant la premiere execution du code invite, et uniquement si les 10 octets attendus sont
// exactement la. Sinon on journalise "res-patch refuse" et on n'ecrit rien.
// Levier 0 (defaut) : la fonction sort immediatement, sans lire la memoire ni journaliser.
// ---------------------------------------------------------------------------
constexpr int       kResPatchSlot   = 20;
constexpr long long kResPatchInElf0 = 0x8ef050;   // decalage dans la section .elf0
const unsigned char kResPatchExpect[10] = {0x48, 0xba, 0x00, 0x0f, 0x00, 0x00, 0x70, 0x08, 0x00, 0x00};

struct ResPatchSize {
	int width;
	int height;
};
const ResPatchSize kResPatchTable[]     = {{0, 0}, {2560, 1440}, {1920, 1080}, {1280, 720}};
constexpr int      kResPatchTableSize  = static_cast<int>(sizeof(kResPatchTable) / sizeof(kResPatchTable[0]));

void HexString(const unsigned char* bytes, int count, char* out, size_t outSize) {
	out[0] = 0;
	for (int i = 0; i < count; i++) {
		char one[4] = {};
		std::snprintf(one, sizeof(one), " %02x", bytes[i]);
		std::strncat(out, i == 0 ? one + 1 : one, outSize - std::strlen(out) - 1);
	}
}

// Section .elf0 de l'image invite : elle porte le segment executable de l'ELF invite et est
// mappee a 0x400000 (base d'image 0x3f0000 + RVA 0x10000).
unsigned char* ResPatchFindGuestSection(HMODULE module, long long* sectionSize) {
	auto* base = reinterpret_cast<unsigned char*>(module);
	auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return nullptr; }
	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
		return nullptr;
	}
	auto* section = IMAGE_FIRST_SECTION(nt);
	for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++, section++) {
		if (std::memcmp(section->Name, ".elf0", 6) != 0) { continue; }
		*sectionSize = static_cast<long long>(section->Misc.VirtualSize);
		return base + section->VirtualAddress;
	}
	return nullptr;
}

void ApplyResPatch() {
	const char* text  = std::getenv(kEnvs[kResPatchSlot]);
	const int   level = text != nullptr ? std::atoi(text) : kDefaults[kResPatchSlot];
	if (level <= 0) { return; }   // inerte : aucune lecture, aucun journal
	if (level >= kResPatchTableSize) {
		std::fprintf(stderr, "[res-patch] refuse : niveau %d inconnu (1..%d)\n", level, kResPatchTableSize - 1);
		std::fflush(stderr);
		return;
	}

	long long    sectionSize = 0;
	unsigned char* section   = ResPatchFindGuestSection(GetModuleHandleW(nullptr), &sectionSize);
	if (section == nullptr || sectionSize < kResPatchInElf0 + 10) {
		std::fprintf(stderr, "[res-patch] refuse : section .elf0 de l'image invite introuvable\n");
		std::fflush(stderr);
		return;
	}
	unsigned char* target = section + kResPatchInElf0;
	char           hex[64] = {};
	if (std::memcmp(target, kResPatchExpect, 10) != 0) {
		HexString(target, 10, hex, sizeof(hex));
		std::fprintf(stderr, "[res-patch] refuse : octets inattendus a 0x%llx (%s)\n",
		             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target)), hex);
		std::fflush(stderr);
		// Diagnostic seul (aucune ecriture) : le motif est-il ailleurs dans .elf0 ?
		unsigned char* first = nullptr;
		unsigned       hits  = 0;
		for (long long i = 0; i + 10 <= sectionSize; i++) {
			if (section[i] != kResPatchExpect[0] || section[i + 1] != kResPatchExpect[1]) { continue; }
			if (std::memcmp(section + i, kResPatchExpect, 10) != 0) { continue; }
			if (hits == 0) { first = section + i; }
			hits++;
		}
		if (hits == 0) {
			std::fprintf(stderr, "[res-patch] motif absent de .elf0\n");
		} else {
			std::fprintf(stderr, "[res-patch] motif present %u fois, premiere a 0x%llx (.elf0+0x%llx)\n",
			             hits, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(first)),
			             static_cast<unsigned long long>(first - section));
		}
		std::fflush(stderr);
		return;
	}

	const ResPatchSize& wanted  = kResPatchTable[level];
	unsigned char       patch[10] = {};
	std::memcpy(patch, kResPatchExpect, sizeof(patch));
	const uint64_t immediate = (static_cast<uint64_t>(wanted.height) << 32) | static_cast<uint32_t>(wanted.width);
	std::memcpy(patch + 2, &immediate, sizeof(immediate));

	DWORD oldProtect = 0;
	if (VirtualProtect(target, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtect) == 0) {
		std::fprintf(stderr, "[res-patch] refuse : VirtualProtect a echoue (%lu)\n", GetLastError());
		std::fflush(stderr);
		return;
	}
	std::memcpy(target, patch, sizeof(patch));
	FlushInstructionCache(GetCurrentProcess(), target, sizeof(patch));
	const bool verified = std::memcmp(target, patch, sizeof(patch)) == 0;
	VirtualProtect(target, sizeof(patch), oldProtect, &oldProtect);
	if (!verified) {
		HexString(target, 10, hex, sizeof(hex));
		std::fprintf(stderr, "[res-patch] refuse : verification apres ecriture negative (%s)\n", hex);
		std::fflush(stderr);
		return;
	}
	std::fprintf(stderr, "[res-patch] applique 3840x2160 -> %dx%d a 0x%llx\n", wanted.width, wanted.height,
	             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target)));
	std::fflush(stderr);
}

// ---------------------------------------------------------------------------
// res-table (levier 14) : resolution de RENDU par les tables de modes du jeu.
//
// Le mode n'est pas ecrit par le port : 0x9fe6b2 (chargement de niveau) appelle
// SetMode(0x90a600) avec mode=3 par defaut, surcharge par [0x2f13b40+0xd38] puis
// +0xd30 s'ils sont non nuls (mesure : le jeu tourne au mode 4, 4K interne).
// La fonction 0x90ab90 construit alors le descripteur de rendu en lisant, pour le
// mode actif, la largeur/hauteur dans deux tables du segment R (.elf2) :
//   largeurs  0x29a2688  [1600, 1920, 2560, 3840]
//   hauteurs  0x29a269c  [ 900, 1080, 1440, 2160]
//   sortie    0x29a26b0 / 0x29a26c4  (INCHANGEE par ce levier : 3840x2160)
// Ce levier remplace la ligne du mode actif (mode 4, ligne 3) par la taille
// demandee. Aucun octet de code n'est touche, aucune autre ligne de table.
// Garde : les 8 valeurs attendues sont verifiees AVANT toute ecriture ; si elles
// ont bouge (relink), on journalise "res-table refuse" et on n'ecrit rien.
// Levier 0 (defaut) : sort immediatement, sans lecture memoire ni journal.
// ---------------------------------------------------------------------------
constexpr int       kResTableSlot      = 14;
constexpr long long kResTableWidthRva  = 0x25c2688;   // VA processus - base d'image
constexpr long long kResTableHeightRva = 0x25c269c;
constexpr int       kResTableRow       = 3;           // mode 4 = 3840x2160 mesure au run

// [res-table5] Le relink a change la FORME des tables : 5 modes par table, plus 4.
// Mesure dans l'image du 25/11 (offset fichier 0x25aec90, 0x25aecb0) :
//   table A  L 1600 1920 2560 2560 2688   H  900 1080 1440 1440 1512
//   table B  L 1920 1920 3840 2560 3840   H 1080 1080 2160 1440 2160
// L'ancien motif a 4 entrees ne pouvait plus matcher : le levier journalisait
// « motif introuvable » a chaque lancement et le jeu restait en 3840x2160.
constexpr int kResTableModes = 5;
const int kResTableExpectW[kResTableModes] = {1920, 1920, 3840, 2560, 3840};
const int kResTableExpectH[kResTableModes] = {1080, 1080, 2160, 1440, 2160};

// Recherche du motif de tables de modes dans les pages lisibles du module : les adresses absolues
// dependent de l'ASLR (mesures : 0x2992688 puis 0x29b2688 sur deux lancements), donc on cherche
// la sequence [1600,1920,2560,3840] suivie, 5 entiers plus loin, de [900,1080,1440,2160].
int* ResTableFind(int** heightsOut, long long* offsetOut) {
	auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
	auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return nullptr; }
	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) { return nullptr; }
	const unsigned char* limit = base + nt->OptionalHeader.SizeOfImage;

	unsigned char* p = base;
	while (p < limit) {
		MEMORY_BASIC_INFORMATION mbi = {};
		if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0) { break; }
		auto* region = static_cast<unsigned char*>(mbi.BaseAddress);
		const std::size_t size = mbi.RegionSize;
		const DWORD prot = mbi.Protect;
		const bool readable = (mbi.State == MEM_COMMIT) &&
			((prot & PAGE_READONLY) || (prot & PAGE_READWRITE) || (prot & PAGE_EXECUTE_READ) ||
			 (prot & PAGE_EXECUTE_READWRITE) || (prot & PAGE_WRITECOPY) || (prot & PAGE_EXECUTE_WRITECOPY));
		unsigned char* from = region < base ? base : region;
		unsigned char* to   = region + size > limit ? const_cast<unsigned char*>(limit) : region + size;
		if (readable) {
			for (auto* q = from; q + 40 <= to; q += 4) {
				auto* w = reinterpret_cast<int*>(q);
				auto* h = reinterpret_cast<int*>(q + 0x14);
				bool ok = true;
				for (int i = 0; i < kResTableModes && ok; i++) {
					if (w[i] != kResTableExpectW[i] || h[i] != kResTableExpectH[i]) { ok = false; }
				}
				if (ok) {
					*heightsOut = h;
					*offsetOut  = static_cast<long long>(q - base);
					return w;
				}
			}
		}
		if (region + size <= p) { break; }
		p = region + size;
	}
	return nullptr;
}

void ApplyResTable() {
	const char* text  = std::getenv(kEnvs[kResTableSlot]);
	const int   level = text != nullptr ? std::atoi(text) : kDefaults[kResTableSlot];
	if (level <= 0) { return; }   // inerte : aucune lecture, aucun journal
	if (level >= kResPatchTableSize) {
		std::fprintf(stderr, "[res-table] refuse : niveau %d inconnu (1..%d)\n", level, kResPatchTableSize - 1);
		std::fflush(stderr);
		return;
	}

	int* heights = nullptr;
	long long offset = 0;
	auto* widths = ResTableFind(&heights, &offset);
	if (widths == nullptr || heights == nullptr) {
		std::fprintf(stderr, "[res-table] refuse : motif 5 modes 1920/1920/3840/2560/3840 introuvable\n");
		std::fflush(stderr);
		return;
	}
	std::fprintf(stderr, "[res-table] motif trouve a +0x%llx\n", offset);
	std::fflush(stderr);

	const ResPatchSize& wanted = kResPatchTable[level];

	// [res-table5] On ne touche plus « la ligne 3 » : le relink a deplace la ligne du mode
	// 4K. On remplace TOUTE ligne de la table qui vaut 3840x2160, c'est-a-dire exactement
	// le mode que le jeu choisit aujourd'hui, et rien d'autre.
	DWORD oldProtW = 0, oldProtH = 0;
	const std::size_t bytes = kResTableModes * sizeof(int);
	if (VirtualProtect(widths, bytes, PAGE_READWRITE, &oldProtW) == 0 ||
	    VirtualProtect(heights, bytes, PAGE_READWRITE, &oldProtH) == 0) {
		std::fprintf(stderr, "[res-table] refuse : VirtualProtect a echoue (%lu)\n", GetLastError());
		std::fflush(stderr);
		return;
	}

	int patched = 0;
	char detail[512] = {};
	for (int i = 0; i < kResTableModes; i++) {
		if (widths[i] != 3840 || heights[i] != 2160) { continue; }
		widths[i]  = wanted.width;
		heights[i] = wanted.height;
		patched++;
		char one[72] = {};
		std::snprintf(one, sizeof(one), "%sligne %d 3840x2160 -> %dx%d", patched > 1 ? " ; " : "",
		              i, wanted.width, wanted.height);
		std::strncat(detail, one, sizeof(detail) - std::strlen(detail) - 1);
	}

	VirtualProtect(widths, bytes, oldProtW, &oldProtW);
	VirtualProtect(heights, bytes, oldProtH, &oldProtH);

	// Relecture en memoire : preuve que l'ecriture a pris, pas seulement qu'on l'a demandee.
	int still_4k = 0;
	for (int i = 0; i < kResTableModes; i++) {
		if (widths[i] == 3840 && heights[i] == 2160) { still_4k++; }
	}
	std::fprintf(stderr, "[res-table] applique niveau %d : %d ligne(s) de 3840x2160 remplacee(s) [%s] | relu : %d ligne(s) 4K restante(s) | table a 0x%llx\n",
	             level, patched, patched > 0 ? detail : "aucune",
	             still_4k, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(widths)));
	std::fflush(stderr);
}

// Initialisation statique : s'execute au chargement de ce PRX, avant le code invite.
struct ResPatchAtLoad {
	ResPatchAtLoad() { ApplyResPatch(); }
};
[[maybe_unused]] ResPatchAtLoad g_resPatchAtLoad;
struct ResTableAtLoad {
	ResTableAtLoad() { ApplyResTable(); }
};
[[maybe_unused]] ResTableAtLoad g_resTableAtLoad;

} // namespace

extern "C" {

// [K1] core/ArchstoneGPU/common/hostSync.h lit ses leviers (40..43) par ce crochet : on l'enregistre ici,
// une seule fois, au chargement du PRX. L'exe Arch autonome ne lie pas Tune.cpp et garde donc
// les defauts, sans aucun symbole faible a l'edition de liens.
int Aps5TuneGet(int slot);   // definition juste en dessous

namespace {
struct K1LeverHook {
	K1LeverHook() { Aps5Sync::LeverHook() = &Aps5TuneGet; }
};
[[maybe_unused]] K1LeverHook g_k1_lever_hook;
} // namespace

namespace {
std::once_flag g_init_once;

// Valeurs initiales (environnement puis defauts compiles), fichiers de levier, puis tune.txt.
// Une seule fois, et surtout : AVANT toute publication de g_ready. Appelee soit par
// Aps5TuneStart, soit par Aps5TuneGet si un verrou est pris par un constructeur statique avant.
void InitValuesOnce() {
	for (int i = 0; i < kSlots; i++) {
		const char* text  = std::getenv(kEnvs[i]);
		const int   value = text != nullptr ? std::atoi(text) : kDefaults[i];
		g_values[i].store(value, std::memory_order_relaxed);
	}
	// [lev34] slot 30 : si l'environnement ne dit rien, liaison\no-prot-churn.txt (0/1) tranche.
	{
		constexpr int kNoProtChurnSlot = 30;
		if (std::getenv(kEnvs[kNoProtChurnSlot]) == nullptr) {
			const int from_file = ReadLeverFile("no-prot-churn.txt");
			if (from_file >= 0) {
				g_values[kNoProtChurnSlot].store(from_file, std::memory_order_relaxed);
				std::fprintf(stderr, "[lev34] no-prot-churn=%d (lu dans liaison\\no-prot-churn.txt)\n", from_file);
				std::fflush(stderr);
			}
		}
	}
	// [lev35] slot 31 : si l'environnement ne dit rien, liaison\phase-prof.txt (0/1) tranche.
	{
		constexpr int kPhaseProfSlot = 31;
		if (std::getenv(kEnvs[kPhaseProfSlot]) == nullptr) {
			const int from_file = ReadLeverFile("phase-prof.txt");
			if (from_file >= 0) {
				g_values[kPhaseProfSlot].store(from_file, std::memory_order_relaxed);
				std::fprintf(stderr, "[lev35] phase-prof=%d (lu dans liaison\\phase-prof.txt)\n", from_file);
				std::fflush(stderr);
			}
		}
	}
	// [lev39] slot 32 : si l'environnement ne dit rien, liaison\prot-coalesce.txt (0/1) tranche.
	{
		constexpr int kProtCoalesceSlot = 32;
		if (std::getenv(kEnvs[kProtCoalesceSlot]) == nullptr) {
			const int from_file = ReadLeverFile("prot-coalesce.txt");
			if (from_file >= 0) {
				g_values[kProtCoalesceSlot].store(from_file, std::memory_order_relaxed);
				std::fprintf(stderr, "[lev39] prot-coalesce=%d (lu dans liaison\\prot-coalesce.txt)\n", from_file);
				std::fflush(stderr);
			}
		}
	}
	// Levier 21 : le niveau vient de l'environnement au demarrage, puis de tune.txt.
	Aps5EvCountSetLevel(g_values[kEvCountSlot].load(std::memory_order_relaxed));
	const char* path = std::getenv("APS5_TUNE_FILE");
	if (path != nullptr && path[0] != 0) { Reload(path); }
	g_ready.store(true, std::memory_order_release);
}
} // namespace

int Aps5TuneGet(int slot) {
	if (slot < 0 || slot >= kSlots) { return 0; }
	if (!g_ready.load(std::memory_order_acquire)) {
		// [K1] premier usage avant Aps5TuneStart (verrou pris par un constructeur statique) :
		// on charge les valeurs ICI, une seule fois. Sinon le mode se figerait sur le defaut et
		// le levier ne mordrait jamais.
		std::call_once(g_init_once, InitValuesOnce);
	}
	return g_values[slot].load(std::memory_order_acquire);
}

void Aps5TuneStart() {
	if (g_started.exchange(true)) { return; }
	std::call_once(g_init_once, InitValuesOnce);
	const char* path = std::getenv("APS5_TUNE_FILE");
	if (path == nullptr || path[0] == 0) { return; }
	NowMs();
	std::fprintf(stderr, "[tune] fichier=%s (relu toutes les 500 ms)\n", path);
	std::fflush(stderr);
	std::thread([path = std::string(path)] { Arch::NameCurrentThread("tune"); Loop(path); }).detach();
}

} // extern "C"
