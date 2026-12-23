// [denombre] Claude 23/12 : lit les operations sur le fil Resolve et compte (denombre.h). Ne change rien. Inclus par graphicsRun.cpp.
#ifndef GRAPHICS_GUEST_GPU_DENOMBRE_LIEN_H
#define GRAPHICS_GUEST_GPU_DENOMBRE_LIEN_H

#include "graphics/guest_gpu/denombre.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::DenombreLien {
inline std::atomic<int> g_mode {-1};   // -1 : variable d'environnement pas encore lue
inline void Regler(int mode) {
	if (g_mode.exchange(mode != 0 ? 1 : 0, std::memory_order_relaxed) != (mode != 0 ? 1 : 0)) {
		std::fprintf(stderr, "[denombre] %s\n", mode != 0 ? "actif" : "eteint");
		std::fflush(stderr);
	}
}
inline Denombre::Mots Copie(const HW::UserSgprInfo& u) {
	Denombre::Mots m;
	std::copy_n(u.value, m.size(), m.begin());
	return m;
}
template <typename T>
inline uint64_t Empreinte(uint64_t h, const T& valeur) {
	unsigned char octets[sizeof(T)];
	std::memcpy(octets, &valeur, sizeof(T));
	for (const auto o: octets) h = (h ^ o) * 0x100000001b3ull;
	return h;
}
inline void Compter(const GpuOperation& op) {
	static Denombre::Compteur c;
	static auto               debut = std::chrono::steady_clock::now();
	const bool async = op.processor->IsAsyncComputeQueue();
	const auto file  = reinterpret_cast<uint64_t>(op.processor);
	switch (op.kind) {
		case GpuOperationKind::DrawIndex:
		case GpuOperationKind::DrawAuto:
		case GpuOperationKind::DrawIndirect: {
			c.CouperFile(file);
			RenderExecutor::TresseDessin t;
			Denombre::Dessin             d;
			d.special = !TresseDecrire(op, t);
			if (op.state.shaders == nullptr || op.state.context == nullptr || op.state.user_config == nullptr) { c.Couper(); break; }
			if (op.kind == GpuOperationKind::DrawIndirect) {
				d.indirect   = true;
				d.commandes  = std::min(op.draw_indirect.max_count, 64u);
				d.index      = op.draw_indirect.index_base;
				d.index_type = op.draw_indirect.index_type;
			} else if (op.kind == GpuOperationKind::DrawIndex) {
				d.index      = reinterpret_cast<uint64_t>(op.draw_index.index_addr);
				d.index_type = op.draw_index.index_type_and_size;
			}
			const auto& vs = op.state.shaders->GetVs();
			const auto& ps = op.state.shaders->GetPs();
			uint64_t    h  = Empreinte(0xcbf29ce484222325ull, vs.es_regs.data_addr);
			h = Empreinte(Empreinte(h, vs.ls_regs.data_addr), vs.hs_regs.data_addr);
			h = Empreinte(Empreinte(h, vs.gs_regs.data_addr), ps.ps_regs.data_addr);
			h = Empreinte(Empreinte(h, vs.hs_regs.rsrc1), vs.hs_regs.rsrc2);
			h = Empreinte(Empreinte(h, vs.gs_regs.rsrc1), vs.gs_regs.rsrc2);
			h = Empreinte(Empreinte(h, ps.ps_regs.rsrc1), ps.ps_regs.rsrc2);
			d.programme       = h;
			d.contexte_id     = op.state.context_id;
			d.config_id       = op.state.user_config_id;
			d.contexte        = op.state.context;
			d.taille_contexte = sizeof(HW::Context);
			d.config          = op.state.user_config;
			d.taille_config   = sizeof(HW::UserConfig);
			d.hs = Copie(vs.hs_user_sgpr); d.gs = Copie(vs.gs_user_sgpr); d.ps = Copie(ps.ps_user_sgpr);
			if (op.after_wait) c.Couper();
			c.Ajouter(d);
			break;
		}
		case GpuOperationKind::DispatchDirect:
		case GpuOperationKind::DispatchIndirect: {
			if (!async) c.Couper();
			if (op.state.shaders == nullptr) { c.CouperFile(file); break; }
			const auto&      cs = op.state.shaders->GetCs();
			Denombre::Calcul k;
			k.programme = cs.cs_regs.data_addr;
			k.indirect  = op.kind == GpuOperationKind::DispatchIndirect;
			k.groupes   = k.indirect ? 0u : op.dispatch.thread_group_x * op.dispatch.thread_group_y * op.dispatch.thread_group_z;
			k.cs        = Copie(cs.cs_user_sgpr);
			c.Ajouter(file, k);
			break;
		}
		case GpuOperationKind::Callback:
			if (!async) c.Couper();
			c.CouperFile(file);
			break;
	}
	const auto maintenant = std::chrono::steady_clock::now();
	if ((c.dessins & 0x3ffu) == 0 && maintenant - debut > std::chrono::seconds(5)) {
		std::fprintf(stderr, "[denombre] ms=%lld %s\n", static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(maintenant - debut).count()), c.Texte().c_str());
		std::fflush(stderr);
		c.Vider();
		debut = std::chrono::steady_clock::now();
	}
}
inline void Lire(const GpuOperation& op) {
	int mode = g_mode.load(std::memory_order_relaxed);
	if (mode < 0) {
		const char* v = std::getenv("ARCHSTONE_DENOMBRE");
		Regler(mode = v != nullptr && v[0] == '1' ? 1 : 0);
	}
	if (mode != 0) Compter(op);
}
}
#endif
