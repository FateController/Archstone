#pragma once
// [temps-0114] (Astra) ou passe le temps du fil de la fenetre : attente d'une image, evenements, synchronisation, limite, envoi. ARCHSTONE_TEMPS_FENETRE=1 seulement.
#include <atomic>
#include <chrono>
#include <cstdlib>

namespace TempsFenetre {
using Clock = std::chrono::steady_clock;
inline const bool actif = []{ const char* s = std::getenv("ARCHSTONE_TEMPS_FENETRE"); return s && s[0]=='1'; }();
struct Mesure {
    std::atomic<unsigned long long> total{0};
    void ajouter(Clock::duration d) {
        if (actif) total.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(d).count(), std::memory_order_relaxed);
    }
    double lire() { return total.exchange(0, std::memory_order_relaxed) / 1000.0; }
};
inline Mesure vide, file, boucle, vblank, limite, pont;
inline std::atomic<unsigned> tours{0}, images{0}, entrees{0}, sorties{0};
inline auto maintenant() { return actif ? Clock::now() : Clock::time_point{}; }
}
