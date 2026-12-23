#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_GENADAPTATIVE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_GENADAPTATIVE_H_
// [gen-adapt] (Fate, 22/12 18h58 puis 21h00) Le joueur choisit sa limite d'images ; la generation ajoute ce qui MANQUE au jeu pour s'en
// approcher. REGLE DE FATE : jamais de limite posee sur les vraies images pour faire de la place aux images generees. Le jeu ne suit que
// la limite du joueur elle-meme. Multiplicateur 1 = rien de genere. Aucune dependance : essaye hors jeu par test-gen-adaptative.cpp.
#include <algorithm>
#include <array>

namespace Libs::Graphics::ImageGen {

class Adaptatif {
public:
	// `libre` : vraies images par seconde. `cible` : images affichees voulues. Appele toutes les 0,5 s ; `maintenant` en secondes.
	int Decider(double libre, double cible, int max, double maintenant) {
		max = std::clamp(max, 1, 6);
		if (libre <= 1.0 || cible <= 1.0) { return m_n = std::min(m_n, max); }
		if (m_cible != cible || m_max != max) {   // nouveau reglage : on oublie les refus
			m_cible = cible;
			m_max   = max;
			m_refus.fill(0.0);
			m_repos = Repos;
			m_essai = m_vote = 0;
			m_n     = std::min(m_n, max);
		}
		if (m_essai != 0) {   // un niveau vient de monter : combien de vraies images coute-t-il ?
			if (++m_attente > 1) { m_somme += libre; }   // la premiere mesure melange encore les deux niveaux
			if (m_attente < 4) { return m_n; }
			libre = m_somme / 3.0;
			if (libre < m_avant * Reste) {   // trop cher : retour, et on n'y revient que de plus en plus rarement
				m_repos      = std::min(m_repos * 2.0, 720.0);
				m_refus[m_n] = maintenant + m_repos;
				m_n          = m_essai;
			}
			m_lisse = 0.0;
			m_essai = m_vote = 0;
			return m_n;
		}
		m_lisse = m_lisse <= 0.0 || libre < m_lisse * 0.8 || libre > m_lisse * 1.25 ? libre : m_lisse * 0.6 + libre * 0.4;
		const double affiche = m_lisse * m_n;
		const bool   monter  = m_n < max && affiche < cible * 0.85 && m_lisse * (m_n + 1) <= cible * 1.15 && m_refus[m_n + 1] <= maintenant;
		const bool   baisser = m_n > 1 && affiche > cible * 1.22;
		const int    sens    = monter ? 1 : baisser ? -1 : 0;
		if (sens == 0) { m_vote = 0; return m_n; }
		m_vote = m_vote * sens > 0 ? m_vote + sens : sens;
		// Baisser vite : trop d'images generees ne sert a rien. Monter doucement : un chargement ou un creux ne compte pas.
		if (m_vote * sens < (sens > 0 ? 4 : 2)) { return m_n; }
		m_vote = 0;
		if (sens < 0) {
			m_lisse = 0.0;
			return --m_n;
		}
		m_essai   = m_n;
		m_avant   = m_lisse;
		m_attente = 0;
		m_somme   = 0.0;
		return ++m_n;   // un niveau a la fois
	}
	[[nodiscard]] int Actuel() const { return m_n; }

private:
	static constexpr double Reste = 0.80, Repos = 22.5;
	std::array<double, 8> m_refus {};
	double m_cible = 0.0, m_avant = 0.0, m_repos = Repos, m_lisse = 0.0, m_somme = 0.0;
	int    m_n = 1, m_max = 0, m_essai = 0, m_attente = 0, m_vote = 0;
};

}   // namespace Libs::Graphics::ImageGen
#endif
