#include "graphics/host_gpu/renderer/commandFragment.h"

#include <immintrin.h>

namespace Libs::Graphics {

void CommandFragment::Fermer() noexcept {
	m_flux.InvalidateCompute();
	_mm_sfence();
	m_ferme = true;
}

void CommandFragment::Coller(CommandStream& cible, Repere debut, Repere fin) {
	EXIT_IF(!m_ferme);
	if (debut == fin) { return; }
	m_tenus.fetch_add(1, std::memory_order_relaxed);
	cible.InvalidateCompute();
	cible.Record([this, debut, fin](vk::CommandBuffer commande) {
		Relire(commande, debut, fin);
		const_cast<CommandFragment*>(this)->Rendre();
	});
}

void CommandFragment::Relire(vk::CommandBuffer commande, Repere debut, Repere fin) const {
	const auto& morceaux = m_flux.Morceaux();
	for (uint32_t m = debut.morceau; m <= fin.morceau; m++) {
		const auto&  c      = *morceaux[m];
		size_t       octet  = m == debut.morceau ? debut.octet : 0;
		const size_t limite = m == fin.morceau ? fin.octet : c.used;
		while (octet < limite) {
			const auto* entree = reinterpret_cast<const CommandStream::Entry*>(c.data + octet);
			EXIT_IF(entree->kind != CommandStream::RecordKind::Command);   // une aide n'envoie jamais elle-meme
			entree->fn(commande, entree->Payload());
			octet += entree->size;
		}
	}
}

void CommandFragment::Rendre() noexcept {
	if (m_tenus.fetch_sub(1, std::memory_order_acq_rel) != 1) { return; }
	for (auto& c: m_flux.TakeChunks()) { m_flux.Recycle(std::move(c)); }
	m_ferme = false;
	const std::lock_guard verrou(m_reserve->m_verrou);
	m_reserve->m_libres.push_back(this);
}

CommandFragment* CommandFragment::Reserve::Prendre() {
	const std::lock_guard verrou(m_verrou);
	if (m_libres.empty()) {
		m_crees++;
		return new CommandFragment(this);
	}
	auto* f = m_libres.back();
	m_libres.pop_back();
	f->m_tenus.store(1, std::memory_order_relaxed);
	return f;
}

CommandFragment::Reserve::~Reserve() {
	for (auto* f: m_libres) { delete f; }
}

}   // namespace Libs::Graphics
