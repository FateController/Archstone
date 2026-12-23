#ifndef GRAPHICS_GUEST_GPU_APS5_SPECULATE_H_
#define GRAPHICS_GUEST_GPU_APS5_SPECULATE_H_

#include <atomic>
#include <cstdint>

// Levier APS5_SPECULATE (liaison/SPEC-DIFF.md) : porte de la traduction anticipee des commandes,
// dont le modele est speculation.cpp de ArchGPU (GPL-2, non repris ici). Etape 1 du plan : le
// levier et ses compteurs seulement. Tant que Config::mode vaut Off (defaut, et seule valeur que
// Parse() produit aujourd'hui), aucun autre fichier n'appelle ces fonctions sur un chemin chaud et
// le comportement du moteur est strictement inchange.
namespace Libs::Graphics::Aps5Spec {

enum class Mode : uint32_t {
	Off   = 0,
	Ahead = 4, // traduction en avance de la soumission suivante, comme ARCH_SPECULATE=4 de Arch
};

struct Config {
	Mode     mode        = Mode::Off; // mode effectivement porte par ce code
	uint32_t requested   = 0;         // valeur lue dans APS5_SPECULATE (0 : absente ou invalide)
	uint32_t threads     = 1;         // APS5_SPECULATE_THREADS
	uint32_t flush_every = 0;         // APS5_SPECULATE_FLUSH_EVERY (0 : a chaque commit)
	bool     pass_thread = false;     // APS5_SPEC_PASS_THREAD
	uint32_t window      = 256;       // APS5_SPECULATE_WINDOW (profondeur toleree)
};

const Config& Get();
bool          Enabled();
const char*   ModeName(Mode mode);
uint64_t      NowNs();

struct Counters {
	std::atomic<uint64_t> translations {0};  // command buffers traduits en avance
	std::atomic<uint64_t> whole {0};         // ... et commites entiers
	std::atomic<uint64_t> partly {0};        // ... et commites en partie
	std::atomic<uint64_t> refused {0};       // ... et refuses (retraduits en ligne)
	std::atomic<uint64_t> holes {0};         // paquets laisses au commit
	std::atomic<uint64_t> waits_blocked {0}; // commits arretes a une attente non satisfaite
	std::atomic<uint64_t> cancelled {0};       // traductions interrompues par le fil GPU
	// Etape 5 : photos d'etat confrontees a l'etat vivant au moment d'executer.
	std::atomic<uint64_t> state_matched {0};
	std::atomic<uint64_t> state_diverged {0};
	// Etape 6 : profondeur de la traduction anticipee (emis - execute) et depassements de la fenetre.
	std::atomic<uint64_t> window_max {0};
	std::atomic<uint64_t> window_over {0};     // depassements de la fenetre
	// Etape 7 : ce que la traduction d'une operation lit vraiment dans la memoire invitee.
	std::atomic<uint64_t> read_passes {0};     // operations dont on a resume les lectures
	std::atomic<uint64_t> read_ranges {0};     // plages distinctes cumulees
	std::atomic<uint64_t> read_bytes {0};      // octets distincts cumules
	std::atomic<uint64_t> read_ranges_max {0}; // maximum de plages pour une seule operation
	std::atomic<uint64_t> read_collisions {0}; // ecritures tombant dans la memoire lue recemment
	std::atomic<uint64_t> read_forgets {0};    // oublis volontaires (fenetre glissante pleine)
	[[nodiscard]] bool Empty() const {
		return translations.load(std::memory_order_relaxed) == 0 && whole.load(std::memory_order_relaxed) == 0 &&
		       partly.load(std::memory_order_relaxed) == 0 && refused.load(std::memory_order_relaxed) == 0 &&
		       holes.load(std::memory_order_relaxed) == 0 && waits_blocked.load(std::memory_order_relaxed) == 0 &&
		       cancelled.load(std::memory_order_relaxed) == 0;
	}
};

Counters& CountersRef();

// Etape 6 : enregistre la profondeur courante. Ne fait rien tant que le levier est a 0 ; sinon met a
// jour le maximum observe et signale les depassements de la fenetre (APS5_SPECULATE_WINDOW).
void NoteWindow(uint64_t emitted, uint64_t executed);

// Etape 7 : resume des lectures d'une operation (plages distinctes, octets distincts).
void NoteReads(uint64_t ranges, uint64_t bytes);

// Etape 8 : une ecriture est tombee dans une plage lue par la traduction recente (collision), ou la
// fenetre glissante a ete videe (oubli).
void NoteCollision();
void NoteForget();

// Lit l'environnement une fois ; n'annonce le levier que s'il est arme.
void Init();
// Une ligne de bilan, seulement si le levier est arme ou si un compteur a bouge.
void Report(uint64_t frame);

} // namespace Libs::Graphics::Aps5Spec

#endif // GRAPHICS_GUEST_GPU_APS5_SPECULATE_H_
