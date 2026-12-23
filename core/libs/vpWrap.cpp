// vp-wrap (levier 30) : attribution de TOUS les appels de protection/allocation noyau, par appelant.
//
// Pourquoi un hook d'IAT et pas --wrap : sous mingw, windows.h declare VirtualProtect & co en
// __declspec(dllimport). Le compilateur emet un appel INDIRECT via l'IAT (__imp_VirtualProtect),
// que --wrap ne peut pas intercepter (il n'agit qu'a la resolution de symboles). Mesure : deux runs
// avec --wrap sur les 5 fonctions, 0 ligne de compteur alors que le reste de l'instrumentation
// sortait. On patche donc directement les entrees d'import de chaque module charge (PEB), ce qui
// couvre DSRemake.exe, les DLL systeme ET les PRX (charges par LoadLibrary sous Windows).
//
// Instrumentation seule : aucun changement de comportement, les fonctions originales sont appelees.
//
// ============================ APS5_RO_SRC (rosrc2) ============================
// Defaut 0 : cout nul (un seul test de booleen statique par appel, aucun compteur, aucune pile).
//
// REGLE DE PREUVE (ce qui a casse en rosrc1) : l'instrumentation PROUVE son propre armement.
//   - `[ro-src] amorce`      : imprime a l'installation, avec la valeur BRUTE de APS5_VP_WRAP.
//                              rosrc1 dependait de APS5_VP_WRAP (On()) : le harnais posait
//                              APS5_VP_WRAP=0 (liaison\vp-wrap.txt = "0"), donc Install(), le hook
//                              ET l'horloge de 140 s etaient sautes, et rien ne le disait.
//                              rosrc2 installe des que (APS5_VP_WRAP != 0) OU (APS5_RO_SRC != 0).
//   - `[ro-src] battement`   : toutes les 10 s, MEME SANS AUCUN EVENEMENT, avec les cumuls bruts.
//                              Si aucun hook n'est appele, le battement sort quand meme du thread.
//   - `[ro-src] actif`       : imprime des le premier evenement qualifiant apres 140 s, ET par le
//                              battement si l'heure est passee sans aucun evenement (compteurs a 0).
// Donc : silence total = thread mort (battement absent) ET hook absent (amorce dit hooks=0).
// Une instrumentation muette ne vaut plus zero : elle vaut "pas de battement" ou "battement a 0".
//
// FAMILLE A (transitions de protection) : VirtualProtect, VirtualProtectEx, NtProtectVirtualMemory.
//   Aucun filtre : TOUTES les nouvelles protections sont comptees, avec un histogramme exact par
//   valeur (0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80 et combinaisons + modificateurs
//   GUARD/NOCACHE/WRITECOMBINE), en appels ET en pages, par couple d'appelants a 2 niveaux
//   (niveau 1 = return_address(0), niveau 2 = trame suivante de RtlCaptureStackBackTrace).
//
// FAMILLE B (creations de vues) : NtMapViewOfSection, MapViewOfFile, MapViewOfFileEx, MapViewOfFile3
//   (hook d'IAT, 2 niveaux) + WindowsMappings::Map() du port (rosrcVues.h, bloc de memoire partagee,
//   niveau 1 seul : voir l'en-tete de rosrcVues.h). Pour chaque creation : appels, pages (octets/4096),
//   protection demandee, ET protection REELLEMENT observee apres coup (VirtualQuery) : c'est la seule
//   preuve qu'une vue est bien mappee en lecture seule.
//
// SORTIES toutes les 10 s : battement, top-vp (TOP 5 par pages puis par appels), prot-vp (histogramme),
// top-vues (TOP 5 par pages puis par appels), total cumule avec le % de pages posees en READONLY.
// Aucun import nouveau : RtlCaptureStackBackTrace, GetModuleHandleExW et VirtualQuery sont resolus
// par GetProcAddress a l'installation (barriere 7 : 0 import croise ajoute).

#include <windows.h>
#include <winternl.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "rosrcVues.h"

#ifndef APS5_MODULE_NAME
#define APS5_MODULE_NAME "?"
#endif

namespace {

// ---------------------------------------------------------------- fonctions suivies
constexpr int kFnCount = 9;

enum FnIndex {
	kFnVirtualProtect           = 0,
	kFnVirtualProtectEx         = 1,
	kFnNtProtectVirtualMemory   = 2,
	kFnNtMapViewOfSection       = 3,
	kFnMapViewOfFile            = 4,
	kFnMapViewOfFileEx          = 5,
	kFnMapViewOfFile3           = 6,
	kFnVirtualAlloc             = 7,
	kFnVirtualAlloc2            = 8
};

// famille : 0 = A (transition de protection), 1 = B (creation de vue), 2 = allocation (legacy seul)
const int kFnFamily[kFnCount] = {0, 0, 0, 1, 1, 1, 1, 2, 2};

// module d'origine : 0 = kernelbase d'abord, 2 = ntdll d'abord.
// PIEGE VERIFIE (gdb) : kernel32 n'exporte PAS une implementation pour MapViewOfFile/MapViewOfFileEx,
// seulement un stub de forwarding (`jmp [__imp_MapViewOfFile]`). En resolvant l'original dans kernel32,
// on obtenait un pointeur DANS kernel32 dont le saut passe par l'entree d'IAT qu'on venait de patcher :
// l'original devenait notre wrapper et la pile explosait (STATUS_STACK_OVERFLOW 0xC00000FD) au premier
// MapViewOfFile. D'ou : kernelbase/ntdll d'abord, et refus de patcher le slot d'un module qui contient
// deja l'original (voir HookModuleImports).
const int kFnSource[kFnCount] = {0, 0, 2, 2, 0, 0, 0, 0, 0};

const char* const kFnNames[kFnCount] = {"VirtualProtect",  "VirtualProtectEx", "NtProtectVirtualMemory",
                                        "NtMapViewOfSection", "MapViewOfFile", "MapViewOfFileEx",
                                        "MapViewOfFile3",  "VirtualAlloc",     "VirtualAlloc2"};

using FnPtr = void*;

FnPtr g_orig[kFnCount] {};

std::atomic<uint64_t> g_calls[kFnCount] {};
std::atomic<uint64_t> g_bytes[kFnCount] {};

struct CallerEntry {
	uint64_t address;
	uint64_t count;
	uint64_t bytes;
};

constexpr unsigned kCallerSlots = 4096;
CallerEntry g_callers[kCallerSlots] {};
SRWLOCK     g_callerLock = SRWLOCK_INIT;

std::atomic<bool> g_installed {false};
std::atomic<bool> g_installing {false};

bool RoSrcOn();
bool On();

bool On() {
	static const bool on = [] {
		const char* value = std::getenv("APS5_VP_WRAP");
		return value == nullptr || std::atoi(value) != 0;
	}();
	return on;
}

void NoteCaller(int fn, void* caller, uint64_t bytes) {
	g_calls[fn].fetch_add(1, std::memory_order_relaxed);
	g_bytes[fn].fetch_add(bytes, std::memory_order_relaxed);
	const auto address = reinterpret_cast<uint64_t>(caller);
	const unsigned base = static_cast<unsigned>((address * 0x9E3779B97F4A7C15ull) >> 52) & (kCallerSlots - 1);
	AcquireSRWLockExclusive(&g_callerLock);
	for (unsigned probe = 0; probe < 4; ++probe) {
		auto& entry = g_callers[(base + probe) & (kCallerSlots - 1)];
		if (entry.address == address) {
			entry.count++;
			entry.bytes += bytes;
			ReleaseSRWLockExclusive(&g_callerLock);
			return;
		}
		if (entry.address == 0) {
			entry.address = address;
			entry.count   = 1;
			entry.bytes   = bytes;
			ReleaseSRWLockExclusive(&g_callerLock);
			return;
		}
	}
	ReleaseSRWLockExclusive(&g_callerLock);
}

// ---------------------------------------------------------------- wrappers
// [ro-src] : bloc defini plus bas (apres ModuleOf) ; declarations ici pour les wrappers.
void  NoteVp(int fn, DWORD protect, void* address, uint64_t bytes, void* caller);
DWORD NoteVues(int fn, DWORD declared, void* address, uint64_t bytes, void* caller);
void  RoTick();
void  RoSrcDump(bool final_dump);
bool  RoMaybeArm();

extern "C" BOOL VpWrap_VirtualProtect(LPVOID address, SIZE_T size, DWORD protect, PDWORD previous) {
	NoteCaller(kFnVirtualProtect, __builtin_return_address(0), size);
	NoteVp(kFnVirtualProtect, protect, address, size, __builtin_return_address(0));
	using Fn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, PDWORD);
	return reinterpret_cast<Fn>(g_orig[kFnVirtualProtect])(address, size, protect, previous);
}

extern "C" BOOL VpWrap_VirtualProtectEx(HANDLE process, LPVOID address, SIZE_T size, DWORD protect,
                                        PDWORD previous) {
	NoteCaller(kFnVirtualProtectEx, __builtin_return_address(0), size);
	NoteVp(kFnVirtualProtectEx, protect, address, size, __builtin_return_address(0));
	using Fn = BOOL(WINAPI*)(HANDLE, LPVOID, SIZE_T, DWORD, PDWORD);
	return reinterpret_cast<Fn>(g_orig[kFnVirtualProtectEx])(process, address, size, protect, previous);
}

extern "C" LONG VpWrap_NtProtectVirtualMemory(HANDLE process, PVOID* base, PSIZE_T size, ULONG protect,
                                              PULONG previous) {
	NoteCaller(kFnNtProtectVirtualMemory, __builtin_return_address(0), size != nullptr ? *size : 0);
	NoteVp(kFnNtProtectVirtualMemory, protect, base != nullptr ? *base : nullptr,
	       size != nullptr ? *size : 0, __builtin_return_address(0));
	using Fn = LONG(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG, PULONG);
	return reinterpret_cast<Fn>(g_orig[kFnNtProtectVirtualMemory])(process, base, size, protect, previous);
}

extern "C" LONG VpWrap_NtMapViewOfSection(HANDLE section, HANDLE process, PVOID* base, ULONG_PTR zero_bits,
                                          SIZE_T commit, void* offset, PSIZE_T view_size, ULONG inherit,
                                          ULONG allocation, ULONG win_protect) {
	NoteCaller(kFnNtMapViewOfSection, __builtin_return_address(0), view_size != nullptr ? *view_size : 0);
	using Fn = LONG(NTAPI*)(HANDLE, HANDLE, PVOID*, ULONG_PTR, SIZE_T, void*, PSIZE_T, ULONG, ULONG, ULONG);
	const auto fn = reinterpret_cast<Fn>(g_orig[kFnNtMapViewOfSection]);
	if (fn == nullptr) { SetLastError(ERROR_CALL_NOT_IMPLEMENTED); return -1073741822L; }
	const LONG status = fn(section, process, base, zero_bits, commit, offset, view_size, inherit, allocation, win_protect);
	if (status >= 0 && base != nullptr && *base != nullptr) {
		NoteVues(kFnNtMapViewOfSection, win_protect, *base, view_size != nullptr ? *view_size : 0,
		         __builtin_return_address(0));
	}
	return status;
}

extern "C" LPVOID VpWrap_MapViewOfFile(HANDLE file, DWORD access, DWORD high, DWORD low, SIZE_T bytes) {
	NoteCaller(kFnMapViewOfFile, __builtin_return_address(0), bytes);
	using Fn = LPVOID(WINAPI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
	const auto fn = reinterpret_cast<Fn>(g_orig[kFnMapViewOfFile]);
	if (fn == nullptr) { SetLastError(ERROR_CALL_NOT_IMPLEMENTED); return nullptr; }
	void* const mapped = fn(file, access, high, low, bytes);
	if (mapped != nullptr) { NoteVues(kFnMapViewOfFile, 0, mapped, bytes, __builtin_return_address(0)); }
	return mapped;
}

extern "C" LPVOID VpWrap_MapViewOfFileEx(HANDLE file, DWORD access, DWORD high, DWORD low, SIZE_T bytes,
                                         LPVOID base) {
	NoteCaller(kFnMapViewOfFileEx, __builtin_return_address(0), bytes);
	using Fn = LPVOID(WINAPI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T, LPVOID);
	const auto fn = reinterpret_cast<Fn>(g_orig[kFnMapViewOfFileEx]);
	if (fn == nullptr) { SetLastError(ERROR_CALL_NOT_IMPLEMENTED); return nullptr; }
	void* const mapped = fn(file, access, high, low, bytes, base);
	if (mapped != nullptr) { NoteVues(kFnMapViewOfFileEx, 0, mapped, bytes, __builtin_return_address(0)); }
	return mapped;
}

extern "C" LPVOID VpWrap_MapViewOfFile3(HANDLE file, HANDLE process, PVOID base, ULONG64 offset, SIZE_T size,
                                        ULONG allocation, ULONG protect, void* params) {
	NoteCaller(kFnMapViewOfFile3, __builtin_return_address(0), size);
	using Fn = LPVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*);
	const auto fn = reinterpret_cast<Fn>(g_orig[kFnMapViewOfFile3]);
	if (fn == nullptr) { SetLastError(ERROR_CALL_NOT_IMPLEMENTED); return nullptr; }
	void* const mapped = fn(file, process, base, offset, size, allocation, protect, params);
	if (mapped != nullptr) { NoteVues(kFnMapViewOfFile3, protect, mapped, size, __builtin_return_address(0)); }
	return mapped;
}

extern "C" LPVOID VpWrap_VirtualAlloc(LPVOID address, SIZE_T size, DWORD type, DWORD protect) {
	NoteCaller(kFnVirtualAlloc, __builtin_return_address(0), size);
	using Fn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
	return reinterpret_cast<Fn>(g_orig[kFnVirtualAlloc])(address, size, type, protect);
}

extern "C" LPVOID VpWrap_VirtualAlloc2(HANDLE process, LPVOID base, SIZE_T size, ULONG type, ULONG protect,
                                       void* params, ULONG count) {
	NoteCaller(kFnVirtualAlloc2, __builtin_return_address(0), size);
	using Fn = LPVOID(WINAPI*)(HANDLE, LPVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
	const auto fn = reinterpret_cast<Fn>(g_orig[kFnVirtualAlloc2]);
	return fn != nullptr ? fn(process, base, size, type, protect, params, count) : nullptr;
}

FnPtr WrapperFor(int fn) {
	switch (fn) {
		case kFnVirtualProtect: return reinterpret_cast<FnPtr>(&VpWrap_VirtualProtect);
		case kFnVirtualProtectEx: return reinterpret_cast<FnPtr>(&VpWrap_VirtualProtectEx);
		case kFnNtProtectVirtualMemory: return reinterpret_cast<FnPtr>(&VpWrap_NtProtectVirtualMemory);
		case kFnNtMapViewOfSection: return reinterpret_cast<FnPtr>(&VpWrap_NtMapViewOfSection);
		case kFnMapViewOfFile: return reinterpret_cast<FnPtr>(&VpWrap_MapViewOfFile);
		case kFnMapViewOfFileEx: return reinterpret_cast<FnPtr>(&VpWrap_MapViewOfFileEx);
		case kFnMapViewOfFile3: return reinterpret_cast<FnPtr>(&VpWrap_MapViewOfFile3);
		case kFnVirtualAlloc: return reinterpret_cast<FnPtr>(&VpWrap_VirtualAlloc);
		case kFnVirtualAlloc2: return reinterpret_cast<FnPtr>(&VpWrap_VirtualAlloc2);
		default: return nullptr;
	}
}

// ---------------------------------------------------------------- modules chargees
struct ModuleRange {
	uint64_t    base;
	uint64_t    end;
	char        name[64];
	HMODULE     handle;
	ModuleRange* next;
};

ModuleRange         g_modules[512] {};
int                 g_module_count = 0;
SRWLOCK             g_moduleLock  = SRWLOCK_INIT;

void RecordModules() {
	AcquireSRWLockExclusive(&g_moduleLock);
	g_module_count = 0;
	const auto peb = reinterpret_cast<PEB*>(__readgsqword(0x60));
	if (peb != nullptr && peb->Ldr != nullptr) {
		auto* head = &peb->Ldr->InMemoryOrderModuleList;
		for (auto* node = head->Flink; node != head && g_module_count < 512; node = node->Flink) {
			auto* entry = CONTAINING_RECORD(node, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
			const auto base = reinterpret_cast<uint64_t>(entry->DllBase);
			if (base == 0) { continue; }
			auto& range  = g_modules[g_module_count++];
			range.base   = base;
			// winternl.hpp ne declare pas SizeOfImage : on lit la taille dans les en-tetes PE.
			uint64_t image_size = 0x1000000;
			auto*    dos        = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
				auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
				if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage != 0) {
					image_size = nt->OptionalHeader.SizeOfImage;
				}
			}
			range.end    = base + image_size;
			range.handle = static_cast<HMODULE>(entry->DllBase);
			range.next   = nullptr;
			const auto* name = entry->FullDllName.Buffer != nullptr ? entry->FullDllName.Buffer : L"?";
			WideCharToMultiByte(CP_UTF8, 0, name, -1, range.name, sizeof(range.name) - 1, nullptr, nullptr);
		}
	}
	ReleaseSRWLockExclusive(&g_moduleLock);
}

const char* ModuleOf(uint64_t address, uint64_t* offset) {
	AcquireSRWLockShared(&g_moduleLock);
	const char* best = "?";
	for (int i = 0; i < g_module_count; ++i) {
		if (address >= g_modules[i].base && address < g_modules[i].end) {
			best     = g_modules[i].name;
			*offset  = address - g_modules[i].base;
			break;
		}
	}
	ReleaseSRWLockShared(&g_moduleLock);
	return best;
}

// ---------------------------------------------------------------- [ro-src]
// APS5_RO_SRC=1 : OU va l'argent des protections (famille A) et des creations de vues (famille B).
// Cout nul par defaut : un test de booleen statique par appel de protection.

constexpr DWORD kProtReadOnly = 0x02;   // PAGE_READONLY

// Marqueur ASCII : present dans les octets du PRX uniquement si ce bloc est compile.
const char kRoMarker[] = "[ro-src] APS5_RO_SRC v2 : armement imprime + battement 10 s, famille A "
                         "(toutes protections, 2 niveaux) + famille B (vues: demande/observe), 140 s";

constexpr unsigned kProtValues = 256;

using RoCaptureFn      = USHORT(NTAPI*)(ULONG, ULONG, PVOID*, PULONG);
using RoModuleHandleFn = BOOL(WINAPI*)(DWORD, LPCWSTR, HMODULE*);
using RoQueryFn        = SIZE_T(WINAPI*)(LPCVOID, PMEMORY_BASIC_INFORMATION, SIZE_T);

RoCaptureFn           g_roCapture      = nullptr;   // resolu a l'execution : aucun import nouveau
RoModuleHandleFn      g_roModuleHandle = nullptr;   // idem (GetModuleHandleExW)
RoQueryFn             g_roQuery        = nullptr;   // idem (VirtualQuery)
std::atomic<uint64_t> g_roStartMs {0};              // 1er appel dans ce module (regle du plafond)
std::atomic<bool>     g_roArmed {false};
std::atomic<bool>     g_roArmLogged {false};
thread_local bool     t_roInHook = false;           // vrai pendant le patch d'IAT (auto-appels)

// --- famille A : cumuls
std::atomic<uint64_t> g_vpCalls {0};
std::atomic<uint64_t> g_vpBytes {0};
std::atomic<uint64_t> g_vpPages {0};
std::atomic<uint64_t> g_vpRoCalls {0};
std::atomic<uint64_t> g_vpRoPages {0};
std::atomic<uint64_t> g_vpGuard {0};
std::atomic<uint64_t> g_vpNoCache {0};
std::atomic<uint64_t> g_vpWriteCombine {0};
std::atomic<uint64_t> g_histCalls[kProtValues] {};
std::atomic<uint64_t> g_histPages[kProtValues] {};
std::atomic<uint64_t> g_histBytes[kProtValues] {};
std::atomic<uint64_t> g_vpDropped {0};

// --- famille B : cumuls (hook d'IAT)
std::atomic<uint64_t> g_vuesCalls {0};
std::atomic<uint64_t> g_vuesPages {0};
std::atomic<uint64_t> g_vuesRoCalls {0};
std::atomic<uint64_t> g_vuesRoPages {0};
std::atomic<uint64_t> g_vuesDropped {0};

// --- couple d'appelants, famille A
struct VpValueSlot {
	uint32_t prot;
	uint32_t pad;
	uint64_t calls;
	uint64_t pages;
};

struct VpPair {
	uint64_t    a1;
	uint64_t    a2;
	uint64_t    calls;      // fenetre
	uint64_t    pages;      // fenetre
	uint64_t    bytes;      // fenetre
	uint64_t    roCalls;    // fenetre, protect == 0x02 exactement
	uint64_t    roPages;    // fenetre
	uint64_t    cumCalls;
	uint64_t    cumPages;
	uint64_t    firstMs;
	uint64_t    o1;
	uint64_t    o2;
	char        m1[64];
	char        m2[64];
	uint32_t    valueCount;
	uint32_t    pad2;
	VpValueSlot values[6];
};

constexpr unsigned kVpPairs     = 256;
constexpr unsigned kRoPageSlots = 65536;
VpPair   g_vpPairs[kVpPairs] {};
uint64_t g_vpPagesSeen[kRoPageSlots] {};   // numero de page (adresse >> 12) deja vue (toutes protections)
uint64_t g_vpPageCount = 0;

// --- couple d'appelants, famille B (hook d'IAT)
struct VuesPair {
	uint32_t fn;
	uint32_t pad;
	uint64_t a1;
	uint64_t a2;
	uint64_t calls;
	uint64_t pages;
	uint64_t roCalls;
	uint64_t roPages;
	uint64_t cumCalls;
	uint64_t cumPages;
	uint64_t declaredLast;
	uint64_t observedLast;
	uint64_t firstMs;
	uint64_t o1;
	uint64_t o2;
	char     m1[64];
	char     m2[64];
};

constexpr unsigned kVuesPairs = 64;
VuesPair g_vuesPairs[kVuesPairs] {};

SRWLOCK g_roLock = SRWLOCK_INIT;

bool RoSrcOn() {
	static const bool on = [] {
		const char* value = std::getenv("APS5_RO_SRC");
		return value != nullptr && std::atoi(value) != 0;
	}();
	return on;
}

// Le hook et son thread servent DEUX modes independants. C'est le correctif de rosrc1 : le mode
// ro-src ne doit pas etre desactive par APS5_VP_WRAP=0 (le harnais posait vp-wrap.txt = "0").
bool NeedHooks() { return On() || RoSrcOn(); }

const char* EnvRaw(const char* name) {
	const char* value = std::getenv(name);
	return value != nullptr ? value : "(absent)";
}

uint64_t RoStart() {
	uint64_t start = g_roStartMs.load(std::memory_order_relaxed);
	if (start != 0) { return start; }
	uint64_t zero = 0;
	g_roStartMs.compare_exchange_strong(zero, static_cast<uint64_t>(GetTickCount64()), std::memory_order_relaxed);
	return g_roStartMs.load(std::memory_order_relaxed);
}

void RoArmLine(const char* source) {
	if (g_roArmLogged.exchange(true)) { return; }
	const uint64_t start = RoStart();
	const uint64_t now   = static_cast<uint64_t>(GetTickCount64());
	std::fprintf(stderr, "[ro-src] actif t=%llu vp=%llu vues=%llu (armement par %s, seuil 140 s, %s)\n",
	             static_cast<unsigned long long>(now - start),
	             static_cast<unsigned long long>(g_vpCalls.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_vuesCalls.load(std::memory_order_relaxed)), source,
	             APS5_MODULE_NAME);
	std::fflush(stderr);
}

// Arme la mesure si l'heure est passee. Renvoie vrai quand on compte.
bool RoMaybeArm() {
	if (!RoSrcOn()) { return false; }
	if (g_roArmed.load(std::memory_order_relaxed)) { return true; }
	const uint64_t start = RoStart();
	const uint64_t now   = static_cast<uint64_t>(GetTickCount64());
	if (now < start + 140000) { return false; }
	bool expected = false;
	if (g_roArmed.compare_exchange_strong(expected, true, std::memory_order_relaxed)) {
		RoArmLine("premier evenement");
	}
	return true;
}

void RoResolve(uint64_t address, char* name, size_t name_size, uint64_t* offset) {
	std::snprintf(name, name_size, "?");
	*offset = 0;
	if (address == 0) { return; }
	HMODULE  module = nullptr;
	uint64_t base   = 0;
	if (g_roModuleHandle != nullptr &&
	    g_roModuleHandle(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                     reinterpret_cast<LPCWSTR>(address), &module) &&
	    module != nullptr) {
		base    = reinterpret_cast<uint64_t>(module);
		*offset = address - base;
	}
	uint64_t    internal_offset = 0;
	const char* full            = ModuleOf(address, &internal_offset);   // repli interne, 0 import
	if (base == 0) { *offset = internal_offset; }
	const char* slash = std::strrchr(full, '\\');
	if (slash == nullptr) { slash = std::strrchr(full, '/'); }
	const char* short_name = slash != nullptr ? slash + 1 : full;
	std::snprintf(name, name_size, "%s", short_name);
}

// Niveau 2 : la pile contient forcement l'adresse de retour du niveau 1, donc la trame suivante.
uint64_t RoLevel2(uint64_t first) {
	if (g_roCapture == nullptr || first == 0) { return 0; }
	void*          frames[10] {};
	const unsigned count = g_roCapture(0, 10, frames, nullptr);
	for (unsigned i = 0; i + 1 < count; ++i) {
		if (reinterpret_cast<uint64_t>(frames[i]) == first) {
			return reinterpret_cast<uint64_t>(frames[i + 1]);
		}
	}
	return 0;
}

// Protection REELLEMENT en vigueur sur la vue : la seule preuve qu'elle est en lecture seule.
DWORD RoObserved(void* address) {
	if (g_roQuery == nullptr || address == nullptr) { return 0; }
	MEMORY_BASIC_INFORMATION info {};
	if (g_roQuery(address, &info, sizeof(info)) == 0) { return 0; }
	return static_cast<DWORD>(info.Protect) & 0xFFu;
}

const char* ProtName(DWORD protect) {
	switch (protect & 0xFFu) {
		case 0x01: return "NOACCESS";
		case 0x02: return "READONLY";
		case 0x04: return "READWRITE";
		case 0x08: return "WRITECOPY";
		case 0x10: return "EXECUTE";
		case 0x20: return "EXECUTE_READ";
		case 0x40: return "EXECUTE_READWRITE";
		case 0x80: return "EXECUTE_WRITECOPY";
		default: return "?";
	}
}

void RoNotePageLocked(uint64_t page) {
	const unsigned base = static_cast<unsigned>((page * 0x9E3779B97F4A7C15ull) >> 52) & (kRoPageSlots - 1);
	for (unsigned probe = 0; probe < 8; ++probe) {
		uint64_t& slot = g_vpPagesSeen[(base + probe) & (kRoPageSlots - 1)];
		if (slot == page) { return; }
		if (slot == 0) {
			slot = page;
			++g_vpPageCount;
			return;
		}
	}
}

// ---------------------------------------------------------------- famille A : transitions
void NoteVp(int fn, DWORD protect, void* address, uint64_t bytes, void* caller) {
	if (!RoSrcOn() || t_roInHook) { return; }
	if (!RoMaybeArm()) { return; }

	const uint64_t first  = reinterpret_cast<uint64_t>(caller);
	const uint64_t second = RoLevel2(first);
	const DWORD    value  = protect & 0xFFu;
	const uint64_t pages  = (bytes + 4095) >> 12;
	const uint64_t now    = static_cast<uint64_t>(GetTickCount64());
	const bool     ro     = value == kProtReadOnly && (protect & 0xFCu) == 0;

	g_vpCalls.fetch_add(1, std::memory_order_relaxed);
	g_vpBytes.fetch_add(bytes, std::memory_order_relaxed);
	g_vpPages.fetch_add(pages, std::memory_order_relaxed);
	g_histCalls[value].fetch_add(1, std::memory_order_relaxed);
	g_histPages[value].fetch_add(pages, std::memory_order_relaxed);
	g_histBytes[value].fetch_add(bytes, std::memory_order_relaxed);
	if ((protect & 0x100u) != 0) { g_vpGuard.fetch_add(1, std::memory_order_relaxed); }
	if ((protect & 0x200u) != 0) { g_vpNoCache.fetch_add(1, std::memory_order_relaxed); }
	if ((protect & 0x400u) != 0) { g_vpWriteCombine.fetch_add(1, std::memory_order_relaxed); }
	if (ro) {
		g_vpRoCalls.fetch_add(1, std::memory_order_relaxed);
		g_vpRoPages.fetch_add(pages, std::memory_order_relaxed);
	}

	AcquireSRWLockExclusive(&g_roLock);
	if (address != nullptr) {
		RoNotePageLocked(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(address)) >> 12);
	}
	const unsigned base = static_cast<unsigned>((first * 0x9E3779B97F4A7C15ull) >> 52) & (kVpPairs - 1);
	VpPair* slot = nullptr;
	for (unsigned probe = 0; probe < 8; ++probe) {
		VpPair& entry = g_vpPairs[(base + probe) & (kVpPairs - 1)];
		if (entry.a1 == first && entry.a2 == second) {
			slot = &entry;
			break;
		}
		if (entry.a1 == 0) {
			entry.a1      = first;
			entry.a2      = second;
			entry.firstMs = now;
			RoResolve(first, entry.m1, sizeof(entry.m1), &entry.o1);
			RoResolve(second, entry.m2, sizeof(entry.m2), &entry.o2);
			slot = &entry;
			break;
		}
	}
	if (slot != nullptr) {
		++slot->calls;
		slot->pages += pages;
		slot->bytes += bytes;
		if (ro) {
			++slot->roCalls;
			slot->roPages += pages;
		}
		++slot->cumCalls;
		slot->cumPages += pages;
		bool seen = false;
		for (uint32_t i = 0; i < slot->valueCount && i < 6; ++i) {
			if (slot->values[i].prot == value) {
				++slot->values[i].calls;
				slot->values[i].pages += pages;
				seen = true;
				break;
			}
		}
		if (!seen && slot->valueCount < 6) {
			auto& added = slot->values[slot->valueCount++];
			added.prot  = value;
			added.pad   = 0;
			added.calls = 1;
			added.pages = pages;
		}
	} else {
		g_vpDropped.fetch_add(1, std::memory_order_relaxed);
	}
	ReleaseSRWLockExclusive(&g_roLock);
	(void)fn;
}

// ---------------------------------------------------------------- famille B : creations de vues
DWORD NoteVues(int fn, DWORD declared, void* address, uint64_t bytes, void* caller) {
	// t_in : l'appel vient de la creation du bloc partage lui-meme (Aps5RoVues::Get) : ne pas le
	// compter comme une vue du jeu, sinon on s'attribue son propre instrumentation.
	if (!RoSrcOn() || t_roInHook || Aps5RoVues::t_in) { return 0; }
	if (!RoMaybeArm()) { return 0; }

	const uint64_t first    = reinterpret_cast<uint64_t>(caller);
	const uint64_t second   = RoLevel2(first);
	const uint64_t pages    = (bytes + 4095) >> 12;
	const uint64_t now      = static_cast<uint64_t>(GetTickCount64());
	const DWORD    observed = RoObserved(address);
	const bool     ro       = observed == kProtReadOnly;

	g_vuesCalls.fetch_add(1, std::memory_order_relaxed);
	g_vuesPages.fetch_add(pages, std::memory_order_relaxed);
	if (ro) {
		g_vuesRoCalls.fetch_add(1, std::memory_order_relaxed);
		g_vuesRoPages.fetch_add(pages, std::memory_order_relaxed);
	}

	AcquireSRWLockExclusive(&g_roLock);
	const unsigned base = static_cast<unsigned>((first * 0x9E3779B97F4A7C15ull) >> 52) & (kVuesPairs - 1);
	VuesPair* slot = nullptr;
	for (unsigned probe = 0; probe < 8; ++probe) {
		VuesPair& entry = g_vuesPairs[(base + probe) & (kVuesPairs - 1)];
		if (entry.a1 == first && entry.a2 == second && entry.fn == static_cast<uint32_t>(fn)) {
			slot = &entry;
			break;
		}
		if (entry.a1 == 0) {
			entry.fn      = static_cast<uint32_t>(fn);
			entry.a1      = first;
			entry.a2      = second;
			entry.firstMs = now;
			RoResolve(first, entry.m1, sizeof(entry.m1), &entry.o1);
			RoResolve(second, entry.m2, sizeof(entry.m2), &entry.o2);
			slot = &entry;
			break;
		}
	}
	if (slot != nullptr) {
		++slot->calls;
		slot->pages += pages;
		if (ro) {
			++slot->roCalls;
			slot->roPages += pages;
		}
		++slot->cumCalls;
		slot->cumPages += pages;
		slot->declaredLast = declared & 0xFFu;
		slot->observedLast = observed;
	} else {
		g_vuesDropped.fetch_add(1, std::memory_order_relaxed);
	}
	ReleaseSRWLockExclusive(&g_roLock);
	return observed;
}

// ---------------------------------------------------------------- sorties
struct VpRow {
	uint64_t pages;
	uint64_t calls;
	uint64_t bytes;
	uint64_t roPages;
	uint32_t prot;
	uint64_t o1;
	uint64_t o2;
	uint64_t firstMs;
	char     m1[64];
	char     m2[64];
};

struct VuesRow {
	uint64_t pages;
	uint64_t calls;
	uint64_t roPages;
	uint32_t fn;
	uint32_t declared;
	uint32_t observed;
	uint64_t o1;
	uint64_t o2;
	char     m1[64];
	char     m2[64];
};

uint32_t DominantValue(const VpPair& entry) {
	uint32_t best      = 0;
	uint64_t bestCalls = 0;
	for (uint32_t i = 0; i < entry.valueCount && i < 6; ++i) {
		if (entry.values[i].calls > bestCalls) {
			bestCalls = entry.values[i].calls;
			best      = entry.values[i].prot;
		}
	}
	return best;
}

void RoSrcDump(bool final_dump) {
	if (!RoSrcOn()) { return; }
	const uint64_t start = RoStart();
	const uint64_t now   = static_cast<uint64_t>(GetTickCount64());
	const uint64_t t     = now > start ? now - start : 0;

	// Armement par le battement : il sort MEME si aucun hook n'a jamais ete appele.
	if (!g_roArmed.load(std::memory_order_relaxed) && t >= 140000) {
		bool expected = false;
		if (g_roArmed.compare_exchange_strong(expected, true, std::memory_order_relaxed)) {
			RoArmLine("battement (aucun evenement)");
		}
	}
	const bool armed = g_roArmed.load(std::memory_order_relaxed);

	std::fprintf(stderr, "[ro-src] battement t=%llu vp=%llu vues=%llu arme=%d hook=%d mod=%s\n",
	             static_cast<unsigned long long>(t),
	             static_cast<unsigned long long>(g_vpCalls.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(g_vuesCalls.load(std::memory_order_relaxed)),
	             armed ? 1 : 0, g_installed.load() ? 1 : 0, APS5_MODULE_NAME);
	if (!armed) {
		std::fflush(stderr);
		return;
	}

	VpRow vpRows[5] {};
	VuesRow vuesRows[5] {};
	uint64_t histPages[kProtValues] {};
	uint64_t histCalls[kProtValues] {};
	uint64_t vpTotal = 0;
	uint64_t vpPages = 0;
	uint64_t vpRoPages = 0;
	uint64_t vuesTotal = 0;
	uint64_t vuesPages = 0;
	uint64_t vuesRoPages = 0;
	uint64_t pagesSeen = 0;
	uint64_t vpDropped = 0;
	uint64_t vuesDropped = 0;
	uint64_t guard = 0;
	uint64_t nocache = 0;
	uint64_t wc = 0;

	AcquireSRWLockExclusive(&g_roLock);
	for (auto& entry : g_vpPairs) {
		if (entry.calls != 0) {
			for (int rank = 0; rank < 5; ++rank) {
				const bool better = entry.pages > vpRows[rank].pages ||
				                    (entry.pages == vpRows[rank].pages && entry.calls > vpRows[rank].calls);
				if (!better) { continue; }
				for (int move = 4; move > rank; --move) { vpRows[move] = vpRows[move - 1]; }
				vpRows[rank].pages    = entry.pages;
				vpRows[rank].calls    = entry.calls;
				vpRows[rank].bytes    = entry.bytes;
				vpRows[rank].roPages  = entry.roPages;
				vpRows[rank].prot     = DominantValue(entry);
				vpRows[rank].o1       = entry.o1;
				vpRows[rank].o2       = entry.o2;
				vpRows[rank].firstMs  = entry.firstMs;
				std::memcpy(vpRows[rank].m1, entry.m1, sizeof(entry.m1));
				std::memcpy(vpRows[rank].m2, entry.m2, sizeof(entry.m2));
				break;
			}
		}
		entry.calls  = 0;
		entry.pages  = 0;
		entry.bytes  = 0;
		entry.roCalls = 0;
		entry.roPages = 0;
	}
	for (auto& entry : g_vuesPairs) {
		if (entry.calls != 0) {
			for (int rank = 0; rank < 5; ++rank) {
				const bool better = entry.pages > vuesRows[rank].pages ||
				                    (entry.pages == vuesRows[rank].pages && entry.calls > vuesRows[rank].calls);
				if (!better) { continue; }
				for (int move = 4; move > rank; --move) { vuesRows[move] = vuesRows[move - 1]; }
				vuesRows[rank].pages    = entry.pages;
				vuesRows[rank].calls    = entry.calls;
				vuesRows[rank].roPages  = entry.roPages;
				vuesRows[rank].fn       = entry.fn;
				vuesRows[rank].declared = static_cast<uint32_t>(entry.declaredLast);
				vuesRows[rank].observed = static_cast<uint32_t>(entry.observedLast);
				vuesRows[rank].o1       = entry.o1;
				vuesRows[rank].o2       = entry.o2;
				std::memcpy(vuesRows[rank].m1, entry.m1, sizeof(entry.m1));
				std::memcpy(vuesRows[rank].m2, entry.m2, sizeof(entry.m2));
				break;
			}
		}
		entry.calls   = 0;
		entry.pages   = 0;
		entry.roCalls = 0;
		entry.roPages = 0;
	}
	pagesSeen = g_vpPageCount;
	ReleaseSRWLockExclusive(&g_roLock);

	for (unsigned i = 0; i < kProtValues; ++i) {
		histPages[i] = g_histPages[i].load(std::memory_order_relaxed);
		histCalls[i] = g_histCalls[i].load(std::memory_order_relaxed);
	}
	vpTotal        = g_vpCalls.load(std::memory_order_relaxed);
	vpPages        = g_vpPages.load(std::memory_order_relaxed);
	vpRoPages      = g_vpRoPages.load(std::memory_order_relaxed);
	vuesTotal      = g_vuesCalls.load(std::memory_order_relaxed);
	vuesPages      = g_vuesPages.load(std::memory_order_relaxed);
	vuesRoPages    = g_vuesRoPages.load(std::memory_order_relaxed);
	vpDropped      = g_vpDropped.load(std::memory_order_relaxed);
	vuesDropped    = g_vuesDropped.load(std::memory_order_relaxed);
	guard          = g_vpGuard.load(std::memory_order_relaxed);
	nocache        = g_vpNoCache.load(std::memory_order_relaxed);
	wc             = g_vpWriteCombine.load(std::memory_order_relaxed);

	// ---- top-vp
	bool vpAny = false;
	for (int rank = 0; rank < 5; ++rank) {
		if (vpRows[rank].pages == 0 && vpRows[rank].calls == 0) { continue; }
		vpAny = true;
		std::fprintf(stderr,
		             "[ro-src] top-vp #%d appels=%llu pages=%llu octets=%llu prot=0x%02x(%s) ro_pages=%llu "
		             "appelant=%s+0x%llx niveau2=%s+0x%llx\n",
		             rank + 1, static_cast<unsigned long long>(vpRows[rank].calls),
		             static_cast<unsigned long long>(vpRows[rank].pages),
		             static_cast<unsigned long long>(vpRows[rank].bytes), vpRows[rank].prot,
		             ProtName(vpRows[rank].prot), static_cast<unsigned long long>(vpRows[rank].roPages),
		             vpRows[rank].m1, static_cast<unsigned long long>(vpRows[rank].o1), vpRows[rank].m2,
		             static_cast<unsigned long long>(vpRows[rank].o2));
	}
	if (!vpAny) { std::fprintf(stderr, "[ro-src] top-vp (aucune transition sur la fenetre)\n"); }

	// ---- histogramme complet (TOP 8 par pages, cumule)
	for (int rank = 0; rank < 8; ++rank) {
		int best = -1;
		uint64_t bestPages = 0;
		for (unsigned i = 0; i < kProtValues; ++i) {
			if (histPages[i] > bestPages) {
				bestPages = histPages[i];
				best      = static_cast<int>(i);
			}
		}
		if (best < 0 || bestPages == 0) { break; }
		std::fprintf(stderr, "[ro-src] prot-vp 0x%02x(%s) pages=%llu appels=%llu\n", best,
		             ProtName(static_cast<DWORD>(best)), static_cast<unsigned long long>(histPages[best]),
		             static_cast<unsigned long long>(histCalls[best]));
		histPages[best] = 0;
	}

	// ---- top-vues (hook)
	bool vuesAny = false;
	for (int rank = 0; rank < 5; ++rank) {
		if (vuesRows[rank].pages == 0 && vuesRows[rank].calls == 0) { continue; }
		vuesAny = true;
		std::fprintf(stderr,
		             "[ro-src] top-vues #%d src=api:%s appels=%llu pages=%llu prot=0x%02x(%s) "
		             "observe=0x%02x(%s) ro_pages=%llu appelant=%s+0x%llx niveau2=%s+0x%llx\n",
		             rank + 1, vuesRows[rank].fn < static_cast<uint32_t>(kFnCount) ? kFnNames[vuesRows[rank].fn] : "?",
		             static_cast<unsigned long long>(vuesRows[rank].calls),
		             static_cast<unsigned long long>(vuesRows[rank].pages), vuesRows[rank].declared,
		             ProtName(vuesRows[rank].declared), vuesRows[rank].observed,
		             ProtName(vuesRows[rank].observed),
		             static_cast<unsigned long long>(vuesRows[rank].roPages), vuesRows[rank].m1,
		             static_cast<unsigned long long>(vuesRows[rank].o1), vuesRows[rank].m2,
		             static_cast<unsigned long long>(vuesRows[rank].o2));
	}
	if (!vuesAny) { std::fprintf(stderr, "[ro-src] top-vues (aucune creation de vue par hook sur la fenetre)\n"); }

	// ---- top-vues : Map() du port (bloc partage, cumuls + fenetre calculee par difference)
	{
		auto* block = Aps5RoVues::Get();
		if (block == nullptr) {
			std::fprintf(stderr, "[ro-src] top-vues port:Map (bloc absent : libc n'a pas encore mappe)\n");
		} else {
			static uint64_t shadowCalls[Aps5RoVues::kSlots] {};
			static uint64_t shadowPages[Aps5RoVues::kSlots] {};
			const uint64_t cumCalls = static_cast<uint64_t>(block->calls);
			const uint64_t cumPages = static_cast<uint64_t>(block->pages);
			const uint64_t cumRo    = static_cast<uint64_t>(block->roPages);
			std::fprintf(stderr, "[ro-src] top-vues port:Map cumul appels=%llu pages=%llu ro_pages=%llu "
			                     "vues_ro=%llu sature=%llu\n",
			             static_cast<unsigned long long>(cumCalls),
			             static_cast<unsigned long long>(cumPages), static_cast<unsigned long long>(cumRo),
			             static_cast<unsigned long long>(block->viewRoPages),
			             static_cast<unsigned long long>(block->dropped));
			VuesRow portRows[5] {};
			for (unsigned i = 0; i < Aps5RoVues::kSlots; ++i) {
				const uint64_t calls = static_cast<uint64_t>(block->slots[i].calls);
				const uint64_t pages = static_cast<uint64_t>(block->slots[i].pages);
				if (calls == 0) { continue; }
				const uint64_t windowPages = pages - shadowPages[i];
				const uint64_t windowCalls = calls - shadowCalls[i];
				shadowPages[i] = pages;
				shadowCalls[i] = calls;
				for (int rank = 0; rank < 5; ++rank) {
					const bool better = windowPages > portRows[rank].pages ||
					                    (windowPages == portRows[rank].pages && windowCalls > portRows[rank].calls);
					if (!better) { continue; }
					for (int move = 4; move > rank; --move) { portRows[move] = portRows[move - 1]; }
					portRows[rank].pages    = windowPages;
					portRows[rank].calls    = windowCalls;
					portRows[rank].roPages  = static_cast<uint64_t>(block->slots[i].roPages);
					portRows[rank].declared = static_cast<uint32_t>(block->slots[i].lastProt) & 0xFFu;
					portRows[rank].observed = static_cast<uint32_t>(block->slots[i].lastView) & 0xFFu;
					portRows[rank].fn       = 0xFFFFu;
					portRows[rank].o1       = static_cast<uint64_t>(block->slots[i].caller);
					portRows[rank].o2       = 0;
					RoResolve(portRows[rank].o1, portRows[rank].m1, sizeof(portRows[rank].m1), &portRows[rank].o1);
					std::snprintf(portRows[rank].m2, sizeof(portRows[rank].m2), "-");
					break;
				}
			}
			bool any = false;
			for (int rank = 0; rank < 5; ++rank) {
				if (portRows[rank].pages == 0 && portRows[rank].calls == 0) { continue; }
				any = true;
				std::fprintf(stderr,
				             "[ro-src] top-vues #%d src=port:Map appels=%llu pages=%llu prot=0x%02x(%s) "
				             "vue=0x%02x(%s) ro_pages=%llu appelant=%s+0x%llx niveau2=(non capture dans libc)\n",
				             rank + 1, static_cast<unsigned long long>(portRows[rank].calls),
				             static_cast<unsigned long long>(portRows[rank].pages), portRows[rank].declared,
				             ProtName(portRows[rank].declared), portRows[rank].observed,
				             ProtName(portRows[rank].observed),
				             static_cast<unsigned long long>(portRows[rank].roPages), portRows[rank].m1,
				             static_cast<unsigned long long>(portRows[rank].o1));
			}
			if (!any) { std::fprintf(stderr, "[ro-src] top-vues src=port:Map (aucun appel sur la fenetre)\n"); }
		}
	}

	// ---- total cumule
	const uint64_t pct = vpPages != 0 ? static_cast<uint64_t>((vpRoPages * 1000ull) / vpPages) : 0;
	std::fprintf(stderr,
	             "[ro-src] total vp=%llu vues=%llu pages_vues=%llu pages_ro=%llu.%llu%% pages_ro_n=%llu "
	             "vues_pages=%llu vues_ro_n=%llu pages_uniques=%llu guard=%llu nocache=%llu writecombine=%llu "
	             "satures=%llu/%llu%s\n",
	             static_cast<unsigned long long>(vpTotal), static_cast<unsigned long long>(vuesTotal),
	             static_cast<unsigned long long>(vpPages), static_cast<unsigned long long>(pct / 10),
	             static_cast<unsigned long long>(pct % 10), static_cast<unsigned long long>(vpRoPages),
	             static_cast<unsigned long long>(vuesPages), static_cast<unsigned long long>(vuesRoPages),
	             static_cast<unsigned long long>(pagesSeen), static_cast<unsigned long long>(guard),
	             static_cast<unsigned long long>(nocache), static_cast<unsigned long long>(wc),
	             static_cast<unsigned long long>(vpDropped), static_cast<unsigned long long>(vuesDropped),
	             final_dump ? " (SORTIE)" : "");
	std::fflush(stderr);
}

void RoTick() {
	if (!RoSrcOn()) { return; }
	static std::atomic<uint64_t> last_ms {0};
	const uint64_t now  = static_cast<uint64_t>(GetTickCount64());
	uint64_t       prev = last_ms.load(std::memory_order_relaxed);
	if (prev != 0 && now - prev < 10000) { return; }
	if (!last_ms.compare_exchange_strong(prev, now, std::memory_order_relaxed)) { return; }
	RoSrcDump(false);
}

// ---------------------------------------------------------------- hook d'IAT
void HookModuleImports(HMODULE module, uint64_t base) {
	auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return; }
	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) { return; }
	const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (dir.VirtualAddress == 0) { return; }
	const uint64_t image_end = base + nt->OptionalHeader.SizeOfImage;
	auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
	for (; descriptor->Name != 0; ++descriptor) {
		auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->FirstThunk);
		auto* name_thunk =
		    descriptor->OriginalFirstThunk != 0
		        ? reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->OriginalFirstThunk)
		        : thunk;
		for (; thunk->u1.Function != 0; ++thunk, ++name_thunk) {
			if (name_thunk->u1.Ordinal == 0 || (name_thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG64) != 0) { continue; }
			const auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + name_thunk->u1.AddressOfData);
			int         fn     = -1;
			for (int i = 0; i < kFnCount; ++i) {
				if (std::strcmp(reinterpret_cast<const char*>(import->Name), kFnNames[i]) == 0) {
					fn = i;
					break;
				}
			}
			if (fn < 0 || g_orig[fn] == nullptr) { continue; }
			// L'original resolu ne doit JAMAIS etre re-routé vers nous : si son code vit dans ce
			// module, c'est que ce module est un stub de forwarding et que son saut passe par ce slot.
			// Patcher ce slot rendrait l'original auto-referentiel (recursion infinie).
			const auto original = reinterpret_cast<uint64_t>(g_orig[fn]);
			if (original >= base && original < image_end) { continue; }
			auto* slot = reinterpret_cast<void**>(&thunk->u1.Function);
			if (*slot == WrapperFor(fn)) { continue; }
			DWORD previous = 0;
			t_roInHook     = true;   // [ro-src] : ne pas attribuer nos propres patchs d'IAT
			const BOOL writable = VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &previous);
			if (writable) {
				*slot = WrapperFor(fn);
				VirtualProtect(slot, sizeof(void*), previous, &previous);
			}
			t_roInHook = false;
			if (!writable) { continue; }
		}
	}
	(void)module;
}

void Install() {
	if (!NeedHooks() || g_installing.exchange(true)) { return; }
	const auto kernel32 = GetModuleHandleA("kernel32.dll");
	const auto kernelbase = GetModuleHandleA("kernelbase.dll");
	const auto ntdll      = GetModuleHandleA("ntdll.dll");
	// [ro-src] : tout est resolu a l'execution, donc AUCUN import nouveau dans le PRX.
	if (RoSrcOn() && ntdll != nullptr) {
		if (g_roCapture == nullptr) {
			g_roCapture = reinterpret_cast<RoCaptureFn>(GetProcAddress(ntdll, "RtlCaptureStackBackTrace"));
		}
		if (g_roQuery == nullptr) {
			const auto query_source = kernelbase != nullptr ? kernelbase : (kernel32 != nullptr ? kernel32 : ntdll);
			g_roQuery = reinterpret_cast<RoQueryFn>(GetProcAddress(query_source, "VirtualQuery"));
		}
	}
	if (RoSrcOn() && g_roModuleHandle == nullptr) {
		const auto source = kernelbase != nullptr ? kernelbase : kernel32;
		if (source != nullptr) {
			g_roModuleHandle = reinterpret_cast<RoModuleHandleFn>(GetProcAddress(source, "GetModuleHandleExW"));
		}
	}
	// L'horloge du seuil de 140 s part de l'installation dans CE module (meme regle que le plafond).
	RoStart();
	for (int i = 0; i < kFnCount; ++i) {
		if (g_orig[i] != nullptr) { continue; }
		HMODULE first  = kFnSource[i] == 2 ? ntdll : (kernelbase != nullptr ? kernelbase : kernel32);
		HMODULE second = kFnSource[i] == 2 ? (kernelbase != nullptr ? kernelbase : kernel32) : ntdll;
		if (first != nullptr) { g_orig[i] = reinterpret_cast<FnPtr>(GetProcAddress(first, kFnNames[i])); }
		if (g_orig[i] == nullptr && second != nullptr) {
			g_orig[i] = reinterpret_cast<FnPtr>(GetProcAddress(second, kFnNames[i]));
		}
		if (g_orig[i] == nullptr && kernel32 != nullptr) {
			g_orig[i] = reinterpret_cast<FnPtr>(GetProcAddress(kernel32, kFnNames[i]));
		}
		if (g_orig[i] == WrapperFor(i)) { g_orig[i] = nullptr; }
	}
	RecordModules();
	if (RoSrcOn()) {
		// Preuve de resolution : quel module implemente reellement chaque original. Sans cette ligne,
		// un original introuvable (donc un hook muet) ne se distingue pas d'une absence d'appel.
		for (int i = 0; i < kFnCount; ++i) {
			if (g_orig[i] == nullptr) {
				std::fprintf(stderr, "[ro-src] original fn=%s INTROUVABLE (hook de cette fonction inactif)\n",
				             kFnNames[i]);
				continue;
			}
			uint64_t    offset = 0;
			const char* module = ModuleOf(reinterpret_cast<uint64_t>(g_orig[i]), &offset);
			std::fprintf(stderr, "[ro-src] original fn=%s module=%s+0x%llx\n", kFnNames[i], module,
			             static_cast<unsigned long long>(offset));
		}
		std::fflush(stderr);
	}
	AcquireSRWLockShared(&g_moduleLock);
	for (int i = 0; i < g_module_count; ++i) { HookModuleImports(g_modules[i].handle, g_modules[i].base); }
	ReleaseSRWLockShared(&g_moduleLock);
	g_installed.store(true);
	g_installing.store(false);
}

void Dump() {
	if (!On()) { return; }
	// Ligne de vie : elle doit sortir meme si aucun appel n'est intercepte. Sans elle, une absence
	// de compteur ne distingue pas "hook non installe" de "aucun appel vu".
	std::fprintf(stderr, "[vp-wrap] mod=%s alive installed=%d modules=%d\n", APS5_MODULE_NAME,
	             g_installed.load() ? 1 : 0, g_module_count);
	if (!g_installed.load()) { return; }
	// nouveaux modules charges depuis la derniere fenetre
	RecordModules();
	AcquireSRWLockShared(&g_moduleLock);
	for (int i = 0; i < g_module_count; ++i) { HookModuleImports(g_modules[i].handle, g_modules[i].base); }
	ReleaseSRWLockShared(&g_moduleLock);

	for (int fn = 0; fn < kFnCount; ++fn) {
		const auto calls = g_calls[fn].exchange(0, std::memory_order_relaxed);
		const auto bytes = g_bytes[fn].exchange(0, std::memory_order_relaxed);
		if (calls != 0) {
			std::fprintf(stderr, "[vp-wrap] mod=%s fn=%s appels=%llu octets=%llu\n", APS5_MODULE_NAME, kFnNames[fn],
			             static_cast<unsigned long long>(calls), static_cast<unsigned long long>(bytes));
		}
	}
	// top 8 appelants
	AcquireSRWLockExclusive(&g_callerLock);
	for (int rank = 0; rank < 8; ++rank) {
		unsigned best       = 0;
		uint64_t best_count = 0;
		for (unsigned i = 0; i < kCallerSlots; ++i) {
			if (g_callers[i].count > best_count) {
				best_count = g_callers[i].count;
				best       = i;
			}
		}
		if (best_count == 0) { break; }
		uint64_t   offset = 0;
		const auto address = g_callers[best].address;
		const auto bytes   = g_callers[best].bytes;
		g_callers[best].count = 0;
		g_callers[best].bytes = 0;
		const char* module  = ModuleOf(address, &offset);
		std::fprintf(stderr, "[vp-wrap] appelant=%s+0x%llx appels=%llu octets=%llu\n", module,
		             static_cast<unsigned long long>(offset),
		             static_cast<unsigned long long>(best_count),
		             static_cast<unsigned long long>(bytes));
	}
	ReleaseSRWLockExclusive(&g_callerLock);
	std::fflush(stderr);
}

// Une seule horloge periodique, appelee par le thread et par l'export Aps5VpWrapTick : deux sources
// de battement pour survivre a la perte de l'une (c'est la lecon de rosrc1).
void Periodic() {
	if (!NeedHooks()) { return; }
	static std::atomic<uint64_t> last_dump {0};
	const uint64_t now  = static_cast<uint64_t>(GetTickCount64());
	uint64_t       prev = last_dump.load(std::memory_order_relaxed);
	if (On() && (prev == 0 || now - prev >= 5000)) {
		if (last_dump.compare_exchange_strong(prev, now, std::memory_order_relaxed)) { Dump(); }
	}
	RoTick();
}

DWORD WINAPI DumpThread(LPVOID) {
	for (;;) {
		Sleep(1000);
		try {
			Periodic();
		} catch (...) {
		}
	}
	return 0;
}

void StartDumpThread() {
	static std::atomic<bool> started {false};
	if (!NeedHooks() || started.exchange(true)) { return; }
	const auto handle = CreateThread(nullptr, 0, &DumpThread, nullptr, 0, nullptr);
	if (handle != nullptr) { CloseHandle(handle); }
}

struct Bootstrap {
	Bootstrap() {
		Install();
		StartDumpThread();
		if (RoSrcOn()) {
			// La ligne qui aurait sauve rosrc1 : elle dit la valeur BRUTE de APS5_VP_WRAP, donc si le
			// hook a ete installe ou non, et par quel mode.
			std::fprintf(stderr, "[ro-src] amorce mod=%s ro_src=%s vp_wrap=%s hooks=%d seuil=140s %s\n",
			             APS5_MODULE_NAME, EnvRaw("APS5_RO_SRC"), EnvRaw("APS5_VP_WRAP"),
			             g_installed.load() ? 1 : 0, kRoMarker);
			std::fprintf(stderr, "[ro-src] installe (APS5_RO_SRC=1) : armement a 140 s, battement 10 s\n");
			std::fflush(stderr);
		}
	}
};

Bootstrap g_bootstrap;

// Vidage final : les destructeurs statiques du PRX tournent au detachement du processus.
struct RoExit {
	~RoExit() {
		try {
			RoSrcDump(true);
		} catch (...) {
		}
	}
};

RoExit g_roExit;

}   // namespace

extern "C" const char* Aps5ResolveAddress(uint64_t address, uint64_t* offset) {
	return ModuleOf(address, offset);
}

extern "C" void Aps5VpWrapTick() { Periodic(); }
extern "C" void Aps5VpWrapInstall() { Install(); }
