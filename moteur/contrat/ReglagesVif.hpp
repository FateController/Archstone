#pragma once
// [f1-direct] (Fate, 23/12 13h50 : pas pu choisir le DLSS dans F1) Le menu F1 vit dans libSceVideoOut et parle au moteur par des
// variables du processus, comme avec l'ancien moteur (upscaler.cpp, RenderRenewal.hpp). Ici : la meme conversation, cote moteur neuf.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ReglagesVif {
inline int Lire(const char* nom, int defaut) {
	char t[16] {};
	const auto n = GetEnvironmentVariableA(nom, t, sizeof(t));
	if (n == 0 || n >= sizeof(t)) return defaut;
	char* fin = nullptr;
	const long v = std::strtol(t, &fin, 10);
	return fin == t ? defaut : static_cast<int>(v);
}
inline void Ecrire(const char* nom, const char* valeur) { // (seulement quand elle change : la variable traverse tout le processus)
	char t[64] {};
	const auto n = GetEnvironmentVariableA(nom, t, sizeof(t));
	if (valeur == nullptr ? n == 0 : (n != 0 && n < sizeof(t) && std::strcmp(t, valeur) == 0)) return;
	SetEnvironmentVariableA(nom, valeur);
}
inline bool Direct() { // ARCHSTONE_F1_DIRECT=0 : reglages du lancement seulement
	static const bool on = Lire("ARCHSTONE_F1_DIRECT", 1) != 0;
	return on;
}
// 0 DLSS, 1 FSR, 2 rien (TAA du jeu ; le temps que le jeu le reprenne, simple agrandissement)
inline std::atomic<int> g_choix {-1}, g_modele {0}, g_aniso {0}, g_nettete_tex {0}, g_qualite_tex {0};
inline std::atomic<uint32_t> g_rapport {0}, g_haute {0}; // 3D / sortie de la grande vue, en 256es (0 : pas encore vue)
// Synchronisation verticale de F1 : 0 le lancement, 1 fifo, 2 mailbox, 3 immediate.
inline std::atomic<int> g_synchro {0};
// Finesse des surfaces 3D (materialLod.h, [double-finesse] et [finesse-2212]) : le jeu croit sortir en 2160 et affine trop, d'ou un scintillement. On vise
// log2(3D / vraie sortie) - 0,5, plus le cran du menu (« Tres nette » = -0,5, pile au conseil de NVIDIA et AMD).
inline float Finesse(float jeu, uint32_t rapport, int choix) {
	static constexpr float crans[10] {0.0f, -0.5f, -0.25f, -0.25f, -0.25f, 0.25f, 0.25f, 0.25f, 0.5f, 0.0f};
	const float cran = crans[choix >= 0 && choix <= 9 ? choix : 0];
	return (rapport == 0 ? std::min(jeu + 0.585f, 0.0f) : std::log2(static_cast<float>(rapport) / 256.0f) - 0.5f) + cran;
}
inline int Choix() { return g_choix.load(std::memory_order_relaxed); }
// Modeles DLSS du menu : 0 recommande, 1 K, 2 L, 3 M ; chez NVIDIA A vaut 1.
inline uint32_t Modele() { const int m = g_modele.load(std::memory_order_relaxed); return m >= 1 && m <= 3 ? static_cast<uint32_t>(10 + m) : 0u; }
inline int Aniso() { return g_aniso.load(std::memory_order_relaxed); }

// Une fois par image affichee. dlss / fsr : ce que ce PC sait faire.
inline void Relever(bool dlss, bool fsr) {
	if (!Direct()) return;
	Ecrire("APS5_UPSCALER_BOTH", dlss && fsr ? "1" : nullptr);
	int c = Lire("APS5_UPSCALER_CHOICE", 0);
	if (c == 0 && !dlss) c = fsr ? 1 : 2;
	if (c == 1 && !fsr) c = dlss ? 0 : 2;
	if (g_choix.exchange(c, std::memory_order_relaxed) != c) {
		std::fprintf(stderr, "[f1-direct] reconstruction : %s\n", c == 0 ? "DLSS" : c == 1 ? "FSR" : "aucune (TAA du jeu)");
		Ecrire("APS5_FSR_READY", c == 1 ? "60" : nullptr); // F1 montre la nettete FSR
	}
	Ecrire("APS5_SL_READY", c == 0 ? "1" : nullptr); // [f1-direct] (partie 14 : il manquait) F1 montre « Mode DLSS » et « Modele DLSS »
	const int m = Lire("APS5_DLSS_PRESET", 0);
	if (g_modele.exchange(m, std::memory_order_relaxed) != m) std::fprintf(stderr, "[f1-direct] modele DLSS : %s\n", m == 1 ? "K" : m == 2 ? "L" : m == 3 ? "M" : "recommande");
	const int lod = std::clamp(Lire("ARCH_TEX_LOD", 0), 0, 9), q = std::clamp(Lire("ARCH_TEX_QUALITY", 0), 0, 2);
	if (g_nettete_tex.exchange(lod, std::memory_order_relaxed) != lod) std::fprintf(stderr, "[f1-direct] finesse des textures : %d\n", lod);
	if (g_qualite_tex.exchange(q, std::memory_order_relaxed) != q) std::fprintf(stderr, "[f1-direct] qualite des textures : %d\n", q);
	const int a = Lire("ARCH_ANISO", 0);
	if (g_aniso.exchange(a, std::memory_order_relaxed) != a) std::fprintf(stderr, "[f1-direct] filtre anisotrope : %d\n", a);
}
// La grande vue vient d'etre reconstruite de e lignes vers s : F1 apprend la taille en cours et celle que le mode choisi demande.
inline void Vue(uint32_t el, uint32_t e, uint32_t s) {
	if (!Direct()) return;
	static thread_local uint32_t dite = 0;
	g_haute.store(e, std::memory_order_relaxed);
	if (s != 0) g_rapport.store(std::min(e * 256u / s, 256u), std::memory_order_relaxed);
	if (dite != e) {
		dite = e;
		char t[48]; std::snprintf(t, sizeof(t), "%ux%u/created", el, e);
		Ecrire("APS5_RENDER_STATUS", t);
		std::fprintf(stderr, "[f1-direct] 3D en %ux%u vers %u lignes\n", el, e, s);
	}
	const int  c    = Choix();
	const int  mode = c == 1 ? Lire("APS5_FSR_MODE", 0) : c == 0 ? Lire("APS5_SL_MODE", 0) : 0;
	// 1 natif, 2 qualite, 3 equilibre, 4 performance, 5 ultra performance, 6 ultra qualite (ModesUpscaling.hpp)
	const uint32_t r = mode == 1 ? 1000 : mode == 6 ? 1300 : mode == 2 ? 1500 : mode == 3 ? (c == 0 ? 1724 : 1700) : mode == 4 ? 2000 : mode == 5 ? 3000 : 0;
	const uint32_t voulue = r == 0 ? 0 : (s * 1000u + r / 2u) / r;
	char t[32]; std::snprintf(t, sizeof(t), "%d/%u", mode, voulue);
	const bool demande = voulue >= 160 && voulue != e;
	Ecrire(c == 1 ? "APS5_FSR_PENDING" : "APS5_SL_PENDING", demande ? t : nullptr);
	std::snprintf(t, sizeof(t), "%d", demande ? 0 : mode);
	Ecrire(c == 1 ? "APS5_FSR_ACTIVE" : "APS5_SL_ACTIVE", t);
}
// ---- generation d'images ----
// F1 (APS5_FG_VOULU) : 0 rien, 1 FSR x2, 12 a 16 DLSS x2 a x6, 20 DLSS adaptatif, 21 FSR adaptatif.
inline std::atomic<int>      g_gen_voulu {0}, g_gen_dlss_max {0};
inline std::atomic<uint32_t> g_vraies {0}, g_generees {0}, g_adapt_vraies {0};
inline bool GenFsr() { const int v = g_gen_voulu.load(std::memory_order_relaxed); return v == 1 || v == 21; }
inline void NoterImages(uint32_t vraies, uint32_t generees) {
	g_vraies.fetch_add(vraies, std::memory_order_relaxed); g_adapt_vraies.fetch_add(vraies, std::memory_order_relaxed);
	g_generees.fetch_add(generees, std::memory_order_relaxed);
}
inline double Nombre(const char* nom) { char t[16] {}; const auto n = GetEnvironmentVariableA(nom, t, sizeof(t)); return n > 0 && n < sizeof(t) ? std::atof(t) : 0.0; }
// Attente precise : a x6 les images sont espacees de moins de 3 ms, le sommeil ordinaire de Windows est trop grossier.
inline void AttendreJusqua(std::chrono::steady_clock::time_point quand) {
	static thread_local HANDLE reveil = CreateWaitableTimerExW(nullptr, nullptr, 0x2, TIMER_ALL_ACCESS);
	const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(quand - std::chrono::steady_clock::now()).count();
	if (ns <= 0) return;
	if (reveil != nullptr && ns > 700000) {
		LARGE_INTEGER d; d.QuadPart = -((ns - 500000) / 100);
		if (SetWaitableTimer(reveil, &d, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(reveil, 100);
	}
	while (std::chrono::steady_clock::now() < quand) YieldProcessor();
}
} // namespace ReglagesVif
