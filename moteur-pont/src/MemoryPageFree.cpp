// MemoryPageFree.cpp - rendre a Windows la memoire que le jeu a liberee (Claude, 27/12 ; accord de Fate 01h24).
//
// Port de KytyPS5-DSW, loader/demonsSoulsPageFree.cpp, KYTY_ENGINE_FREE=giveback (GPL-2.0, DevList1454 et contributeurs) :
// l'allocateur de pages du jeu garde ses blocs liberes en RAM. Un fil relit ses listes toutes les 2 s, sous son verrou, et
// rend les octets des blocs restes libres environ 30 s. Le jeu les retrouve a zero s'il les reprend.
//
// Ordre et reprise des blocs : FreeBlocks.hpp, repris de todojuegos67-bot/KytyPS5 (GPL-2.0, commit 7a81fb6) : sans lui, chaque tour
// recommencait au debut du plus gros bloc (partie11 : 15 Mio rendus en 30 s, verrou du jeu tenu 793 ms).
//
// Differences chez nous :
//  - l'executable du jeu est charge sous 4 Gio : ses objets statiques sont acceptes en plus de la memoire du jeu ;
//  - le fil part avec le moteur graphique et s'arrete avant lui (Memoire.cpp, InstallGpuResources) ;
//  - eteint sauf KYTY_ENGINE_FREE=giveback (rendre) ou =walk (lire seulement, ne rend rien) ou =low
//    (rendre seulement quand Windows a moins de 2,5 Gio libres, jusqu'a 3,5). Jouer.ps1 l'allume selon la RAM.
// Au moindre ecart entre les listes lues et les compteurs du jeu, plus rien n'est rendu jusqu'a la fin de la partie.
#include "RamEssai.hpp"
#include "loader/demonsSoulsPageFree.h"

#ifndef RENDRE_BANC
#include "kernel/memory.h"
#endif

#ifdef _WIN32
#include "FreeBlocks.hpp"
#include "Lent.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <thread>
#include <utility>
#include <vector>
#include <windows.h>
#include "FinMoteur.hpp"
#endif

namespace Loader::DemonsSoulsPageFree {

bool FreeBlocksIn(uint64_t, uint64_t, std::vector<std::pair<uint64_t, uint64_t>>*) {
	return false;
}

#ifdef _WIN32
namespace {
namespace Memoire = Libs::LibKernel::Memory;

uint64_t          g_verrou = 0, g_compteurs = 0;       // le mot du verrou de l'allocateur, et le pointeur vers ses compteurs
uint64_t          g_image = 0, g_image_fin = 0;        // l'executable du jeu
bool              g_rendre = false, g_si_besoin = false;
std::atomic<bool> g_arret {false};
HANDLE            g_fin = nullptr, g_fil = nullptr;

int64_t Ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
uint64_t Lire(uint64_t a) { return __atomic_load_n(reinterpret_cast<const uint64_t*>(a), __ATOMIC_RELAXED); }
uint32_t Lire32(uint64_t a) { return __atomic_load_n(reinterpret_cast<const uint32_t*>(a), __ATOMIC_RELAXED); }

// Le verrou comme le jeu le prend : 0 libre, tout a un pris.
bool Prendre(int patience_ms) {
	const int64_t limite = Ns() + int64_t {patience_ms} * 1'000'000;
	auto*         mot    = reinterpret_cast<uint64_t*>(g_verrou);
	for (uint32_t tours = 0;; tours++) {
		uint64_t attendu = 0;
		if (__atomic_load_n(mot, __ATOMIC_RELAXED) == 0 &&
		    __atomic_compare_exchange_n(mot, &attendu, ~uint64_t {0}, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
			return true;
		_mm_pause();
		if ((tours & 1023u) == 1023u) {
			if (Ns() > limite || g_arret.load(std::memory_order_relaxed)) return false;
			std::this_thread::yield();
		}
	}
}
void Lacher() { __atomic_store_n(reinterpret_cast<uint64_t*>(g_verrou), 0, __ATOMIC_RELEASE); }

bool Lisible(uint64_t a, uint64_t taille) {
	MEMORY_BASIC_INFORMATION i {};
	if (VirtualQuery(reinterpret_cast<const void*>(a), &i, sizeof(i)) != sizeof(i) || i.State != MEM_COMMIT) return false;
	if ((i.Protect & PAGE_GUARD) != 0 || (i.Protect & 0xffu) == PAGE_NOACCESS || (i.Protect & 0xffu) == PAGE_EXECUTE) return false;
	return a + taille <= reinterpret_cast<uint64_t>(i.BaseAddress) + i.RegionSize;
}
bool Pointeur(uint64_t p, bool verifie) {
	const bool place = (p >= 0x100000000ull && p < (uint64_t {1} << 40u)) || (p >= g_image && p + 0x80 <= g_image_fin);
	return place && (p & 7u) == 0 && (!verifie || Lisible(p, 0x80));
}

struct Bloc { uint64_t descripteur = 0, adresse = 0, taille = 0, tete = 0; };
struct Totaux { std::array<uint64_t, Pools> blocs {}, pages {}, blocs_jeu {}, pages_jeu {}; };

// (Verrou pris) les blocs libres dont toutes les pages sont en place ; faux si un lien n'est pas comme dans le code lu.
bool Parcourir(std::vector<Bloc>& blocs, Totaux& t, bool verifie) {
	const uint64_t compteurs = Lire(g_compteurs);
	if (!Pointeur(compteurs, verifie)) return false;
	for (uint64_t p = 0; p < Pools; p++) {
		const uint64_t fiche = compteurs + p * PoolStride, tete = fiche + FreeHeadAt;
		t.blocs_jeu[p] = Lire32(fiche + FreeCountAt);
		t.pages_jeu[p] = Lire32(fiche + FreePagesAt);
		uint64_t noeud = Lire(fiche + FreeFirstAt);
		for (uint64_t pas = 0; noeud != tete; pas++) {
			if (pas > 1'000'000 || !Pointeur(noeud, verifie)) return false;
			const uint64_t d = Lire(noeud);
			if (!Pointeur(d, verifie) || d + NodeAt != noeud || Lire(d + ListAt) != tete) return false;
			const uint64_t taille = Lire(d + SizeAt), place = Lire(d + MappedAt);
			t.blocs[p]++;
			t.pages[p] += place >> 16u;
			if (place == taille && taille != 0) blocs.push_back({d, Lire(d + AddressAt), taille, tete});
			noeud = Lire(d + NextAt);
		}
	}
	return true;
}

// (Verrou pris, bloc revu libre) les octets jetes, a zero dans les deux vues. Vrai s'il reste a sortir les pages de la vue du jeu.
// [attente-0110] `sortir` : ce qui reste a sortir du jeu de pages, apres avoir lache le verrou. Sortir une page ne change pas son contenu
// (le jeu peut deja l'avoir reprise), et le faire sous le verrou tenait l'allocateur du jeu 9 ms par morceau, 18 au plus (partie15).
bool Jeter(uint64_t adresse, uint64_t taille, uint64_t* rendu, bool vite, std::vector<std::pair<const uint8_t*, uint64_t>>& sortir) {
	thread_local std::vector<std::pair<const uint8_t*, uint64_t>> fonds;
	fonds.clear();
	if (!Memoire::TryGetBackingPieces(adresse, taille, fonds) || fonds.empty()) return false;
	if (DiscardVirtualMemory(reinterpret_cast<void*>(adresse), taille) == ERROR_SUCCESS) {
		for (const auto& [p, n]: fonds) {
			sortir.emplace_back(p, n);   // sort du jeu de pages : une page qu'aucune vue ne garde est liberee
			*rendu += n;
		}
		return false;
	}
	if (vite) return false;   // la vue du jeu est surveillee : pas avant les 30 s
	for (const auto& [p, n]: fonds)
		if (DiscardVirtualMemory(const_cast<uint8_t*>(p), n) == ERROR_SUCCESS) *rendu += n;
	return true;
}

uint64_t RamLibre() {
	MEMORYSTATUSEX m {sizeof(m)};
	return GlobalMemoryStatusEx(&m) != 0 ? RamEssai(m.ullAvailPhys >> 20u, 'r') << 20u : 0;
}

// Combien Windows met a servir une page a nous : long quand il manque de RAM, et tout attendrait avec lui.
uint64_t SonderNs() {
	static auto* const page = static_cast<volatile uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
	if (page == nullptr) return 0;
	const int64_t debut = Ns();
	page[0]             = static_cast<uint8_t>(page[0] + 1u);
	(void)DiscardVirtualMemory(const_cast<uint8_t*>(page), 4096);
	return static_cast<uint64_t>(Ns() - debut);
}

DWORD WINAPI Boucle(void*) {
	(void)SetThreadDescription(GetCurrentThread(), L"Archstone.Rendre");
	// (valeurs de l'amont, mesurees sur ses PC de 16 Go : morceaux de 64 Kio, 128 Mio par tour, bloc libre depuis 15 tours,
	// verrou tenu 50 ms au plus par tour, pause de 30 s a 2 min quand Windows est lent)
	constexpr uint64_t Morceau = uint64_t {64} << 10u, ParTour = uint64_t {128} << 20u;
	constexpr uint64_t VerrouNs = 8'000'000, LentNs = 2'000'000, MoyenneNs = 1'000'000, SondeNs = 2'000'000;   // [attente-0110] (amont : 50, 20 et 8 ms)
	constexpr uint64_t Pause = 15, PauseMax = 60;
	BloquesLibres::Cuaderno            carnet(true, true);
	std::vector<BloquesLibres::Bloque> liste;
	std::vector<Bloc>                  blocs;
	std::vector<std::pair<const uint8_t*, uint64_t>> a_sortir;
	bool                               manque = false;
	uint64_t tour = 0, total = 0, periode = 0, tenu = 0, tenu_max = 0, pause = Pause, reprise = 0, lents = 0, pauses = 0;
	int64_t  bilan = Ns() + 30'000'000'000;
	while (WaitForSingleObject(g_fin, 2000) == WAIT_TIMEOUT) {
		if (Lire(g_compteurs) == 0) continue;   // l'allocateur du jeu n'existe pas encore
		tour++;
		blocs.clear();
		Totaux     t;
		const bool verifie = tour <= 3;
		if (!Prendre(50)) continue;
		const int64_t debut  = Ns();
		const bool    lu     = Parcourir(blocs, t, verifie);
		Lacher();
		tenu_max         = std::max<uint64_t>(tenu_max, static_cast<uint64_t>(Ns() - debut));
		const bool pareil = lu && t.blocs == t.blocs_jeu && t.pages == t.pages_jeu;
		if (!pareil) {
			std::fprintf(stderr, "[rendre] ARRET : listes differentes des compteurs du jeu (lu %d, blocs %llu+%llu contre %llu+%llu, pages %llu+%llu contre %llu+%llu), plus rien n'est rendu\n",
			             lu ? 1 : 0, static_cast<unsigned long long>(t.blocs[0]), static_cast<unsigned long long>(t.blocs[1]), static_cast<unsigned long long>(t.blocs_jeu[0]),
			             static_cast<unsigned long long>(t.blocs_jeu[1]), static_cast<unsigned long long>(t.pages[0]), static_cast<unsigned long long>(t.pages[1]),
			             static_cast<unsigned long long>(t.pages_jeu[0]), static_cast<unsigned long long>(t.pages_jeu[1]));
			std::fflush(stderr);
			return 0;
		}
		liste.clear();
		for (const auto& b: blocs) liste.push_back({b.adresse, b.taille});
		manque = BloquesLibres::Aprieta(manque, RamLibre());
		carnet.Pasada(liste, manque, tour);
		const auto choix = g_rendre && (!g_si_besoin || manque) ? carnet.Candidatos() : std::vector<size_t> {};
		uint64_t reste = ParTour, tenu_tour = 0, morceaux = 0;
		bool     lent = false, fini = choix.empty() || tour < reprise;
		if (!fini) lent = fini = SonderNs() >= SondeNs;
		for (const size_t i: choix) {
			const Bloc&    b      = blocs[i];
			auto&          v      = carnet.De(i);
			const uint64_t depuis = carnet.Desde(i);
			const bool     vite   = carnet.Pronto(v);   // rendu avant 30 s, faute de RAM : seulement ce que la carte ne surveille pas
			if (fini || reste == 0 || tenu_tour >= VerrouNs || g_arret.load(std::memory_order_relaxed)) break;
			// hors du verrou : les textures et tampons poses sur ce bloc libre sont oublies par le moteur, comme avant une ecriture complete
			if (vite) {
				if (Memoire::GuestRangeWatched(b.adresse, b.taille)) { v.otra = v.primera + BloquesLibres::EdadNormal; continue; }
			} else {
				Lent::Operation lente("rendre-preparer", b.adresse + depuis, b.taille - depuis);
				(void)Memoire::TryPrepareHostOverwrite(b.adresse + depuis, b.taille - depuis);
			}
			uint64_t duree_bloc = 0, morceaux_bloc = 0;
			for (uint64_t x = depuis; x < b.taille; x += Morceau) {
				if (reste == 0 || tenu_tour >= VerrouNs || g_arret.load(std::memory_order_relaxed)) break;
				if (SonderNs() >= SondeNs) { lent = fini = true; break; }
				if (!Prendre(20)) break;
				Lent::Operation lente("rendre-morceau", b.adresse + x, Morceau);
				const int64_t pris  = Ns();
				const bool    libre = Lire(b.descripteur + ListAt) == b.tete && Lire(b.descripteur + AddressAt) == b.adresse && Lire(b.descripteur + SizeAt) == b.taille &&
				                   Lire(b.descripteur + MappedAt) == b.taille && Lire(b.descripteur + NodeAt) == b.descripteur;
				uint64_t   octets = 0;
				const auto n      = std::min(Morceau, b.taille - x);
				a_sortir.clear();
				const bool sortir = libre && Jeter(b.adresse + x, n, &octets, vite, a_sortir);
				Lacher();
				lente.Fin();
				const auto duree = static_cast<uint64_t>(Ns() - pris);
				tenu += duree; tenu_tour += duree; morceaux++; duree_bloc += duree; morceaux_bloc++;
				tenu_max = std::max(tenu_max, duree);
				if (!libre) break;
				if (vite && octets == 0) { v.otra = v.primera + BloquesLibres::EdadNormal; break; }
				carnet.Trozo(i, x + n);
				if (sortir) (void)VirtualUnlock(reinterpret_cast<void*>(b.adresse + x), n);
				for (const auto& [p, m]: a_sortir) (void)VirtualUnlock(const_cast<uint8_t*>(p), m);
				total += octets; periode += octets;
				reste -= std::min(reste, n);
				if (duree >= LentNs) { fini = true; break; }
				std::this_thread::yield();
			}
			carnet.Fin(i, duree_bloc, morceaux_bloc);
		}
		lent = lent || (morceaux != 0 && tenu_tour >= MoyenneNs * morceaux);
		if (lent && ++lents >= 2) { reprise = tour + pause; pause = std::min(pause * 2, PauseMax); lents = 0; pauses++; }
		else if (!lent && morceaux != 0) { lents = 0; pause = Pause; }
		if (const int64_t maintenant = Ns(); maintenant >= bilan) {
			uint64_t libres = 0;
			uint64_t attend = 0, lents_n = 0;
			for (size_t i = 0; i < blocs.size(); i++) { libres += blocs[i].taille; if (!carnet.De(i).dado) attend += blocs[i].taille - std::min(blocs[i].taille, carnet.De(i).hecho); lents_n += carnet.De(i).lento ? 1 : 0; }
			std::fprintf(stderr, "[rendre] %llu blocs libres, %.0f Mio, a rendre encore %.0f, %llu lents%s ; %s %.0f Mio en 30 s, %.0f depuis le debut ; verrou du jeu tenu %.1f ms, %.2f au plus ; %llu pauses\n",
			             static_cast<unsigned long long>(blocs.size()), static_cast<double>(libres) / 1048576.0, static_cast<double>(attend) / 1048576.0, static_cast<unsigned long long>(lents_n), manque ? ", RAM basse" : "", g_rendre ? "rendu" : "lecture seule, rendu", static_cast<double>(periode) / 1048576.0,
			             static_cast<double>(total) / 1048576.0, static_cast<double>(tenu) / 1e6, static_cast<double>(tenu_max) / 1e6, static_cast<unsigned long long>(pauses));
			std::fflush(stderr);
			periode = tenu = tenu_max = pauses = 0;
			bilan   = maintenant + 30'000'000'000;
		}
	}
	return 0;
}

bool Motif(const uint8_t* ici, std::string_view texte) {
	const auto chiffre = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
	for (size_t i = 0; i < texte.size(); i += 3, ici++)
		if (texte[i] != '?' && *ici != static_cast<uint8_t>(chiffre(texte[i]) * 16 + chiffre(texte[i + 1]))) return false;
	return true;
}
bool Trouver() {
	auto* image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
	auto* nt    = reinterpret_cast<IMAGE_NT_HEADERS64*>(image + reinterpret_cast<IMAGE_DOS_HEADER*>(image)->e_lfanew);
	g_image     = reinterpret_cast<uint64_t>(image);
	g_image_fin = g_image + nt->OptionalHeader.SizeOfImage;
	const uint8_t* site = nullptr;
	unsigned       n    = 0;
	auto*          s    = IMAGE_FIRST_SECTION(nt);
	for (unsigned k = 0; k < nt->FileHeader.NumberOfSections; k++) {
		if (std::memcmp(s[k].Name, ".elf0", 6) != 0) continue;
		const uint8_t *a = image + s[k].VirtualAddress, *fin = a + s[k].Misc.VirtualSize - 0x130;
		for (; a < fin; a++)
			if (*a == 0x55 && Motif(a, FreeBlock) && Motif(a + FreeBlockBodyAt, FreeBlockBody)) { site = a; n++; }
	}
	if (n != 1) { std::fprintf(stderr, "[rendre] refuse : %u site(s) au lieu de 1, rien ne change\n", n); std::fflush(stderr); return false; }
	int32_t v = 0, c = 0;
	std::memcpy(&v, site + LockOperandAt, 4);
	std::memcpy(&c, site + StatsOperandAt, 4);
	g_verrou    = reinterpret_cast<uint64_t>(site + LockOperandEnd) + static_cast<int64_t>(v);
	g_compteurs = reinterpret_cast<uint64_t>(site + StatsOperandEnd) + static_cast<int64_t>(c);
	return Lisible(g_verrou, 8) && Lisible(g_compteurs, 8);
}
} // namespace

void Install(Program*) {
	const char* mode = std::getenv("KYTY_ENGINE_FREE");
	if (g_fil != nullptr || mode == nullptr) return;
	g_si_besoin = std::strcmp(mode, "low") == 0;
	g_rendre    = g_si_besoin || std::strcmp(mode, "giveback") == 0;
	if ((!g_rendre && std::strcmp(mode, "walk") != 0) || !Trouver()) return;
	g_arret.store(false);
	g_fin = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	g_fil = g_fin != nullptr ? CreateThread(nullptr, 0, &Boucle, nullptr, 0, nullptr) : nullptr;
	std::fprintf(stderr, "[rendre] %s : blocs du jeu libres depuis 30 s %s\n", g_fil != nullptr ? "en route" : "REFUSE", g_si_besoin ? "rendus a Windows si la RAM manque" : g_rendre ? "rendus a Windows" : "comptes seulement");
	std::fflush(stderr);
}
void Clear() {
	if (g_fil == nullptr) return;
	g_arret.store(true);
	SetEvent(g_fin);
	FinMoteur::Attendre(g_fil, 5000);
}
#else
void Install(Program*) {}
void Clear() {}
#endif

} // namespace Loader::DemonsSoulsPageFree
