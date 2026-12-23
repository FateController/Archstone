#ifndef GRAPHICS_GUEST_GPU_TISSELIEN_H
#define GRAPHICS_GUEST_GPU_TISSELIEN_H
// [tisse] Branchement (inclus par graphicsRun.cpp). Le fil Resolve coupe les paquets, les aides font les vrais dessins dans leur carnet
// (renderer/tisse.inc), le fil d'execution colle ce qui est encore bon et fait normalement tout le reste.
// tisse=0 (defaut) : eteint. tisse=1 : colle. tisse=2 : comparaison, le fil d'execution fait TOUS ses dessins et compare ceux des aides.
#include "graphics/host_gpu/renderer/tisseLecteur.h"

#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::TisseLien {

struct Arguments {
	uint64_t      index_base = 0, index_bytes = 0;
	uint64_t      adresse = 0;                    // premier argument, ou base des decalages
	int32_t       decalages = -1, base_vertex = 0;
	uint32_t      index_count = 0, instance_count = 0;
	uint32_t      commandes = 0, pas = 0;         // 0 commande : dessin direct
	uint32_t      liste = 0;
	bool          index32 = false, par_liste = false;
};
struct Resultat {
	std::shared_ptr<RenderExecutor::TisseCarnet> carnet;
};
using Fil     = Tisse::Lecteur<HW::Context, HW::UserConfig, HW::Shader, Arguments, Resultat>;
using Atelier = Fil::Atelier;

constexpr uint32_t DessinsParPaquet = 16;   // une suite de 84 dessins occupe alors toutes les aides en meme temps
constexpr uint32_t SuiteMin         = 24;   // plus court : ouvrir une zone couterait plus que le gain
constexpr int64_t  PatienceNs       = 300'000;

inline std::atomic<int> g_mode {0};
inline void Regler(int mode) {
	mode = std::clamp(mode, 0, 2);
	RenderExecutor::s_tisse_mode.store(mode, std::memory_order_relaxed);
	if (g_mode.exchange(mode, std::memory_order_relaxed) != mode) {
		std::fprintf(stderr, "[tisse] mode=%d\n", mode);
		std::fflush(stderr);
	}
}

struct Moteur {
	RenderExecutor& executor;
	RenderContext&  contexte;
	Tisse::Zone     zone;
	Atelier         atelier;
	Fil             lecteur {atelier, DessinsParPaquet};   // fil Resolve seulement
	// fil Resolve
	bool     indirect_vu  = false;
	uint64_t indirect_seq = 0, envoi = 0;
	// fil d'execution
	bool     suspendu = false;
	uint32_t a_sauter = 0;
	uint32_t moi = 0;          // rang du fil d'execution quand il fait un paquet lui-meme (apres ceux des aides)
	uint64_t faits_ici = 0;
	uint64_t suite = 0, suite_longue = 0, suite_perdue = 0;
	uint64_t dessins = 0, colles = 0, collages = 0, sans_paquet = 0, courtes = 0, encore = 0, perdus = 0, trous = 0, refuses = 0, zones = 0, bilan = 0;
	int64_t  ns_colle = 0, ns_attente = 0;
	Moteur(RenderExecutor& e, RenderContext& c): executor(e), contexte(c) {}
};
inline std::atomic<Moteur*> g_moteur {nullptr};   // cree par le fil d'execution, jamais detruit (le fil Resolve le lit)

// --- fil Resolve ---
inline bool Decrire(Moteur& m, const GpuOperation& op, RenderExecutor::TresseDessin& d, Arguments& a, std::array<uint32_t, 64>& liste) {
	if (!TresseDecrire(op, d) || op.processor->IsAsyncComputeQueue()) return false;
	a.decalages = d.decalages;
	if (op.kind == GpuOperationKind::DrawIndirect) {
		const auto& i = op.draw_indirect;
		a.index_base  = i.index_base;
		a.index32     = i.index_type != 0;
		a.index_bytes = uint64_t {i.index_buffer_size} * (a.index32 ? 4u : 2u);
		a.commandes   = i.max_count;   // 1 a 64, verifie par TresseDecrire
		a.pas         = i.stride;
		if (i.run_offsets != nullptr) {
			a.par_liste = true;
			a.adresse   = i.args_base;
			for (uint32_t n = 0; n < a.commandes; n++) { liste[n] = i.run_offsets[5 * n]; }
		} else {
			a.adresse = i.args_base + i.data_offset;
		}
		return true;
	}
	const auto& i    = op.draw_index;
	a.index_base     = reinterpret_cast<uint64_t>(i.index_addr);
	a.index32        = i.index_type_and_size != 0;
	a.index_bytes    = uint64_t {i.index_count} * (a.index32 ? 4u : 2u);
	a.index_count    = i.index_count;
	a.base_vertex    = i.base_vertex;
	a.instance_count = i.instance_count;
	if (a.instance_count == 0) {   // comme ResolveNumInstances ; apres un indirect du meme reglage, seul le fil d'execution peut le lire
		if (m.indirect_vu && m.indirect_seq == op.num_instances.sequence) return false;
		a.instance_count = op.num_instances.value;
	}
	return a.instance_count != 0;
}
inline void Lire(const GpuOperation& op) {
	auto* m = g_moteur.load(std::memory_order_acquire);
	if (m == nullptr) { return; }
	const bool dessin = op.kind == GpuOperationKind::DrawIndex || op.kind == GpuOperationKind::DrawIndirect || op.kind == GpuOperationKind::DrawAuto;
	RenderExecutor::TresseDessin d;
	Arguments                    a;
	std::array<uint32_t, 64>     liste;
	const bool pris = g_mode.load(std::memory_order_relaxed) != 0 && dessin && Decrire(*m, op, d, a, liste);
	if (op.kind == GpuOperationKind::DrawIndirect) {
		m->indirect_vu  = true;
		m->indirect_seq = op.num_instances.sequence;
	}
	if (!pris) {
		dessin ? m->lecteur.Fermer() : m->lecteur.Couper();
		return;
	}
	if (op.after_wait || op.guest_sync || op.submit_id != m->envoi) { m->lecteur.Fermer(); }   // ce dessin a des effets a lui : il commence un paquet
	m->envoi = op.submit_id;
	m->lecteur.Ajouter(op.sequence, {d.contexte, d.config, d.shaders, d.contexte_id, d.config_id}, a, {liste.data(), a.par_liste ? a.commandes : 0u});
}
inline void PlusRien() {
	if (auto* m = g_moteur.load(std::memory_order_acquire); m != nullptr) { m->lecteur.Pousser(); }
}

// --- aides ---
inline void Faire(Moteur& m, uint32_t aide, Atelier::Paquet& p) {
	auto& c = p.charge;
	auto& r = c.resultat;
	const struct Lecture {   // le fil d'execution passe aussi par ici : il reprend sa lecture normale en sortant
		Lecture() { BufferCache::s_tisse_aide = RenderExecutor::TissePlus(1); }
		~Lecture() { BufferCache::s_tisse_aide = false; }
	} lecture;
	if (r.carnet == nullptr) { r.carnet = RenderExecutor::TisseNouveauCarnet(); }
	m.executor.TisseCommencer(aide, *r.carnet, p.nombre, p.suite, g_mode.load(std::memory_order_relaxed) == 2);
	std::array<uint64_t, 64> adresses;
	for (uint32_t i = 0; i < p.nombre; i++) {
		const auto& d = c.dessins[i];
		const auto& a = d.arguments;
		for (uint32_t n = 0; n < a.commandes; n++) { adresses[n] = a.adresse + (a.par_liste ? uint64_t {c.decalages[a.liste + n]} : uint64_t {n} * a.pas); }
		const RenderExecutor::TisseDemande demande {.contexte = &c.contextes[d.contexte], .config = &c.configs[d.config], .shaders = &c.shaders[d.shaders],
		                                            .contexte_id = d.contexte_id, .config_id = d.config_id, .decalages = a.decalages,
		                                            .index_base = a.index_base, .index_bytes = a.index_bytes,
		                                            .index_type = a.index32 ? vk::IndexType::eUint32 : vk::IndexType::eUint16,
		                                            .commandes = {adresses.data(), a.commandes}, .index_count = a.index_count,
		                                            .instance_count = a.instance_count, .base_vertex = a.base_vertex};
		if (!m.zone.Entrer(aide, p.suite, p.lache)) {
			p.perdu.store(true, std::memory_order_release);
			break;
		}
		(void)m.executor.TisseUn(aide, *r.carnet, i, demande);
		m.zone.Sortir(aide);
	}
	m.executor.TisseFinir(*r.carnet);
	if (!p.perdu.load(std::memory_order_relaxed)) { p.avance.store(p.nombre, std::memory_order_release); }
}

// --- fil d'execution ---
[[nodiscard]] inline int64_t Ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
inline void Bilan(Moteur& m) {   // zone fermee
	const auto maintenant = static_cast<uint64_t>(Ns() / 1'000'000);
	if (maintenant - m.bilan < 5000) { return; }
	m.bilan      = maintenant;
	const auto b = m.atelier.Bilan();
	std::fprintf(stderr, "[tisse] mode=%d dessins=%llu colles=%llu en %llu morceaux, %.2f us par dessin colle ; attente %.1f ms, zones=%llu | sans-paquet=%llu courtes=%llu pas-encore=%llu perdus=%llu trous=%llu refuses=%llu ici=%llu | paquets=%llu courts=%llu sans-case=%llu sautes=%llu | %s\n",
	             g_mode.load(std::memory_order_relaxed), (unsigned long long)m.dessins, (unsigned long long)m.colles, (unsigned long long)m.collages,
	             m.colles != 0 ? static_cast<double>(m.ns_colle) / 1000.0 / static_cast<double>(m.colles) : 0.0, static_cast<double>(m.ns_attente) / 1e6,
	             (unsigned long long)m.zones, (unsigned long long)m.sans_paquet, (unsigned long long)m.courtes, (unsigned long long)m.encore,
	             (unsigned long long)m.perdus, (unsigned long long)m.trous, (unsigned long long)m.refuses, (unsigned long long)m.faits_ici, (unsigned long long)b.publies,
	             (unsigned long long)b.abandons, (unsigned long long)b.sans_case, (unsigned long long)b.sautes, m.executor.TisseBilan().c_str());
	std::fflush(stderr);
	m.dessins = m.colles = m.collages = m.zones = m.sans_paquet = m.courtes = m.encore = m.perdus = m.trous = m.refuses = m.faits_ici = 0;
	m.ns_colle = m.ns_attente = 0;
}
// La zone tient aussi le verrou du rendu : la fenetre et la presentation le prennent, et TableXprTry le tenait pendant chaque dessin.
inline void Fermer(Moteur& m) {
	if (m.zone.Ouverte() == 0) { return; }
	m.zone.Fermer();
	m.contexte.GetMutex().Unlock();
}
// Avant tout travail du fil d'execution qui n'est ni un dessin d'aide ni une attente de paquet.
inline void Fermer() {
	if (auto* m = g_moteur.load(std::memory_order_relaxed); m != nullptr) { Fermer(*m); }
}
inline void Demarrer(RenderContext& contexte) {
	static uint32_t essais = 0;
	if (essais > 2000) { return; }
	++essais;
	auto&       executor = contexte.GetRenderExecutor();
	if (!executor.TableDrewDraws()) { return; }
	const char* v      = std::getenv("ARCHSTONE_TISSE_FILS");
	const auto  coeurs = std::max(1u, std::thread::hardware_concurrency());
	const auto  aides  = v != nullptr ? static_cast<uint32_t>(std::clamp(std::atoi(v), 0, static_cast<int>(Tisse::AidesMax))) : (coeurs >= 16 ? 5u : coeurs >= 12 ? 3u : coeurs >= 8 ? 1u : 0u);
	essais             = 2001;
	auto* m            = new Moteur {executor, contexte};
	Atelier::Corps corps;
	corps.faire   = [m](uint32_t aide, Atelier::Paquet& p) { Faire(*m, aide, p); };
	corps.rendre  = [m](Atelier::Paquet& p) { if (p.charge.resultat.carnet != nullptr) { m->executor.TisseRendre(*p.charge.resultat.carnet); } };
	corps.secouer = [m] { m->zone.Secouer(); };
	m->moi = aides;
	const bool marche = aides != 0 && aides < Tisse::AidesMax && executor.TisseDemarrer(aides + 1) && m->atelier.Demarrer(aides, std::move(corps));
	std::fprintf(stderr, "[tisse] %u aides, marche=%d\n", aides, int(marche));
	std::fflush(stderr);
	if (marche) { g_moteur.store(m, std::memory_order_release); }   // (sinon rien d'autre : quelques octets perdus, une seule fois)
}
// Vrai : l'operation est deja faite. Faux : la faire normalement, zone fermee.
inline bool Avant(RenderContext& contexte, const GpuOperation& op) {
	const int mode = g_mode.load(std::memory_order_relaxed);
	auto*     m    = g_moteur.load(std::memory_order_relaxed);
	if (m == nullptr) {
		if (mode != 0 && op.kind == GpuOperationKind::DrawIndirect) { Demarrer(contexte); }
		return false;
	}
	if (m->a_sauter != 0) {   // colle avec le premier dessin de son morceau
		m->a_sauter--;
		op.processor->TisseSauter(op);
		return true;
	}
	if ((mode == 0) != m->suspendu) {
		Fermer(*m);
		m->suspendu = mode == 0;
		m->suspendu ? m->atelier.Suspendre() : m->atelier.Reprendre();
	}
	const auto normal = [&](uint64_t& compte) { ++compte; Fermer(*m); return false; };
	if (m->suspendu || (op.kind != GpuOperationKind::DrawIndex && op.kind != GpuOperationKind::DrawIndirect)) {
		Fermer(*m);
		return false;
	}
	if ((++m->dessins & 0x3ffu) == 0) { Fermer(*m); Bilan(*m); }
	uint32_t rang = 0;
	auto*    p    = m->atelier.Trouver(op.sequence, rang);
	if (p == nullptr) { return normal(m->sans_paquet); }
	if (p->suite == m->suite_perdue) { return normal(m->encore); }   // les aides n'ont pas suivi : une seule attente par suite
	if (m->zone.Ouverte() != p->suite) {
		Fermer(*m);
		if (m->suite_longue != p->suite) {
			if (m->atelier.Longueur(p->suite, SuiteMin) < SuiteMin) { return normal(m->courtes); }
			m->suite_longue = p->suite;
		}
		if (std::exchange(m->suite, p->suite) != p->suite) { m->executor.TisseSuite(); }
		m->contexte.GetMutex().Lock();
		m->zone.Ouvrir(p->suite);
		m->zones++;
	}
	const auto debut   = Ns();
	auto       reponse = m->atelier.Attendre(*p, 0);
	while (reponse == Atelier::Reponse::PasEncore && RenderExecutor::TissePlus(16) && m->atelier.Prendre(p->suite, m->moi)) {
		m->faits_ici++;
		reponse = m->atelier.Attendre(*p, 0);
	}
	if (reponse == Atelier::Reponse::PasEncore) { reponse = m->atelier.Attendre(*p, PatienceNs); }
	const auto pret    = Ns();
	m->ns_attente += pret - debut;
	if (reponse == Atelier::Reponse::PasEncore) {
		m->suite_perdue = p->suite;
		return normal(m->encore);
	}
	if (reponse != Atelier::Reponse::Pret) {
		m->atelier.PasserAvant(p->numero.load(std::memory_order_relaxed) + 1);
		return normal(m->perdus);
	}
	auto& carnet = *p->charge.resultat.carnet;
	if (mode == 2) {
		Fermer(*m);
		m->executor.TisseDemander(carnet, rang);
		return false;
	}
	uint32_t   nombre  = 0;
	const auto morceau = m->executor.TisseMorceau(carnet, rang, nombre);
	if (morceau == UINT32_MAX) { return normal(m->trous); }
	if (!op.processor->TisseColler(op, carnet, morceau)) { return normal(m->refuses); }
	m->ns_colle += Ns() - pret;
	m->collages++;
	m->colles += nombre;
	m->a_sauter = nombre - 1;
	return true;
}
// Fin du fil d'execution : le fil Resolve a deja fini.
inline void Finir() {
	if (auto* m = g_moteur.load(std::memory_order_acquire); m != nullptr) {
		Fermer(*m);
		m->atelier.Arreter();
	}
}

}   // namespace Libs::Graphics::TisseLien
#endif
