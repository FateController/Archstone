// pipeFast.cpp - levier 37 "pipe-fast" : imprimeur et alimentation du levier.
//
// Compile dans libSceAgcDriver (core/libs/CMakeLists.txt, a cote de phaseProf.cpp) : c'est le
// seul module dont le stderr atteint le log du jeu. Les sites instrumentes (shader.cpp,
// pipelineCache.cpp, programLock.cpp, Attentes.cpp) ecrivent dans le bloc partage
// "Local\\APS5PipeFast_v1" sans referencer aucun symbole d'ici.
//
// Levier : levier 37 = slot 37 de Tune.cpp, variable d'environnement APS5_PIPE_FAST, defaut 0.
// Trois sources, dans cet ordre : tune.txt (slot 37, bascule a chaud), APS5_PIPE_FAST, puis
// liaison\pipe-fast.txt (relu toutes les 500 ms). La premiere source non nulle gagne : pour
// eteindre, il faut remettre a 0 la source qui arme.
//
// Levier 38 = slot 38 de Tune.cpp, variable d'environnement APS5_PIPE_ASYNC, defaut 0. Memes
// trois sources, dans le meme ordre : tune.txt (slot 38), APS5_PIPE_ASYNC, liaison\pipe-async.txt.
// La VALEUR du levier 38 est le budget de rejets consecutifs par programme (1..8, 2 = reference).
//
// Sortie, toutes les 10 s, uniquement quand le levier est a 1 :
//   [pipe-fast] actif : levier=37 (rapport 10 s, QPC <hz> Hz)                  (au demarrage)
//   [pipe-fast] hits=<n> miss=<n> evites=<n> ms/img=<x.xx>                     (preuve)
//   [pipe-fast-split] prep=.. lock=.. lookup=.. pipe-key=.. ms/img  n=.. moy_us=.. retries=..
//   [pipe-fast-split] dont build=.. wait=.. ms/img  n=.. moy_us=..
// Sortie du levier 38, toutes les 10 s, uniquement quand il est arme :
//   [pipe-async] actif : levier=38 budget=<b> (rapport 10 s, QPC <hz> Hz)      (au demarrage)
//   [pipe-async] diferees=<n> depot=<n> reutil=<n> repli=<n> jobs=<n> ok=<n> dif/img=<x.xx> us/compile=<x>
// diferees = draws rejetes (rejoues a l'image suivante), depot = jobs deposes au pool, reutil =
// rejets alors qu'un job etait deja en vol, repli = budget epuise donc chemin synchrone, jobs/ok =
// jobs 38 executes par le pool et ayant produit un module, dif/img = rejets par image, us/compile
// = duree moyenne d'un job de compilation du pool. Ce que ces compteurs prouvent : dif/img > 0 et
// la disparition de kBuild/kWait du levier 37 (le travail a quitte le fil de draw), avec ok/jobs
// proche de 1 (le pool rend bien les modules : les draws rejoues les trouvent).
// ms/img est la somme des QUATRE composants disjoints, normalisee par les IMAGES de la fenetre :
// c'est directement comparable a la ligne "pipe-state ms/img=" du levier 35 (8,24 ms/img au run
// ph1). build et wait sont des sous-parties de lookup (imbriquees), donc affichees a part et
// jamais ajoutees au total. hits/miss portent sur le memo de ShaderGetMappedData ; evites compte
// les couples mutex+find supprimes (= hits) ; retries compte les GetGraphicsPipeline qui ont rendu
// nullptr (draw rejoue a l'image suivante) : un retry eleve signifie que la phase mesure du
// travail jete.

#include "pipeFast.h"

#if defined(_WIN32)

#include <cstdio>
#include <cstdlib>

extern "C" int Aps5TuneGet(int slot);   // Tune.cpp, meme PRX : leviers relus en direct

namespace {

constexpr int       kLeverSlot = 37;      // levier 37 (kSlots >= 38 dans Tune.cpp)
constexpr int       kAsyncSlot = 38;      // levier 38 (kSlots >= 39 dans Tune.cpp)
constexpr ULONGLONG kReportMs  = 10000;
constexpr DWORD     kPollMs    = 500;

// Dossier des fichiers leviers : le meme que le lanceur, et le meme defaut que le levier 37.
const char* LeverDir() {
	const char* dir = std::getenv("APS5_LEVER_DIR");
	return dir != nullptr ? dir : "D:\\Games\\DS-Remake-Recomp\\liaison";
}

bool ReadLeverFile(const char* name, int& value) {
	char path[MAX_PATH] = {};
	std::snprintf(path, sizeof(path), "%s\\%s", LeverDir(), name);
	auto* file = std::fopen(path, "rb");
	if (file == nullptr) {
		return false;
	}
	char       buffer[32] = {};
	const auto read       = std::fread(buffer, 1, sizeof(buffer) - 1, file);
	std::fclose(file);
	if (read == 0) {
		return false;
	}
	value = std::atoi(buffer);
	return true;
}

// Trois sources, dans cet ordre : tune.txt (bascule a chaud), variable d'environnement, fichier.
int ReadLever(int slot, const char* env_name, const char* file_name) {
	const int tune = Aps5TuneGet(slot);   // 0 si Tune n'a pas demarre
	if (tune != 0) {
		return tune;
	}
	const char* env = std::getenv(env_name);
	if (env != nullptr && std::atoi(env) != 0) {
		return std::atoi(env);
	}
	int value = 0;
	return ReadLeverFile(file_name, value) ? value : 0;
}

void ResetWindow(Aps5PipeFast::Block* block) {
	for (int i = 0; i < Aps5PipeFast::kPartCount; ++i) {
		InterlockedExchange64(&block->calls[i], 0);
		InterlockedExchange64(&block->ticks[i], 0);
	}
	InterlockedExchange64(&block->hits, 0);
	InterlockedExchange64(&block->misses, 0);
	InterlockedExchange64(&block->evites, 0);
	InterlockedExchange64(&block->retries, 0);
	InterlockedExchange64(&block->async_defer, 0);
	InterlockedExchange64(&block->async_queue, 0);
	InterlockedExchange64(&block->async_reuse, 0);
	InterlockedExchange64(&block->async_fallback, 0);
	InterlockedExchange64(&block->async_jobs, 0);
	InterlockedExchange64(&block->async_ok, 0);
	InterlockedExchange64(&block->async_ticks, 0);
}

void EnsureFreq(Aps5PipeFast::Block* block) {
	if (block->freq <= 0) {
		LARGE_INTEGER freq {};
		QueryPerformanceFrequency(&freq);
		block->freq = freq.QuadPart > 0 ? freq.QuadPart : 1;
	}
}

DWORD WINAPI Loop(LPVOID) {
	auto* block = Aps5PipeFast::Mapping();
	if (block == nullptr) {
		return 0;
	}
	ULONGLONG window_ms      = GetTickCount64();
	LONG64    frames_at_start = 0;
	int       last           = -1;
	int       last_async     = -1;
	for (;;) {
		Sleep(kPollMs);
		const int lever = ReadLever(kLeverSlot, "APS5_PIPE_FAST", "pipe-fast.txt");
		int       async = ReadLever(kAsyncSlot, "APS5_PIPE_ASYNC", "pipe-async.txt");
		async           = async < 0 ? 0 : (async > Aps5PipeFast::kAsyncBudgetMax ? Aps5PipeFast::kAsyncBudgetMax : async);
		bool changed    = false;
		if (lever != last) {
			if (lever > 0) {
				EnsureFreq(block);
				ResetWindow(block);
				block->lever = lever;
				block->on    = 1;   // arme APRES la frequence : un site ne mesure jamais sans freq
				std::fprintf(stderr,
				             "[pipe-fast] actif : levier=%d (rapport 10 s, QPC %lld Hz)\n", lever,
				             static_cast<long long>(block->freq));
			} else {
				block->on    = 0;
				block->lever = 0;
				ResetWindow(block);
				// Levier 0 : aucune ligne, sauf si on vient de l'eteindre a chaud (1 -> 0), ou la
				// ligne documente la transition. Au demarrage a 0, `last` vaut -1 : rien.
				if (last >= 0) {
					std::fprintf(stderr,
					             "[pipe-fast] inactif : levier=0, aucun memo, aucun QPC, aucune ligne\n");
				}
			}
			last    = lever;
			changed = true;
		}
		if (async != last_async) {
			if (async > 0) {
				EnsureFreq(block);
				ResetWindow(block);
				block->async_budget = async;
				block->async_on     = 1;   // arme APRES la frequence et le budget
				std::fprintf(stderr,
				             "[pipe-async] actif : levier=38 budget=%d (rapport 10 s, QPC %lld Hz)\n",
				             async, static_cast<long long>(block->freq));
			} else {
				block->async_on     = 0;
				block->async_budget = 0;
				ResetWindow(block);
				if (last_async > 0) {
					std::fprintf(stderr,
					             "[pipe-async] inactif : levier=0, compilation sur le fil de draw, aucune ligne\n");
				}
			}
			last_async = async;
			changed    = true;
		}
		if (changed) {
			std::fflush(stderr);
			window_ms       = GetTickCount64();
			frames_at_start = block->frame;
		}
		if (lever <= 0 && async <= 0) {
			continue;
		}
		const ULONGLONG now = GetTickCount64();
		if (now - window_ms < kReportMs) {
			continue;
		}

		LONG64 calls[Aps5PipeFast::kPartCount] = {};
		LONG64 ticks[Aps5PipeFast::kPartCount] = {};
		for (int i = 0; i < Aps5PipeFast::kPartCount; ++i) {
			calls[i] = InterlockedExchange64(&block->calls[i], 0);
			ticks[i] = InterlockedExchange64(&block->ticks[i], 0);
		}
		const LONG64 hits    = InterlockedExchange64(&block->hits, 0);
		const LONG64 misses  = InterlockedExchange64(&block->misses, 0);
		const LONG64 evites  = InterlockedExchange64(&block->evites, 0);
		const LONG64 retries = InterlockedExchange64(&block->retries, 0);
		const LONG64 frames  = block->frame - frames_at_start;
		frames_at_start      = block->frame;
		const double seconds = static_cast<double>(now - window_ms) / 1000.0;
		window_ms            = now;
		if (frames <= 0) {   // aucune image dans la fenetre : rien a normaliser
			continue;
		}
		const double freq = static_cast<double>(block->freq > 0 ? block->freq : 1);

		double ms_img[Aps5PipeFast::kPartCount] = {};
		double moy_us[Aps5PipeFast::kPartCount] = {};
		double total                            = 0.0;
		for (int i = 0; i < Aps5PipeFast::kPartCount; ++i) {
			const double seconds_part = static_cast<double>(ticks[i]) / freq;
			ms_img[i]                 = seconds_part * 1000.0 / static_cast<double>(frames);
			moy_us[i] = calls[i] > 0 ? seconds_part * 1e6 / static_cast<double>(calls[i]) : 0.0;
			if (i < Aps5PipeFast::kTopCount) {
				total += ms_img[i];   // seuls les postes disjoints s'additionnent
			}
		}

		if (lever > 0) {
			std::fprintf(stderr, "[pipe-fast] hits=%lld miss=%lld evites=%lld ms/img=%.2f\n",
			             static_cast<long long>(hits), static_cast<long long>(misses),
			             static_cast<long long>(evites), total);
			std::fprintf(stderr,
			             "[pipe-fast-split] prep=%.2f lock=%.2f lookup=%.2f pipe-key=%.2f ms/img "
			             "n=%lld/%lld/%lld/%lld moy_us=%.2f/%.2f/%.2f/%.2f retries=%lld\n",
			             ms_img[0], ms_img[1], ms_img[2], ms_img[3],
			             static_cast<long long>(calls[0]), static_cast<long long>(calls[1]),
			             static_cast<long long>(calls[2]), static_cast<long long>(calls[3]), moy_us[0],
			             moy_us[1], moy_us[2], moy_us[3], static_cast<long long>(retries));
			std::fprintf(stderr,
			             "[pipe-fast-split] dont build=%.2f wait=%.2f ms/img n=%lld/%lld "
			             "moy_us=%.2f/%.2f (sous-parties de lookup, non additionnees)\n",
			             ms_img[4], ms_img[5], static_cast<long long>(calls[4]),
			             static_cast<long long>(calls[5]), moy_us[4], moy_us[5]);
			// levier 40 "pipe-mres" : les trois composantes du lookup quand il n'y a rien a
			// compiler. Si mres domine, le poste est la marche du SRT par draw (a memo-iser ou a
			// supprimer en faisant reussir la revalidation du fil "ahead") ; si c'est relock,
			// c'est l'attente du verrou global, et la fenetre deverrouillee est le sujet.
			std::fprintf(stderr,
			             "[pipe-fast-split] mres=%.2f match=%.2f relock=%.2f ms/img n=%lld/%lld/%lld "
			             "moy_us=%.2f/%.2f/%.2f (sous-parties de lookup, non additionnees)\n",
			             ms_img[6], ms_img[7], ms_img[8], static_cast<long long>(calls[6]),
			             static_cast<long long>(calls[7]), static_cast<long long>(calls[8]),
			             moy_us[6], moy_us[7], moy_us[8]);
		}
		if (async > 0) {
			const LONG64 diferees  = InterlockedExchange64(&block->async_defer, 0);
			const LONG64 depot     = InterlockedExchange64(&block->async_queue, 0);
			const LONG64 reutil    = InterlockedExchange64(&block->async_reuse, 0);
			const LONG64 repli     = InterlockedExchange64(&block->async_fallback, 0);
			const LONG64 jobs      = InterlockedExchange64(&block->async_jobs, 0);
			const LONG64 ok        = InterlockedExchange64(&block->async_ok, 0);
			const LONG64 job_ticks = InterlockedExchange64(&block->async_ticks, 0);
			const double dif_img   = static_cast<double>(diferees) / static_cast<double>(frames);
			const double us_job    = jobs > 0
			                             ? static_cast<double>(job_ticks) / freq * 1e6 /
			                                   static_cast<double>(jobs)
			                             : 0.0;
			std::fprintf(stderr,
			             "[pipe-async] diferees=%lld depot=%lld reutil=%lld repli=%lld jobs=%lld "
			             "ok=%lld dif/img=%.2f us/compile=%.0f img=%lld\n",
			             static_cast<long long>(diferees), static_cast<long long>(depot),
			             static_cast<long long>(reutil), static_cast<long long>(repli),
			             static_cast<long long>(jobs), static_cast<long long>(ok), dif_img, us_job,
			             static_cast<long long>(frames));
		}
		std::fflush(stderr);
	}
	return 0;
}

struct Bootstrap {
	Bootstrap() {
		auto* block = Aps5PipeFast::Mapping();   // publie le bloc pour tous les modules
		if (block == nullptr) {
			return;
		}
		// Le fil n'est cree que si un levier est present : sans APS5_PIPE_FAST, sans
		// APS5_PIPE_ASYNC, sans APS5_TUNE_FILE, sans liaison\pipe-fast.txt et sans
		// liaison\pipe-async.txt, le processus ne demarre aucun fil et ne fait aucune lecture QPC.
		int        scratch = 0;
		const bool wanted  = std::getenv("APS5_PIPE_FAST") != nullptr ||
		                    std::getenv("APS5_PIPE_ASYNC") != nullptr ||
		                    std::getenv("APS5_TUNE_FILE") != nullptr ||
		                    ReadLeverFile("pipe-fast.txt", scratch) ||
		                    ReadLeverFile("pipe-async.txt", scratch);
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

#endif
