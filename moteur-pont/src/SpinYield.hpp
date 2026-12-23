#pragma once
// APS5_GUEST_SPIN_YIELD=1 : variante ArchMod (backend arch) du parcage des workers tryPop.
// Arme sur le compteur de flips (60) au lieu d'une attente bloquante de la file 0 : en mode arch
// l'Execution/Driver n'est pas compile(e), donc WaitMemory n'existe pas.
// Patch du site d'appel unique de tryPop
// dans la worker loop invitee (guest VA 0x830F3B, E8 E0 02 00 00 -> call 0x831220) vers un wrapper
// alloue a moins de 2 Gio. tryPop reste intact (ni trampoline ni octets voles). Quand tryPop rend 0
// (aucun job, aucun verrou ni claim tenu a ce stade), le worker fait SwitchToThread puis une courte
// attente (1 ms) sur un evenement auto-reset au lieu de spinner ; chaque pop reussi signale
// l'evenement pour reveiller UN worker parque.
// Chantier 1 du PLAN-VITESSE (anti-churn) : l'evenement est auto-reset (un seul reveil par signal)
// et le signal n'est emis que si `parked` != 0, ou `parked` est l'occupation reelle tenue par les
// workers (inc avant l'attente, dec apres). Les pops sans parque n'excitent plus le noyau :
// compteur `skips`. Installe seulement apres une attente
// bloquante de la file 0 > 100 ms (regime menu) : le boot n'est pas touche. Le wrapper preserve
// l'ABI System V invitee (rdi/rsi, retour al) et les registres callee-saved.
//
// APS5_CPU_WRITER_WATCH=1 (defaut 0, lecture stricte) : watchpoint materiel ECRITURE (Dr1-Dr3,
// Dr0 est reserve au ReturnBreak de libkernel) sur les adresses attendues par WAIT_REG_MEM de la
// file 0. Un VEH journalise l'ecrivain : [cpu-writer] addr tid nom rip valeur. Pendant l'attente,
// le fil ecrivain connu est echantillonne (rip) : [cpu-writer-state] spin/guest/parked/hle.
#include <cstddef>
#include <cstdint>

namespace ArchShim::SpinYield {

bool Enabled();
bool WatchEnabled();
// Appele depuis la boucle bloquante de waitMemory (file 0 uniquement). blockedMs = duree bloquee.
void OnWaitBlocked(std::uint64_t address, std::size_t bytes, double blockedMs);
// Appele a la sortie d'une attente bloquante (destructeur BlockedWait).
void OnWaitExit(std::uint64_t address, double ms);
// Appele a chaque flip GPU complete (VideoOutDriver::CompleteFlip). Arme le detour apres 60 flips.
void OnFlip();

}