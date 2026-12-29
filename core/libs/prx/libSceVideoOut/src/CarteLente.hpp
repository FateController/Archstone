#pragma once
// [carte-0114] Le pilote NVIDIA laisse parfois la carte a mi-vitesse alors qu'elle est occupee (28/12 14h00 : 1537 MHz, 46 W, 94 % ; Alt+Tab : 2812 MHz, 128 W).
// Hors jeu, une fenetre qui revient devant reveille la carte. Ici : une lecture par seconde ; carte lente et occupee 6 s de suite, jeu devant : une petite fenetre
// du jeu passe devant 0,2 s, puis le jeu revient. Trois essais au plus par partie. Aucun reglage de Windows ni du pilote n'est lu ou change.
// ARCHSTONE_CARTE_LENTE=2 : agit ; sinon note seulement (relecture d'Astra : pas prouve en jeu) ; 0 : rien. Seule compte la carte dont le pilote dit que ce
// programme se sert. Sans carte NVIDIA, le fil s'arrete tout de suite.
#include "TempsFenetre.hpp"
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <type_traits>

namespace CarteLente {

struct Nvml {
	using Carte = void*;
	struct Taux { unsigned carte, memoire; };
	struct Programme { unsigned pid; unsigned long long memoire; unsigned gi, ci; };
	HMODULE dll = nullptr;
	int (*init)() = nullptr, (*nombre)(unsigned*) = nullptr, (*prendre)(unsigned, Carte*) = nullptr;
	int (*vitesse)(Carte, int, unsigned*) = nullptr, (*maxi)(Carte, int, unsigned*) = nullptr, (*taux)(Carte, Taux*) = nullptr, (*programmes)(Carte, unsigned*, Programme*) = nullptr;
	Carte carte[8] {};
	unsigned n = 0;

	bool Ouvrir() {
		dll = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (dll == nullptr) return false;
		const auto f = [&](auto& p, const char* nom) { p = reinterpret_cast<std::remove_reference_t<decltype(p)>>(reinterpret_cast<void*>(GetProcAddress(dll, nom))); return p != nullptr; };
		if (!f(init, "nvmlInit_v2") || !f(nombre, "nvmlDeviceGetCount_v2") || !f(prendre, "nvmlDeviceGetHandleByIndex_v2") || !f(vitesse, "nvmlDeviceGetClockInfo") ||
		    !f(maxi, "nvmlDeviceGetMaxClockInfo") || !f(taux, "nvmlDeviceGetUtilizationRates") || !f(programmes, "nvmlDeviceGetGraphicsRunningProcesses_v3") || init() != 0 || nombre(&n) != 0) return false;
		n = n > 8 ? 8 : n;
		for (unsigned i = 0; i < n; ++i) if (prendre(i, &carte[i]) != 0) return false;
		return n != 0;
	}
	// la carte sur laquelle ce programme dessine, -1 si le pilote ne le dit pas
	int Mienne(unsigned pid) const {
		static Programme p[512];
		for (unsigned i = 0; i < n; ++i) {
			unsigned m = 512;
			if (programmes(carte[i], &m, p) != 0) continue;
			for (unsigned k = 0; k < m && k < 512; ++k) if (p[k].pid == pid) return static_cast<int>(i);
		}
		return -1;
	}
	bool Lire(int i, unsigned& mhz, unsigned& plein, unsigned& occupee) const {
		Taux t {};
		if (i < 0 || taux(carte[i], &t) != 0 || vitesse(carte[i], 0, &mhz) != 0 || maxi(carte[i], 0, &plein) != 0 || plein == 0) return false;
		occupee = t.carte;
		return true;
	}
};

inline bool Lente(unsigned mhz, unsigned plein, unsigned occupee) { return occupee >= 80 && mhz * 100u < plein * 65u; }

// Le programme qui a le premier plan a le droit de le donner a une autre de ses fenetres. Si le joueur est parti ailleurs entre-temps, on ne le lui reprend pas.
inline bool Reveiller(HWND jeu) {
	const HWND petite = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	if (petite == nullptr) return false;
	const bool passe = SetForegroundWindow(petite) != FALSE;
	for (int i = 0; i < 20; ++i) { MSG m; while (PeekMessageW(&m, petite, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(10); }
	if (passe && GetForegroundWindow() == petite) SetForegroundWindow(jeu);
	DestroyWindow(petite);
	return passe && GetForegroundWindow() == jeu;
}

inline void Veiller(HWND jeu, bool agir) {
	Nvml nv;
	if (!nv.Ouvrir()) { std::fprintf(stderr, "[carte] pas de lecture de vitesse : rien a surveiller\n"); return; }
	int lentes = 0, essais = 0, repos = 0, apres = 0, carte = -1, cherche = 0; bool dite = false, dite_devant = false;
	while (IsWindow(jeu)) {
		Sleep(1000);
		if (cherche-- <= 0) {   // toutes les 30 s : la carte du jeu (deux cartes sur un portable)
			const int c = nv.Mienne(GetCurrentProcessId());
			if (c != carte) { carte = c; lentes = 0; std::fprintf(stderr, "[carte] jeu sur la carte NVIDIA %d\n", carte); }
			cherche = carte < 0 ? 5 : 30;
		}
		unsigned mhz = 0, plein = 0, occupee = 0;
		const bool lu = nv.Lire(carte, mhz, plein, occupee);
        if (TempsFenetre::actif) {
            using namespace TempsFenetre;
            SYSTEMTIME t{}; GetLocalTime(&t);
            std::fprintf(stderr, "[fenetre] %02u:%02u:%02u.%03u devant=%d gains=%u pertes=%u lu=%d MHz=%u charge=%u tours=%u flips=%u ms attente_requete=%.2f queue=%.2f evenements_pad_ecran=%.2f vblank=%.2f limite=%.2f pont=%.2f\n",
                unsigned(t.wHour),unsigned(t.wMinute),unsigned(t.wSecond),unsigned(t.wMilliseconds),
                int(GetForegroundWindow()==jeu),entrees.exchange(0),sorties.exchange(0),int(lu),mhz,occupee,
                tours.exchange(0),images.exchange(0),vide.lire(),file.lire(),boucle.lire(),vblank.lire(),limite.lire(),pont.lire());
        }
		if (!lu) { lentes = 0; continue; }
		const bool devant = GetForegroundWindow() == jeu, lente = Lente(mhz, plein, occupee);
		if (lente != dite || (lente && devant != dite_devant)) {
			dite = lente; dite_devant = devant;
			std::fprintf(stderr, "[carte] %s : %u MHz sur %u, occupee %u %%, jeu %s\n", lente ? "LENTE" : "normale", mhz, plein, occupee, devant ? "devant" : "derriere");
		}
		if (apres > 0 && --apres % 4 == 0) std::fprintf(stderr, "[carte] %d s apres le reveil : %u MHz, occupee %u %%, jeu %s\n", 12 - apres, mhz, occupee, devant ? "devant" : "derriere");
		if (repos > 0) --repos;
		lentes = lente && devant ? lentes + 1 : 0;   // le joueur est ailleurs : on repart de zero
		if (!agir || lentes < 6 || repos > 0 || essais >= 3) continue;
		++essais; lentes = 0; repos = 20; apres = 12;
		const bool rendu = Reveiller(jeu);
		std::fprintf(stderr, "[carte] reveil %d sur 3, premier plan rendu au jeu : %s\n", essais, rendu ? "oui" : "non");
	}
}

inline void Demarrer(HWND jeu) {
	static std::atomic<bool> fait {false};
	const char* v = std::getenv("ARCHSTONE_CARTE_LENTE");
	if (jeu == nullptr || (v != nullptr && v[0] == '0') || fait.exchange(true)) return;
	std::thread(Veiller, jeu, !TempsFenetre::actif && v != nullptr && v[0] == '2').detach();
}

} // namespace CarteLente
