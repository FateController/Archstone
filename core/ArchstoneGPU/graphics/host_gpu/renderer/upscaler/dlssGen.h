#pragma once
// [dlss-g] Generation d'images DLSS par NGX directement : une evaluation = une image intermediaire, x2 a x6 selon la carte.
// La bibliotheque nvngx_dlssg.dll est celle du SDK Streamline 2.14.16, a cote des autres modeles du paquet.
// Aucune dependance au moteur, pour etre essayee hors jeu (nuit-2212/dlssg/essai.cpp).
#include "graphics/host_gpu/renderer/upscaler/dlss.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace Libs::Graphics::DlssGen {

struct Api {
	int (*init)(const char*, int, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int, const void*) = nullptr;
	int (*capabilities)(Dlss::Parameter**) = nullptr;
	int (*allocate)(Dlss::Parameter**)     = nullptr;
	int (*destroy)(Dlss::Parameter*)       = nullptr;
	int (*create)(VkDevice, VkCommandBuffer, int, Dlss::Parameter*, Dlss::Feature**) = nullptr;
	int (*release)(Dlss::Feature*)         = nullptr;
	int (*evaluate)(VkCommandBuffer, const Dlss::Feature*, Dlss::Parameter*, void*)   = nullptr;
};

inline bool Ok(int result) { return (static_cast<uint32_t>(result) & 0xfff00000u) != 0xbad00000u; }

class Generator {
public:
	// Rend le nombre d'images intermediaires possible entre deux vraies (0 = indisponible). dossier : ou se trouve nvngx_dlssg.dll.
	int Start(VkInstance instance, VkPhysicalDevice gpu, VkDevice device, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa, const std::wstring& dossier) {
		if (m_started) { return m_max; }
		m_started = true;
		m_device  = device;
		wchar_t       folder[260] {};
		unsigned long size = sizeof(folder);
		if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore",
		                 L"NGXPath", RRF_RT_REG_SZ, nullptr, folder, &size) != 0) { return Refuse("pas de pilote NGX", 0); }
		HMODULE module = LoadLibraryW((std::wstring(folder) + L"\\_nvngx.dll").c_str());
		if (module == nullptr) { return Refuse("_nvngx.dll introuvable", 0); }
		const auto bind = [&](auto& f, const char* name) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(GetProcAddress(module, name)); return f != nullptr; };
		if (!bind(m_api.init, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext") || !bind(m_api.capabilities, "NVSDK_NGX_VULKAN_GetCapabilityParameters") ||
		    !bind(m_api.allocate, "NVSDK_NGX_VULKAN_AllocateParameters") || !bind(m_api.destroy, "NVSDK_NGX_VULKAN_DestroyParameters") ||
		    !bind(m_api.create, "NVSDK_NGX_VULKAN_CreateFeature1") || !bind(m_api.release, "NVSDK_NGX_VULKAN_ReleaseFeature") ||
		    !bind(m_api.evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature")) { return Refuse("fonction NGX absente", 0); }
		static std::wstring chemin;
		chemin = dossier;
		static const wchar_t* chemins[1];
		chemins[0] = chemin.c_str();
		struct Info {
			const wchar_t* const* paths;
			uint32_t              count;
			void*                 internal;
			void*                 callback;
			int32_t               level;
			uint8_t               only;
		};
		static const Info info {chemins, 1, nullptr, nullptr, 0, 0};
		const int r = m_api.init("a10e2777-9818-4681-b625-25d71ae45d72", 0, "1.0", chemin.c_str(), instance, gpu, device, gipa, gdpa, 0x15, &info);
		std::fprintf(stderr, "[dlss-g] init=0x%08x\n", static_cast<unsigned>(r));   // deja lance par Streamline : on continue
		if (!Ok(m_api.capabilities(&m_caps)) || m_caps == nullptr) { return Refuse("capacites illisibles", r); }
		int      disponible = 0, raison = 0;
		unsigned max = 0;
		(void)m_caps->Get("FrameGeneration.Available", &disponible);
		(void)m_caps->Get("FrameGeneration.FeatureInitResult", &raison);
		(void)m_caps->Get("DLSSG.MultiFrameCountMax", &max);
		std::fprintf(stderr, "[dlss-g] disponible=%d raison=0x%08x images_max=%u\n", disponible, static_cast<unsigned>(raison), max);
		std::fflush(stderr);
		if (disponible == 0) { return 0; }
		if (!Ok(m_api.allocate(&m_params))) { return Refuse("parametres", 0); }
		m_max = max == 0 ? 1 : static_cast<int>(max);
		return m_max;
	}
	[[nodiscard]] int  Max() const { return m_max; }
	[[nodiscard]] bool Failed() const { return m_failed; }

	bool Matches(uint32_t width, uint32_t height, VkFormat format, uint32_t rw, uint32_t rh) const {
		return m_feature != nullptr && m_width == width && m_height == height && m_format == format && m_rw == rw && m_rh == rh;
	}
	void Release() {   // la carte ne doit plus s'en servir
		if (m_feature != nullptr) { (void)m_api.release(m_feature); m_feature = nullptr; }
	}
	bool Create(VkCommandBuffer command, uint32_t width, uint32_t height, VkFormat format, uint32_t rw, uint32_t rh) {
		auto& p = *m_params;
		p.Reset();
		p.Set("CreationNodeMask", 1u);
		p.Set("VisibilityNodeMask", 1u);
		p.Set("Width", width);
		p.Set("Height", height);
		p.Set("DLSSG.Width", width);
		p.Set("DLSSG.Height", height);
		p.Set("DLSSG.BackbufferFormat", static_cast<unsigned int>(format));
		p.Set("DLSSG.InternalWidth", rw);
		p.Set("DLSSG.InternalHeight", rh);
		p.Set("DLSSG.DynamicResolution", 0u);
		const int r = m_api.create(m_device, command, 11, m_params, &m_feature);
		std::fprintf(stderr, "[dlss-g] creation %ux%u format %d, entrees %ux%u : 0x%08x\n", width, height, static_cast<int>(format), rw, rh, static_cast<unsigned>(r));
		std::fflush(stderr);
		if (!Ok(r)) { m_feature = nullptr; m_failed = true; return false; }
		m_width = width; m_height = height; m_format = format; m_rw = rw; m_rh = rh;
		return true;
	}

	struct Frame {
		Dlss::Resource color {}, depth {}, motion {}, output {};
		float          motion_scale[2] {};   // vers des pixels, en direction de l'image precedente
		unsigned       count = 1, index = 1;
		bool           reset = false;
		float          fov_y = 0.75f, near_plane = 0.1f;
	};
	bool Evaluate(VkCommandBuffer command, Frame& f) {
		// Projection a profondeur inversee, lointain a l'infini ; le mouvement de la camera est deja dans les vecteurs.
		const float aspect = static_cast<float>(m_width) / static_cast<float>(m_height), h = 1.0f / std::tan(f.fov_y * 0.5f);
		m_view_clip[0][0] = h / aspect; m_view_clip[1][1] = h; m_view_clip[2][3] = 1.0f; m_view_clip[3][2] = f.near_plane;
		m_clip_view[0][0] = aspect / h; m_clip_view[1][1] = 1.0f / h; m_clip_view[2][3] = 1.0f / f.near_plane; m_clip_view[3][2] = 1.0f;
		for (int i = 0; i < 4; i++) { m_identity[i][i] = 1.0f; }
		auto& p = *m_params;
		const auto res = [&](const char* n, Dlss::Resource& r) { p.Set(n, static_cast<void*>(&r)); };
		const auto mat = [&](const char* n, float (&m)[4][4]) { p.Set(n, static_cast<void*>(m)); };
		res("DLSSG.Backbuffer", f.color); res("DLSSG.Depth", f.depth); res("DLSSG.MVecs", f.motion); res("DLSSG.OutputInterpolated", f.output);
		for (const char* n: {"DLSSG.HUDLess", "DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.BidirectionalDistortionField", "DLSSG.OutputReal", "DLSSG.OutputDisableInterpolation"}) { p.Set(n, static_cast<void*>(nullptr)); }
		p.Set("DLSSG.MultiFrameCount", f.count);
		p.Set("DLSSG.MultiFrameIndex", f.index);
		mat("DLSSG.CameraViewToClip", m_view_clip); mat("DLSSG.ClipToCameraView", m_clip_view); mat("DLSSG.ClipToLensClip", m_identity);
		mat("DLSSG.ClipToPrevClip", m_identity); mat("DLSSG.PrevClipToClip", m_identity);
		const auto s = [&](const char* n, float v) { p.Set(n, v); };
		const auto u = [&](const char* n, unsigned v) { p.Set(n, v); };
		s("DLSSG.JitterOffsetX", 0); s("DLSSG.JitterOffsetY", 0);
		s("DLSSG.MvecScaleX", f.motion_scale[0]); s("DLSSG.MvecScaleY", f.motion_scale[1]);
		s("DLSSG.CameraPinholeOffsetX", 0); s("DLSSG.CameraPinholeOffsetY", 0);
		s("DLSSG.CameraPosX", 0); s("DLSSG.CameraPosY", 0); s("DLSSG.CameraPosZ", 0);
		s("DLSSG.CameraUpX", 0); s("DLSSG.CameraUpY", 1); s("DLSSG.CameraUpZ", 0);
		s("DLSSG.CameraRightX", 1); s("DLSSG.CameraRightY", 0); s("DLSSG.CameraRightZ", 0);
		s("DLSSG.CameraFwdX", 0); s("DLSSG.CameraFwdY", 0); s("DLSSG.CameraFwdZ", 1);
		s("DLSSG.CameraNear", f.near_plane); s("DLSSG.CameraFar", 100000.0f); s("DLSSG.CameraFOV", f.fov_y); s("DLSSG.CameraAspectRatio", aspect);
		u("DLSSG.ColorBuffersHDR", 0); u("DLSSG.DepthInverted", 1); u("DLSSG.CameraMotionIncluded", 1);
		u("DLSSG.Reset", f.reset ? 1u : 0u); u("DLSSG.AutomodeOverrideReset", 0); u("DLSSG.NotRenderingGameFrames", 0); u("DLSSG.OrthoProjection", 0);
		s("DLSSG.MvecInvalidValue", 0); u("DLSSG.MvecDilated", 0); u("DLSSG.MvecJittered", 0); u("DLSSG.MenuDetectionEnabled", 0);
		u("DLSSG.MVecsSubrectBaseX", 0); u("DLSSG.MVecsSubrectBaseY", 0); u("DLSSG.MVecsSubrectWidth", f.motion.width); u("DLSSG.MVecsSubrectHeight", f.motion.height);
		u("DLSSG.DepthSubrectBaseX", 0); u("DLSSG.DepthSubrectBaseY", 0); u("DLSSG.DepthSubrectWidth", f.depth.width); u("DLSSG.DepthSubrectHeight", f.depth.height);
		const int r = m_api.evaluate(command, m_feature, m_params, nullptr);
		if (!Ok(r)) {
			std::fprintf(stderr, "[dlss-g] evaluation %u/%u : 0x%08x, generation DLSS coupee\n", f.index, f.count, static_cast<unsigned>(r));
			std::fflush(stderr);
			m_failed = true;
			return false;
		}
		return true;
	}

private:
	int Refuse(const char* raison, int code) {
		std::fprintf(stderr, "[dlss-g] indisponible : %s (0x%08x)\n", raison, static_cast<unsigned>(code));
		std::fflush(stderr);
		return 0;
	}
	Api              m_api;
	VkDevice         m_device  = nullptr;
	Dlss::Parameter* m_caps    = nullptr;
	Dlss::Parameter* m_params  = nullptr;
	Dlss::Feature*   m_feature = nullptr;
	uint32_t         m_width = 0, m_height = 0, m_rw = 0, m_rh = 0;
	VkFormat         m_format = VK_FORMAT_UNDEFINED;
	int              m_max     = 0;
	bool             m_started = false, m_failed = false;
	float            m_view_clip[4][4] {}, m_clip_view[4][4] {}, m_identity[4][4] {};
};

}   // namespace Libs::Graphics::DlssGen
