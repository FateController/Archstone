// EvCount.hpp - levier 21 "ev-count" : qui cree les evenements noyau du processus ?
//
// L'implementation vit dans EvCount.cpp (detour d'entree de fonction ; le detour d'IAT du
// commit 0410402cbd a ete retire, il ne pouvait pas fonctionner sur les PRX mappes par Arch).
// Ce fichier ne declare que le point d'entree appele par Tune.cpp.
//
// Aps5EvCountSetLevel(0) : strictement inerte (ni VirtualProtect, ni VirtualAlloc, ni fil, ni
//                          journal, ni lecture de code).
// Aps5EvCountSetLevel(1) : detours CreateEventW + CreateEventExW (voie 1 : e9 rel32 sur le stub
//                          de kernel32, aucun octet de prologue copie ; voie 2 : prologue +
//                          trampoline quand l'entree n'est pas un stub), compteur par site
//                          appelant (module+offset) et par type, rapport toutes les 5 s.
// Aps5EvCountSetLevel(2) : idem + detour ntdll!NtCreateEvent (creations internes de kernel32 et
//                          du pool de threads ; le retour y est dans kernel32, une trame est
//                          remontee pour trouver le vrai appelant). NtCreateEvent commence par
//                          `syscall`, que le decodeur refuse : l'echec est attendu et logue.
// Aps5EvCountSetLevel(3) : SIMULATION (dry-run). Resolution, decodage et calcul du plan de patch
//                          complets, lignes "[ev] PLAN ..." sur stderr ; aucun VirtualProtect,
//                          aucun VirtualAlloc, aucune ecriture, aucun detour, aucun fil.
//                          Passer ensuite a 1 installe pour de vrai (3 -> 1 est permis).
//
// Un appel repete avec la meme valeur est sans effet. Redescendre a 0 arrete le comptage et les
// journaux, mais ne retire pas les detours (ils restent sans effet de bord sur le comportement :
// le handle rendu est celui de l'original, inchange).
#pragma once

extern "C" void Aps5EvCountSetLevel(int level);
