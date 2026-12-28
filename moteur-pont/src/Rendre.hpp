#pragma once
// [rendre-0112] Ce que MemoryPageFree.cpp demande au moteur pour rendre a Windows un bloc libre du jeu, sans risque pour un bloc
// repris entre-temps (REVUE-ASTRA.md du 27/12, points 1 et 2).
#include <cstdint>

namespace Libs::LibKernel::Memory {
// Le travail fait sur le fil de la carte, entre deux paquets, attendu ici ; faux si le moteur n'est plus la. Ce fil est le seul a
// noter ce que la carte ecrit : rien ne peut donc etre note pendant le travail. Jamais appele avec le verrou du jeu pris.
bool SurFilCarte(void (*travail)(void*), void* donnees);
// (Sur ce fil, le verrou du jeu pris et le bloc vu libre) les images et tampons poses dessus sont oublies, sans rien relire de la
// carte. Faux, et rien de fait, si la plage n'est pas toute connue du moteur ou si une relecture y est encore en route.
bool OublierBlocLibre(uint64_t vaddr, uint64_t size);
// Des pages sorties de la RAM du jeu, sauf celles que la garde de lecture tient verrouillees : elle seule les deverrouille.
void SortirDuJeuDePages(const uint8_t* fond, uint64_t size);
}
