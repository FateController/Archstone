// rosrcVues.h — famille B (creations de vues) : compteur pour WindowsMappings::Map().
//
// Pourquoi un bloc nomme et pas un symbole : WindowsMappings.hpp est compile dans libc.prx, qui ne
// peut pas imprimer (stdio propre) et qui ne peut pas referencer un symbole d'AgcDriver (barriere 7).
// Map() publie donc ses comptes dans un bloc de memoire partagee nomme, lu et imprime par
// vpWrap.cpp (compile dans libSceAgcDriver). Aucun import nouveau : CreateFileMappingW,
// MapViewOfFile et GetTickCount64 sont deja importes par les modules qui compilent ce header.
//
// Cout : APS5_RO_SRC absent -> Get() rend nullptr au premier appel (une fois) et Note() sort sur un
// simple test de pointeur. Aucun compteur, aucune carte, aucun appel noyau.
//
// Niveau 2 : Map() n'a qu'un seul niveau d'appelant exploitable sans capture de pile (aucun import
// nouveau n'est permis dans libc), il publie donc caller2 = 0. Le niveau 2 des creations de vues est
// fourni par les lignes src=api:* (hook d'IAT de NtMapViewOfSection/MapViewOfFile*), qui capturent
// deux trames. Les deux sources se recoupent par l'adresse de niveau 1.

#pragma once

#include <windows.h>

#include <cstdint>
#include <cstdlib>

namespace Aps5RoVues {

constexpr LONG64 kMagic  = 0x52535632;   // "RSV2"
constexpr unsigned kSlots = 96;
constexpr unsigned kProbe = 8;

struct Slot {
	volatile LONG64 caller;    // niveau 1 (return_address(0) dans Map()) ; 0 = libre
	volatile LONG64 caller2;   // niveau 2 (0 : voir en-tete)
	volatile LONG64 calls;     // cumule
	volatile LONG64 pages;     // cumule, octets/4096 arrondi au superieur
	volatile LONG64 roCalls;   // protection demandee == PAGE_READONLY
	volatile LONG64 roPages;
	volatile LONG64 viewRoPages;  // pages mappees avec une viewProtection lecture seule
	volatile LONG64 lastProt;     // derniere protection demandee
	volatile LONG64 lastView;     // derniere viewProtection
	volatile LONG64 firstMs;      // GetTickCount64 du premier appel
};

struct Block {
	volatile LONG64 magic;
	volatile LONG64 ready;
	volatile LONG64 calls;       // cumule
	volatile LONG64 pages;       // cumule
	volatile LONG64 roCalls;
	volatile LONG64 roPages;
	volatile LONG64 viewRoPages;
	volatile LONG64 dropped;     // appels qui n'ont pas trouve de slot libre (preuve de saturation)
	volatile LONG64 hist[256];   // histogramme exact des protections demandees (index = protect & 0xFF)
	Slot            slots[kSlots];
};

inline thread_local bool t_in = false;   // vrai pendant la creation du bloc (MapViewOfFile est hooke)

inline Block* Get() {
	static Block* block = [] () -> Block* {
		const char* value = std::getenv("APS5_RO_SRC");
		if (value == nullptr || std::atoi(value) == 0) { return nullptr; }
		t_in = true;
		auto* handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
		                                  static_cast<DWORD>(sizeof(Block)), L"Local\\APS5ROSRC_VUES_v1");
		Block* mapped = nullptr;
		if (handle != nullptr) {
			auto* view = MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Block));
			if (view != nullptr) {
				mapped = static_cast<Block*>(view);
				// La memoire d'un mapping anonyme est a zero : on marque seulement le format.
				InterlockedCompareExchange64(&mapped->magic, kMagic, 0);
				InterlockedExchange64(&mapped->ready, 1);
			}
		}
		t_in = false;
		return mapped;
	}();
	return block;
}

inline void Note(std::uint64_t caller, std::uint64_t bytes, DWORD protect, DWORD view_protect) {
	Block* block = Get();
	if (block == nullptr || t_in) { return; }
	const LONG64 pages = static_cast<LONG64>((bytes + 4095) >> 12);
	const DWORD  prot  = protect & 0xFFu;
	const DWORD  view  = view_protect & 0xFFu;
	const bool   ro    = prot == PAGE_READONLY;
	const bool   vro   = view == PAGE_READONLY;

	InterlockedIncrement64(&block->calls);
	InterlockedExchangeAdd64(&block->pages, pages);
	InterlockedIncrement64(&block->hist[prot]);
	if (ro) {
		InterlockedIncrement64(&block->roCalls);
		InterlockedExchangeAdd64(&block->roPages, pages);
	}
	if (vro) { InterlockedExchangeAdd64(&block->viewRoPages, pages); }

	const LONG64 key  = static_cast<LONG64>(caller);
	const unsigned base = static_cast<unsigned>((caller * 0x9E3779B97F4A7C15ull) >> 58) % kSlots;
	for (unsigned probe = 0; probe < kProbe; ++probe) {
		Slot& slot = block->slots[(base + probe) % kSlots];
		const LONG64 current = InterlockedCompareExchange64(&slot.caller, 0, 0);
		if (current == key) {
			InterlockedIncrement64(&slot.calls);
			InterlockedExchangeAdd64(&slot.pages, pages);
			if (ro) {
				InterlockedIncrement64(&slot.roCalls);
				InterlockedExchangeAdd64(&slot.roPages, pages);
			}
			if (vro) { InterlockedExchangeAdd64(&slot.viewRoPages, pages); }
			InterlockedExchange64(&slot.lastProt, prot);
			InterlockedExchange64(&slot.lastView, view);
			return;
		}
		if (current == 0 && InterlockedCompareExchange64(&slot.caller, key, 0) == 0) {
			InterlockedExchange64(&slot.caller2, 0);
			InterlockedExchange64(&slot.firstMs, static_cast<LONG64>(GetTickCount64()));
			InterlockedExchange64(&slot.lastProt, prot);
			InterlockedExchange64(&slot.lastView, view);
			InterlockedIncrement64(&slot.calls);
			InterlockedExchangeAdd64(&slot.pages, pages);
			if (ro) {
				InterlockedIncrement64(&slot.roCalls);
				InterlockedExchangeAdd64(&slot.roPages, pages);
			}
			if (vro) { InterlockedExchangeAdd64(&slot.viewRoPages, pages); }
			return;
		}
	}
	InterlockedIncrement64(&block->dropped);
}

}   // namespace Aps5RoVues
