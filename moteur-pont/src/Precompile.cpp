// [preparation] Les programmes graphiques fabriques d'avance PAR NOTRE MOTEUR (memes traductions, donc memes cles que le jeu). Partie de Fate du
// 23/12 15h00 : la reserve faite par l'outil de ArchGPU-DSW etait lue mais ne servait pas. Aucun jeu lance.
// ARCHSTONE_PREPARE = "merge" ou "liste.seeds|morceau|morceaux|fils|plan.bin|essai"   (essai = 1 : compte seulement)
#include "prx/libSceAgcDriver/ArchstoneBridge/src/Runtime.hpp"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>
#ifdef ARCH_STATIC_PRECOMPILE   // module de preparation (pont/sortie/prep) ; dans le jeu : rien
namespace Libs::Graphics { bool CreateHeadlessGraphicContext(GraphicContext& graphic_ctx); }
namespace ArchShim {
void StartRuntime();
namespace Entry {
[[noreturn]] void PreparerProgrammes(const char* demande) {
	using Libs::Graphics::PipelineCache;
	std::vector<std::string> m; { std::stringstream s(demande); std::string x; while (std::getline(s, x, '|')) m.push_back(x); }
	StartRuntime(); Common::InitializeThreads();
	static Libs::Graphics::GraphicContext graphics;
	if (!Libs::Graphics::CreateHeadlessGraphicContext(graphics)) { std::fprintf(stderr, "[preparation] pas de carte\n"); std::fflush(nullptr); std::_Exit(1); }
	bool fait = false; size_t reste = 0;
	if (m[0] == "merge") fait = PipelineCache::MergePrecompileShards(graphics, false, false, true);
	else {
		PipelineCache::PrecompileOptions o;
		const auto n = [&](size_t i, uint32_t d) { return i < m.size() && !m[i].empty() ? static_cast<uint32_t>(std::strtoul(m[i].c_str(), nullptr, 10)) : d; };
		o.seeds = m[0]; o.shard = n(1, 0); o.shards = n(2, 1); o.threads = n(3, 3); if (m.size() > 4 && !m[4].empty()) o.plan = m[4]; o.dry_run = n(5, 0) != 0;
		o.host_subgroup_size = graphics.SupportsComputeWave64() ? 64u : 32u;
		fait = PipelineCache::Precompile(graphics, o, reste);
	}
	std::printf("[preparation] %s, laisses %zu\n", fait ? "fini" : "ECHEC", reste);
	std::fflush(nullptr);
	std::_Exit(!fait ? 1 : reste != 0 ? 3 : 0);
}
}
}
#else
namespace ArchShim::Entry { [[noreturn]] void PreparerProgrammes(const char*) { std::fprintf(stderr, "[preparation] pas dans ce module\n"); std::fflush(nullptr); std::_Exit(4); } }
#endif
