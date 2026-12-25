#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_KYTYSHIM_SRC_SHADERSCREENPUBLISH_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_KYTYSHIM_SRC_SHADERSCREENPUBLISH_HPP

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

// Publieur de l'ecran de progression de compilation des shaders (levier "shader-screen").
//
// Cote AgcDriver, on ne dessine rien : le presenter ne presente aucune image pendant la
// precompilation, donc un panneau Vulkan n'aurait aucune surface ou apparaitre. Ce fichier
// ne fait que publier l'avancement recu par ShowPrecompileNotice / ShowManifestProgress
// dans un bloc de memoire partagee NOMME que libSceVideoOut (qui possede la fenetre) lit
// et peint lui-meme.
//
// AUCUN symbole n'est exporte ni importe : le contrat (struct SharedBlock) est duplique
// dans prx/libSceVideoOut/include/ShaderScreen.hpp, chaque module compile sa copie.
//
// Levier 0 (defaut, inerte) : aucun mapping n'est cree, aucune ecriture, aucun journal.

namespace KytyShim::ShaderScreen {

// Doit rester IDENTIQUE a VideoOut::ShaderScreen::SharedBlock (meme ordre, memes tailles).
struct SharedBlock {
	std::uint32_t magic;
	std::uint32_t version;
	std::uint32_t seq;            // seqlock : impair pendant une ecriture
	std::uint32_t visible;        // 1 tant qu'une barre est affichee
	std::uint32_t done;           // shaders et pipelines termines
	std::uint32_t total;          // done + ce qui reste
	std::uint32_t pipelines_left;
	std::uint32_t shaders_left;
	// [archstone-screen] compteurs separes publies par le precompilateur : chacun a son
	// propre total (plus de deduction de l'un par l'autre, qui affichait deux fois le
	// meme chiffre a l'ecran).
	std::uint32_t shaders_done;
	std::uint32_t shaders_total;
	std::uint32_t pipelines_done;
	std::uint32_t pipelines_total;
	std::uint32_t elapsed_ms;     // depuis le premier instantane publie
	std::uint32_t notice_done;    // pipelines termines (avis de precompilation)
	std::uint32_t notice_total;   // pipelines au total
	std::uint32_t notice_visible;
	std::uint64_t stamp_ms;       // GetTickCount64() de la derniere ecriture
};
static_assert(sizeof(SharedBlock) == 72, "SharedBlock doit rester identique cote VideoOut");

inline constexpr std::uint32_t SharedMagic   = 0x35534353u;   // "SCS5"
inline constexpr std::uint32_t SharedVersion = 2;
inline constexpr const wchar_t* SharedName   = L"Local\\ArchstoneShaderScreen_v1";

namespace detail {

struct State {
	bool          started         = false;
	bool          on              = false;
	bool          manifest_visible = false;
	bool          notice_visible  = false;
	std::uint32_t manifest_done   = 0;
	std::uint32_t manifest_total  = 0;
	std::uint32_t manifest_pipes  = 0;
	std::uint32_t manifest_shaders = 0;
	std::uint32_t manifest_sdone  = 0;
	std::uint32_t manifest_stotal = 0;
	std::uint32_t manifest_pdone  = 0;
	std::uint32_t manifest_ptotal = 0;
	std::uint32_t notice_done     = 0;
	std::uint32_t notice_total    = 0;
	// [compteurs-exacts] Avis de precompilation : memes compteurs separes que le manifeste.
	std::uint32_t notice_sdone    = 0;
	std::uint32_t notice_stotal   = 0;
	std::uint32_t notice_pdone    = 0;
	std::uint32_t notice_ptotal   = 0;
	std::uint32_t notice_shaders  = 0;
	std::uint64_t first_ms        = 0;
#ifdef _WIN32
	HANDLE        mapping         = nullptr;
	SharedBlock*  view            = nullptr;
#endif
};

inline State& state() {
	static State s;
	return s;
}

// AUTOMATIQUE : sans reglage, le panneau est actif (defaut 1). APS5_SHADER_SCREEN=0 ou
// "shader-screen 0" dans APS5_TUNE_FILE le coupent. Relu une seule fois.
inline bool leverOn() {
	if (const char* value = std::getenv("APS5_SHADER_SCREEN"); value != nullptr) {
		return std::atoi(value) != 0;
	}
	const char* path = std::getenv("APS5_TUNE_FILE");
	if (path == nullptr || path[0] == '\0') {
		return true;
	}
	std::ifstream file(path);
	if (!file) {
		return true;
	}
	std::string line;
	while (std::getline(file, line)) {
		char name[64] = {};
		int  value    = 0;
		if (std::sscanf(line.c_str(), "%63s %d", name, &value) != 2) {
			continue;
		}
		if (std::strcmp(name, "shader-screen") == 0) {
			return value != 0;
		}
	}
	return true;
}

} // namespace detail

inline bool Enabled() {
	using detail::state;
	auto& s = detail::state();
	if (!s.started) {
		s.started = true;
		s.on      = detail::leverOn();
	}
	return s.on;
}

#ifdef _WIN32

namespace detail {

inline bool attach() {
	auto& s = detail::state();
	if (s.view != nullptr) {
		return true;
	}
	s.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedBlock), SharedName);
	if (s.mapping == nullptr) {
		std::fprintf(stderr, "[shader-screen] CreateFileMapping failed (%lu), panneau inerte\n",
		             static_cast<unsigned long>(GetLastError()));
		std::fflush(stderr);
		s.on = false;
		return false;
	}
	s.view = static_cast<SharedBlock*>(MapViewOfFile(s.mapping, FILE_MAP_WRITE, 0, 0, sizeof(SharedBlock)));
	if (s.view == nullptr) {
		std::fprintf(stderr, "[shader-screen] MapViewOfFile failed (%lu), panneau inerte\n",
		             static_cast<unsigned long>(GetLastError()));
		std::fflush(stderr);
		s.on = false;
		return false;
	}
	std::memset(s.view, 0, sizeof(SharedBlock));
	s.view->magic   = SharedMagic;
	s.view->version = SharedVersion;
	std::fprintf(stderr, "[shader-screen] publieur actif : bloc nomme %ls (%zu octets), levier shader-screen=1\n",
	             SharedName, sizeof(SharedBlock));
	std::fflush(stderr);
	return true;
}

inline void write() {
	auto& s = detail::state();
	if (!s.on || !attach()) {
		return;
	}
	const std::uint64_t now = static_cast<std::uint64_t>(GetTickCount64());
	if (s.first_ms == 0) {
		s.first_ms = now;
	}
	const bool manifest = s.manifest_visible;
	const bool visible  = manifest || s.notice_visible;
	const std::uint32_t done  = manifest ? s.manifest_done : s.notice_done;
	const std::uint32_t total = manifest ? s.manifest_total : s.notice_total;
	const std::uint32_t pipes_left =
	    manifest ? s.manifest_pipes
	             : (s.notice_total > s.notice_done ? s.notice_total - s.notice_done : 0u);
	const std::uint32_t shaders_left = manifest ? s.manifest_shaders : s.notice_shaders;

	SharedBlock* b = s.view;
	const std::uint32_t seq = b->seq;
	b->seq = seq + 1;   // impair : ecriture en cours
	std::atomic_thread_fence(std::memory_order_release);
	b->visible        = visible ? 1u : 0u;
	b->done           = done;
	b->total          = total;
	b->pipelines_left = pipes_left;
	b->shaders_left   = shaders_left;
	b->shaders_done   = manifest ? s.manifest_sdone : s.notice_sdone;
	b->shaders_total  = manifest ? s.manifest_stotal : s.notice_stotal;
	b->pipelines_done = manifest ? s.manifest_pdone : s.notice_pdone;
	b->pipelines_total = manifest ? s.manifest_ptotal : s.notice_ptotal;
	b->elapsed_ms     = static_cast<std::uint32_t>(now - s.first_ms);
	b->notice_done    = s.notice_done;
	b->notice_total   = s.notice_total;
	b->notice_visible = s.notice_visible ? 1u : 0u;
	b->stamp_ms       = now;
	std::atomic_thread_fence(std::memory_order_release);
	b->seq = seq + 2;   // pair : instantane complet
	// [compteurs-exacts] Trace de controle : une ligne par seconde au plus, avec les quatre
	// compteurs reellement publies. Sans elle, impossible de verifier depuis une autre session
	// Windows ce que le bloc contient (Local\ est propre a chaque session).
	{
		static std::uint64_t lastLog = 0;
		if (visible && (lastLog == 0 || now - lastLog >= 1000)) {
			lastLog = now;
			std::fprintf(stderr,
			             "[shader-screen] shaders=%u/%u pipelines=%u/%u melange=%u/%u\n",
			             static_cast<unsigned>(b->shaders_done), static_cast<unsigned>(b->shaders_total),
			             static_cast<unsigned>(b->pipelines_done), static_cast<unsigned>(b->pipelines_total),
			             static_cast<unsigned>(done), static_cast<unsigned>(total));
			std::fflush(stderr);
		}
	}
	std::atomic_thread_fence(std::memory_order_release);
}

} // namespace detail

inline void Notice(bool visible, std::uint32_t done, std::uint32_t total, std::uint32_t shaders_left,
                   std::uint32_t shaders_done = 0, std::uint32_t shaders_total = 0,
                   std::uint32_t pipelines_done = 0, std::uint32_t pipelines_total = 0) {
	if (!Enabled()) {
		return;
	}
	auto& s = detail::state();
	s.notice_visible = visible;
	s.notice_done    = done;
	s.notice_total   = total;
	s.notice_shaders = shaders_left;
	s.notice_sdone   = shaders_done;
	s.notice_stotal  = shaders_total;
	s.notice_pdone   = pipelines_done;
	s.notice_ptotal  = pipelines_total;
	detail::write();
}

inline void Manifest(bool visible, std::uint32_t done, std::uint32_t total, std::uint32_t pipelines_left,
                     std::uint32_t shaders_left, std::uint32_t shaders_done = 0, std::uint32_t shaders_total = 0,
                     std::uint32_t pipelines_done = 0, std::uint32_t pipelines_total = 0) {
	if (!Enabled()) {
		return;
	}
	auto& s = detail::state();
	s.manifest_visible = visible;
	s.manifest_done    = done;
	s.manifest_total   = total;
	s.manifest_pipes   = pipelines_left;
	s.manifest_shaders = shaders_left;
	// [compteurs-exacts] Les quatre compteurs separes etaient ACCEPTES en parametres mais
	// jamais memorises : write() publiait donc toujours zero pour « shaders termines » et
	// « pipelines termines », et le panneau ne pouvait afficher qu'une progression melangee.
	// Le moteur, lui, les calcule deja (pipelinePrecompile.cpp : e.shaders_finished, e.finished).
	s.manifest_sdone   = shaders_done;
	s.manifest_stotal  = shaders_total;
	s.manifest_pdone   = pipelines_done;
	s.manifest_ptotal  = pipelines_total;
	detail::write();
}

#else

inline void Notice(bool, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t = 0,
                   std::uint32_t = 0, std::uint32_t = 0, std::uint32_t = 0) {}
inline void Manifest(bool, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t = 0,
                     std::uint32_t = 0, std::uint32_t = 0, std::uint32_t = 0) {}

#endif

}

#endif
