// [agc-count] levier APS5_AGC_COUNT=1 (0 par defaut, Claude 08/12) : combien de draws / dispatchs le jeu emet
// PAR LES FONCTIONS de libSceAgc (interceptables pour un rendu natif) ; a comparer avec les operations
// executees par le fil CP ([phase-prof] gpu-exec n=). Une ligne toutes les 10 s. Compteurs seulement.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

inline bool Aps5AgcCountOn() {
    static const bool on = [] { const char* v = std::getenv("APS5_AGC_COUNT"); return v != nullptr && std::atoi(v) != 0; }();
    return on;
}
inline std::atomic<unsigned long long> g_agc_count[16] {};
inline const char* g_agc_names[16] {};
inline std::atomic<long long> g_agc_last {0};
inline void Aps5AgcCount(int id, const char* name) {
    if (!Aps5AgcCountOn()) return;
    g_agc_names[id] = name;
    g_agc_count[id].fetch_add(1, std::memory_order_relaxed);
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    long long last = g_agc_last.load(std::memory_order_relaxed);
    if (last == 0) { g_agc_last.compare_exchange_strong(last, now); return; }
    if (now - last < 10000 || !g_agc_last.compare_exchange_strong(last, now)) return;
    char line[1024]; int n = std::snprintf(line, sizeof line, "[agc-count] 10s");
    for (int i = 0; i < 16 && n < 1000; ++i) {
        const auto c = g_agc_count[i].exchange(0, std::memory_order_relaxed);
        if (c != 0 && g_agc_names[i] != nullptr) n += std::snprintf(line + n, sizeof line - n, " %s=%llu", g_agc_names[i], c);
    }
    std::fprintf(stderr, "%s\n", line);
}
