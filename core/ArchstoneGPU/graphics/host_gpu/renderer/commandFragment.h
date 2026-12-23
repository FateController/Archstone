#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDFRAGMENT_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDFRAGMENT_H_
// [tisse] Etape 1 du partage des dessins : une aide enregistre ses commandes dans son propre carnet, le fil d'execution en colle ensuite
// des morceaux, dans l'ordre, dans le flux principal. Meme principe que « the weave » de ArchGPU-DSW (GPL-2, tresse-2212/WEAVE.md) ; chez nous
// le flux est deja un carnet relu par le fil d'enregistrement, donc coller = une seule entree qui relit le morceau.
//
// Regles : l'aide ecrit seule jusqu'a Fermer(), puis plus personne n'ecrit. Un morceau peut etre colle en plusieurs parties. Le carnet
// revient a sa reserve quand le createur l'a lache ET que toutes ses parties ont ete relues.
#include "graphics/host_gpu/renderer/commandRecorder.h"

#include <atomic>
#include <mutex>

namespace Libs::Graphics {

class CommandFragment {
public:
	struct Repere {
		uint32_t morceau = 0, octet = 0;
		bool operator==(const Repere&) const = default;
	};
	class Reserve;

	[[nodiscard]] CommandStream* Flux() noexcept { return &m_flux; }
	[[nodiscard]] Repere Ici() const noexcept {
		const auto& c = m_flux.Morceaux();
		return c.empty() ? Repere {} : Repere {static_cast<uint32_t>(c.size() - 1), static_cast<uint32_t>(c.back()->used)};
	}
	void Fermer() noexcept;                                              // l'aide a fini
	void Coller(CommandStream& cible, Repere debut, Repere fin);         // fil d'execution, apres Fermer
	void Lacher() noexcept { Rendre(); }                                 // le createur n'en a plus besoin

private:
	friend class Reserve;
	explicit CommandFragment(Reserve* reserve) noexcept: m_reserve(reserve) {}
	void Relire(vk::CommandBuffer commande, Repere debut, Repere fin) const;
	void Rendre() noexcept;

	CommandStream         m_flux;
	Reserve*              m_reserve = nullptr;
	std::atomic<uint32_t> m_tenus {1};
	bool                  m_ferme = false;
};

class CommandFragment::Reserve {
public:
	~Reserve();
	[[nodiscard]] CommandFragment* Prendre();
	[[nodiscard]] size_t Crees() const noexcept { return m_crees; }

private:
	friend class CommandFragment;
	std::mutex                    m_verrou;
	std::vector<CommandFragment*> m_libres;
	size_t                        m_crees = 0;
};

}   // namespace Libs::Graphics
#endif
