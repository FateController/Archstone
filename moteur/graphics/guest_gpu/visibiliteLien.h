#pragma once
// [greffe2] (23/12) raccord au moteur KytyPS5-DSW : les masques sont calcules par nos fils et ECRITS par le fil de rendu, a l'endroit exact des calculs
// de la carte qu'ils remplacent. 5 = automatique : se compare a la carte, puis passe a 2 si tout est identique, sinon s'eteint.
// [vis-cpu] Raccord entre visibiliteCpu.h et le moteur (Claude, 21/12). Inclus par graphicsRun.cpp seulement.
// Reglage : ARCHSTONE_VIS_CPU au lancement, ou vis=N en direct dans le fichier APS5_ACB_LIVE. 0/absent = inerte.
#include "visibiliteCpu.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <utility>

extern "C" __declspec(dllimport) int __stdcall   SetThreadPriority(void*, int);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread(void);

namespace Libs::Graphics::VisLien {

using VisCpu::PTravail;
using VisCpu::Us;
using VisCpu::u32;
using VisCpu::u64;
using VisCpu::u8;

inline std::atomic<int> g_mode {[] {
	const char* v = std::getenv("ARCHSTONE_VIS_CPU");
	const int   m = v != nullptr ? std::atoi(v) : 0;
	return m < 0 || m > 5 ? 0 : m;
}()};
inline std::atomic<u64> g_auto_bonnes {0}, g_auto_fausses {0};   // images jugees en automatique
inline RenderContext*    g_rendu = nullptr;
inline std::atomic<u64>  g_champ {0}, g_profondeur {0}, g_etiquette {0};
inline std::atomic<u64>  g_ecritures_lentes {0};
inline std::atomic<u64>  g_dernier {0};      // [decal] numero du dernier travail confie
inline PTravail          g_courant;          // [decal] travail de l'image en cours, fil d'execution seulement

inline void Regler(int m) {
	if (m < 0 || m > 5) m = 0;
	if (g_mode.exchange(m) != m) { std::fprintf(stderr, "[vis-cpu] mode=%d\n", m); std::fflush(stderr); }
}

inline void Ecrire(u64 va, const void* src, u64 n) {
	(void)va; (void)src; (void)n;   // [greffe2] ecrit par le fil de rendu (CommandProcessor::DispatchDirect)
}

// Une zone lue est-elle vraiment ecrite par la carte ? Le suivi rapide du moteur est par page de 4 Ko : une zone voisine
// d'une sortie de la carte (les spheres touchent le tampon de fondu) y parait ecrite. Le suivi a l'octet n'est lisible que
// par le fil d'execution : il controle ici les zones douteuses a chaque image, et une zone sert apres 3 controles propres.
class Voisins {
public:
	bool Ecrite(u64 a, u64 n) {   // fil du calcul
		if (!Libs::LibKernel::Memory::ReadFaults(a, n)) return false;
		{
			std::lock_guard l(m);
			auto& z   = zones[{a, n}];
			z.demande = Us();
			if (z.propres >= 3 && z.demande - z.controle <= 200000) return false;
			// [rapatrier] (Claude, 22/12) Une donnee fixe (la matrice des obstacles) peut avoir ete posee une seule fois par la carte :
			// personne ne la relit, elle restait donc "a la carte" toute la partie et la visibilite etait refusee a chaque image
			// (34 images/s au lieu de 44 face au chateau, un lancement sur trois environ). La faire revenir une fois, comme si
			// le jeu la lisait. Si la carte la reecrit a chaque image, 6 essais espaces puis plus rien.
			if (!rapatrier || n > 65536 || z.sales < 8 || z.essais >= 6 || z.demande - z.essai < 300000) return true;
			z.essais++;
			z.sales = 0;
			z.essai = z.demande;
		}
		const u64 t0 = Us();
		g_rendu->GetBufferCache().ReadMemory(a, n);
		const auto k = ++rapatries;
		if (k <= 24) std::fprintf(stderr, "[rapatrier] %llx+%llx revenu en %llu us\n", (unsigned long long)a, (unsigned long long)n, (unsigned long long)(Us() - t0));
		return true;   // servira quand le controle l'aura vu propre
	}
	void Controler() {   // fil d'execution seulement
		if (Us() - dernier < 4000 || !GuestGpu::IsGpuThread() || g_rendu == nullptr) return;
		std::lock_guard l(m);
		const u64 t = dernier = Us();
		for (auto i = zones.begin(); i != zones.end();) {
			if (t - i->second.demande > 1000000) { i = zones.erase(i); continue; }
			const bool sale     = g_rendu->GetBufferCache().HasGpuDirtyBytes(i->first.first, i->first.second) || g_rendu->GetTextureCache().IsRegionGpuModified(i->first.first, i->first.second);
			i->second.propres   = sale ? 0 : i->second.propres + 1;
			i->second.sales     = sale ? i->second.sales + 1 : 0;
			i->second.controle  = t;
			sales += sale ? 1 : 0;
			++i;
		}
		controles++;
		nombre = zones.size();
	}
	std::atomic<u64> controles {0}, sales {0}, nombre {0};

private:
	struct Zone { u64 demande = 0, controle = 0, propres = 0, sales = 0, essais = 0, essai = 0; };
	const bool                          rapatrier = [] { const char* v = std::getenv("ARCHSTONE_VIS_RAPATRIER"); return v == nullptr || v[0] != '0'; }();
	std::atomic<u64>                    rapatries {0};
	std::mutex                          m;
	std::map<std::pair<u64, u64>, Zone> zones;
	u64                                 dernier = 0;
};
inline Voisins g_voisins;

class Lien {
public:
	static Lien& Get() { static Lien* l = new Lien; return *l; }   // jamais detruit : ses fils vivent jusqu'a la fin

	// Fil du jeu, avant la mise en file de chaque envoi graphique.
	void Soumission(RenderContext& rendu, std::span<const u32> cmd, int mode) {
		std::lock_guard l(m);
		if (!pret) {
			pret    = true;
			g_rendu = &rendu;
			moteur.env.direct = [](u64 a, u64 n) { return static_cast<const u8*>(Libs::LibKernel::Memory::TryGetBackingPointer(a, n)); };
			moteur.env.brut   = [](u64 a, u64) { return reinterpret_cast<const u8*>(a); };
			moteur.env.copier = [](u64 a, void* d, u64 n) { return Libs::LibKernel::Memory::TryReadBacking(a, d, n); };
			moteur.env.carte  = [](u64 a, u64 n) { return g_voisins.Ecrite(a, n); };
			moteur.env.ecrire = &Ecrire;
			// [vis8-0117] Ecrire ne fait plus rien depuis [greffe2] : attendre avant lui ne protege rien. ARCHSTONE_VIS_ETIQUETTE=1 : comme avant.
			moteur.env.sans_attente = [] { const char* v = std::getenv("ARCHSTONE_VIS_ETIQUETTE"); return v == nullptr || v[0] != '1'; }();
			moteur.env.fil    = [](int) { SetThreadPriority(GetCurrentThread(), 1); };
			moteur.apres      = [this](const PTravail& t) { Apres(t); };
			analyse = std::make_unique<VisCpu::Analyse>(moteur.env);
			moteur.Demarrer();
			std::fprintf(stderr, "[vis-cpu] demarre, mode=%d\n", mode);
			std::fflush(stderr);
		}
		if (attend != nullptr) {
			const u64 a = VisCpu::Analyse::Etiquette(cmd, attend->attentes_a);
			attend->t_vue.store(Us(), std::memory_order_relaxed);
			attend->etiquette.store(a != 0 ? a : 1, std::memory_order_release);
			g_etiquette.store(a, std::memory_order_release);
			attend.reset();
		}
		const u64 t0 = Us();
		auto      t  = analyse->Envoi(cmd);
		us_analyse += Us() - t0;
		if (t == nullptr) return;
		t->mode   = mode == 4 ? 2 : mode;
		t->tolere = mode == 4;
		t->numero = ++numero;
		g_dernier.store(numero, std::memory_order_release);   // [decal]
		t->t_envoi.store(Us(), std::memory_order_relaxed);
		g_champ.store(t->champs.front().adresse, std::memory_order_relaxed);
		g_profondeur.store(t->profondeurs.empty() ? 0 : t->profondeurs.front().adresse, std::memory_order_relaxed);
		{
			std::lock_guard l2(m_recents);
			recents[numero % recents.size()] = t;
		}
		attend = t;
		moteur.Confier(std::move(t));
	}

	// Fil qui lit les commandes : ce calcul est-il deja fait par le processeur ? Rend le travail, ou nullptr.
	PTravail Remplace(u64 table) {
		PTravail t;
		{
			std::lock_guard l(m_recents);
			for (const auto& r: recents) {
				if (r != nullptr && r->mode >= 2 && std::find(r->cles.begin(), r->cles.end(), table) != r->cles.end() && (t == nullptr || r->numero > t->numero)) t = r;
			}
		}
		if (t == nullptr) return nullptr;
		const u64 fin = Us() + 50000;
		while (t->etat.load(std::memory_order_acquire) == 0) {
			if (Us() > fin) { int z = 0; t->etat.compare_exchange_strong(z, 2); break; }
			GuestGpu::ServePendingCommands();
			for (int i = 0; i < 32; i++) _mm_pause();
		}
		return t->etat.load(std::memory_order_acquire) == 1 ? t : nullptr;
	}

	// Fil d'execution : les masques doivent etre ecrits avant tout ce qui suit dans l'image.
	static bool AttendreFin(const PTravail& t) {
		g_courant = t;   // [decal]
		t->passee.store(true, std::memory_order_release);
		const u64 t0 = Us();
		static const bool aide = [] { const char* v = std::getenv("ARCHSTONE_VIS_AIDER"); return v == nullptr || v[0] != '0'; }();
		while (!t->fini.load(std::memory_order_acquire)) {
			GuestGpu::ServePendingCommands();
			if (t->fini.load(std::memory_order_acquire)) break;
			if (aide && Get().moteur.Aider(t.get())) continue;   // [vis6-0114]
			for (int i = 0; i < 32; i++) _mm_pause();
			if (Us() - t0 > 2000000) { std::fprintf(stderr, "[vis-cpu] ALERTE calcul non fini apres 2 s\n"); std::fflush(stderr); return false; }
		}
		return true;
	}

	void EtiquetteEcrite(u64 a) {
		std::lock_guard l(m_recents);
		for (const auto& r: recents) {
			if (r != nullptr && r->numero + 2 > numero_vu && r->etiquette.load(std::memory_order_acquire) == a && r->t_carte.load(std::memory_order_relaxed) == 0) {
				r->t_carte.store(Us(), std::memory_order_relaxed);
			}
		}
	}

private:
	std::mutex                       m, m_recents;
	bool                             pret = false;
	VisCpu::Moteur                   moteur;
	std::unique_ptr<VisCpu::Analyse> analyse;
	PTravail                         attend, precedent;
	std::array<PTravail, 4>          recents;
	u64                              numero = 0, us_analyse = 0;
	std::atomic<u64>                 numero_vu {0};
	int                              mode_bilan = 0;
	struct Bilan {
		u64 images = 0, acceptes = 0, calcules = 0, us_calcul = 0, us_max = 0, etapes[5] {};
		u64 mots[6] {}, faux[6] {}, objets[6] {}, non_lus = 0, compares = 0, images_exactes = 0, images_jugees = 0;
		u64 avances = 0, attente = 0, avance = 0, signaux = 0, retard_signal = 0;
		std::map<std::string, u64> refus, notes;
		std::map<u64, std::pair<u64, u64>> lentes;   // etiquette la plus lente de chaque image : fois, duree
		u64 us_attente = 0;
		u64 t0 = 0;
		int exemples = 0;
	} b;

	// Fil principal du calcul, une fois les masques prets.
	void Apres(const PTravail& t) {
		numero_vu.store(t->numero, std::memory_order_relaxed);
		if (precedent != nullptr) Juger(*precedent);
		precedent = t;
	}
	void Juger(VisCpu::Travail& t) {
		if (b.images != 0 && t.mode != mode_bilan) Imprimer(mode_bilan);   // un bilan ne melange jamais deux modes
		mode_bilan = t.mode;
		b.images++;
		if (t.etat.load() != 1) {
			b.refus[t.refus.empty() ? "decision" : t.refus.substr(0, 60)]++;
		} else {
			for (const auto& s: t.notes) b.notes[s.substr(0, 60)]++;
			if (t.notes.empty()) b.acceptes++;   // en mode 1, une image notee aurait ete refusee en mode 2
			b.calcules++;
			const u64 d = t.t_fini - t.t_envoi;
			b.us_calcul += d; b.us_max = std::max(b.us_max, d);
			b.us_attente += t.us_attente;
			if (t.us_etiquette > 20) { auto& e = b.lentes[t.etiquette_lente]; e.first++; e.second += t.us_etiquette; }
			for (int i = 0; i < 5; i++) b.etapes[i] += t.etapes[static_cast<size_t>(i)];
			const u64 c = t.t_carte.load(), v = t.t_vue.load();
			if (c != 0 && v != 0 && c > v) {
				b.avances++; b.attente += c - v;
				const u64 p = std::max<u64>(t.t_signal != 0 ? t.t_signal.load() : t.t_fini.load(), v);
				b.avance += c > p ? c - p : 0;
			}
			if (t.t_signal != 0) { b.signaux++; b.retard_signal += t.t_signal - t.t_envoi; }
			if (t.mode == 1) Comparer(t);
			if (t.mode == 1 && g_mode.load(std::memory_order_relaxed) == 5) Decider();
		}
		if (b.t0 == 0) b.t0 = Us();
		if (Us() - b.t0 > 5000000) Imprimer(t.mode);
	}
	void Decider() {   // [greffe2] automatique
		const u64 bonnes = g_auto_bonnes.load(), fausses = g_auto_fausses.load();
		if (bonnes + fausses < 200) return;
		const bool bon = fausses * 100 <= bonnes;
		std::fprintf(stderr, "[vis-cpu] automatique : %llu images identiques a la carte, %llu differentes : %s\n", (unsigned long long)bonnes, (unsigned long long)fausses, bon ? "ALLUME" : "ETEINT");
		Regler(bon ? 2 : 0);
	}
	void Comparer(const VisCpu::Travail& t) {
		u64 faux = 0, vus = 0;
		for (const auto& s: t.sorties) {
			const auto n = u64 {s.mots} * 4u;
			if (n == 0) continue;
			const auto* o = Libs::LibKernel::Memory::ReadFaults(s.a, n) ? nullptr : moteur.env.direct(s.a, n);
			if (o == nullptr) { b.non_lus++; continue; }
			b.compares++; vus++;
			b.mots[s.genre] += s.mots;
			for (u32 i = 0; i < s.mots; i++) {
				u32 w;
				std::memcpy(&w, o + 4ull * i, 4);
				if (w == s.v[i]) continue;
				if (b.exemples < 6) {   // de quoi comprendre un ecart sans refaire une partie
					b.exemples++;
					std::fprintf(stderr, "[vis-cpu-ecart] image %llu genre %d tampon %zu/%zu %llx+%u mot %u : carte %08x processeur %08x\n", (unsigned long long)t.numero, static_cast<int>(s.genre),
					             static_cast<size_t>(&s - t.sorties.data()), t.sorties.size(), (unsigned long long)s.a, s.mots, i, w, s.v[i]);
				}
				faux++; b.faux[s.genre]++; b.objets[s.genre] += static_cast<u64>(__builtin_popcount(w ^ s.v[i]));
			}
		}
		if (vus != 0 && t.notes.empty()) (faux == 0 ? g_auto_bonnes : g_auto_fausses).fetch_add(1);
		if (vus != 0) { b.images_jugees++; b.images_exactes += faux == 0 ? 1 : 0; }
	}
	void Imprimer(int mode) {
		const auto n = std::max<u64>(b.calcules, 1), k = std::max<u64>(b.avances, 1);
		u64        an = 0;
		{ std::lock_guard l(m); an = std::exchange(us_analyse, 0); }
		std::fprintf(stderr, "[vis-cpu] mode=%d images=%llu acceptees=%llu | envoi->pret %llu us (max %llu) [prep %llu niveau %llu tri %llu champ %llu prof %llu] analyse %llu us/img | attente du jeu %llu us, avance possible %llu us (%llu img) | signaux %llu a +%llu us | ecritures lentes %llu\n",
		             mode, (unsigned long long)b.images, (unsigned long long)b.acceptes, (unsigned long long)(b.us_calcul / n), (unsigned long long)b.us_max,
		             (unsigned long long)(b.etapes[0] / n), (unsigned long long)(b.etapes[1] / n), (unsigned long long)(b.etapes[2] / n), (unsigned long long)(b.etapes[3] / n), (unsigned long long)(b.etapes[4] / n),
		             (unsigned long long)(an / std::max<u64>(b.images, 1)), (unsigned long long)(b.attente / k), (unsigned long long)(b.avance / k), (unsigned long long)b.avances,
		             (unsigned long long)b.signaux, (unsigned long long)(b.retard_signal / std::max<u64>(b.signaux, 1)), (unsigned long long)g_ecritures_lentes.exchange(0));
		if (b.compares != 0 || b.non_lus != 0) {
			std::fprintf(stderr, "[vis-cpu-juge] images exactes %llu/%llu, tampons compares %llu non lus %llu", (unsigned long long)b.images_exactes, (unsigned long long)b.images_jugees, (unsigned long long)b.compares, (unsigned long long)b.non_lus);
			static constexpr const char* kNoms[6] = {"champ-plein", "champ-fondu", "prof-tous", "prof-pleins", "prof-fondu", "prof-ancien"};
			for (int i = 0; i < 6; i++) std::fprintf(stderr, " | %s %llu mots %llu faux %llu objets", kNoms[i], (unsigned long long)b.mots[i], (unsigned long long)b.faux[i], (unsigned long long)b.objets[i]);
			std::fputc('\n', stderr);
		}
		if (g_voisins.nombre != 0) std::fprintf(stderr, "[vis-cpu-voisins] zones %llu controles %llu ecrites %llu\n", (unsigned long long)g_voisins.nombre, (unsigned long long)g_voisins.controles.exchange(0), (unsigned long long)g_voisins.sales.exchange(0));
		std::fprintf(stderr, "[vis-cpu-attente] masques prets, etiquettes attendues encore %llu us/img", (unsigned long long)(b.us_attente / n));
		for (const auto& [a, e]: b.lentes) std::fprintf(stderr, " | %llx %llu fois %llu us", (unsigned long long)a, (unsigned long long)e.first, (unsigned long long)(e.second / std::max<u64>(e.first, 1)));
		std::fputc('\n', stderr);
		int lignes = 0;
		for (const auto& [r, c]: b.notes) if (lignes++ < 12) std::fprintf(stderr, "[vis-cpu-note] %llu x %s\n", (unsigned long long)c, r.c_str());
		for (const auto& [r, c]: b.refus) std::fprintf(stderr, "[vis-cpu-refus] %llu x %s\n", (unsigned long long)c, r.c_str());
		std::fflush(stderr);
		b    = {};
		b.t0 = Us();
	}
};

inline void Soumission(RenderContext& r, std::span<const u32> cmd) {
	if (const int mode = g_mode.load(std::memory_order_relaxed); mode != 0) Lien::Get().Soumission(r, cmd, mode == 5 ? 1 : mode);
}
inline PTravail Remplace(u64 cs, const u32* ud) {
	if (g_mode.load(std::memory_order_relaxed) < 2 || cs == 0) return nullptr;
	if (cs != g_champ.load(std::memory_order_relaxed) && cs != g_profondeur.load(std::memory_order_relaxed)) return nullptr;
	return Lien::Get().Remplace(VisCpu::Ptr(ud + 12));
}
inline void EtiquetteEcrite(u64 a) {
	if (g_mode.load(std::memory_order_relaxed) == 0) return;
	if (a != 0 && a == g_etiquette.load(std::memory_order_acquire)) Lien::Get().EtiquetteEcrite(a);
}

}   // namespace Libs::Graphics::VisLien
