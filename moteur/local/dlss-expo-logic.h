#pragma once
// [dlss-expo-0115] Logique pure et testable pour l'exposition du jeu dans DLSS (portage #414 chenxiao07, GPL-2.0)
// Compatible NGX direct (PontDlss.cpp) + moteur (frame-gen.cpp, renderSuperResolution.cpp).
// Opt-in par defaut : KYTY_DLSS_GAME_EXPOSURE=0 (live switch dlss_game_exposure=0).

#include <cstdint>

namespace Archstone::DlssExpo {

inline constexpr int kFlagHdr              = 1 << 0;
inline constexpr int kFlagMotionLowRes     = 1 << 1;
inline constexpr int kFlagDepthInverted    = 1 << 3;
inline constexpr int kFlagAutoExposure     = 1 << 6;

// Valeurs de KytyDlssFeature::hdr :
//   0 = LDR (tone-mapped)
//   1 = HDR lineaire + AutoExposure NGX (comportement historique Archstone)
//   2 = HDR lineaire + ExposureTexture du jeu (AutoExposure coupe, exige par la spec NGX)
inline constexpr int32_t kHdrLdr           = 0;
inline constexpr int32_t kHdrAutoExposure  = 1;
inline constexpr int32_t kHdrGameExposure  = 2;

// Calcule DLSS.Feature.Create.Flags pour NGX.
inline constexpr int BuildNgxCreateFlags(int32_t hdr_mode, int32_t depth_inverted) noexcept {
	int flags = kFlagMotionLowRes;
	if (depth_inverted != 0) flags |= kFlagDepthInverted;
	if (hdr_mode == kHdrGameExposure) {
		flags |= kFlagHdr; // AutoExposure volontairement desactive quand ExposureTexture est fournie
	} else if (hdr_mode == kHdrAutoExposure) {
		flags |= kFlagHdr | kFlagAutoExposure;
	}
	return flags;
}

// Decide si l'image 1x1 R32_SFLOAT d'exposition du jeu peut etre copiee et transmise a DLSS sur cette image.
struct SlotCheck {
	bool     switch_on        = false; // KYTY_DLSS_GAME_EXPOSURE / live dlss_game_exposure != 0
	bool     is_dlss          = false; // chemin DLSS actif (pas FSR ni stretch)
	bool     slot_given       = false; // packet.textures_given & (1u << SlotExposure)
	bool     slot_non_null    = false; // !exposure_texture.IsNull()
	bool     format_r32f      = false; // exposure_texture.Format() == k32Float
	bool     buffer_valid     = false; // ObtainBuffer != nullptr
	uint64_t buffer_offset    = 0;     // offset octets dans le VkBuffer (doit etre multiple de 4 pour R32_SFLOAT)
	bool     target_valid     = false; // image 1x1 + view creees avec succes
	bool     fallback_latched = false; // vrai si NGX a deja refuse hdr=2 sur ce pilote
};

inline constexpr bool CanUseGameExposure(const SlotCheck& c) noexcept {
	if (!c.switch_on || !c.is_dlss || c.fallback_latched) return false;
	if (!c.slot_given || !c.slot_non_null || !c.format_r32f) return false;
	if (!c.buffer_valid || (c.buffer_offset & 3ull) != 0ull) return false;
	if (!c.target_valid) return false;
	return true;
}

// Cle de recreation de la feature NGX : doit recreer si taille, preset ou mode d'exposition change.
struct FeatureKey {
	uint32_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
	uint32_t model = 0;
	int32_t  hdr   = kHdrAutoExposure;
	constexpr bool operator==(const FeatureKey&) const noexcept = default;
};

inline constexpr int32_t SelectHdrMode(bool has_exposure_image, bool has_exposure_view, bool fallback_latched) noexcept {
	return (!fallback_latched && has_exposure_image && has_exposure_view) ? kHdrGameExposure : kHdrAutoExposure;
}

// Determine si PontDlss::Evaluer doit passer ExposureTexture (non-null) ou nullptr a NGX.
inline constexpr bool ShouldBindExposureTexture(int32_t feature_hdr, bool eval_has_image, bool eval_has_view) noexcept {
	return feature_hdr == kHdrGameExposure && eval_has_image && eval_has_view;
}

// [dlss-expo-0115 / avis Astra 30/12] Dans PontDlss::Creer, ne pas evincer une entree en cache
// de meme taille de sortie si SEUL le mode d'exposition (hdr=1 vs hdr=2) change :
// permet a la grande vue (hdr=2) et a une vue menu/cinematique de meme taille (hdr=1)
// de cohabiter dans e.pretes avec 0 recreation NGX lors des allers-retours.
struct CachedFeatureDesc {
	uint32_t input_width   = 0, input_height   = 0;
	uint32_t output_width  = 0, output_height  = 0;
	int32_t  quality       = 0;
	uint32_t preset        = 0;
	int32_t  hdr           = kHdrAutoExposure;
};

inline constexpr bool ShouldEvictSameOutputFeature(const CachedFeatureDesc& existing,
                                                   const CachedFeatureDesc& incoming) noexcept {
	if (existing.output_width != incoming.output_width || existing.output_height != incoming.output_height)
		return false;
	if (existing.input_width == incoming.input_width && existing.input_height == incoming.input_height &&
	    existing.quality == incoming.quality && existing.preset == incoming.preset && existing.hdr != incoming.hdr)
		return false;
	return true;
}

} // namespace Archstone::DlssExpo
