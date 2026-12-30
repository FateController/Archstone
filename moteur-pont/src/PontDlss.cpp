// [greffe2] DLSS pour le moteur KytyPS5-DSW, sans Streamline : la bibliotheque NGX du pilote NVIDIA, appelee comme dans notre
// ancien moteur (renderer/upscaler/dlss.cpp), derriere l'interface que ce moteur attend (moteur/local/kyty-dlss-bridge.h).
// Le modele nvngx_dlss.dll est celui du dossier KYTY_DLSS_FOLDER (telecharge par le joueur, jamais fourni).
#include <windows.h>
#include "graphics/host_gpu/vulkanCommon.h"
#include "kyty-dlss-bridge.h"
#include "dlss-expo-logic.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {
using Resultat = int;
constexpr int kSdk = 0x15, kMoteurLibre = 0, kSuperResolution = 1;
constexpr const char* kProjet = "a10e2777-9818-4681-b625-25d71ae45d72";   // le meme que notre ancien moteur
constexpr int kHdr = 1 << 0, kMouvementPetit = 1 << 1, kProfondeurInversee = 1 << 3, kExpositionAuto = 1 << 6;

struct D3D11R; struct D3D12R; struct Fonction;
// NGX est compile par MSVC, qui range a l'envers les fonctions de meme nom : ordre de dlss.h.
class Parametres {
public:
	virtual void Set(const char*, void*) = 0;
	virtual void Set(const char*, D3D12R*) = 0;
	virtual void Set(const char*, D3D11R*) = 0;
	virtual void Set(const char*, int) = 0;
	virtual void Set(const char*, unsigned int) = 0;
	virtual void Set(const char*, double) = 0;
	virtual void Set(const char*, float) = 0;
	virtual void Set(const char*, unsigned long long) = 0;
	virtual int Get(const char*, void**) const = 0;
	virtual int Get(const char*, D3D12R**) const = 0;
	virtual int Get(const char*, D3D11R**) const = 0;
	virtual int Get(const char*, int*) const = 0;
	virtual int Get(const char*, unsigned int*) const = 0;
	virtual int Get(const char*, double*) const = 0;
	virtual int Get(const char*, float*) const = 0;
	virtual int Get(const char*, unsigned long long*) const = 0;
	virtual void Reset() = 0;
protected:
	~Parametres() = default;
};
struct Image {
	VkImageView view; VkImage image; VkImageSubresourceRange range; VkFormat format;
	uint32_t width, height; int32_t type; uint8_t read_write;
};
static_assert(sizeof(Image) == 56);
struct Commun { const wchar_t* const* dossiers; uint32_t nombre; void* interne; void* journal; int32_t niveau; uint8_t seul; };
static_assert(sizeof(Commun) == 40);

struct {
	Resultat (*extensions)(uint32_t*, const char***, uint32_t*, const char***);
	Resultat (*init)(const char*, int, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int, const Commun*);
	Resultat (*arret)(VkDevice, int*);
	Resultat (*capacites)(Parametres**);
	Resultat (*alloue)(Parametres**);
	Resultat (*detruit)(Parametres*);
	Resultat (*cree)(VkDevice, VkCommandBuffer, int, Parametres*, Fonction**);
	Resultat (*libere)(Fonction*);
	Resultat (*evalue)(VkCommandBuffer, const Fonction*, Parametres*, void*);
} ngx;

// Une par taille : dans ses menus, le jeu demande deux vues par image (la grande, et un petit fond 320x180). Avec une seule, DLSS etait detruit et
// recree deux fois par image : 19 images par seconde et aucune memoire des images precedentes (partie13).
struct Prete { Fonction* f; KytyDlssFeature desc; uint64_t servie; std::chrono::steady_clock::time_point quand; };
struct Vieille { Fonction* f; uint64_t quand; };
struct {
	std::mutex verrou;
	HMODULE module = nullptr;
	std::wstring dossier;
	const wchar_t* dossiers[1] {};
	Commun commun {};
	KytyDlssLogFn journal = nullptr;
	std::vector<VkExtensionProperties> instance, appareil;
	VkDevice device = nullptr;
	Parametres *capacites = nullptr, *parametres = nullptr;
	std::vector<Prete> pretes;
	size_t active = 0;
	std::vector<Vieille> vieilles;
	uint64_t images = 0;
} e;

bool Bon(Resultat r) { return (static_cast<uint32_t>(r) & 0xfff00000u) != 0xbad00000u; }
bool Verifie(const char* quoi, Resultat r) {
	if (Bon(r)) return true;
	char t[160]; std::snprintf(t, sizeof(t), "%s : echec 0x%08x", quoi, static_cast<uint32_t>(r));
	if (e.journal != nullptr) e.journal(1, t);
	return false;
}
template <class F> bool Lie(F& f, const char* nom) { f = reinterpret_cast<F>(reinterpret_cast<void*>(::GetProcAddress(e.module, nom))); return f != nullptr; }

bool Demandees(std::vector<VkExtensionProperties>& sortie, bool appareil) {
	uint32_t n[2] {}; const char** noms[2] {};
	if (!Verifie("extensions Vulkan de NGX", ngx.extensions(&n[0], &noms[0], &n[1], &noms[1]))) return false;
	sortie.clear();
	for (uint32_t i = 0; i < n[appareil]; ++i) {
		VkExtensionProperties p {};
		std::snprintf(p.extensionName, sizeof(p.extensionName), "%s", noms[appareil][i]);
		sortie.push_back(p);
	}
	return true;
}
// Ce que Vulkan n'a pas est laisse de cote, comme dans notre ancien moteur (NGX refuse ensuite de lui-meme s'il en a besoin).
void Garde(std::vector<VkExtensionProperties>& liste, const std::vector<vk::ExtensionProperties>& offertes) {
	std::erase_if(liste, [&](const VkExtensionProperties& p) { return std::none_of(offertes.begin(), offertes.end(), [&](const auto& o) { return std::strcmp(o.extensionName.data(), p.extensionName) == 0; }); });
}

int32_t Configurer(const char*, const char*, KytyDlssLogFn journal) {
	e.journal = journal;
	const wchar_t* d = _wgetenv(L"KYTY_DLSS_FOLDER");
	if (d == nullptr || *d == 0) { journal(1, "KYTY_DLSS_FOLDER absent : pas de modele DLSS"); return 0; }
	e.dossier = d;
	if (::GetFileAttributesW((e.dossier + L"\\nvngx_dlss.dll").c_str()) == INVALID_FILE_ATTRIBUTES) { journal(1, "nvngx_dlss.dll absent du dossier DLSS"); return 0; }
	wchar_t chemin[MAX_PATH]; DWORD taille = sizeof(chemin);
	if (::RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore", L"NGXPath", RRF_RT_REG_SZ, nullptr, chemin, &taille) != ERROR_SUCCESS) { journal(1, "pas de pilote NVIDIA avec NGX"); return 0; }
	e.module = ::LoadLibraryW((std::wstring(chemin) + L"\\_nvngx.dll").c_str());
	if (e.module == nullptr || !Lie(ngx.extensions, "NVSDK_NGX_VULKAN_RequiredExtensions") || !Lie(ngx.init, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext") || !Lie(ngx.arret, "NVSDK_NGX_VULKAN_Shutdown1") ||
	    !Lie(ngx.capacites, "NVSDK_NGX_VULKAN_GetCapabilityParameters") || !Lie(ngx.alloue, "NVSDK_NGX_VULKAN_AllocateParameters") || !Lie(ngx.detruit, "NVSDK_NGX_VULKAN_DestroyParameters") ||
	    !Lie(ngx.cree, "NVSDK_NGX_VULKAN_CreateFeature1") || !Lie(ngx.libere, "NVSDK_NGX_VULKAN_ReleaseFeature") || !Lie(ngx.evalue, "NVSDK_NGX_VULKAN_EvaluateFeature")) { journal(1, "NGX du pilote incomplet"); return 0; }
	e.dossiers[0] = e.dossier.c_str();
	e.commun = {e.dossiers, 1, nullptr, nullptr, 0, 0};
	return 1;
}
int32_t ExtensionsInstance(uint32_t* n, const VkExtensionProperties** x) {
	if (e.module == nullptr || !Demandees(e.instance, false)) return 0;
	Garde(e.instance, vk::enumerateInstanceExtensionProperties().value);
	*n = static_cast<uint32_t>(e.instance.size()); *x = e.instance.data();
	return 1;
}
int32_t ExtensionsAppareil(VkInstance, VkPhysicalDevice carte, uint32_t* n, const VkExtensionProperties** x) {
	if (e.module == nullptr || !Demandees(e.appareil, true)) return 0;
	VkPhysicalDeviceProperties p {};
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties(carte, &p);
	if (p.vendorID != 0x10de) return 0;
	Garde(e.appareil, vk::PhysicalDevice(carte).enumerateDeviceExtensionProperties().value);
	std::string t = "extensions NGX :"; for (const auto& a: e.appareil) t += std::string(" ") + a.extensionName;
	e.journal(0, t.c_str());
	*n = static_cast<uint32_t>(e.appareil.size()); *x = e.appareil.data();
	return 1;
}
int32_t Initialiser(VkInstance instance, VkPhysicalDevice carte, VkDevice device, PFN_vkGetInstanceProcAddr gi, PFN_vkGetDeviceProcAddr gd) {
	if (e.module == nullptr || e.device != nullptr) return 0;
	if (!Verifie("demarrage de NGX", ngx.init(kProjet, kMoteurLibre, "1.0", e.dossier.c_str(), instance, carte, device, gi, gd, kSdk, &e.commun))) return 0;
	e.device = device;
	int la = 0, etat = 0;
	if (!Verifie("capacites", ngx.capacites(&e.capacites))) return 0;
	if (!Bon(e.capacites->Get("SuperSampling.Available", &la)) || la == 0) {
		(void)e.capacites->Get("SuperSampling.FeatureInitResult", &etat);
		Verifie("DLSS indisponible", etat);
		return 0;
	}
	return Verifie("parametres", ngx.alloue(&e.parametres)) ? 1 : 0;
}
void Ramasse(bool tout) {
	std::erase_if(e.vieilles, [&](const Vieille& v) { if (!tout && e.images - v.quand < 16) return false; ngx.libere(v.f); return true; });
}
int32_t Creer(VkCommandBuffer commande, const KytyDlssFeature* d) {
	const std::lock_guard garde(e.verrou);
	if (e.parametres == nullptr) return 0;
	for (size_t i = 0; i < e.pretes.size(); ++i)
		if (std::memcmp(&e.pretes[i].desc, d, sizeof(*d)) == 0) { e.active = i; return 2; }   // deja faite
	// [dlss-panne] meme sortie, autre taille ou autre modele : l'ancien reglage ne resservira pas, sa memoire video est rendue
	// [dlss-expo-0115 / avis Astra] conserver la paire hdr=1/hdr=2 de meme taille pour eviter toute recreation en menu/cinematique
	std::erase_if(e.pretes, [&](const Prete& a) {
		const Archstone::DlssExpo::CachedFeatureDesc ex {a.desc.input_width, a.desc.input_height, a.desc.output_width, a.desc.output_height, a.desc.quality, a.desc.preset, a.desc.hdr};
		const Archstone::DlssExpo::CachedFeatureDesc in {d->input_width, d->input_height, d->output_width, d->output_height, d->quality, d->preset, d->hdr};
		if (!Archstone::DlssExpo::ShouldEvictSameOutputFeature(ex, in)) return false;
		e.vieilles.push_back({a.f, e.images}); return true; });
	if (e.pretes.size() >= 4) {   // la moins recemment servie laisse sa place (4 = grande vue + mini-vue x hdr=1/2)
		const auto v = std::min_element(e.pretes.begin(), e.pretes.end(), [](const Prete& a, const Prete& b) { return a.servie < b.servie; });
		e.vieilles.push_back({v->f, e.images}); e.pretes.erase(v);
	}
	Fonction* f = nullptr;
	static constexpr int qualites[] {5, 2, 1, 0, 3};   // DLAA, Qualite, Equilibre, Performance, Ultra performance chez NGX
	auto& p = *e.parametres;
	p.Set("CreationNodeMask", 1u); p.Set("VisibilityNodeMask", 1u);
	p.Set("Width", d->input_width); p.Set("Height", d->input_height);
	p.Set("OutWidth", d->output_width); p.Set("OutHeight", d->output_height);
	p.Set("PerfQualityValue", qualites[std::clamp(d->quality, 0, 4)]);
	p.Set("DLSS.Feature.Create.Flags", Archstone::DlssExpo::BuildNgxCreateFlags(d->hdr, d->depth_inverted));
	for (const char* c: {"DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.Quality", "DLSS.Hint.Render.Preset.Balanced", "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality"}) p.Set(c, d->preset);
	if (!Verifie("creation DLSS", ngx.cree(e.device, commande, kSuperResolution, e.parametres, &f)) || f == nullptr) { e.active = e.pretes.size(); e.images += 8; Ramasse(false); return 0; }   // rien n'avance sinon : les anciennes ne seraient jamais liberees
	e.pretes.push_back({f, *d, e.images, {}}); e.active = e.pretes.size() - 1;
	return 1;
}
Image Vue(const KytyDlssImage& i, bool ecrite) { return {i.view, i.image, i.range, i.format, i.width, i.height, 0, static_cast<uint8_t>(ecrite ? 1 : 0)}; }
int32_t Evaluer(VkCommandBuffer commande, const KytyDlssEvaluate* v) {
	const std::lock_guard garde(e.verrou);
	if (e.active >= e.pretes.size()) return 0;
	++e.images; Ramasse(false);
	auto& a = e.pretes[e.active];
	const auto  maintenant = std::chrono::steady_clock::now();
	const float ecart = std::chrono::duration<float, std::milli>(maintenant - a.quand).count();   // le temps depuis la derniere image de CETTE vue
	const bool  neuve = a.quand.time_since_epoch().count() == 0 || ecart > 500.0f;              // menu rouvert : l'ancienne memoire ne vaut plus rien
	a.quand = maintenant; a.servie = e.images;
	auto couleur = Vue(v->color, false), profondeur = Vue(v->depth, false), mouvement = Vue(v->motion, false), sortie = Vue(v->output, true);
	auto& p = *e.parametres;
	p.Set("Color", static_cast<void*>(&couleur)); p.Set("Depth", static_cast<void*>(&profondeur));
	p.Set("MotionVectors", static_cast<void*>(&mouvement)); p.Set("Output", static_cast<void*>(&sortie));
	const bool a_expo = Archstone::DlssExpo::ShouldBindExposureTexture(
	    a.desc.hdr, v->exposure.image != VK_NULL_HANDLE, v->exposure.view != VK_NULL_HANDLE);
	Image exposition {};
	if (a_expo) exposition = Vue(v->exposure, false);
	p.Set("ExposureTexture", a_expo ? static_cast<void*>(&exposition) : static_cast<void*>(nullptr));
	p.Set("Jitter.Offset.X", v->jitter_x); p.Set("Jitter.Offset.Y", v->jitter_y);
	p.Set("MV.Scale.X", v->mv_scale_x); p.Set("MV.Scale.Y", v->mv_scale_y);
	p.Set("DLSS.Pre.Exposure", 1.0f); p.Set("Reset", v->reset || neuve ? 1 : 0); p.Set("Sharpness", 0.0f);
	p.Set("FrameTimeDeltaInMsec", neuve ? v->frame_ms : std::min(ecart, 100.0f));
	p.Set("DLSS.Render.Subrect.Dimensions.Width", a.desc.input_width); p.Set("DLSS.Render.Subrect.Dimensions.Height", a.desc.input_height);
	for (const char* c: {"DLSS.Input.Color.Subrect.Base.X", "DLSS.Input.Color.Subrect.Base.Y", "DLSS.Input.Depth.Subrect.Base.X", "DLSS.Input.Depth.Subrect.Base.Y", "DLSS.Input.MV.Subrect.Base.X", "DLSS.Input.MV.Subrect.Base.Y"}) p.Set(c, 0u);
	return Verifie("image DLSS", ngx.evalue(commande, a.f, e.parametres, nullptr)) ? 1 : 0;
}
struct { Parametres* p = nullptr; Fonction* f = nullptr; KytyDlssgFeature desc {}; bool perdue = false; float m[4][4][4] {}, un[4][4] {}; } g;
void Arreter() {
	const std::lock_guard garde(e.verrou);
	for (const auto& p : e.pretes) e.vieilles.push_back({p.f, e.images});
	e.pretes.clear();
	if (g.f != nullptr) { e.vieilles.push_back({g.f, e.images}); g.f = nullptr; }
	Ramasse(true);
	if (g.p != nullptr) { ngx.detruit(g.p); g.p = nullptr; }
	if (e.parametres != nullptr) { ngx.detruit(e.parametres); e.parametres = nullptr; }
	if (e.capacites != nullptr) { ngx.detruit(e.capacites); e.capacites = nullptr; }
	if (e.device != nullptr) { int reste = 0; ngx.arret(e.device, &reste); e.device = nullptr; }
}
// ---- generation d'images DLSS (nvngx_dlssg.dll, meme dossier) : reprise de dlssGen.h de notre ancien moteur, avec la vraie camera du jeu.
int32_t GenerationMax() {
	const std::lock_guard garde(e.verrou);
	if (e.capacites == nullptr) return 0;
	int la = 0, raison = 0; unsigned max = 0;
	(void)e.capacites->Get("FrameGeneration.Available", &la);
	(void)e.capacites->Get("FrameGeneration.FeatureInitResult", &raison);
	(void)e.capacites->Get("DLSSG.MultiFrameCountMax", &max);
	char t[120]; std::snprintf(t, sizeof(t), "generation d'images : disponible=%d raison=0x%08x images_max=%u", la, static_cast<unsigned>(raison), max);
	if (e.journal != nullptr) e.journal(0, t);
	std::fprintf(stderr, "[dlss-g] %s\n", t);
	if (la == 0) return 0;
	if (g.p == nullptr && !Verifie("parametres de generation", ngx.alloue(&g.p))) return 0;
	return max == 0 ? 1 : static_cast<int32_t>(std::min(max, 5u));
}
int32_t GenerationCree(VkCommandBuffer commande, const KytyDlssgFeature* d) {
	const std::lock_guard garde(e.verrou);
	if (g.p == nullptr || g.perdue) return 0;
	if (g.f != nullptr) { e.vieilles.push_back({g.f, e.images}); g.f = nullptr; }
	auto& p = *g.p;
	p.Reset();
	p.Set("CreationNodeMask", 1u); p.Set("VisibilityNodeMask", 1u);
	p.Set("Width", d->width); p.Set("Height", d->height); p.Set("DLSSG.Width", d->width); p.Set("DLSSG.Height", d->height);
	p.Set("DLSSG.BackbufferFormat", static_cast<unsigned int>(d->format));
	p.Set("DLSSG.InternalWidth", d->render_width); p.Set("DLSSG.InternalHeight", d->render_height); p.Set("DLSSG.DynamicResolution", 0u);
	if (!Verifie("creation de la generation DLSS", ngx.cree(e.device, commande, 11, g.p, &g.f)) || g.f == nullptr) { g.f = nullptr; return 0; }
	g.desc = *d;
	return 1;
}
int32_t GenerationEvalue(VkCommandBuffer commande, const KytyDlssgEvaluate* v) {
	const std::lock_guard garde(e.verrou);
	if (g.f == nullptr || g.perdue) return 0;
	auto image = Vue(v->backbuffer, false), profondeur = Vue(v->depth, false), mouvement = Vue(v->motion, false), sortie = Vue(v->output, true), sans = Vue(v->hudless, false);
	auto& p = *g.p;
	p.Set("DLSSG.Backbuffer", static_cast<void*>(&image)); p.Set("DLSSG.Depth", static_cast<void*>(&profondeur)); p.Set("DLSSG.MVecs", static_cast<void*>(&mouvement)); p.Set("DLSSG.OutputInterpolated", static_cast<void*>(&sortie));
	for (const char* n: {"DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.BidirectionalDistortionField", "DLSSG.OutputReal", "DLSSG.OutputDisableInterpolation"}) p.Set(n, static_cast<void*>(nullptr));
	p.Set("DLSSG.HUDLess", v->hudless.image != nullptr ? static_cast<void*>(&sans) : nullptr);
	p.Set("DLSSG.MultiFrameCount", v->multi_frame_count); p.Set("DLSSG.MultiFrameIndex", v->multi_frame_index);
	const float* sources[4] {v->camera_view_to_clip, v->clip_to_camera_view, v->clip_to_prev_clip, v->prev_clip_to_clip};
	const char*  noms[4] {"DLSSG.CameraViewToClip", "DLSSG.ClipToCameraView", "DLSSG.ClipToPrevClip", "DLSSG.PrevClipToClip"};
	for (int i = 0; i < 4; ++i) { std::memcpy(g.m[i], sources[i], sizeof(g.m[i])); p.Set(noms[i], static_cast<void*>(g.m[i])); g.un[i][i] = 1.0f; }
	p.Set("DLSSG.ClipToLensClip", static_cast<void*>(g.un));
	const auto s = [&](const char* n, float x) { p.Set(n, x); };
	const auto u = [&](const char* n, unsigned x) { p.Set(n, x); };
	s("DLSSG.JitterOffsetX", v->jitter_x); s("DLSSG.JitterOffsetY", v->jitter_y);
	// le moteur donne des parts d'image, NGX veut des pixels (comme l'ancien moteur : -largeur, -hauteur)
	s("DLSSG.MvecScaleX", v->mv_scale_x * static_cast<float>(g.desc.render_width)); s("DLSSG.MvecScaleY", v->mv_scale_y * static_cast<float>(g.desc.render_height));
	s("DLSSG.CameraPinholeOffsetX", 0); s("DLSSG.CameraPinholeOffsetY", 0);
	const char* axes[3] {"X", "Y", "Z"};
	for (int i = 0; i < 3; ++i) {
		s((std::string("DLSSG.CameraPos") + axes[i]).c_str(), v->camera_pos[i]); s((std::string("DLSSG.CameraUp") + axes[i]).c_str(), v->camera_up[i]);
		s((std::string("DLSSG.CameraRight") + axes[i]).c_str(), v->camera_right[i]); s((std::string("DLSSG.CameraFwd") + axes[i]).c_str(), v->camera_fwd[i]);
	}
	s("DLSSG.CameraNear", v->camera_near); s("DLSSG.CameraFar", v->camera_far); s("DLSSG.CameraFOV", v->camera_fov); s("DLSSG.CameraAspectRatio", v->camera_aspect);
	u("DLSSG.ColorBuffersHDR", 0); u("DLSSG.DepthInverted", v->depth_inverted != 0 ? 1u : 0u); u("DLSSG.CameraMotionIncluded", 1); u("DLSSG.Reset", v->reset != 0 ? 1u : 0u);
	u("DLSSG.AutomodeOverrideReset", 0); u("DLSSG.NotRenderingGameFrames", 0); u("DLSSG.OrthoProjection", 0); s("DLSSG.MvecInvalidValue", 0);
	u("DLSSG.MvecDilated", 0); u("DLSSG.MvecJittered", 0); u("DLSSG.MenuDetectionEnabled", 0);
	u("DLSSG.MVecsSubrectBaseX", 0); u("DLSSG.MVecsSubrectBaseY", 0); u("DLSSG.MVecsSubrectWidth", mouvement.width); u("DLSSG.MVecsSubrectHeight", mouvement.height);
	u("DLSSG.DepthSubrectBaseX", 0); u("DLSSG.DepthSubrectBaseY", 0); u("DLSSG.DepthSubrectWidth", profondeur.width); u("DLSSG.DepthSubrectHeight", profondeur.height);
	if (!Verifie("image generee DLSS", ngx.evalue(commande, g.f, g.p, nullptr))) { g.perdue = true; return 0; }
	return 1;
}
const KytyDlssApi api {KYTY_DLSS_BRIDGE_ABI, Configurer, ExtensionsInstance, ExtensionsAppareil, Initialiser, Creer, Evaluer, Arreter, GenerationMax, GenerationCree, GenerationEvalue};
}

extern "C" const KytyDlssApi* KytyDlssGetApi() { return &api; }
