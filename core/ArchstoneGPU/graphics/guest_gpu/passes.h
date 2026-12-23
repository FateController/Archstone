#pragma once
// [passes] / [prepasse] Claude 23/12, voir host_gpu/renderer/passesLien.h. Inclus par graphicsRun.cpp seulement.
#include "graphics/host_gpu/renderer/passesLien.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace Libs::Graphics::Passes {
inline int                g_reste = 0;        // images encore a prendre
inline bool               g_ouvert = false;
inline uint64_t           g_derniere = 0;
inline uint32_t           g_numero = 0;
inline std::vector<Fiche> g_fiches;
inline uint64_t           g_z_decor = 0;      // profondeur du dernier dessin a quatre couleurs ou plus
inline uint64_t           g_sautes = 0, g_gardes = 0, g_images_saut = 0, g_derniere_saut = 0;

inline void Regler(int images) {
	images = std::clamp(images, 0, 8);
	static int posee = 0;
	if (images == posee) return;
	posee   = images;
	g_reste = images;
	if (images != 0) { std::fprintf(stderr, "[passes] demande de %d images\n", images); std::fflush(stderr); }
}
inline void ReglerPrepasse(int mode) {
	mode = std::clamp(mode, 0, 2);
	if (g_prepasse.exchange(mode) == mode) return;
	std::fprintf(stderr, "[prepasse] mode=%d (avant : sautes %llu, troues gardes %llu, en %llu images)\n", mode, (unsigned long long)g_sautes, (unsigned long long)g_gardes, (unsigned long long)g_images_saut);
	std::fflush(stderr);
	g_sautes = g_gardes = g_images_saut = 0;
}
inline uint32_t Couleurs(const HW::Context& hw) {
	uint32_t n = 0;
	for (uint32_t i = 0; i < 8; ++i) n += ((hw.GetRenderTargetMask() >> (4 * i)) & 0xfu) != 0 && hw.GetRenderTarget(i).base.addr != 0;
	return n;
}
// Vrai : ce dessin de la premiere passe de profondeur du decor est a sauter.
inline bool ASauter(const GpuOperation& op, uint64_t image) {
	const int mode = g_prepasse.load(std::memory_order_relaxed);
	if (mode == 0 || op.state.context == nullptr || op.state.shaders == nullptr) return false;
	const auto& hw = *op.state.context;
	const auto  z  = hw.GetDepthRenderTarget().z_write_base_addr;
	const auto& dc = hw.GetDepthControl();
	const auto  n  = Couleurs(hw);
	if (n >= 4 && z != 0) { g_z_decor = z; return false; }
	if (n != 0 || z == 0 || z != g_z_decor || !dc.z_enable || !dc.z_write_enable || hw.GetRenderControl().depth_clear_enable) return false;
	const auto& c = hw.GetShaderRegisters().db_shader_control;
	if (mode == 1 && op.state.shaders->GetPs().ps_regs.data_addr != 0 && (c.shader_kill_enable || c.shader_z_export_enable)) { ++g_gardes; return false; }
	++g_sautes;
	if (image != g_derniere_saut) { g_derniere_saut = image; ++g_images_saut; }
	if (g_fiche != nullptr) g_fiche->saute = 1;
	return true;
}
inline bool Lire(uint64_t adresse, void* sortie, uint64_t taille) {   // meme lecture que les tables : ne reveille jamais la carte
	if ((adresse & 3u) != 0 || adresse < 0x10000 || adresse >= (1ull << 44u)) return false;
	if (Libs::LibKernel::Memory::MayFaultOnGpuRead(adresse, taille)) return Libs::LibKernel::Memory::TryReadAroundGpuWrites(adresse, sortie, taille);
	return Libs::LibKernel::Memory::TryReadBacking(adresse, sortie, taille);
}
inline void Ecrire() {
	const char* const base = std::getenv("APS5_ACB_LIVE");
	const auto chemin = (base != nullptr ? std::string(base) : std::string("levier")) + ".passes-" + std::to_string(++g_numero) + ".bin";
	bool bon = false;
	if (std::FILE* f = std::fopen(chemin.c_str(), "wb"); f != nullptr) {
		const uint32_t tete[4] = {0x53534150u, 1u, static_cast<uint32_t>(sizeof(Fiche)), static_cast<uint32_t>(g_fiches.size())};
		bon = std::fwrite(tete, sizeof(tete), 1, f) == 1 && std::fwrite(g_fiches.data(), sizeof(Fiche), g_fiches.size(), f) == g_fiches.size();
		std::fclose(f);
	}
	std::fprintf(stderr, "[passes] %zu operations %s\n", g_fiches.size(), bon ? "ecrites" : "ECHEC d'ecriture");
	std::fflush(stderr);
	g_fiches = {};
}
class Suivi {
public:
	Suivi(const GpuOperation& op, uint64_t image, uint32_t file) {
		if (g_reste == 0 && !g_ouvert) [[likely]] return;
		if (g_derniere != image) {
			const bool premier = g_derniere == 0;
			g_derniere         = image;
			if (g_ouvert && --g_reste <= 0) { g_reste = 0; g_ouvert = false; g_derniere = 0; Ecrire(); return; }
			if (!g_ouvert && !premier) { g_ouvert = true; g_fiches.reserve(16384); }
		}
		if (!g_ouvert || g_fiches.size() >= 60000) return;
		if (g_fiche != nullptr) return;   // une operation dans une autre
		g_fiches.emplace_back();
		m_place = g_fiches.size() - 1;
		m_pris  = true;
		Remplir(g_fiches.back(), op, image, file);
		g_fil   = std::this_thread::get_id();
		g_fiche = &g_fiches.back();
		m_debut = std::chrono::steady_clock::now();
	}
	~Suivi() {
		if (!m_pris) return;
		g_fiche = nullptr;
		g_fiches[m_place].duree_ns = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - m_debut).count());
	}
	Suivi(const Suivi&)            = delete;
	Suivi& operator=(const Suivi&) = delete;

private:
	static void Memo(Fiche& f, const uint32_t (&sgpr)[32]) {
		uint32_t n = 0;
		for (uint32_t i = 0; i + 1 < 32 && n < 4; i += 2) {
			const uint64_t a = sgpr[i] | uint64_t {sgpr[i + 1]} << 32u;
			bool           vu = false;
			for (uint32_t k = 0; k < n; ++k) vu = vu || f.memo_adresse[k] == a;
			if (vu || (!Lire(a, f.memo[n], 256) && !Lire(a, f.memo[n], 64))) continue;
			f.memo_adresse[n++] = a;
		}
	}
	static void Remplir(Fiche& f, const GpuOperation& op, uint64_t image, uint32_t file) {
		f.image   = static_cast<uint32_t>(image);
		f.seq     = static_cast<uint32_t>(op.sequence);
		f.genre   = static_cast<uint8_t>(op.kind);
		f.file    = static_cast<uint8_t>(file);
		f.attente = op.after_wait;
		f.sync    = op.guest_sync;
		const bool calcul = op.kind == GpuOperationKind::DispatchDirect || op.kind == GpuOperationKind::DispatchIndirect;
		if (op.kind == GpuOperationKind::Callback || op.state.shaders == nullptr) { f.enregs = op.prof_class; return; }
		if (calcul) {
			const auto& cs = op.state.shaders->GetCs();
			f.cs = cs.cs_regs.data_addr;
			std::memcpy(f.sgpr_vs, cs.cs_user_sgpr.value, sizeof(f.sgpr_vs));
			f.groupes[0] = op.dispatch.thread_group_x; f.groupes[1] = op.dispatch.thread_group_y; f.groupes[2] = op.dispatch.thread_group_z;
			f.args = op.dispatch.args_addr;
			Memo(f, f.sgpr_vs);
			return;
		}
		const auto& vs = op.state.shaders->GetVs();
		f.vs = vs.es_regs.data_addr;
		f.ps = op.state.shaders->GetPs().ps_regs.data_addr;
		std::memcpy(f.sgpr_vs, vs.gs_user_sgpr.value, sizeof(f.sgpr_vs));
		std::memcpy(f.sgpr_ps, op.state.shaders->GetPs().ps_user_sgpr.value, sizeof(f.sgpr_ps));
		Memo(f, f.sgpr_vs);
		if (op.kind == GpuOperationKind::DrawIndex) {
			f.nindex = op.draw_index.index_count; f.index = reinterpret_cast<uint64_t>(op.draw_index.index_addr);
			f.ninst = op.draw_index.instance_count; f.base_vertex = op.draw_index.base_vertex; f.premiere_instance = op.draw_index.first_instance;
		} else if (op.kind == GpuOperationKind::DrawAuto) {
			f.nindex = op.draw_auto.vertex_count; f.ninst = op.draw_auto.instance_count;
			f.premier_index = op.draw_auto.first_vertex; f.premiere_instance = op.draw_auto.first_instance;
		} else {
			const auto& in = op.draw_indirect;
			f.index = in.index_base; f.args = in.args_base + in.data_offset; f.enregs = in.max_count; f.nindex = in.index_buffer_size;
			for (uint32_t i = 0; i < std::min(in.max_count, 16u); ++i) {
				const uint64_t a = in.run_offsets != nullptr ? in.args_base + in.run_offsets[5 * i] : f.args + uint64_t {i} * in.stride;
				if (!Lire(a, f.enreg[i], in.indexed ? 20 : 16)) f.enreg[i][0] = 0xffffffffu;
			}
		}
		if (op.state.context == nullptr) return;
		const auto& hw = *op.state.context;
		const auto& z  = hw.GetDepthRenderTarget();
		const auto& dc = hw.GetDepthControl();
		const auto& c  = hw.GetShaderRegisters().db_shader_control;
		const auto& m  = hw.GetModeControl();
		f.z = z.z_write_base_addr; f.htile = z.htile_data_base_addr; f.z_format = static_cast<uint8_t>(z.z_info.format);
		f.tranche = static_cast<uint8_t>(z.depth_view.slice_start); f.z_vue_lecture = z.depth_view.depth_write_disable;
		f.largeur = z.size.x_max; f.hauteur = z.size.y_max;
		f.masque = hw.GetRenderTargetMask(); f.masque_ps = hw.GetShaderRegisters().m_cbShaderMask;
		for (uint32_t i = 0; i < 8; ++i) { f.couleurs[i] = hw.GetRenderTarget(i).base.addr; f.melange |= uint8_t(hw.GetBlendControl(i).enable << i); }
		f.z_actif = dc.z_enable; f.z_ecrit = dc.z_write_enable; f.z_fonc = dc.zfunc; f.stencil = dc.stencil_enable; f.bornes = dc.depth_bounds_enable;
		f.efface = uint8_t(hw.GetRenderControl().depth_clear_enable | hw.GetRenderControl().stencil_clear_enable << 1);
		f.troue = c.shader_kill_enable; f.z_export = c.shader_z_export_enable; f.z_ordre = c.shader_z_behavior;
		f.a2m = hw.GetShaderRegisters().AlphaToMask();
		f.faces = uint8_t(m.cull_front | m.cull_back << 1 | m.face << 2); f.decale = uint8_t(m.poly_offset_front_enable | m.poly_offset_back_enable << 1);
		const auto& v = hw.GetScreenViewport().viewports[0];
		f.vue[0] = v.xscale; f.vue[1] = v.xoffset; f.vue[2] = v.yscale; f.vue[3] = v.yoffset; f.vue[4] = v.zscale; f.vue[5] = v.zoffset;
	}
	size_t m_place = 0;
	bool   m_pris  = false;
	std::chrono::steady_clock::time_point m_debut;
};
}   // namespace Libs::Graphics::Passes
