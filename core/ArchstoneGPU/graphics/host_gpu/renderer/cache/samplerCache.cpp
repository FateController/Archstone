#include "graphics/host_gpu/renderer/cache/samplerCache.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" uint32_t Aps5RenderHeight();
#ifdef _WIN32
extern "C" {
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
__declspec(dllimport) int __stdcall SetEnvironmentVariableA(const char*, const char*);
}
#endif

namespace Libs::Graphics {

// [rendu-3d] 3D calculee plus petit que les 1440 lignes du jeu : textures des materiaux lues a la finesse d'origine
// (log2(hauteur / 1440), idee de ArchGPU, GPL-2). ARCH_UPSCALE_LOD_BIAS : 0 = rien, sinon cette valeur.
MaterialLod SamplerCache::InitialLod() {
	const MaterialLod lod {Aps5RenderHeight(), std::getenv("ARCH_UPSCALE_LOD_BIAS")};
	std::fprintf(stderr, "[rendu-3d] finesse des textures : %.3f\n", double(lod.Bias()));
	return lod;
}

// [textures] Choix du menu F1 : variable de processus ARCH_ANISO (0 Jeu, 1 2x, 2 4x, 3 8x, 4 16x), partagee
// avec libSceVideoOut. -1 si absente ou invalide.
static int TextureChoice(const char* name, int count) {
#ifdef _WIN32
	char text[4] {};
	const auto n = GetEnvironmentVariableA(name, text, sizeof(text));
	if (n == 1 && text[0] >= '0' && text[0] < '0' + count) return text[0] - '0';
#endif
	return -1;
}

static int AnisoChoice() { return TextureChoice("ARCH_ANISO", MaterialAniso::kChoices); }

static void LogAniso(uint32_t level, const char* source) {
	if (level) std::fprintf(stderr, "[textures] filtrage anisotrope : %ux (%s)\n", level, source);
	else std::fprintf(stderr, "[textures] filtrage anisotrope : Jeu (%s)\n", source);
}

// Au demarrage : la variable (lanceur), sinon le fichier ARCH_ANISO.txt ecrit par le menu dans le dossier des
// leviers, sinon l'ancien ARCHSTONE_MATERIAL_AF=1 (= 16x). La variable est alors posee pour que le menu affiche
// le meme choix.
uint32_t SamplerCache::InitialAniso() {
	int         choice = AnisoChoice();
	const char* source = "variable";
#ifdef _WIN32
	if (choice < 0) {
		const char* dir = std::getenv("APS5_LEVER_DIR");
		char        path[512] {};
		std::snprintf(path, sizeof(path), "%s\\ARCH_ANISO.txt",
		              dir != nullptr && dir[0] != '\0' ? dir : "D:\\Games\\DS-Remake-Recomp\\liaison");
		if (std::FILE* f = std::fopen(path, "rb")) {
			char text[8] {};
			const auto n = std::fread(text, 1, sizeof(text) - 1, f);
			std::fclose(f);
			if (n >= 1 && text[0] >= '0' && text[0] < '0' + MaterialAniso::kChoices &&
			    (n == 1 || text[1] == '\r' || text[1] == '\n')) {
				choice = text[0] - '0';
				source = "ARCH_ANISO.txt";
			}
		}
	}
	if (choice < 0) {
		const char* legacy = std::getenv("ARCHSTONE_MATERIAL_AF");
		if (legacy != nullptr && legacy[0] == '1' && legacy[1] == '\0') {
			choice = 4;
			source = "ARCHSTONE_MATERIAL_AF=1";
		}
	}
	if (choice > 0 && source[0] != 'v') {
		const char text[2] = {static_cast<char>('0' + choice), '\0'};
		SetEnvironmentVariableA("ARCH_ANISO", text);
	}
#endif
	if (choice < 0) source = "defaut";
	const uint32_t level = MaterialAniso::LevelFromChoice(choice);
	LogAniso(level, source);
	return level;
}

// Une fois par image, au meme endroit que la finesse : le jeton LodKey change, descriptors.cpp reprend les filtres.
// Les anciens filtres restent dans m_samplers (detruits avec le cache), comme pour un changement de finesse :
// aucun filtre encore utilise par la carte n'est detruit, et le nombre reste borne (5 niveaux au plus).
void SamplerCache::PollAniso() {
	const uint32_t level = MaterialAniso::LevelFromChoice(AnisoChoice());
	if (level == m_aniso_level) return;
	m_aniso_level = level;
	LogAniso(level, "menu, en direct");
}

void SamplerCache::ObserveRenderSize(uint32_t width, uint32_t height) {
	PollAniso();
	const int quality = TextureChoice("ARCH_TEX_QUALITY", 3);
    if (quality >= 0 && m_lod.SetQuality(quality))
        std::fprintf(stderr, "[textures] qualite = %d\n", quality);
    const int lod = TextureChoice("ARCH_TEX_LOD", 10);
    const bool changed = lod >= 0 && m_lod.SetChoice(lod);
    if (m_lod.Observe(width, height) || changed) {
		std::fprintf(stderr, "[rendu-3d] finesse des textures : %.3f (%ux%u)\n", double(m_lod.Bias()), width, height);
	}
}

SamplerCache::~SamplerCache() {
	for (const auto& [key, sampler]: m_samplers) {
		(void)key;
		m_graphics.device.destroySampler(sampler, nullptr);
	}
}

vk::Sampler SamplerCache::GetSampler(const ShaderSamplerResource& r, bool integer_border) {


	float      aniso_ratio = 1.0f;
	const auto mag_filter  = r.XyMagFilter();
	const auto min_filter  = r.XyMinFilter();

	auto is_aniso_filter = [](uint8_t filter) {
		switch (static_cast<Prospero::SamplerFilter>(filter)) {
			case Prospero::SamplerFilter::kAnisoPoint:
			case Prospero::SamplerFilter::kAnisoLinear: return true;
			case Prospero::SamplerFilter::kPoint:
			case Prospero::SamplerFilter::kBilinear: return false;
			default: EXIT("unknown sampler filter: %u\n", filter);
		}
		return false;
	};

	auto to_vk_filter = [](uint8_t filter) {
		switch (static_cast<Prospero::SamplerFilter>(filter)) {
			case Prospero::SamplerFilter::kPoint:
			case Prospero::SamplerFilter::kAnisoPoint: return vk::Filter::eNearest;
			case Prospero::SamplerFilter::kBilinear:
			case Prospero::SamplerFilter::kAnisoLinear: return vk::Filter::eLinear;
			default: EXIT("unknown sampler filter: %u\n", filter);
		}
		return vk::Filter::eNearest;
	};

	const bool aniso = is_aniso_filter(mag_filter) || is_aniso_filter(min_filter);
	if (aniso) {
		switch (static_cast<Prospero::SamplerAnisoRatio>(r.MaxAnisoRatio())) {
			case Prospero::SamplerAnisoRatio::kOne: aniso_ratio = 1.0f; break;
			case Prospero::SamplerAnisoRatio::kTwo: aniso_ratio = 2.0f; break;
			case Prospero::SamplerAnisoRatio::kFour: aniso_ratio = 4.0f; break;
			case Prospero::SamplerAnisoRatio::kEight: aniso_ratio = 8.0f; break;
			case Prospero::SamplerAnisoRatio::kSixteen:
			default: aniso_ratio = 16.0f; break;
		}
	}

	const auto mip_filter = r.MipFilter();
	float      min_lod    = 0.0f;
	float      max_lod    = 0.0f;
	if (static_cast<Prospero::SamplerMipFilter>(mip_filter) != Prospero::SamplerMipFilter::kNone) {
		min_lod = static_cast<float>(r.MinLod()) / 256.0f;
		max_lod = static_cast<float>(r.MaxLod()) / 256.0f;
	}

	const bool material = aniso && r.DepthCompareFunc() == 0 && max_lod > 0.0f;
	static const bool aniso_strict = [] {
		const char* v = std::getenv("ARCH_ANISO_STRICT");
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	const bool af_target = MaterialAniso::Eligible(
	    to_vk_filter(min_filter) == vk::Filter::eLinear,
	    static_cast<Prospero::SamplerMipFilter>(mip_filter) != Prospero::SamplerMipFilter::kNone, max_lod,
	    r.DepthCompareFunc() != 0, r.ForceUnormCoords() != 0, aniso, aniso_strict);
	// Niveau Jeu : cle identique a avant. Sinon seuls les filtres concernes changent de cle.
	const SamplerKey key {r.fields[0], r.fields[1], r.fields[2], r.fields[3], integer_border,
	                      (material ? m_lod.Key() : 0u) | (af_target ? m_aniso_level << 16u : 0u)};
	if (auto iter = m_samplers.find(key); iter != m_samplers.end()) return iter->second;
	vk::SamplerCreateInfo sampler_info {};

	auto to_vk_address_mode = [](uint8_t clamp) {
		switch (static_cast<Prospero::SamplerClampMode>(clamp)) {
			case Prospero::SamplerClampMode::kWrap: return vk::SamplerAddressMode::eRepeat;
			case Prospero::SamplerClampMode::kMirror:
				return vk::SamplerAddressMode::eMirroredRepeat;
			case Prospero::SamplerClampMode::kClampLastTexel:
				return vk::SamplerAddressMode::eClampToEdge;
			case Prospero::SamplerClampMode::kMirrorOnceLastTexel:
				return vk::SamplerAddressMode::eMirrorClampToEdge;
			case Prospero::SamplerClampMode::kClampHalfBorder:
				return vk::SamplerAddressMode::eClampToBorder;
			case Prospero::SamplerClampMode::kMirrorOnceHalfBorder:
				return vk::SamplerAddressMode::eMirrorClampToEdge;
			case Prospero::SamplerClampMode::kClampBorder:
				return vk::SamplerAddressMode::eClampToBorder;
			case Prospero::SamplerClampMode::kMirrorOnceBorder:
				return vk::SamplerAddressMode::eMirrorClampToEdge;
			default: EXIT("unknown clamp: %u\n", clamp);
		}
		return vk::SamplerAddressMode::eClampToBorder;
	};

	vk::BorderColor border = integer_border ? vk::BorderColor::eIntTransparentBlack
	                                       : vk::BorderColor::eFloatTransparentBlack;
	switch (static_cast<Prospero::SamplerBorderColor>(r.BorderColorType())) {
		case Prospero::SamplerBorderColor::kTransBlack: break;
		case Prospero::SamplerBorderColor::kOpaqueBlack:
			border = integer_border ? vk::BorderColor::eIntOpaqueBlack
			                        : vk::BorderColor::eFloatOpaqueBlack;
			break;
		case Prospero::SamplerBorderColor::kOpaqueWhite:
			border = integer_border ? vk::BorderColor::eIntOpaqueWhite
			                        : vk::BorderColor::eFloatOpaqueWhite;
			break;
		case Prospero::SamplerBorderColor::kFromTable:
			LOGF(
			    "temporary: approximating table border color as transparent black, index = %" PRIu16
			    "\n",
			    r.BorderColorPtr());
			break;
		default: EXIT("unknown border color: %d", static_cast<int>(r.BorderColorType()));
	}

	sampler_info.magFilter = to_vk_filter(mag_filter);
	sampler_info.minFilter = to_vk_filter(min_filter);
	sampler_info.mipmapMode =
	    (static_cast<Prospero::SamplerMipFilter>(mip_filter) == Prospero::SamplerMipFilter::kLinear
	         ? vk::SamplerMipmapMode::eLinear
	         : vk::SamplerMipmapMode::eNearest);
	sampler_info.addressModeU = to_vk_address_mode(r.ClampX());
	sampler_info.addressModeV = to_vk_address_mode(r.ClampY());
	sampler_info.addressModeW = to_vk_address_mode(r.ClampZ());
    const auto max_lod_bias = m_graphics.GetPhysicalDeviceProperties().limits.maxSamplerLodBias;
    sampler_info.mipLodBias = std::clamp(
        static_cast<float>(static_cast<int16_t>((r.LodBias() ^ 0x2000u) - 0x2000u)) / 256.0f,
        -max_lod_bias, max_lod_bias
    );
	bool reduire = material;   // [textes-nets] (Fate, 22/12 11h59) « Haute » et « Moyenne » rendaient les textes des menus du jeu illisibles
	if (material) {   // materiaux seulement, pas les effets plein ecran
		static const bool pro = [] { const char* v = std::getenv("APS5_SUPER_RES_LOAD"); return v != nullptr && v[0] == '1'; }();
		const float sortie = m_lod.Sortie();   // [sortie-direct]
		const float avant = sampler_info.mipLodBias;
		if (pro) reduire = avant < -0.4f;   // le jeu n'affine que ses surfaces 3D : le reste (textes, interface) garde tout son detail
		sampler_info.mipLodBias = std::clamp(m_lod.Total(avant, pro, sortie), -max_lod_bias, max_lod_bias);
		if (pro && avant < -0.4f) {   // [double-finesse] une ligne par valeur
			static float dite = 1.0f;
			if (dite != avant) { dite = avant; std::fprintf(stderr, "[double-finesse] demande du jeu %.3f, posee %.3f (avant ce correctif %.3f)\n", double(avant), double(sampler_info.mipLodBias), double(avant + m_lod.Bias())); }
		}
	}
	// [textures] Jeu : demande du jeu inchangee. 2x a 16x : max(jeu, menu), borne par la carte, filtres concernes seulement.
	// (ARCHSTONE_MATERIAL_AF=1 est devenu le choix 16x de depart, voir InitialAniso.)
	const auto af = MaterialAniso::Choose(aniso, aniso_ratio, m_aniso_level, af_target,
	                                      m_graphics.GetPhysicalDeviceProperties().limits.maxSamplerAnisotropy);
	sampler_info.anisotropyEnable = (af.enable ? VK_TRUE : VK_FALSE);
	sampler_info.maxAnisotropy    = af.max;
	if (af_target && m_aniso_level && !(m_aniso_told & m_aniso_level)) {
		m_aniso_told |= m_aniso_level;
		std::fprintf(stderr, "[textures] anisotrope %ux : premier filtre (jeu : aniso=%d x%.0f, cree : x%.0f%s)\n", m_aniso_level,
		             int(aniso), double(aniso_ratio), double(af.max), aniso_strict ? ", strict" : "");
	}
	sampler_info.compareEnable           = (r.DepthCompareFunc() != 0 ? VK_TRUE : VK_FALSE);
	sampler_info.compareOp               = static_cast<vk::CompareOp>(r.DepthCompareFunc());
	sampler_info.minLod = reduire ? m_lod.MinLod(min_lod, max_lod) : min_lod;
	sampler_info.maxLod                  = max_lod;
	sampler_info.borderColor             = border;
	sampler_info.unnormalizedCoordinates = (r.ForceUnormCoords() ? VK_TRUE : VK_FALSE);

	if (r.ForceUnormCoords()) {
		sampler_info.addressModeU     = vk::SamplerAddressMode::eClampToEdge;
		sampler_info.addressModeV     = vk::SamplerAddressMode::eClampToEdge;
		sampler_info.addressModeW     = vk::SamplerAddressMode::eClampToEdge;
		sampler_info.mipmapMode       = vk::SamplerMipmapMode::eNearest;
		sampler_info.minLod           = 0.0f;
		sampler_info.maxLod           = 0.0f;
		sampler_info.anisotropyEnable = VK_FALSE;
		sampler_info.maxAnisotropy    = 1.0f;
		sampler_info.compareEnable    = VK_FALSE;
		sampler_info.mipLodBias       = 0.0f;
	}

	vk::SamplerReductionModeCreateInfo reduction {};
	if (m_graphics.sampler_filter_minmax_enabled && !sampler_info.compareEnable &&
	    r.FilterMode() < 3) {
		reduction.reductionMode = static_cast<vk::SamplerReductionMode>(r.FilterMode());
	}
	sampler_info.pNext = &reduction;

	vk::Sampler vk_sampler = nullptr;
	const auto  result     = m_graphics.device.createSampler(&sampler_info, nullptr, &vk_sampler);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || vk_sampler == nullptr);

	m_samplers.emplace(key, vk_sampler);
	return vk_sampler;
}

}
