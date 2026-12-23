#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TISSELECTEUR_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TISSELECTEUR_H_
// [tisse] Etape 2 : le lecteur en avance. « the weave » relit les commandes du jeu sur un fil a part ; chez nous le fil Resolve voit deja passer
// chaque operation decodee, avec la photo de ses registres, avant le fil d'execution. Il coupe donc les paquets au passage.
//
// Un paquet = des dessins qui se suivent sans rien entre eux, DessinsMin a DessinsMax. Toute autre operation le ferme et finit la suite.
// Le paquet COPIE les registres : la photo d'une operation est reutilisee des qu'elle est executee, or une aide en retard lit encore.
#include "graphics/host_gpu/renderer/tissePaquets.h"

namespace Libs::Graphics::Tisse {

struct Rien {};

template <typename Contexte, typename Config, typename Shaders, typename Arguments, typename Resultat = Rien>
struct Suite {
	struct Dessin {
		uint32_t  contexte = 0, config = 0, shaders = 0;   // rangs dans les copies
		uint64_t  contexte_id = 0, config_id = 0;
		Arguments arguments {};
	};
	std::vector<Contexte> contextes;
	std::vector<Config>   configs;
	std::vector<Shaders>  shaders;
	std::vector<uint32_t> decalages;   // listes recopiees de la memoire du jeu (Arguments y garde un rang)
	std::vector<Dessin>   dessins;
	Resultat              resultat {};   // a l'aide ; ses tableaux prennent leur taille AVANT le premier dessin fini (le fil d'execution lit pendant qu'elle ecrit la suite)
	void Vider() noexcept {
		contextes.clear();
		configs.clear();
		shaders.clear();
		decalages.clear();
		dessins.clear();
	}
};

// Fil Resolve seulement.
template <typename Contexte, typename Config, typename Shaders, typename Arguments, typename Resultat = Rien>
class Lecteur {
public:
	using Charge  = Suite<Contexte, Config, Shaders, Arguments, Resultat>;
	using Atelier = Paquets<Charge>;
	// 64 par defaut : la file resolue tient 256 operations, un paquet doit etre publie bien avant que le fil d'execution y arrive (modele.py).
	// Les photos tournent sur 512 cases au moins : sous 512 dessins, une meme adresse dans un paquet est bien la meme photo.
	static constexpr uint32_t DessinsMin = 8, DessinsLimite = 256;

	explicit Lecteur(Atelier& atelier, uint32_t dessins_max = 64): m_atelier(atelier), m_max(std::clamp(dessins_max, DessinsMin, DessinsLimite)) {}

	struct Photo {
		const Contexte* contexte = nullptr;
		const Config*   config   = nullptr;
		const Shaders*  shaders  = nullptr;
		uint64_t        contexte_id = 0, config_id = 0;
	};
	// Un dessin qu'une aide saurait faire, AVANT que le fil d'execution puisse le voir (sa photo est encore a nous). Faux : aucun paquet possible.
	bool Ajouter(uint64_t sequence, const Photo& photo, const Arguments& arguments, std::span<const uint32_t> liste = {}) {
		if (m_paquet != nullptr && (m_paquet->nombre >= m_max || m_paquet->premiere + m_paquet->nombre != sequence)) { Fermer(); }
		if (m_paquet == nullptr) {
			m_paquet = m_atelier.Commencer();
			if (m_paquet == nullptr) { return false; }
			m_paquet->premiere = sequence;
			m_paquet->suite    = m_suite;
			m_paquet->charge.Vider();
			m_vue = {};
		}
		auto& c = m_paquet->charge;
		if (m_vue.contexte != photo.contexte || m_vue.contexte_id != photo.contexte_id) { c.contextes.push_back(*photo.contexte); }
		if (m_vue.config != photo.config || m_vue.config_id != photo.config_id) { c.configs.push_back(*photo.config); }
		if (m_vue.shaders != photo.shaders) { c.shaders.push_back(*photo.shaders); }
		m_vue = photo;
		m_suivie = true;
		auto& d = c.dessins.emplace_back();
		d = {static_cast<uint32_t>(c.contextes.size() - 1), static_cast<uint32_t>(c.configs.size() - 1), static_cast<uint32_t>(c.shaders.size() - 1),
		     photo.contexte_id, photo.config_id, arguments};
		if (!liste.empty()) {
			d.arguments.liste = static_cast<uint32_t>(c.decalages.size());
			c.decalages.insert(c.decalages.end(), liste.begin(), liste.end());
		}
		m_paquet->nombre++;
		return true;
	}
	// Plus rien a lire pour l'instant : un paquet deja assez long part sans attendre, un court reste ouvert.
	void Pousser() {
		if (m_paquet != nullptr && m_paquet->nombre >= DessinsMin) { Fermer(); }
	}
	// Avant toute operation qui n'est pas un dessin d'aide.
	void Couper() {
		Fermer();
		if (m_suivie) { m_suite++; }
		m_suivie = false;
	}
	// Meme suite, autre paquet : ce dessin-la doit commencer un paquet.
	void Fermer() {
		if (m_paquet == nullptr) { return; }
		auto& p = *std::exchange(m_paquet, nullptr);
		if (p.nombre < DessinsMin) {
			m_atelier.Abandonner(p);
		} else {
			m_atelier.Publier(p);
		}
	}

private:
	Atelier&                  m_atelier;
	const uint32_t            m_max;
	typename Atelier::Paquet* m_paquet = nullptr;
	Photo                     m_vue {};
	uint64_t                  m_suite  = 1;
	bool                      m_suivie = false;
};

}   // namespace Libs::Graphics::Tisse
#endif
