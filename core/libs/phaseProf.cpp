// phaseProf.cpp - levier 35 "phase-prof" : imprimeur et alimentation du levier.
//
// Compile dans libSceAgcDriver (core/libs/CMakeLists.txt, a cote de residentCtrPrinter.cpp) :
// c'est le seul module dont le stderr atteint le log du jeu. Les sites instrumentes (graphicsRun,
// renderDraw, pageManager, bufferCache, commandScheduler, SrtWalker, Attentes) ecrivent dans le
// bloc partage "Local\\APS5PhaseProf_v1" sans referencer aucun symbole d'ici.
//
// Levier : levier 35 = slot 31 de Tune.cpp, variable d'environnement APS5_PHASE_PROF, defaut 0.
// Trois sources, dans cet ordre : tune.txt (slot 31, bascule a chaud), APS5_PHASE_PROF, puis
// liaison\phase-prof.txt (relu toutes les 500 ms). La premiere source non nulle gagne : pour
// eteindre, il faut remettre a 0 la source qui arme.
//
// Sortie, toutes les 10 s, triee par part decroissante :
//   [phase-prof] <nom> ms/img=<x.xx> part=<p.p>% n=<appels> moy_us=<x.xx>
//   [phase-prof] total ms/img=<somme> fps=<x.x> frames=<n> ms_img_mural=<x.xx> couverture=<p.p>%
// ms/img est normalise par les IMAGES ecoulees dans la fenetre (compteur du moteur, Aps5WaitFrame),
// pas par le temps : une phase a 3 ms/img coute 3 ms de CPU par image, quel que soit le fps.
// part est la part dans la SOMME des phases mesurees ; couverture dit quelle part du temps mural
// de l'image cette somme represente (le reste = attentes, sommeil, GPU, code non instrumente).

#include "phaseProf.h"
#include "resReval.h"   // [res-reval] levier 40

#if defined(_WIN32)

#include <cstdio>
#include <cstdlib>

extern "C" int Aps5TuneGet(int slot);   // Tune.cpp, meme PRX : leviers relus en direct

namespace {

constexpr int       kLeverSlot = 31;      // levier 35 (slot 31 depuis kSlots = 32)
constexpr ULONGLONG kReportMs  = 10000;
constexpr DWORD     kPollMs    = 500;

const char* LeverPath() {
	static char       path[MAX_PATH] = {};
	static const bool ready          = [] {
        const char* dir = std::getenv("APS5_LEVER_DIR");
        if (dir != nullptr) {
            std::snprintf(path, sizeof(path), "%s\\phase-prof.txt", dir);
        } else {
            std::snprintf(path, sizeof(path), "%s",
                          "D:\\Games\\DS-Remake-Recomp\\liaison\\phase-prof.txt");
        }
        return true;
    }();
	(void) ready;
	return path;
}

int ReadLeverFile(int fallback) {
	auto* file = std::fopen(LeverPath(), "rb");
	if (file == nullptr) {
		return fallback;
	}
	char       buffer[32] = {};
	const auto read       = std::fread(buffer, 1, sizeof(buffer) - 1, file);
	std::fclose(file);
	return read != 0 ? std::atoi(buffer) : fallback;
}

int ReadLever() {
	const int tune = Aps5TuneGet(kLeverSlot);   // 0 si Tune n'a pas demarre
	if (tune != 0) {
		return tune;
	}
	const char* env = std::getenv("APS5_PHASE_PROF");
	if (env != nullptr && std::atoi(env) != 0) {
		return std::atoi(env);
	}
	return ReadLeverFile(0);
}

void ResetWindow(Aps5PhaseProf::Block* block) {
	for (int i = 0; i < Aps5PhaseProf::kPhaseCount; ++i) {
		InterlockedExchange64(&block->calls[i], 0);
		InterlockedExchange64(&block->ticks[i], 0);
	}
}

// [res-reval] levier 40 : levier 40 = variable d'environnement APS5_RES_REVALIDATE, puis
// liaison\res-reval.txt (relu toutes les 500 ms). Defaut 0 = aucun compteur, aucune ligne, aucun
// appel QPC. 1 = compteurs + reprise sans re-materialisation. 2 = compteurs seuls (temoin du
// meme run, meme surcout, marche complete).
const char* ResRevalPath() {
	static char       path[MAX_PATH] = {};
	static const bool ready          = [] {
		const char* dir = std::getenv("APS5_LEVER_DIR");
		if (dir != nullptr) {
			std::snprintf(path, sizeof(path), "%s\\res-reval.txt", dir);
		} else {
			std::snprintf(path, sizeof(path), "%s",
			              "D:\\Games\\DS-Remake-Recomp\\liaison\\res-reval.txt");
		}
		return true;
	}();
	(void)ready;
	return path;
}

int ReadResRevalFile(int fallback) {
	auto* file = std::fopen(ResRevalPath(), "rb");
	if (file == nullptr) {
		return fallback;
	}
	char       buffer[32] = {};
	const auto read       = std::fread(buffer, 1, sizeof(buffer) - 1, file);
	std::fclose(file);
	return read != 0 ? std::atoi(buffer) : fallback;
}

int ReadResReval() {
	const char* env = std::getenv("APS5_RES_REVALIDATE");
	if (env != nullptr) {
		const int value = std::atoi(env);
		if (value != 0) {
			return value;
		}
	}
	return ReadResRevalFile(0);
}

void ResetResRevalWindow(Aps5ResReval::Block* block) {
	InterlockedExchange64(&block->essais, 0);
	InterlockedExchange64(&block->ok, 0);
	InterlockedExchange64(&block->echecs, 0);
	for (int i = 0; i < 6; ++i) {
		InterlockedExchange64(&block->motif[i], 0);
	}
	for (int i = 0; i < Aps5ResReval::kWhy2Count; ++i) {
		InterlockedExchange64(&block->m2[i], 0);
	}
	for (int i = 0; i < Aps5ResReval::kTakeCount; ++i) {
		InterlockedExchange64(&block->take[i], 0);
	}
	for (int i = 0; i < Aps5ResReval::kPartCount; ++i) {
		InterlockedExchange64(&block->calls[i], 0);
		InterlockedExchange64(&block->ticks[i], 0);
	}
	InterlockedExchange64(&block->nocompile, 0);
	InterlockedExchange64(&block->pub, 0);
}

// Une seule ligne, toutes les 10 s. `frames` et `freq` viennent du rapport phase-prof : c'est la
// meme fenetre, donc ms/img est comparable a la ligne [phase-prof] pipe-state du meme tick.
void PrintResReval(Aps5ResReval::Block* block, LONG64 frames, double freq) {
	const auto exchange = [](volatile LONG64* slot) {
		return static_cast<long long>(InterlockedExchange64(slot, 0));
	};
	const long long essais    = exchange(&block->essais);
	const long long ok        = exchange(&block->ok);
	const long long echecs    = exchange(&block->echecs);
	const long long nocompile = exchange(&block->nocompile);
	const long long pub       = exchange(&block->pub);
	const long long m1 = exchange(&block->motif[1]);
	const long long m2 = exchange(&block->motif[2]);
	const long long m3 = exchange(&block->motif[3]);
	const long long m4 = exchange(&block->motif[4]);
	const long long m5 = exchange(&block->motif[5]);
	const long long no_key = exchange(&block->m2[0]);
	const long long full   = exchange(&block->m2[1]);
	const long long skip   = exchange(&block->m2[2]);
	const long long call   = exchange(&block->m2[3]);
	const long long heap   = exchange(&block->m2[4]);
	const long long t_ok    = exchange(&block->take[0]);
	const long long t_stale = exchange(&block->take[1]);
	const long long t_gpu   = exchange(&block->take[2]);
	const long long t_addr  = exchange(&block->take[3]);
	const long long mres_calls  = exchange(&block->calls[0]);
	const long long mres_ticks  = exchange(&block->ticks[0]);
	const long long reval_calls = exchange(&block->calls[1]);
	const long long reval_ticks = exchange(&block->ticks[1]);
	const double    mres_ms_img =
	    frames > 0 ? static_cast<double>(mres_ticks) / freq * 1000.0 / static_cast<double>(frames) : 0.0;
	const double mres_us = mres_calls > 0
	                           ? static_cast<double>(mres_ticks) / freq * 1e6 / static_cast<double>(mres_calls)
	                           : 0.0;
	const double reval_us = reval_calls > 0
	                            ? static_cast<double>(reval_ticks) / freq * 1e6 / static_cast<double>(reval_calls)
	                            : 0.0;
	std::fprintf(stderr,
	             "[res-reval] actif mode=%lld essais=%lld ok=%lld echecs=%lld "
	             "motif(1/2/3/4/5)=%lld/%lld/%lld/%lld/%lld "
	             "m2(nokey/full/skip/call/heap)=%lld/%lld/%lld/%lld/%lld nocompile=%lld "
	             "pref(pub/ok/stale/gpu/addr)=%lld/%lld/%lld/%lld/%lld "
	             "mres ms/img=%.2f n=%lld moy_us=%.1f reval n=%lld moy_us=%.1f img=%lld\n",
	             static_cast<long long>(block->mode), essais, ok, echecs, m1, m2, m3, m4, m5, no_key,
	             full, skip, call, heap, nocompile, pub, t_ok, t_stale, t_gpu, t_addr, mres_ms_img,
	             mres_calls, mres_us, reval_calls, reval_us, static_cast<long long>(frames));
	std::fflush(stderr);
}

DWORD WINAPI Loop(LPVOID) {
	auto* block = Aps5PhaseProf::Mapping();
	if (block == nullptr) {
		return 0;
	}
	ULONGLONG window_ms      = GetTickCount64();
	LONG64    frames_at_start = 0;
	int       last           = -1;
	int       last_res       = -1;
	Aps5ResReval::Block* res_block = nullptr;
	for (;;) {
		Sleep(kPollMs);
		const int lever = ReadLever();
		// [res-reval] levier 40 : meme boucle, meme cadence. Le mode 0 n'arme rien et n'imprime
		// rien ; les sites comptes ne font alors qu'un test de pointeur.
		const int res_lever = ReadResReval();
		if (res_lever != last_res) {
			res_block = Aps5ResReval::Mapping();
			if (res_block != nullptr) {
				ResetResRevalWindow(res_block);
				res_block->mode = res_lever > 0 ? res_lever : 0;
				res_block->on   = res_lever > 0 ? 1 : 0;
				if (res_lever > 0) {
					std::fprintf(stderr,
					             "[res-reval] actif mode=%d (levier 40, rapport 10 s, QPC %lld Hz)\n",
					             res_lever,
					             static_cast<long long>(block->freq > 0 ? block->freq : 0));
				} else {
					std::fprintf(stderr,
					             "[res-reval] inactif : levier=0, aucun compteur, aucun appel QPC\n");
				}
				std::fflush(stderr);
			}
			last_res = res_lever;
		}
		if (lever != last) {
			if (lever > 0) {
				if (block->freq <= 0) {
					LARGE_INTEGER freq {};
					QueryPerformanceFrequency(&freq);
					block->freq = freq.QuadPart > 0 ? freq.QuadPart : 1;
				}
				ResetWindow(block);
				block->lever = lever;
				block->on    = 1;   // arme APRES la frequence : un site ne mesure jamais sans freq
				window_ms       = GetTickCount64();
				frames_at_start = block->frame;
				std::fprintf(stderr,
				             "[phase-prof] actif : levier=%d (levier 35, rapport 10 s, QPC %lld Hz)\n",
				             lever, static_cast<long long>(block->freq));
			} else {
				block->on    = 0;
				block->lever = 0;
				ResetWindow(block);
				std::fprintf(stderr,
				             "[phase-prof] inactif : levier=0, aucune mesure, aucun appel QPC\n");
			}
			std::fflush(stderr);
			last = lever;
		}
		if (lever <= 0 && res_lever <= 0) {
			continue;
		}
		const ULONGLONG now = GetTickCount64();
		if (now - window_ms < kReportMs) {
			continue;
		}

		LONG64 calls[Aps5PhaseProf::kPhaseCount] = {};
		LONG64 ticks[Aps5PhaseProf::kPhaseCount] = {};
		for (int i = 0; i < Aps5PhaseProf::kPhaseCount; ++i) {
			calls[i] = InterlockedExchange64(&block->calls[i], 0);
			ticks[i] = InterlockedExchange64(&block->ticks[i], 0);
		}
		const LONG64 frame_wall_ticks = InterlockedExchange64(&block->frame_wall, 0);
		LONG64 frames = block->frame - frames_at_start;
		frames_at_start     = block->frame;
		const double seconds = static_cast<double>(now - window_ms) / 1000.0;
		window_ms            = now;
		if (res_lever > 0 && res_block != nullptr) {
			// Le levier 40 peut tourner sans phase-prof : frames vaut alors 0 et ms/img aussi,
			// mais les compteurs restent lisibles (c'est eux qui portent le diagnostic).
			PrintResReval(res_block, frames > 0 ? frames : 0,
			              static_cast<double>(block->freq > 0 ? block->freq : 1));
		}
		// [boucle-perf v2] Une fenetre sans image doit quand meme publier les compteurs : c'est
		// pendant un demarrage bloque qu'on a besoin de savoir quelle phase accumule les appels.
		const bool   have_frames = frames > 0;
		const double nframes     = have_frames ? static_cast<double>(frames) : 1.0;
		const double freq = static_cast<double>(block->freq > 0 ? block->freq : 1);

		double ms_img[Aps5PhaseProf::kPhaseCount] = {};
		double moy_us[Aps5PhaseProf::kPhaseCount] = {};
		double total                              = 0.0;
		for (int i = 0; i < Aps5PhaseProf::kPhaseCount; ++i) {
			const double seconds_phase = static_cast<double>(ticks[i]) / freq;
			ms_img[i]                  = seconds_phase * 1000.0 / nframes;
			moy_us[i] = calls[i] > 0 ? seconds_phase * 1e6 / static_cast<double>(calls[i]) : 0.0;
		total += ms_img[i];
		}

		int order[Aps5PhaseProf::kPhaseCount] = {};
		for (int i = 0; i < Aps5PhaseProf::kPhaseCount; ++i) {
			order[i] = i;
		}
		for (int i = 0; i < Aps5PhaseProf::kPhaseCount; ++i) {
			for (int j = i + 1; j < Aps5PhaseProf::kPhaseCount; ++j) {
				if (ms_img[order[j]] > ms_img[order[i]]) {
					const int swap = order[i];
					order[i]       = order[j];
					order[j]       = swap;
				}
			}
		}

		const double wall_ms_img = have_frames && seconds > 0 ? seconds * 1000.0 / nframes : 0.0;
		// [boucle-perf v2] Le fil de flip : duree murale de ses images, et residu non explique.
		// `explique` doit tendre vers 100 % ; tant qu'il ne le fait pas, les ms manquantes sont
		// nommees par la ligne frame-resid, pas subies.
		const double frame_ms = static_cast<double>(frame_wall_ticks) / freq * 1000.0 / nframes;
		if (have_frames) {
			const double resid_ms =
			    ms_img[static_cast<int>(Aps5PhaseProf::Phase::kFrameResid)];
			std::fprintf(stderr,
			             "[phase-prof] image-fil-flip ms/img=%.2f residu=%.2f explique=%.1f%% "
			             "images=%lld\n",
			             frame_ms, resid_ms,
			             frame_ms > 0.0 ? ((frame_ms - resid_ms) * 100.0 / frame_ms) : 0.0,
			             static_cast<long long>(frames));
		}
		for (int k = 0; k < Aps5PhaseProf::kPhaseCount; ++k) {
			const int i = order[k];
			if (calls[i] == 0 && ticks[i] == 0) {
				continue;   // phase non sollicitee dans cette fenetre : pas de ligne a 0.00
			}
			const double part = total > 0.0 ? ms_img[i] * 100.0 / total : 0.0;
			std::fprintf(stderr, "[phase-prof] %-11s ms/img=%.2f part=%5.1f%% n=%lld moy_us=%.2f\n",
			             Aps5PhaseProf::PhaseName(static_cast<Aps5PhaseProf::Phase>(i)), ms_img[i],
			             part, static_cast<long long>(calls[i]), moy_us[i]);
		}
		std::fprintf(stderr,
		             "[phase-prof] total ms/img=%.2f fps=%.1f frames=%lld ms_img_mural=%.2f "
		             "couverture=%.1f%%\n",
		             total, seconds > 0 ? static_cast<double>(frames) / seconds : 0.0,
		             static_cast<long long>(frames), wall_ms_img,
		             wall_ms_img > 0.0 ? total * 100.0 / wall_ms_img : 0.0);
		std::fflush(stderr);
	}
	return 0;
}

struct Bootstrap {
	Bootstrap() {
		auto* block = Aps5PhaseProf::Mapping();   // publie le bloc pour tous les modules
		Aps5ResReval::Mapping();                  // [res-reval] levier 40 : idem
		if (block == nullptr) {
			return;
		}
		// Le fil n'est cree que si un levier est present : sans APS5_PHASE_PROF, sans
		// APS5_TUNE_FILE et sans liaison\phase-prof.txt, le processus ne demarre aucun fil et ne
		// fait aucune lecture QPC.
		const bool wanted = std::getenv("APS5_PHASE_PROF") != nullptr ||
		                    std::getenv("APS5_TUNE_FILE") != nullptr ||
		                    ReadLeverFile(-1) >= 0 || ReadResReval() > 0;
		if (!wanted) {
			return;
		}
		const auto handle = CreateThread(nullptr, 0, &Loop, nullptr, 0, nullptr);
		if (handle != nullptr) {
			CloseHandle(handle);
		}
	}
};

Bootstrap g_bootstrap;

}   // namespace

#else

namespace {
struct Bootstrap {
	Bootstrap() {}
};
Bootstrap g_bootstrap;
}   // namespace

#endif
