#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_SPIRVCACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_SPIRVCACHE_H_

#include "graphics/shader/recompiler/ShaderRecompiler.h"

#include <cstdint>
#include <span>
#include <vector>

namespace Libs::Graphics::SpirvCache {

// Version du format d'entree ET du traducteur. A INCREMENTER A CHAQUE CHANGEMENT SUSCEPTIBLE DE
// MODIFIER LES OCTETS SPIR-V (frontend, passes IR, emetteur, profils). Le tampon de build
// (ARCH_SHADER_STORE_STAMP) couvre deja toute modification des sources shader; cette constante
// couvre les dependances hors de ces dossiers, et sert de garde-fou si le tampon est contourne
// (ARCH_SHADER_CACHE_STAMP).
inline constexpr uint64_t kSpirvCacheVersion = 1;

// Levier APS5_SPIRV_CACHE (liaison\spirv-cache.txt). 0 (defaut) : aucune lecture, aucune ecriture,
// aucun dossier cree, aucune horloge lue : totalement inerte.
[[nodiscard]] bool Enabled();

// Cle de contenu : couvre chaque entree qui change la sortie du traducteur. Voir spirvCache.cpp
// pour la liste exacte et pour ce qui est volontairement exclu (user_data brut).
[[nodiscard]] uint64_t MakeKey(ShaderType                                  stage,
                               uint64_t                                    program_hash,
                               uint32_t                                    user_data_count,
                               std::span<const uint32_t>                   static_state,
                               const ShaderRecompiler::CompileOptions&     options,
                               const ShaderRecompiler::TranslateResult&    translated,
                               const ShaderRecompiler::IR::ResourceSpecialization& specialization,
                               std::span<const uint32_t>                   function_code,
                               uint32_t                                    push_data_start_dword);

struct Entry {
	ShaderRecompiler::IR::CompiledShaderInfo info;
	std::vector<uint32_t>                    spirv;
	std::vector<uint32_t>                    plain_spirv;
};

// true = entree valide servie. Toute entree illisible, tronquee ou de CRC faux est rejetee (et
// comptee) : l'appelant recompile, jamais de faux hit.
[[nodiscard]] bool Load(uint64_t key, Entry& entry);

void Save(uint64_t key, std::span<const uint32_t> spirv, std::span<const uint32_t> plain_spirv,
          const ShaderRecompiler::IR::CompiledShaderInfo& info);

// Duree reelle d'une compilation ratee (miss), pour chiffrer ce que les hits evitent.
void NoteCompileNanoseconds(uint64_t nanoseconds);

struct Stats {
	uint64_t hits     = 0;  // (a) entrees valides servies : CompileProgram evite
	uint64_t misses   = 0;  // (b) cle absente du disque
	uint64_t written  = 0;  // (c) entrees ecrites
	uint64_t rejected = 0;  // (d) entrees presentes mais invalides (magic/version/cle/CRC/zstd)
	uint64_t hit_ns   = 0;
	uint64_t miss_ns  = 0;
};
[[nodiscard]] Stats GetStats();

} // namespace Libs::Graphics::SpirvCache

#endif
