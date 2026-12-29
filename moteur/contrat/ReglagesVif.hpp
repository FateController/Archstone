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

extern "C" int64_t ArchstoneDisplayMenuSeq();
extern "C" int64_t ArchstoneGameMenuOpen();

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
inline std::atomic<int> g_choix {-1}, g_modele {0}, g_aniso {0}, g_nettete_tex {0}, g_qualite_tex {0}, g_prompt_mode {0};
// [icones-0112] Changement de manette / clavier, ou icone de bouton reconnue : seuls les jeux d'images qui contiennent une icone sont a
// refaire. Avant, g_samplers_gen les jetait tous (environ 500 par image, une image de 40 a 60 ms a chaque passage manette <-> clavier).
inline std::atomic<uint64_t> g_icones_gen {1};
inline std::atomic<uint64_t> g_samplers_gen {1}; // [f1-direct] (24/12) invalide TableImageSet quand aniso / qualite / finesse / rapport change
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
// [dlss-panne] (Fate, 23/12 19h42 : « ecran qui vibre » en DLAA) NVIDIA refuse le DLSS quand la memoire video est pleine : FSR prend la suite.
inline std::atomic<bool> g_dlss_panne {false};
inline std::atomic<uint32_t> g_tailles {0}; // [vieilles-tailles] nombre de changements de taille de la 3D (textureCache.cpp)
inline int Choix() { return g_choix.load(std::memory_order_relaxed); }
// Modeles DLSS du menu : 0 recommande, 1 K, 2 L, 3 M ; chez NVIDIA A vaut 1.
inline uint32_t Modele() { const int m = g_modele.load(std::memory_order_relaxed); return m >= 1 && m <= 3 ? static_cast<uint32_t>(10 + m) : 0u; }
inline int Aniso() { return g_aniso.load(std::memory_order_relaxed); }

// Une fois par image affichee. dlss / fsr : ce que ce PC sait faire.
inline void Relever(bool dlss, bool fsr) {
	if (!Direct()) return;
	Ecrire("APS5_UPSCALER_BOTH", dlss && fsr ? "1" : nullptr);
	int c = Lire("APS5_UPSCALER_CHOICE", 0);
	if (c != 0) g_dlss_panne.store(false, std::memory_order_relaxed); // (le rechoisir dans F1 le redemande)
	else if (g_dlss_panne.load(std::memory_order_relaxed) && fsr) c = 1;
	if (c == 0 && !dlss) c = fsr ? 1 : 2;
	if (c == 1 && !fsr) c = dlss ? 0 : 2;
	if (g_choix.exchange(c, std::memory_order_relaxed) != c) {
		std::fprintf(stderr, "[f1-direct] reconstruction : %s\n", c == 0 ? "DLSS" : c == 1 ? "FSR" : "aucune (TAA du jeu)");
		Ecrire("APS5_FSR_READY", c == 1 ? "60" : nullptr); // F1 montre la nettete FSR
	}
	Ecrire("APS5_SL_READY", c == 0 ? "1" : nullptr); // [f1-direct] (partie 14 : il manquait) F1 montre « Mode DLSS » et « Modele DLSS »
	const int m = Lire("APS5_DLSS_PRESET", 0);
	if (g_modele.exchange(m, std::memory_order_relaxed) != m) std::fprintf(stderr, "[f1-direct] modele DLSS : %s\n", m == 1 ? "K" : m == 2 ? "L" : m == 3 ? "M" : "recommande");
	{ char mb[8]; std::snprintf(mb, sizeof(mb), "%d", m); Ecrire("APS5_DLSS_PRESET_ACTIVE", mb); } // [f1-direct] (24/12) retire les « ... » sur K/L/M dans F1
	const int lod = std::clamp(Lire("ARCH_TEX_LOD", 0), 0, 9);
	static const int q_init = std::clamp(Lire("ARCH_TEX_QUALITY", 0), 0, 5);
	g_qualite_tex.store(q_init, std::memory_order_relaxed);
	if (g_nettete_tex.exchange(lod, std::memory_order_relaxed) != lod) { g_samplers_gen.fetch_add(1, std::memory_order_release); std::fprintf(stderr, "[f1-direct] finesse des textures : %d\n", lod); }
	const int a = Lire("ARCH_ANISO", 0);
	if (g_aniso.exchange(a, std::memory_order_relaxed) != a) { g_samplers_gen.fetch_add(1, std::memory_order_release); std::fprintf(stderr, "[f1-direct] filtre anisotrope : %d\n", a); }
	// [icones-jeu] (24/12) Bascule temps reel PS (0) / Xbox (1) / Clavier-Souris (2) via variable processus
	{
		const int pm = std::clamp(Lire("ARCHSTONE_PROMPT_MODE", 0), 0, 2);
		if (g_prompt_mode.exchange(pm, std::memory_order_release) != pm) {
			g_icones_gen.fetch_add(1, std::memory_order_release);
			std::fprintf(stderr, "[icones-jeu] peripherique -> %s\n", pm == 0 ? "PlayStation" : pm == 1 ? "Xbox" : "Clavier-Souris");
		}
	}
	// [menu-natif-etat] (24/12) Indique a F1 si un menu du jeu est ouvert (1 = plein ecran opaque, 0 = transparent en gameplay).
	Ecrire("ARCHSTONE_GAME_MENU", ArchstoneGameMenuOpen() != 0 ? "1" : "0");
	// [f1-direct-jeu] (24/12) Applique en direct (sans redemarrer) options-jeu.txt (tessellation, ombres, flou) dans DSRemake.exe 1.07.
	// Note : texturePoolSizeMiBs n'est PAS modifie a chaud (le changer en jeu fait paniquer le streamer de textures PS5 : -20 fps) ; il s'applique proprement au lancement via Open.cpp.
	static uint64_t ticks_jeu = 0;
	if ((++ticks_jeu & 15u) == 1u) {
		auto* image = reinterpret_cast<uint8_t*>(GetModuleHandleA(nullptr));
		uint32_t pe = 0, taille = 0;
		if (image != nullptr && image[0] == 'M' && image[1] == 'Z') {
			std::memcpy(&pe, image + 0x3c, 4);
			if (pe < 0x1000u) std::memcpy(&taille, image + pe + 24 + 56, 4);
		}
		if (taille == 0x3b72000u) {
			uint8_t* jeu = image + 0x10000;
			// options-jeu.txt a chaud dans l'objet reglages global (0x2f13b40, recopie a chaque image)
			static constexpr uint8_t kRegCode[7] = {0x80, 0xb9, 0xaa, 0x0c, 0x00, 0x00, 0x01};
			if (std::memcmp(jeu + 0xa0d6ff, kRegCode, sizeof(kRegCode)) == 0) {
				char dir[512] {};
				const auto dn = GetEnvironmentVariableA("APS5_LEVER_DIR", dir, sizeof(dir));
				if (dn > 0 && dn < sizeof(dir) - 20) {
					char path[540]; std::snprintf(path, sizeof(path), "%s\\options-jeu.txt", dir);
					WIN32_FILE_ATTRIBUTE_DATA fad {};
					static uint64_t last_ft = 0;
					if (GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
						const uint64_t ft = (uint64_t(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
						if (ft != last_ft) {
							last_ft = ft;
							uint8_t* reg = jeu + 0x2f13b40;
							if (std::FILE* f = std::fopen(path, "r")) {
								char line[256];
								while (std::fgets(line, sizeof(line), f)) {
									char* eq = std::strchr(line, '=');
									if (!eq) continue;
									*eq = '\0';
									const char* k = line;
									char* v = eq + 1;
									while (*v == ' ' || *v == '\t') ++v;
									const bool bv = (v[0] == 't' || v[0] == 'T' || v[0] == '1');
									if (std::strcmp(k, "r_contactShadowsEnabled") == 0) reg[0x91] = bv ? 1 : 0;
									else if (std::strcmp(k, "r_enableSpotShadows") == 0) reg[0xf0] = bv ? 1 : 0;
									else if (std::strcmp(k, "r_enableAmbientShadowing") == 0) reg[0x10c] = bv ? 1 : 0;
									else if (std::strcmp(k, "r_tessellationEnable") == 0) reg[0x968] = bv ? 1 : 0;
									else if (std::strcmp(k, "r_motionBlurEnable") == 0) { int32_t iv = bv ? 1 : 0; std::memcpy(reg + 0xa88, &iv, 4); }
									else if (std::strcmp(k, "sunShadowMaxDistance") == 0) { float fv = std::strtof(v, nullptr); if (fv > 1.0f && fv < 1000.0f) std::memcpy(reg + 0xd8, &fv, 4); }
									else if (std::strcmp(k, "r_tessellationDensity") == 0) { float fv = std::strtof(v, nullptr); if (fv > 0.5f && fv < 64.0f) std::memcpy(reg + 0x988, &fv, 4); }
									else if (std::strcmp(k, "r_virtualGeometryNumShadowCascades") == 0) { int32_t iv = std::atoi(v); if (iv >= 0 && iv <= 4) std::memcpy(reg + 0xa00, &iv, 4); }
									else if (std::strcmp(k, "r_ssrMaxIterations") == 0) { int32_t iv = std::atoi(v); if (iv >= 0 && iv <= 128) std::memcpy(reg + 0x79c, &iv, 4); }
									else if (std::strcmp(k, "GIEnableMultiBounce") == 0) reg[0x7f8] = bv ? 1 : 0;
									else if (std::strcmp(k, "subsurfaceEnable") == 0) { int32_t iv = bv ? 1 : 0; std::memcpy(reg + 0x140, &iv, 4); }
								}
								std::fclose(f);
								std::fprintf(stderr, "[f1-direct-jeu] options-jeu.txt appliquees en direct (0x2f13b40)\n");
							}
						}
					}
				}
			}
		}
	}
}
// [vram-f1] (24/12) publie la VRAM reelle (Mio) pour la jauge du menu F1, au plus 4 fois/s.
inline void PublierVram(uint64_t used_bytes, uint64_t budget_bytes) {
	static uint64_t last_u = 0, last_b = 0;
	const uint64_t u = used_bytes >> 20u, b = budget_bytes >> 20u;
	if (u == last_u && b == last_b) return;
	last_u = u; last_b = b;
	char t[24];
	std::snprintf(t, sizeof(t), "%llu", static_cast<unsigned long long>(u)); Ecrire("ARCHSTONE_VRAM_USED_MIB", t);
	std::snprintf(t, sizeof(t), "%llu", static_cast<unsigned long long>(b)); Ecrire("ARCHSTONE_VRAM_BUDGET_MIB", t);
}
// [fondu-menu] (24/12) Fondu noir doux (~280-320 ms) sur les transitions sans scene 3D (fin ecran shaders -> logo, Continuer -> brouillard).
inline std::atomic<uint64_t> g_fondu_debut_ms {0};
inline std::atomic<uint32_t> g_fondu_duree_ms {0};
inline std::atomic<uint32_t> g_fondu_maintien_ms {0};
inline uint64_t HorlogeMs() {
	return static_cast<uint64_t>(GetTickCount64());
}
inline void DeclencherFondu(uint32_t duree_ms, uint32_t maintien_ms = 0) {
	g_fondu_duree_ms.store(duree_ms, std::memory_order_relaxed);
	g_fondu_maintien_ms.store(maintien_ms, std::memory_order_relaxed);
	g_fondu_debut_ms.store(HorlogeMs(), std::memory_order_release);
}
// [intro-0113] (Fate, 28/12 03h33 : page blanche avant le logo) l'ecran reste noir jusqu'a cette heure (0 : non), quoi que fassent les autres fondus :
// le film d'intro qu'on coupe est cache. Toujours une heure de fin : le noir ne peut pas rester.
inline std::atomic<uint64_t> g_noir_jusqua_ms {0};
inline std::atomic<bool>     g_film_decode {false};   // la carte a decode les premieres images d'un film (table-xpr.inc)
inline uint8_t AlphaFondu() {
	if (uint64_t noir = g_noir_jusqua_ms.load(std::memory_order_acquire); noir != 0) {
		if (HorlogeMs() < noir) return 255;
		g_noir_jusqua_ms.compare_exchange_strong(noir, 0, std::memory_order_relaxed);
	}
	const uint64_t debut = g_fondu_debut_ms.load(std::memory_order_acquire);
	if (debut == 0) return 0;
	const uint64_t ecoule = HorlogeMs() - debut;
	const uint32_t maintien = g_fondu_maintien_ms.load(std::memory_order_relaxed);
	const uint32_t duree = g_fondu_duree_ms.load(std::memory_order_relaxed);
	if (ecoule < maintien) return 255;
	const uint64_t dt = ecoule - maintien;
	if (duree == 0 || dt >= duree) { g_fondu_debut_ms.store(0, std::memory_order_relaxed); return 0; }
	const float t = static_cast<float>(dt) / static_cast<float>(duree);
	const float a = 1.0f - t * t * (3.0f - 2.0f * t);
	return static_cast<uint8_t>(a * 255.0f + 0.5f);
}
// La grande vue vient d'etre reconstruite de e lignes vers s : F1 apprend la taille en cours et celle que le mode choisi demande.
inline void Vue(uint32_t el, uint32_t e, uint32_t s) {
	if (!Direct()) return;
	static thread_local uint32_t dite = 0;
	g_haute.store(e, std::memory_order_relaxed);
	if (s != 0) {
		const uint32_t nr = std::min(e * 256u / s, 256u);
		if (g_rapport.exchange(nr, std::memory_order_relaxed) != nr) g_samplers_gen.fetch_add(1, std::memory_order_release);
	}
	if (dite != e) {
		dite = e;
		g_tailles.fetch_add(1, std::memory_order_relaxed);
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
