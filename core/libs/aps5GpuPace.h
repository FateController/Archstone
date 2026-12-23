#pragma once
// [gpu-pace] levier APS5_GPU_PACE (0/absent = strictement inerte, 1 = actif). Claude 14/12.
// « Lecture au rythme de la carte » (claude/DERNIER-POINT.md) : une lecture invitee d'une page que la carte
// n'a pas fini d'ecrire n'attend plus ; la page est rendue lisible avec l'ancienne valeur (ce que lirait une
// PS5 tant que la carte n'a pas ecrit), une copie asynchrone part sur la file de copie et la nouvelle valeur
// est publiee des que la carte a fini. Garde : toute etiquette / EOP / fin de flip d'un tick >= T n'est
// visible qu'APRES publication des copies <= T (crochet CommandScheduler::PaceBefore).
#include <cstdlib>

inline bool Aps5GpuPaceOn() noexcept {
	static const bool on = [] {
		const char* v = std::getenv("APS5_GPU_PACE");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}
