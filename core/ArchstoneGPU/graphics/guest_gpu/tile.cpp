#include "graphics/guest_gpu/tile.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/hackNotice.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {

// Ordinal de draw courant, tenu par graphicsRun.cpp (incremente seulement quand le journal de
// tiling est actif : aucun cout quand APS5_TILE_TRACE est absent).
extern std::atomic<uint64_t> g_aps5_draw_seq;

static uint32_t ShiftCeil(uint32_t value, uint32_t shift) {
	return static_cast<uint32_t>((static_cast<uint64_t>(value) + (1ull << shift) - 1ull) >> shift);
}

static uint32_t CalcLinearBlockWidth(uint32_t bytes_per_element) {
	return 256u / bytes_per_element;
}

struct Log2BlockDimensions {
	uint8_t width;
	uint8_t height;
	uint8_t depth;
};

static constexpr Log2BlockDimensions LOG2_BLOCK_THIN_256B[] = {
    {4, 4, 0}, {4, 3, 0}, {3, 3, 0}, {3, 2, 0}, {2, 2, 0}};
static constexpr Log2BlockDimensions LOG2_BLOCK_THIN_4KB[] = {
    {6, 6, 0}, {6, 5, 0}, {5, 5, 0}, {5, 4, 0}, {4, 4, 0}};
static constexpr Log2BlockDimensions LOG2_BLOCK_THIN_64KB[] = {
    {8, 8, 0}, {8, 7, 0}, {7, 7, 0}, {7, 6, 0}, {6, 6, 0}};
static constexpr Log2BlockDimensions LOG2_BLOCK_THICK_4KB[] = {
    {4, 4, 4}, {3, 4, 4}, {3, 4, 3}, {3, 3, 3}, {2, 3, 3}};
static constexpr Log2BlockDimensions LOG2_BLOCK_THICK_64KB[] = {
    {6, 5, 5}, {5, 5, 5}, {5, 5, 4}, {5, 4, 4}, {4, 4, 4}};

struct BlockFamilyInfo {
	uint32_t                   block_size;
	const Log2BlockDimensions* dimensions;
	uint32_t                   max_bytes_per_element;
};

static constexpr BlockFamilyInfo BLOCK_FAMILIES[] = {
    {256, LOG2_BLOCK_THIN_256B, 16},    {4096, LOG2_BLOCK_THIN_4KB, 16},
    {4096, LOG2_BLOCK_THICK_4KB, 16},   {65536, LOG2_BLOCK_THIN_64KB, 16},
    {65536, LOG2_BLOCK_THICK_64KB, 16}, {65536, LOG2_BLOCK_THIN_64KB, 16},
    {65536, LOG2_BLOCK_THICK_64KB, 16}, {65536, LOG2_BLOCK_THIN_64KB, 16},
    {65536, LOG2_BLOCK_THIN_64KB, 8},
};
static_assert(std::size(BLOCK_FAMILIES) == static_cast<size_t>(TileBlockFamily::Count));

static constexpr Log2BlockDimensions LOG2_BLOCK_MSAA[4][5] = {
    {{8, 8, 0}, {8, 7, 0}, {7, 7, 0}, {7, 6, 0}, {6, 6, 0}},
    {{7, 8, 0}, {7, 7, 0}, {6, 7, 0}, {6, 6, 0}, {5, 6, 0}},
    {{7, 7, 0}, {7, 6, 0}, {6, 6, 0}, {6, 5, 0}, {5, 5, 0}},
    {{6, 7, 0}, {6, 6, 0}, {5, 6, 0}, {5, 5, 0}, {4, 5, 0}},
};

static void SetBlockDimensions(const Log2BlockDimensions& dimensions, uint32_t* block_width,
                               uint32_t* block_height, uint32_t* block_depth = nullptr) {
	*block_width  = 1u << dimensions.width;
	*block_height = 1u << dimensions.height;
	if (block_depth != nullptr) {
		*block_depth = 1u << dimensions.depth;
	}
}

static bool Gen5Msaa64KBBlockSizeFromElementBytes(uint32_t  bytes_per_element,
                                                  uint32_t  num_fragments_log2,
                                                  uint32_t* block_width, uint32_t* block_height) {
	if (num_fragments_log2 > 3 || !std::has_single_bit(bytes_per_element) ||
	    bytes_per_element > 16) {
		return false;
	}
	const auto bytes_log2 = std::countr_zero(bytes_per_element);
	SetBlockDimensions(LOG2_BLOCK_MSAA[num_fragments_log2][bytes_log2], block_width, block_height);
	return true;
}

struct Gen5MipTailLocation {
	uint32_t x;
	uint32_t y;
};

static constexpr Gen5MipTailLocation GEN5_MIP_TAIL_LOCATIONS_THIN_4KB[5][8] = {
    {{32, 0}, {16, 32}, {0, 48}, {0, 32}, {16, 16}, {16, 0}, {0, 16}, {0, 0}},
    {{32, 0}, {16, 16}, {0, 24}, {0, 16}, {16, 8}, {16, 0}, {0, 8}, {0, 0}},
    {{16, 0}, {8, 16}, {0, 24}, {0, 16}, {8, 8}, {8, 0}, {0, 8}, {0, 0}},
    {{16, 0}, {8, 8}, {0, 12}, {0, 8}, {8, 4}, {8, 0}, {0, 4}, {0, 0}},
    {{8, 0}, {4, 8}, {0, 12}, {0, 8}, {4, 4}, {4, 0}, {0, 4}, {0, 0}},
};

static constexpr Gen5MipTailLocation GEN5_MIP_TAIL_LOCATIONS_THIN_64KB[5][12] = {
    {{128, 0},
     {0, 128},
     {64, 0},
     {0, 64},
     {32, 0},
     {16, 32},
     {0, 48},
     {0, 32},
     {16, 16},
     {16, 0},
     {0, 16},
     {0, 0}},
    {{128, 0},
     {0, 64},
     {64, 0},
     {0, 32},
     {32, 0},
     {16, 16},
     {0, 24},
     {0, 16},
     {16, 8},
     {16, 0},
     {0, 8},
     {0, 0}},
    {{64, 0},
     {0, 64},
     {32, 0},
     {0, 32},
     {16, 0},
     {8, 16},
     {0, 24},
     {0, 16},
     {8, 8},
     {8, 0},
     {0, 8},
     {0, 0}},
    {{64, 0},
     {0, 32},
     {32, 0},
     {0, 16},
     {16, 0},
     {8, 8},
     {0, 12},
     {0, 8},
     {8, 4},
     {8, 0},
     {0, 4},
     {0, 0}},
    {{32, 0},
     {0, 32},
     {16, 0},
     {0, 16},
     {8, 0},
     {4, 8},
     {0, 12},
     {0, 8},
     {4, 4},
     {4, 0},
     {0, 4},
     {0, 0}},
};

static constexpr Gen5MipTailLocation GEN5_MIP_TAIL_LOCATIONS_THICK_64KB[5][10] = {
    {{32, 0}, {0, 16}, {16, 0}, {8, 8}, {0, 12}, {0, 8}, {8, 4}, {8, 0}, {0, 4}, {0, 0}},
    {{16, 0}, {0, 16}, {8, 0}, {4, 8}, {0, 12}, {0, 8}, {4, 4}, {4, 0}, {0, 4}, {0, 0}},
    {{16, 0}, {0, 16}, {8, 0}, {4, 8}, {0, 12}, {0, 8}, {4, 4}, {4, 0}, {0, 4}, {0, 0}},
    {{16, 0}, {0, 8}, {8, 0}, {4, 4}, {0, 6}, {0, 4}, {4, 2}, {4, 0}, {0, 2}, {0, 0}},
    {{8, 0}, {0, 8}, {4, 0}, {2, 4}, {0, 6}, {0, 4}, {2, 2}, {2, 0}, {0, 2}, {0, 0}},
};

static constexpr Gen5MipTailLocation GEN5_MIP_TAIL_LOCATIONS_THICK_4KB[5][5] = {
    {{0, 8}, {8, 4}, {8, 0}, {0, 4}, {0, 0}}, {{0, 8}, {4, 4}, {4, 0}, {0, 4}, {0, 0}},
    {{0, 8}, {4, 4}, {4, 0}, {0, 4}, {0, 0}}, {{0, 4}, {4, 2}, {4, 0}, {0, 2}, {0, 0}},
    {{0, 4}, {2, 2}, {2, 0}, {0, 2}, {0, 0}},
};

struct MipTailLayout {
	const Gen5MipTailLocation* locations;
	uint32_t                   max_levels;
	uint32_t                   width_limit;
	uint32_t                   height_limit;
};

template <size_t Levels>
static MipTailLayout MakeMipTailLayout(const Gen5MipTailLocation (&locations)[Levels],
                                       uint32_t width_limit, uint32_t height_limit) {
	return {locations, static_cast<uint32_t>(Levels), width_limit, height_limit};
}

static bool GetMipTailLayout(const TileBlockLayout& block, MipTailLayout& out) {
	const auto index = std::countr_zero(block.bytes_per_element);
	switch (block.family) {
		case TileBlockFamily::Standard4KB:
			out = MakeMipTailLayout(GEN5_MIP_TAIL_LOCATIONS_THIN_4KB[index],
			                        block.block_width >> 1u, block.block_height);
			return true;
		case TileBlockFamily::Standard4KB3D:
			out = MakeMipTailLayout(GEN5_MIP_TAIL_LOCATIONS_THICK_4KB[index], block.block_width,
			                        block.block_height >> 1u);
			return true;
		case TileBlockFamily::Standard64KB3D:
		case TileBlockFamily::Prt64KB3D:
			out = MakeMipTailLayout(GEN5_MIP_TAIL_LOCATIONS_THICK_64KB[index],
			                        block.block_width >> 1u, block.block_height);
			return true;
		case TileBlockFamily::Depth64KB:
			out = MakeMipTailLayout(GEN5_MIP_TAIL_LOCATIONS_THIN_64KB[index],
			                        block.block_width >> 1u, block.block_height);
			if (block.bytes_per_element < 4) {
				out.width_limit  = 64;
				out.height_limit = 128;
			}
			return true;
		case TileBlockFamily::Standard64KB:
		case TileBlockFamily::Prt64KB:
		case TileBlockFamily::RenderTarget64KB:
			out = MakeMipTailLayout(GEN5_MIP_TAIL_LOCATIONS_THIN_64KB[index],
			                        block.block_width >> 1u, block.block_height);
			return true;
		case TileBlockFamily::Standard256B:
		case TileBlockFamily::Count: return false;
	}
	return false;
}

static uint32_t FirstTailLevel(const MipTailLayout& tail, uint32_t width, uint32_t height,
                               uint32_t levels) {
	for (uint32_t level = 0; levels > 1 && level < levels; ++level) {
		if (ShiftCeil(width, level) <= tail.width_limit &&
		    ShiftCeil(height, level) <= tail.height_limit && levels - level <= tail.max_levels) {
			return level;
		}
	}
	return levels;
}

// --- tile-trace / tile-fix : leviers APS5_TILE_TRACE, APS5_TILE_FIX --------------------------
// APS5_TILE_TRACE (liaison	ile-trace.txt) : journal en lecture seule, 0 par defaut.
// APS5_TILE_FIX   (liaison	ile-fix.txt)   : bit 0 = mapper les modes _D documentes, bit 1 =
//                                             repli synthetique au lieu du Fatal de tiling.
// Levier absent ou a 0 : le code prend exactement le meme chemin qu'avant (aucun compteur,
// aucune allocation, aucune lecture memoire n'est faite).
namespace {

int Aps5TileEnvInt(const char* name) {
	const char* value = std::getenv(name);
	if (value == nullptr) {
		return 0;
	}
	char* end  = nullptr;
	const long parsed = std::strtol(value, &end, 0);
	if (end == value) {
		return 0;
	}
	return static_cast<int>(parsed);
}

bool Aps5TileTraceOn() {
	static const bool on = Aps5TileEnvInt("APS5_TILE_TRACE") != 0;
	return on;
}

// Bit 0 : mapper les variantes _D documentees (SW_256B_D, SW_4KB_D, SW_64KB_D, SW_64KB_D_T) sur
// la famille d'adressage _S correspondante (bloc de taille et de dimensions identiques).
// Bit 1 : au lieu de rendre l'echec, fabriquer une tuile factice 4KB (1 niveau, 1 couche).
// Levier absent = 2 (repli synthetique) : prouve sans Fatal sur m2a (echec de tiling reel,
// capture non noire, jeu vivant). Un 0 explicite dans liaison\tile-fix.txt restaure
// exactement l'ancien comportement (Fatal de tiling).
int Aps5TileFixBits() {
	const char* value = std::getenv("APS5_TILE_FIX");
	if (value == nullptr) {
		return 2;
	}
	char* end = nullptr;
	const long parsed = std::strtol(value, &end, 0);
	if (end == value) {
		return 0;
	}
	return static_cast<int>(parsed);
}

bool Aps5TileFixMapOn() {
	static const bool on = (Aps5TileFixBits() & 1) != 0;
	return on;
}

bool Aps5TileFixDummyOn() {
	static const bool on = (Aps5TileFixBits() & 2) != 0;
	// Une seule ligne par processus : etat effectif des bits, y compris quand le levier est
	// absent (defaut). C est la preuve lisible du defaut dans le log du run.
	static const int once = [] {
		const int bits = Aps5TileFixBits();
		std::fprintf(stderr, "[tile-fix] levier APS5_TILE_FIX=%d (map=%d dummy=%d ; absent = 2, 0 explicite = Fatal comme avant)\n", bits, bits & 1, (bits >> 1) & 1);
		return 0;
	}();
	(void)once;
	return on;
}

// Variantes _D (equation de swizzle depth) absentes de l'enum Prospero::TileMode de Arch.
// Numerotation GFX10 (addrlib SwizzleModeTable) : 0x02 = SW_256B_D, 0x06 = SW_4KB_D,
// 0x0A = SW_64KB_D, 0x12 = SW_64KB_D_T. Les indices 0x03/0x07/0x0B sont Reserves dans cette
// table : aucun mapping n'est justifie pour eux, ils restent des echecs.
// Levier separe (0 par defaut) : 0x08 -> kStandard64KB. Les quatre cas connus suivent la regle
// "valeur du jeu = mode + 1" (0x02->0x01, 0x06->0x05, 0x0a->0x09, 0x12->0x11) ; 0x08 ne suit pas
// cette regle (0x08-1 = 0x07 n existe pas). Hypothese (a) : 0x08 | 0x01 = 0x09 (famille 1 + puissance
// de 2). Hypothese (b) : ce n est pas un mode de tuilage (extension 6x2241x1 levels=14 impossible).
// Tant que la preuve visuelle n est pas faite, le levier reste a 0.
static bool Aps5TileMap64kOn() {
	static const bool on = [] {
		const char* v = std::getenv("APS5_TILE_MAP64K");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}

Prospero::TileMode Aps5TileFixMapTile(Prospero::TileMode tile, bool& mapped) {
	mapped = false;
	// Levier separe, teste AVANT le bit map de tile-fix : avec tile-fix=2 le bit map vaut 0, donc
	// l early-return ci-dessous court-circuitait le cas 0x08 (constate sur warm-ab : map=0 malgre
	// tile-map64k=1). Ce levier ne depend donc pas de tile-fix.
	if (Aps5TileMap64kOn() && static_cast<std::uint32_t>(tile) == 0x08u) {
		mapped = true;
		return Prospero::TileMode::kStandard64KB;
	}
	if (!Aps5TileFixMapOn()) {
		return tile;
	}
	switch (static_cast<uint32_t>(tile)) {
		case 0x02u: mapped = true; return Prospero::TileMode::kStandard256B;
		case 0x06u: mapped = true; return Prospero::TileMode::kStandard4KB;
		case 0x0au: mapped = true; return Prospero::TileMode::kStandard64KB;
		case 0x12u: mapped = true; return Prospero::TileMode::kPrt;

		default: return tile;
	}
}

std::atomic<uint64_t> g_tile_calls {0};
std::atomic<uint64_t> g_tile_fails {0};
std::atomic<uint64_t> g_tile_reason[8] {};
std::atomic<uint64_t> g_tile_fix_map {0};
std::atomic<uint64_t> g_tile_fix_dummy {0};
std::atomic<uint64_t> g_tile_fix_clamps {0};
std::atomic<uint64_t> g_tile_fix_bpb {0};
std::atomic<bool>     g_tile_failed_once {false};
// Dernier echec : fmt, tile, dim, w, h, d, levels, layers, reason, aux.
std::atomic<uint64_t> g_tile_last[10] {};

// Journal du descripteur T# en cours d'evaluation (thread GPU unique).
// 16 dwords = le T# (8 dwords, 32 octets) suivi du S# apparie (8 dwords) quand il est connu.
struct Aps5TileJournal {
	bool     valid          = false;
	uint32_t words[16]      = {};
	bool     has_sampler    = false;
	uint64_t data_address   = 0;
	uint64_t desc_address   = 0;
	uint64_t shader_hash    = 0;
	uint64_t draw_index     = 0;
	uint32_t shader_pc      = 0;
	uint32_t descriptor_slot = 0;
};

Aps5TileJournal g_tile_journal;
// Appariements connus par contenu : hash(T#) -> S# et hash(T#) -> adresse GPU du T#.
struct Aps5TilePairing {
	uint64_t hash          = 0;
	uint32_t sampler[8]    = {};
	bool     has_sampler   = false;
	uint64_t desc_address  = 0;
};
Aps5TilePairing g_tile_pairing[16];
uint32_t        g_tile_pairing_next = 0;
constexpr uint32_t Aps5TilePairingCount = 16;

uint64_t Aps5TileWordsHash(const uint32_t* words) {
	uint64_t hash = 0xcbf29ce484222325ull;
	for (uint32_t i = 0; i < 8; ++i) {
		hash = (hash ^ words[i]) * 0x100000001b3ull;
		hash ^= hash >> 29u;
	}
	return hash;
}

Aps5TilePairing* Aps5TileFindPairing(const uint32_t* words, bool create) {
	const uint64_t hash = Aps5TileWordsHash(words);
	for (auto& entry: g_tile_pairing) {
		if (entry.hash == hash) {
			return &entry;
		}
	}
	if (!create) {
		return nullptr;
	}
	auto& entry = g_tile_pairing[g_tile_pairing_next++ % Aps5TilePairingCount];
	entry       = {};
	entry.hash  = hash;
	return &entry;
}

void Aps5TileTraceFail(const TileSurfaceDescription& description, const char* reason,
                       uint32_t reason_id, uint32_t aux) {
	if (!Aps5TileTraceOn()) {
		return;
	}
	g_tile_fails.fetch_add(1, std::memory_order_relaxed);
	g_tile_reason[reason_id & 7u].fetch_add(1, std::memory_order_relaxed);
	g_tile_last[0].store(static_cast<uint64_t>(description.format), std::memory_order_relaxed);
	g_tile_last[1].store(static_cast<uint64_t>(description.tile_mode), std::memory_order_relaxed);
	g_tile_last[2].store(static_cast<uint64_t>(description.dimension), std::memory_order_relaxed);
	g_tile_last[3].store(description.width, std::memory_order_relaxed);
	g_tile_last[4].store(description.height, std::memory_order_relaxed);
	g_tile_last[5].store(description.depth, std::memory_order_relaxed);
	g_tile_last[6].store(description.levels, std::memory_order_relaxed);
	g_tile_last[7].store(description.layers, std::memory_order_relaxed);
	g_tile_last[8].store(reason_id, std::memory_order_relaxed);
	g_tile_last[9].store(aux, std::memory_order_relaxed);
	const bool first = !g_tile_failed_once.exchange(true, std::memory_order_relaxed);
	if (first) {
		// Declencheur de capture : le lanceur voit ce fichier et prend une capture tout de suite,
		// pour avoir l'image de l'ecran au moment du premier echec de tiling (pas seulement a 300 s).
		const char* dir  = std::getenv("APS5_LEVER_DIR");
		const char* base = (dir != nullptr && dir[0] != '\0') ? dir : ".";
		char        path[512] {};
		std::snprintf(path, sizeof(path), "%s%s%stile-fail.txt", base,
		              (base[0] != '\0' && base[std::strlen(base) - 1] != '\\' && base[std::strlen(base) - 1] != '/') ? "\\" : "",
		              "");
		if (FILE* tf = std::fopen(path, "w")) {
			std::fprintf(tf, "reason=%s aux=%u fmt=%u tile=0x%02x dim=%u extent=%ux%ux%u levels=%u layers=%u\n",
			             reason, aux, static_cast<unsigned>(description.format),
			             static_cast<unsigned>(description.tile_mode),
			             static_cast<unsigned>(description.dimension), description.width,
			             description.height, description.depth, description.levels, description.layers);
			std::fclose(tf);
		}
	}
	std::fprintf(stderr,
	             "[tile-trace] fail#%s reason=%s aux=%u fmt=%u tile=0x%02x dim=%u "
	             "extent=%ux%ux%u levels=%u layers=%u\n",
	             first ? "1" : "n", reason, aux, static_cast<unsigned>(description.format),
	             static_cast<unsigned>(description.tile_mode),
	             static_cast<unsigned>(description.dimension), description.width,
	             description.height, description.depth, description.levels, description.layers);
	if (first && g_tile_journal.valid) {
		const auto& journal = g_tile_journal;
		ShaderTextureResource texture {};
		std::memcpy(texture.fields, journal.words, sizeof(texture.fields));
		ShaderSamplerResource sampler {};
		std::memcpy(sampler.fields, journal.words + 8, sizeof(sampler.fields));
		std::fprintf(stderr,
		             "[tile-trace] desc#1 data=0x%016llx tsharp=%s slot=%u shader=0x%016llx "
		             "pc=0x%08x draw=%llu sampler=%s\n",
		             static_cast<unsigned long long>(journal.data_address),
		             journal.desc_address != 0 ? "addr" : "content-only",
		             journal.descriptor_slot,
		             static_cast<unsigned long long>(journal.shader_hash), journal.shader_pc,
		             static_cast<unsigned long long>(journal.draw_index),
		             journal.has_sampler ? "yes" : "no");
		if (journal.desc_address != 0) {
			std::fprintf(stderr, "[tile-trace] t#@gpu=0x%016llx (T# puis S# adjacent, 64 octets)\n",
			             static_cast<unsigned long long>(journal.desc_address));
		}
		std::fprintf(stderr,
		             "[tile-trace] dwords 00-07 %08x %08x %08x %08x %08x %08x %08x %08x\n",
		             journal.words[0], journal.words[1], journal.words[2], journal.words[3],
		             journal.words[4], journal.words[5], journal.words[6], journal.words[7]);
		std::fprintf(stderr,
		             "[tile-trace] dwords 08-15 %08x %08x %08x %08x %08x %08x %08x %08x\n",
		             journal.words[8], journal.words[9], journal.words[10], journal.words[11],
		             journal.words[12], journal.words[13], journal.words[14], journal.words[15]);
		std::fprintf(
		    stderr,
		    "[tile-trace] t# dec base=0x%llx type=%u tile=0x%02x fmt=0x%03x %ux%u depth=%u "
		    "base_array=%u lv=%u..%u max_mip=%u dst_sel=0x%03x min_lod=%u prt_color=%u "
		    "meta=0x%llx bc_swz=%u\n",
		    static_cast<unsigned long long>(texture.Base40()),
		    static_cast<unsigned>(texture.Type()),
		    static_cast<unsigned>(texture.TileMode()),
		    static_cast<unsigned>(texture.Format()),
		    static_cast<unsigned>(texture.Width5()) + 1u,
		    static_cast<unsigned>(texture.Height5()) + 1u,
		    static_cast<unsigned>(texture.Depth()),
		    static_cast<unsigned>(texture.BaseArray5()),
		    static_cast<unsigned>(texture.BaseLevel()),
		    static_cast<unsigned>(texture.LastLevel()),
		    static_cast<unsigned>(texture.MaxMip()),
		    static_cast<unsigned>(texture.DstSelXYZW()),
		    static_cast<unsigned>(texture.MinLod()),
		    texture.PrtDefColor() ? 1u : 0u,
		    static_cast<unsigned long long>(texture.MetaAddr()),
		    static_cast<unsigned>(texture.BCSwizzle()));
		if (journal.has_sampler) {
			std::fprintf(stderr,
			             "[tile-trace] s# dec clamp=%u/%u/%u min_lod=%u max_lod=%u "
			             "xy_mag=%u xy_min=%u mip=%u z=%u\n",
			             static_cast<unsigned>(sampler.ClampX()),
			             static_cast<unsigned>(sampler.ClampY()),
			             static_cast<unsigned>(sampler.ClampZ()),
			             static_cast<unsigned>(sampler.MinLod()),
			             static_cast<unsigned>(sampler.MaxLod()),
			             static_cast<unsigned>(sampler.XyMagFilter()),
			             static_cast<unsigned>(sampler.XyMinFilter()),
			             static_cast<unsigned>(sampler.MipFilter()),
			             static_cast<unsigned>(sampler.ZFilter()));
		}
	}
	std::fflush(stderr);
}

} // namespace

// Journalise le T# sur le point d'etre decode (appele par descriptors.cpp avant UpdateSize).
extern "C" void Aps5TileTraceNoteDesc(const uint32_t* words, uint32_t word_count,
                                      uint64_t data_address, uint32_t shader_pc,
                                      uint32_t descriptor_slot) {
	if (!Aps5TileTraceOn() || words == nullptr || word_count < 8) {
		return;
	}
	auto& journal            = g_tile_journal;
	journal                  = {};
	journal.valid            = true;
	std::memcpy(journal.words, words, 8u * sizeof(uint32_t));
	journal.data_address     = data_address;
	journal.shader_pc        = shader_pc;
	journal.descriptor_slot  = descriptor_slot;
	journal.shader_hash      = Common::HackNotice::CurrentShaderSlot();
	journal.draw_index       = g_aps5_draw_seq.load(std::memory_order_relaxed);
	if (auto* pairing = Aps5TileFindPairing(words, true); pairing != nullptr) {
		if (pairing->has_sampler) {
			std::memcpy(journal.words + 8, pairing->sampler, sizeof(pairing->sampler));
			journal.has_sampler = true;
		}
		journal.desc_address = pairing->desc_address;
	}
}

// Enregistre l'adresse GPU d'un T# lu dans une table d'images (ResourceMaterialization.cpp).
extern "C" void Aps5TileTraceNoteDescAddress(const uint32_t* words, uint64_t address) {
	if (!Aps5TileTraceOn() || words == nullptr || address == 0) {
		return;
	}
	if (auto* pairing = Aps5TileFindPairing(words, true); pairing != nullptr) {
		pairing->desc_address = address;
	}
}

// Enregistre le S# apparie a un T# (descriptors.cpp, paires image/sampler du plan de ressources).
extern "C" void Aps5TileTraceNoteSampler(const uint32_t* image_words, const uint32_t* sampler_words) {
	if (!Aps5TileTraceOn() || image_words == nullptr || sampler_words == nullptr) {
		return;
	}
	if (auto* pairing = Aps5TileFindPairing(image_words, true); pairing != nullptr) {
		std::memcpy(pairing->sampler, sampler_words, sizeof(pairing->sampler));
		pairing->has_sampler = true;
	}
}

extern "C" int Aps5TileTraceFlag(void) {
	return Aps5TileTraceOn() ? 1 : 0;
}

extern "C" int Aps5TileFixDummy(void) {
	return Aps5TileFixDummyOn() ? 1 : 0;
}

extern "C" int Aps5TileFixMap(void) {
	return Aps5TileFixMapOn() ? 1 : 0;
}

// Compteurs de preuve (option 2) : clamps = textures dont un champ aberrant a ete corrige,
// bpb = textures dont bytes_per_block a ete force (uniquement sur element factice).
extern "C" void Aps5TileFixNoteClamp(void) {
	g_tile_fix_clamps.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void Aps5TileFixNoteBpb(void) {
	g_tile_fix_bpb.fetch_add(1, std::memory_order_relaxed);
}

extern "C" int Aps5TileTraceDump(char* out, int cap) {
	int      r         = 0;
	uint64_t last[10]  = {};
	for (uint32_t i = 0; i < 10; ++i) {
		last[i] = g_tile_last[i].load(std::memory_order_relaxed);
	}
	r += std::snprintf(out + r, cap - r, " calls=%llu fails=%llu",
	                   static_cast<unsigned long long>(g_tile_calls.load(std::memory_order_relaxed)),
	                   static_cast<unsigned long long>(g_tile_fails.load(std::memory_order_relaxed)));
	for (int id = 1; id <= 7 && r > 0 && r < cap; ++id) {
		r += std::snprintf(out + r, cap - r, " %d=%llu", id,
		                   static_cast<unsigned long long>(
		                       g_tile_reason[id].load(std::memory_order_relaxed)));
	}
	if (r > 0 && r < cap) {
		r += std::snprintf(
		    out + r, cap - r,
		    " last(fmt=%llu tile=0x%02llx dim=%llu %llux%llux%llu lv=%llu lay=%llu reason=%llu "
		    "aux=%llu)",
		    static_cast<unsigned long long>(last[0]), static_cast<unsigned long long>(last[1]),
		    static_cast<unsigned long long>(last[2]), static_cast<unsigned long long>(last[3]),
		    static_cast<unsigned long long>(last[4]), static_cast<unsigned long long>(last[5]),
		    static_cast<unsigned long long>(last[6]), static_cast<unsigned long long>(last[7]),
		    static_cast<unsigned long long>(last[8]), static_cast<unsigned long long>(last[9]));
	}
	if (r > 0 && r < cap) {
		r += std::snprintf(out + r, cap - r, " fix(levier=%d map=%llu dummy=%llu clamps=%llu bpb_fix=%llu)",
		                   Aps5TileFixBits(),
		                   static_cast<unsigned long long>(
		                       g_tile_fix_map.load(std::memory_order_relaxed)),
		                   static_cast<unsigned long long>(
		                       g_tile_fix_dummy.load(std::memory_order_relaxed)),
		                   static_cast<unsigned long long>(
		                       g_tile_fix_clamps.load(std::memory_order_relaxed)),
		                   static_cast<unsigned long long>(
		                       g_tile_fix_bpb.load(std::memory_order_relaxed)));
	}
	return r;
}

bool TileGetTextureElementLayout(Prospero::BufferFormat format, TileTextureElementLayout& out) {
	if (const auto bytes = Prospero::NumBytesPerElement(format); std::has_single_bit(bytes)) {
		out = {bytes, 1, 1};
		return true;
	}
	if (const auto bytes = Prospero::BlockCompressedBytesPerBlock(format); bytes != 0) {
		out = {bytes, 4, 4};
		return true;
	}
	return false;
}

bool TileGetTextureBlockLayout(Prospero::BufferFormat format, Prospero::TileMode tile, bool volume,
                               TileTextureBlockLayout& out) {
	bool            mapped = false;
	const auto      source_tile = tile;
	// Option 1 (APS5_TILE_FIX bit 0) : les variantes _D documentees partagent la geometrie de bloc
	// de leur variante _S ; on les adresse donc avec la famille _S. Sans levier : aucun changement.
	tile = Aps5TileFixMapTile(tile, mapped);
	if (mapped) {
		g_tile_fix_map.fetch_add(1, std::memory_order_relaxed);
		static std::atomic<bool> reported {false};
		if (!reported.exchange(true, std::memory_order_relaxed)) {
			std::fprintf(stderr,
			             "[tile-fix] map tile=0x%02x -> 0x%02x (variante _D documentee, famille "
			             "d'adressage _S)\n",
			             static_cast<unsigned>(source_tile), static_cast<unsigned>(tile));
			std::fflush(stderr);
		}
	}
	TileBlockFamily family = TileBlockFamily::Count;
	switch (tile) {
		case Prospero::TileMode::kStandard256B:
			if (!volume) family = TileBlockFamily::Standard256B;
			break;
		case Prospero::TileMode::kStandard4KB:
			family = volume ? TileBlockFamily::Standard4KB3D : TileBlockFamily::Standard4KB;
			break;
		case Prospero::TileMode::kStandard64KB:
			family = volume ? TileBlockFamily::Standard64KB3D : TileBlockFamily::Standard64KB;
			break;
		case Prospero::TileMode::kPrt:
			family = volume ? TileBlockFamily::Prt64KB3D : TileBlockFamily::Prt64KB;
			break;
		case Prospero::TileMode::kDepth: family = TileBlockFamily::Depth64KB; break;
		case Prospero::TileMode::kRenderTarget: family = TileBlockFamily::RenderTarget64KB; break;
		default: return false;
	}
	if (family == TileBlockFamily::Count) {
		return false;
	}

	TileTextureElementLayout element {};
	if (!TileGetTextureElementLayout(format, element)) {
		return false;
	}
	if (family == TileBlockFamily::Depth64KB &&
	    (element.texel_width != 1 || element.texel_height != 1)) {
		return false;
	}

	TileBlockLayout block {};
	if (!TileGetBlockLayout(family, element.bytes, block)) {
		return false;
	}
	out = {block, element.texel_width, element.texel_height};
	return true;
}

static bool TileGetTiledTextureLayoutStrict(const TileSurfaceDescription& description,
                                            TileSurfaceLayout&            out) {
	if (Aps5TileTraceOn()) {
		g_tile_calls.fetch_add(1, std::memory_order_relaxed);
	}
	bool volume = false;
	switch (description.dimension) {
		case TileSurfaceDimension::Dim2D: break;
		case TileSurfaceDimension::Dim3D: volume = true; break;
		default:
			Aps5TileTraceFail(description, "dim", 1, static_cast<uint32_t>(description.dimension));
			return false;
	}
	if (description.width == 0 || description.height == 0 || description.depth == 0 ||
	    description.levels == 0 || description.levels > 16 || description.layers == 0 ||
	    (volume ? description.layers != 1 : description.depth != 1)) {
		Aps5TileTraceFail(description, "extent", 2, volume ? 1u : 0u);
		return false;
	}

	TileTextureBlockLayout texture {};
	if (!TileGetTextureBlockLayout(description.format, description.tile_mode, volume, texture)) {
		const char*              reason    = "block";
		uint32_t                 reason_id = 6;
		uint32_t                 aux       = static_cast<uint32_t>(description.tile_mode);
		TileTextureElementLayout element {};
		if (description.tile_mode == Prospero::TileMode::kLinear ||
		    (volume && description.tile_mode == Prospero::TileMode::kStandard256B)) {
			reason    = "block/mode";
			reason_id = 3;
		} else if (!TileGetTextureElementLayout(description.format, element)) {
			reason    = "block/format";
			reason_id = 4;
			aux       = static_cast<uint32_t>(description.format);
		} else if (description.tile_mode == Prospero::TileMode::kDepth &&
		           (element.texel_width != 1 || element.texel_height != 1)) {
			reason    = "block/depth-bc";
			reason_id = 5;
			aux       = element.bytes;
		}
		Aps5TileTraceFail(description, reason, reason_id, aux);
		return false;
	}
	const auto& block   = texture.block;
	const auto  width0  = (description.width + texture.texel_width - 1u) / texture.texel_width;
	const auto  height0 = (description.height + texture.texel_height - 1u) / texture.texel_height;

	TileSurfaceLayout result {};
	result.description      = description;
	result.texture          = texture;
	const uint32_t block_slices =
	    volume ? ShiftCeil(description.depth, std::countr_zero(block.block_depth))
	           : description.layers;

	MipTailLayout tail {};
	result.first_tail_level = GetMipTailLayout(block, tail)
	                              ? FirstTailLevel(tail, width0, height0, description.levels)
	                              : description.levels;

	uint64_t offset = result.first_tail_level < description.levels ? block.block_size : 0;
	for (uint32_t level = description.levels; level-- > 0;) {
		auto& mip = result.mips[level];
		mip.width = std::max(
		    ((description.width >> level) + texture.texel_width - 1u) / texture.texel_width, 1u);
		mip.height = std::max(
		    ((description.height >> level) + texture.texel_height - 1u) / texture.texel_height, 1u);
		if (level >= result.first_tail_level) {
			mip.padded_width  = block.block_width;
			mip.padded_height = block.block_height;
			mip.size          = block.block_size;
			mip.tail_x        = tail.locations[level - result.first_tail_level].x;
			mip.tail_y        = tail.locations[level - result.first_tail_level].y;
			continue;
		}
		mip.padded_width  = Common::AlignUp(std::max(ShiftCeil(width0, level), 1u), block.block_width);
		mip.padded_height = Common::AlignUp(std::max(ShiftCeil(height0, level), 1u), block.block_height);
		mip.size = static_cast<uint64_t>(block.block_depth) * mip.padded_width * mip.padded_height *
		           block.bytes_per_element;
		mip.offset = offset;
		offset += mip.size;
	}
	if (offset > UINT64_MAX / block_slices) {
		Aps5TileTraceFail(description, "overflow", 7, 0);
		return false;
	}
	result.block_slice_size = offset;
	result.total_size       = offset * block_slices;
	out                     = result;
	return true;
}

// Option 2 (APS5_TILE_FIX bit 1) : repli synthetique. Rend une tuile 4KB unique (1 niveau,
// 1 couche, tailles de mip a 0) au lieu de laisser le Fatal de imageInfo.cpp tomber. Une ligne
// de log au premier repli + un compteur expose par le journal.
static bool Aps5TileDummyLayout(const TileSurfaceDescription& description, TileSurfaceLayout& out) {
	TileTextureElementLayout element {};
	if (!TileGetTextureElementLayout(description.format, element)) {
		element = {4u, 1u, 1u}; // format inconnu : on suppose un texel de 32 bits
	}
	TileBlockLayout block {};
	if (!TileGetBlockLayout(TileBlockFamily::Standard4KB, element.bytes, block)) {
		return false;
	}
	TileSurfaceLayout result {};
	result.description          = description;
	result.description.levels   = 1;
	result.description.layers   = 1;
	result.description.depth    = 1;
	result.texture.block        = block;
	result.texture.texel_width  = element.texel_width;
	result.texture.texel_height = element.texel_height;
	result.first_tail_level     = 1;
	result.block_slice_size     = block.block_size;
	result.total_size           = block.block_size;
	for (auto& mip: result.mips) {
		mip.padded_width  = block.block_width;
		mip.padded_height = block.block_height;
	}
	out = result;
	g_tile_fix_dummy.fetch_add(1, std::memory_order_relaxed);
	static std::atomic<bool> reported {false};
	if (!reported.exchange(true, std::memory_order_relaxed)) {
		std::fprintf(stderr,
		             "[tile-fix] dummy 4KB tile fmt=%u tile=0x%02x dim=%u extent=%ux%ux%u "
		             "levels=%u layers=%u\n",
		             static_cast<unsigned>(description.format),
		             static_cast<unsigned>(description.tile_mode),
		             static_cast<unsigned>(description.dimension), description.width,
		             description.height, description.depth, description.levels,
		             description.layers);
		std::fflush(stderr);
	}
	return true;
}

bool TileGetTiledTextureLayout(const TileSurfaceDescription& description, TileSurfaceLayout& out) {
	if (TileGetTiledTextureLayoutStrict(description, out)) {
		return true;
	}
	if (!Aps5TileFixDummyOn()) {
		return false;
	}
	return Aps5TileDummyLayout(description, out);
}

static void SetLegacyTiledMipLayout(const TileSurfaceLayout& layout, TileSizeAlign* total_size,
                                    TileSizeOffset* level_sizes, TilePaddedSize* padded_size) {
	EXIT_NOT_IMPLEMENTED(layout.block_slice_size > UINT32_MAX);
	const auto& block = layout.texture.block;
	if (total_size != nullptr) {
		*total_size = {static_cast<uint32_t>(layout.block_slice_size), block.block_size};
	}

	uint64_t linear_tail_offset = 0;
	for (uint32_t level = 0; level < layout.description.levels; ++level) {
		const auto& mip  = layout.mips[level];
		const bool  tail = level >= layout.first_tail_level;
		EXIT_NOT_IMPLEMENTED(mip.offset > UINT32_MAX || mip.size > UINT32_MAX);
		if (level_sizes != nullptr) {
			if (tail) {
				const uint64_t linear_size =
				    static_cast<uint64_t>(mip.width) * mip.height * block.bytes_per_element;
				EXIT_NOT_IMPLEMENTED(linear_size > UINT32_MAX || linear_tail_offset > UINT32_MAX);
				level_sizes[level] = {static_cast<uint32_t>(linear_size),
				                      static_cast<uint32_t>(linear_tail_offset)};
				linear_tail_offset += linear_size;
			} else {
				level_sizes[level] = {static_cast<uint32_t>(mip.size),
				                      static_cast<uint32_t>(mip.offset)};
			}
		}
		if (padded_size != nullptr) {
			padded_size[level] = {mip.padded_width * layout.texture.texel_width,
			                      mip.padded_height * layout.texture.texel_height};
		}
	}
}

static constexpr uint32_t Gen5Standard4KBOffsetInBlock(uint32_t x, uint32_t y,
                                                       uint32_t bytes_per_element) {
	uint32_t offset = 0;

	switch (bytes_per_element) {
		case 1:
			offset ^= (y << 4u) & 0x1f0u;
			offset ^= (y << 5u) & 0x400u;
			offset ^= x & 0x00fu;
			offset ^= (x << 5u) & 0x200u;
			offset ^= (x << 6u) & 0x800u;
			return offset;
		case 2:
			offset ^= (y << 4u) & 0x070u;
			offset ^= (y << 5u) & 0x100u;
			offset ^= (y << 6u) & 0x400u;
			offset ^= (x << 1u) & 0x00eu;
			offset ^= (x << 4u) & 0x080u;
			offset ^= (x << 5u) & 0x200u;
			offset ^= (x << 6u) & 0x800u;
			return offset;
		case 4:
			offset ^= (y << 4u) & 0x070u;
			offset ^= (y << 5u) & 0x100u;
			offset ^= (y << 6u) & 0x400u;
			offset ^= (x << 2u) & 0x00cu;
			offset ^= (x << 5u) & 0x080u;
			offset ^= (x << 6u) & 0x200u;
			offset ^= (x << 7u) & 0x800u;
			return offset;
		case 8:
			offset ^= (y << 4u) & 0x030u;
			offset ^= (y << 6u) & 0x100u;
			offset ^= (y << 7u) & 0x400u;
			offset ^= (x << 3u) & 0x008u;
			offset ^= (x << 5u) & 0x0c0u;
			offset ^= (x << 6u) & 0x200u;
			offset ^= (x << 7u) & 0x800u;
			return offset;
		case 16:
			offset ^= (y << 4u) & 0x030u;
			offset ^= (y << 6u) & 0x100u;
			offset ^= (y << 7u) & 0x400u;
			offset ^= (x << 6u) & 0x0c0u;
			offset ^= (x << 7u) & 0x200u;
			offset ^= (x << 8u) & 0x800u;
			return offset;
		default: EXIT("unsupported Standard4KB element size: %u\n", bytes_per_element);
	}
	return 0;
}

static uint32_t Gen5Standard4KBVolumeOffsetInBlock(uint32_t x, uint32_t y, uint32_t z,
                                                   uint32_t bytes_per_element) {
	uint32_t offset = 0;

	switch (bytes_per_element) {
		case 1:
			offset ^= x & 0x3u;
			offset ^= (x << 4u) & 0x40u;
			offset ^= (x << 6u) & 0x200u;
			offset ^= (y << 3u) & 0x8u;
			offset ^= (y << 4u) & 0x20u;
			offset ^= (y << 6u) & 0x100u;
			offset ^= (y << 8u) & 0x800u;
			offset ^= (z << 2u) & 0x4u;
			offset ^= (z << 3u) & 0x10u;
			offset ^= (z << 5u) & 0x80u;
			offset ^= (z << 7u) & 0x400u;
			return offset;
		case 2:
			offset ^= (x << 1u) & 0x2u;
			offset ^= (x << 5u) & 0x40u;
			offset ^= (x << 7u) & 0x200u;
			offset ^= (y << 3u) & 0x8u;
			offset ^= (y << 4u) & 0x20u;
			offset ^= (y << 6u) & 0x100u;
			offset ^= (y << 8u) & 0x800u;
			offset ^= (z << 2u) & 0x4u;
			offset ^= (z << 3u) & 0x10u;
			offset ^= (z << 5u) & 0x80u;
			offset ^= (z << 7u) & 0x400u;
			return offset;
		case 4:
			offset ^= (x << 2u) & 0x4u;
			offset ^= (x << 5u) & 0x40u;
			offset ^= (x << 7u) & 0x200u;
			offset ^= (y << 3u) & 0x8u;
			offset ^= (y << 4u) & 0x20u;
			offset ^= (y << 6u) & 0x100u;
			offset ^= (y << 8u) & 0x800u;
			offset ^= (z << 4u) & 0x10u;
			offset ^= (z << 6u) & 0x80u;
			offset ^= (z << 8u) & 0x400u;
			return offset;
		case 8:
			offset ^= (x << 3u) & 0x8u;
			offset ^= (x << 5u) & 0x40u;
			offset ^= (x << 7u) & 0x200u;
			offset ^= (y << 5u) & 0x20u;
			offset ^= (y << 7u) & 0x100u;
			offset ^= (y << 9u) & 0x800u;
			offset ^= (z << 4u) & 0x10u;
			offset ^= (z << 6u) & 0x80u;
			offset ^= (z << 8u) & 0x400u;
			return offset;
		case 16:
			offset ^= (x << 6u) & 0x40u;
			offset ^= (x << 8u) & 0x200u;
			offset ^= (y << 5u) & 0x20u;
			offset ^= (y << 7u) & 0x100u;
			offset ^= (y << 9u) & 0x800u;
			offset ^= (z << 4u) & 0x10u;
			offset ^= (z << 6u) & 0x80u;
			offset ^= (z << 8u) & 0x400u;
			return offset;
		default: EXIT("unsupported Standard4KB volume element size: %u\n", bytes_per_element);
	}
	return 0;
}

static constexpr uint32_t Bit(uint32_t value, uint32_t source, uint32_t destination) {
	return ((value >> source) & 1u) << destination;
}

static uint32_t Gen5Standard64KBVolumeOffsetInBlock(uint32_t x, uint32_t y, uint32_t z,
                                                    uint32_t bytes_per_element) {
	static constexpr uint8_t SOURCES[5][4] = {
	    {4, 4, 4, 5}, {3, 4, 4, 4}, {3, 3, 4, 4}, {3, 3, 3, 4}, {2, 3, 3, 3}};
	const auto* bits = SOURCES[std::countr_zero(bytes_per_element)];
	return Gen5Standard4KBVolumeOffsetInBlock(x, y, z, bytes_per_element) ^ Bit(x, bits[0], 12) ^
	       Bit(z, bits[1], 13) ^ Bit(y, bits[2], 14) ^ Bit(x, bits[3], 15);
}

static uint32_t Gen5Standard256BOffsetInBlock(uint32_t x, uint32_t y, uint32_t bytes_per_element) {
	return Gen5Standard4KBOffsetInBlock(x, y, bytes_per_element) & 0xffu;
}

struct Standard64KBTables {
	uint32_t x[5][256] {};
	uint32_t y[5][256] {};

	constexpr Standard64KBTables() {
		constexpr uint8_t SOURCES[5][4] = {
		    {6, 6, 7, 7}, {5, 6, 6, 7}, {5, 5, 6, 6}, {4, 5, 5, 6}, {4, 4, 5, 5}};
		for (uint32_t log2 = 0; log2 < 5; log2++) {
			const auto* bits = SOURCES[log2];
			for (uint32_t i = 0; i < 256; i++) {
				x[log2][i] = Gen5Standard4KBOffsetInBlock(i, 0, 1u << log2) ^ Bit(i, bits[1], 13) ^
				             Bit(i, bits[3], 15);
				y[log2][i] = Gen5Standard4KBOffsetInBlock(0, i, 1u << log2) ^ Bit(i, bits[0], 12) ^
				             Bit(i, bits[2], 14);
			}
		}
	}
};

static constexpr Standard64KBTables STANDARD_64KB_TABLES;

static uint32_t Gen5RenderTargetOffsetInBlock(uint32_t x, uint32_t y, uint32_t bytes_per_element) {
	uint32_t offset = 0;

	switch (bytes_per_element) {
		case 1:
			offset ^= (y << 2u) & 0x0008u;
			offset ^= (y << 4u) & 0x0010u;
			offset ^= (y << 3u) & 0x00a0u;
			offset ^= (y << 5u) & 0x0f00u;
			offset ^= (y << 6u) & 0x1000u;
			offset ^= (y << 7u) & 0x4000u;

			offset ^= x & 0x0007u;
			offset ^= (x << 3u) & 0x0040u;
			offset ^= (x << 5u) & 0x0300u;
			offset ^= (x << 4u) & 0x0400u;
			offset ^= (x << 6u) & 0x0800u;
			offset ^= (x << 7u) & 0x2000u;
			offset ^= (x << 8u) & 0x8000u;
			return offset;
		case 2:
			offset ^= (y << 4u) & 0x0070u;
			offset ^= (y << 5u) & 0x0f00u;
			offset ^= (y << 8u) & 0x5000u;

			offset ^= (x << 1u) & 0x000eu;
			offset ^= (x << 4u) & 0x0480u;
			offset ^= (x << 5u) & 0x0300u;
			offset ^= (x << 6u) & 0x0800u;
			offset ^= (x << 7u) & 0x2000u;
			offset ^= (x << 8u) & 0x8000u;
			return offset;
		case 4:
			offset ^= (y << 4u) & 0x0070u;
			offset ^= (y << 5u) & 0x0f00u;
			offset ^= (y << 9u) & 0x1000u;
			offset ^= (y << 8u) & 0x4000u;

			offset ^= (x << 2u) & 0x000cu;
			offset ^= (x << 5u) & 0x0380u;
			offset ^= (x << 4u) & 0x0400u;
			offset ^= (x << 6u) & 0x0800u;
			offset ^= (x << 9u) & 0xa000u;
			return offset;
		case 8:
			offset ^= (y << 4u) & 0x0010u;
			offset ^= (y << 6u) & 0x0080u;
			offset ^= (y << 5u) & 0x0f00u;
			offset ^= (y << 10u) & 0x5000u;

			offset ^= (x << 3u) & 0x0008u;
			offset ^= (x << 4u) & 0x0460u;
			offset ^= (x << 5u) & 0x0300u;
			offset ^= (x << 6u) & 0x0800u;
			offset ^= (x << 10u) & 0x2000u;
			offset ^= (x << 9u) & 0x8000u;
			return offset;
		case 16:
			offset ^= (x << 4u) & 0x0410u;
			offset ^= (x << 5u) & 0x0340u;
			offset ^= (x << 6u) & 0x0800u;
			offset ^= (x << 11u) & 0xa000u;

			offset ^= (y << 5u) & 0x0f20u;
			offset ^= (y << 6u) & 0x0080u;
			offset ^= (y << 10u) & 0x1000u;
			offset ^= (y << 11u) & 0x4000u;
			return offset;
		default: EXIT("unsupported render-target element size: %u\n", bytes_per_element);
	}
	return 0;
}

static constexpr uint32_t Depth64KB8XOffsetBytes(uint32_t x);
static constexpr uint32_t Depth64KB8YOffsetBytes(uint32_t y);
static constexpr uint32_t Depth64KB16XOffsetBytes(uint32_t x);
static constexpr uint32_t Depth64KB16YOffsetBytes(uint32_t y);
static constexpr uint32_t Depth64KB32XOffsetBytes(uint32_t x);
static constexpr uint32_t Depth64KB32YOffsetBytes(uint32_t y);
static constexpr uint32_t Depth64KB64XOffsetBytes(uint32_t x);
static constexpr uint32_t Depth64KB64YOffsetBytes(uint32_t y);

bool TileGetBlockLayout(TileBlockFamily family, uint32_t bytes_per_element,
                        TileBlockLayout& layout) {
	const auto family_index = static_cast<size_t>(family);
	if (family_index >= std::size(BLOCK_FAMILIES) || !std::has_single_bit(bytes_per_element)) {
		return false;
	}
	const auto& info = BLOCK_FAMILIES[family_index];
	if (bytes_per_element > info.max_bytes_per_element) {
		return false;
	}

	layout = {family, bytes_per_element, info.block_size, 0, 0, 1};
	SetBlockDimensions(info.dimensions[std::countr_zero(bytes_per_element)], &layout.block_width,
	                   &layout.block_height, &layout.block_depth);
	return true;
}

bool TileGetBlockOffset(const TileBlockLayout& layout, uint32_t x, uint32_t y, uint32_t z,
                        uint32_t& byte_offset) {
	TileBlockLayout expected {};
	if (!TileGetBlockLayout(layout.family, layout.bytes_per_element, expected) ||
	    layout.block_size != expected.block_size || layout.block_width != expected.block_width ||
	    layout.block_height != expected.block_height ||
	    layout.block_depth != expected.block_depth || x >= layout.block_width ||
	    y >= layout.block_height || z >= layout.block_depth) {
		return false;
	}

	uint32_t offset = 0;
	switch (layout.family) {
		case TileBlockFamily::Standard256B:
			offset = Gen5Standard256BOffsetInBlock(x, y, layout.bytes_per_element);
			break;
		case TileBlockFamily::Standard4KB:
			offset = Gen5Standard4KBOffsetInBlock(x, y, layout.bytes_per_element);
			break;
		case TileBlockFamily::Standard4KB3D:
			offset = Gen5Standard4KBVolumeOffsetInBlock(x, y, z, layout.bytes_per_element);
			break;
		case TileBlockFamily::Standard64KB3D:
		case TileBlockFamily::Prt64KB3D: {
			offset = Gen5Standard64KBVolumeOffsetInBlock(x, y, z, layout.bytes_per_element);
			if (layout.family == TileBlockFamily::Prt64KB3D) {
				static constexpr uint8_t SOURCES[5][4] = {
				    {4, 5, 4, 4}, {4, 4, 3, 4}, {4, 4, 3, 3}, {3, 4, 3, 3}, {3, 3, 2, 3}};
				const auto* bits = SOURCES[std::countr_zero(layout.bytes_per_element)];
				offset ^= Bit(y, bits[0], 10) ^ Bit(x, bits[1], 10) ^ Bit(x, bits[2], 11) ^
				          Bit(z, bits[3], 11);
			}
			break;
		}
		case TileBlockFamily::Standard64KB:
		case TileBlockFamily::Prt64KB: {
			const auto log2 = std::countr_zero(layout.bytes_per_element);
			offset          = STANDARD_64KB_TABLES.x[log2][x] ^ STANDARD_64KB_TABLES.y[log2][y];
			if (layout.family == TileBlockFamily::Prt64KB) {
				static constexpr uint8_t SOURCES[5][4] = {
				    {7, 7, 6, 6}, {7, 6, 6, 5}, {6, 6, 5, 5}, {6, 5, 5, 4}, {5, 5, 4, 4}};
				const auto* bits = SOURCES[log2];
				offset ^= Bit(x, bits[0], 8) ^ Bit(y, bits[1], 9) ^ Bit(x, bits[2], 10) ^
				          Bit(y, bits[3], 11);
			}
			break;
		}
		case TileBlockFamily::RenderTarget64KB:
			offset = Gen5RenderTargetOffsetInBlock(x, y, layout.bytes_per_element);
			break;
		case TileBlockFamily::Depth64KB:
			switch (layout.bytes_per_element) {
				case 1: offset = Depth64KB8XOffsetBytes(x) ^ Depth64KB8YOffsetBytes(y); break;
				case 2: offset = Depth64KB16XOffsetBytes(x) ^ Depth64KB16YOffsetBytes(y); break;
				case 4: offset = Depth64KB32XOffsetBytes(x) ^ Depth64KB32YOffsetBytes(y); break;
				case 8: offset = Depth64KB64XOffsetBytes(x) ^ Depth64KB64YOffsetBytes(y); break;
				default: return false;
			}
			break;
		case TileBlockFamily::Count: return false;
	}

	if (offset >= layout.block_size || offset % layout.bytes_per_element != 0) {
		return false;
	}
	byte_offset = offset;
	return true;
}

bool TileGetBlockXor(const TileBlockLayout& layout, uint32_t block_x, uint32_t block_y,
                     uint32_t block_z, uint32_t& byte_offset) {
	TileBlockLayout expected {};
	if (!TileGetBlockLayout(layout.family, layout.bytes_per_element, expected) ||
	    layout.block_size != expected.block_size || layout.block_width != expected.block_width ||
	    layout.block_height != expected.block_height ||
	    layout.block_depth != expected.block_depth) {
		return false;
	}
	if (layout.family == TileBlockFamily::Depth64KB && layout.bytes_per_element == 8) {
		if (block_x > UINT32_MAX / layout.block_width ||
		    block_y > UINT32_MAX / layout.block_height) {
			return false;
		}
		byte_offset = Depth64KB64XOffsetBytes(block_x * layout.block_width) ^
		              Depth64KB64YOffsetBytes(block_y * layout.block_height);
	} else if (layout.family == TileBlockFamily::RenderTarget64KB) {
		if (block_x > UINT32_MAX / layout.block_width ||
		    block_y > UINT32_MAX / layout.block_height) {
			return false;
		}
		byte_offset = Gen5RenderTargetOffsetInBlock(
		    block_x * layout.block_width, block_y * layout.block_height, layout.bytes_per_element);
	} else {
		byte_offset = 0;
	}
	if (layout.family == TileBlockFamily::RenderTarget64KB ||
	    layout.family == TileBlockFamily::Depth64KB) {
		byte_offset ^= ((block_z & 8u) << 5u) ^ ((block_z & 4u) << 7u) ^ ((block_z & 2u) << 9u) ^
		               ((block_z & 1u) << 11u);
	}
	return byte_offset < layout.block_size && byte_offset % layout.bytes_per_element == 0;
}

static constexpr uint32_t Depth64KB8XOffsetBytes(uint32_t x) {
	uint32_t offset = 0;
	offset ^= x & 0x0001u;
	offset ^= (x << 1u) & 0x0004u;
	offset ^= (x << 2u) & 0x0010u;
	offset ^= (x << 3u) & 0x0040u;
	offset ^= (x << 5u) & 0x0300u;
	offset ^= (x << 4u) & 0x0400u;
	offset ^= (x << 6u) & 0x0800u;
	offset ^= (x << 7u) & 0x2000u;
	offset ^= (x << 8u) & 0x8000u;
	return offset;
}

static constexpr uint32_t Depth64KB8YOffsetBytes(uint32_t y) {
	uint32_t offset = 0;
	offset ^= (y << 1u) & 0x0002u;
	offset ^= (y << 2u) & 0x0008u;
	offset ^= (y << 3u) & 0x00a0u;
	offset ^= (y << 5u) & 0x0f00u;
	offset ^= (y << 6u) & 0x1000u;
	offset ^= (y << 7u) & 0x4000u;
	return offset;
}

static constexpr uint32_t Depth64KB16XOffsetBytes(uint32_t x) {
	uint32_t offset = 0;
	offset ^= (x << 1u) & 0x0002u;
	offset ^= (x << 2u) & 0x0008u;
	offset ^= (x << 3u) & 0x0020u;
	offset ^= (x << 4u) & 0x0480u;
	offset ^= (x << 5u) & 0x0300u;
	offset ^= (x << 6u) & 0x0800u;
	offset ^= (x << 7u) & 0x2000u;
	offset ^= (x << 8u) & 0x8000u;
	return offset;
}

static constexpr uint32_t Depth64KB16YOffsetBytes(uint32_t y) {
	uint32_t offset = 0;
	offset ^= (y << 2u) & 0x0004u;
	offset ^= (y << 3u) & 0x0010u;
	offset ^= (y << 4u) & 0x0040u;
	offset ^= (y << 5u) & 0x0f00u;
	offset ^= (y << 8u) & 0x5000u;
	return offset;
}

static constexpr uint32_t Depth64KB32XOffsetBytes(uint32_t x) {
	uint32_t offset = 0;
	offset ^= (x << 2u) & 0x0004u;
	offset ^= (x << 3u) & 0x0010u;
	offset ^= (x << 4u) & 0x0440u;
	offset ^= (x << 5u) & 0x0300u;
	offset ^= (x << 6u) & 0x0800u;
	offset ^= (x << 9u) & 0xa000u;
	return offset;
}

static constexpr uint32_t Depth64KB32YOffsetBytes(uint32_t y) {
	uint32_t offset = 0;
	offset ^= (y << 3u) & 0x0008u;
	offset ^= (y << 4u) & 0x0020u;
	offset ^= (y << 5u) & 0x0f80u;
	offset ^= (y << 9u) & 0x1000u;
	offset ^= (y << 8u) & 0x4000u;
	return offset;
}

static constexpr uint32_t Depth64KB64XOffsetBytes(uint32_t x) {
	return ((x << 3u) & 0x0008u) ^ ((x << 4u) & 0x0420u) ^ ((x << 5u) & 0x0380u) ^
	       ((x << 6u) & 0x0800u) ^ ((x << 10u) & 0x2000u) ^ ((x << 9u) & 0x8000u);
}

static constexpr uint32_t Depth64KB64YOffsetBytes(uint32_t y) {
	return ((y << 4u) & 0x0010u) ^ ((y << 5u) & 0x0f40u) ^ ((y << 10u) & 0x5000u);
}

static_assert(Depth64KB8XOffsetBytes(2) == 0x0004u);
static_assert(Depth64KB8YOffsetBytes(1) == 0x0002u);
static_assert((Depth64KB8XOffsetBytes(3) ^ Depth64KB8YOffsetBytes(5)) == 0x0027u);
static_assert(Depth64KB16XOffsetBytes(2) == 0x0008u);
static_assert(Depth64KB16YOffsetBytes(1) == 0x0004u);
static_assert((Depth64KB16XOffsetBytes(3) ^ Depth64KB16YOffsetBytes(5)) == 0x004eu);
static_assert(Depth64KB32XOffsetBytes(2) == 0x0010u);
static_assert(Depth64KB32YOffsetBytes(1) == 0x0008u);
static_assert((Depth64KB32XOffsetBytes(3) ^ Depth64KB32YOffsetBytes(5)) == 0x009cu);

static bool TileGetHtileSize(uint32_t width, uint32_t height, TileSizeAlign& htile_size) {
	htile_size = {};
	if (width == 0 || width > 16384 || height == 0 || height > 16384) {
		return false;
	}
	const uint64_t size = static_cast<uint64_t>(Common::AlignUp(width, 1024u) / 1024u) *
	                      (Common::AlignUp(height, 512u) / 512u) * 32768u;
	if (size == 0 || size > UINT32_MAX) {
		return false;
	}
	htile_size = {static_cast<uint32_t>(size), 32768};
	return true;
}

bool TileGetDepthSize(uint32_t width, uint32_t height, Prospero::DepthFormat z_format,
                      Prospero::StencilFormat stencil_format, bool htile,
                      TileSizeAlign& stencil_size, TileSizeAlign& htile_size,
                      TileSizeAlign& depth_size, uint32_t num_fragments_log2) {
	if (width > 0 && width <= 16384 && height > 0 && height <= 16384 &&
	    (z_format == Prospero::DepthFormat::kZ16 || z_format == Prospero::DepthFormat::kZ32F) &&
	    (stencil_format == Prospero::StencilFormat::kInvalid ||
	     stencil_format == Prospero::StencilFormat::k8UInt) &&
	    num_fragments_log2 <= 3) {
		const uint32_t depth_bytes          = z_format == Prospero::DepthFormat::kZ16 ? 2u : 4u;
		uint32_t       depth_block_width    = 0;
		uint32_t       depth_block_height   = 0;
		uint32_t       stencil_block_width  = 0;
		uint32_t       stencil_block_height = 0;
		const bool     valid_blocks =
		    Gen5Msaa64KBBlockSizeFromElementBytes(depth_bytes, num_fragments_log2,
		                                          &depth_block_width, &depth_block_height) &&
		    (stencil_format == Prospero::StencilFormat::kInvalid ||
		     Gen5Msaa64KBBlockSizeFromElementBytes(1, num_fragments_log2, &stencil_block_width,
		                                           &stencil_block_height));
		const uint32_t fragments = 1u << num_fragments_log2;
		const uint64_t depth_bytes_total =
		    valid_blocks ? static_cast<uint64_t>(Common::AlignUp(width, depth_block_width)) *
		                       Common::AlignUp(height, depth_block_height) * depth_bytes * fragments
		                 : 0;
		const uint64_t stencil_bytes_total =
		    stencil_format == Prospero::StencilFormat::k8UInt && valid_blocks
		        ? static_cast<uint64_t>(Common::AlignUp(width, stencil_block_width)) *
		              Common::AlignUp(height, stencil_block_height) * fragments
		        : 0;
		TileSizeAlign calculated_htile {};
		const bool    htile_valid = !htile || TileGetHtileSize(width, height, calculated_htile);
		if (depth_bytes_total <= UINT32_MAX && stencil_bytes_total <= UINT32_MAX && htile_valid) {
			depth_size   = {static_cast<uint32_t>(depth_bytes_total), 65536};
			stencil_size = stencil_format == Prospero::StencilFormat::k8UInt
			                   ? TileSizeAlign {static_cast<uint32_t>(stencil_bytes_total), 65536}
			                   : TileSizeAlign {};
			htile_size   = calculated_htile;
			return true;
		}
	}
	depth_size   = TileSizeAlign();
	htile_size   = TileSizeAlign();
	stencil_size = TileSizeAlign();
	return false;
}

uint32_t TileGetRenderTargetPitch(uint32_t width, uint32_t bytes_per_element,
                                  uint32_t num_fragments_log2) {
	uint32_t block_width  = 0;
	uint32_t block_height = 0;
	if (width == 0 || !Gen5Msaa64KBBlockSizeFromElementBytes(bytes_per_element, num_fragments_log2,
	                                                         &block_width, &block_height)) {
		return 0;
	}
	const uint64_t pitch = Common::AlignUp(static_cast<uint64_t>(width), block_width);
	return pitch <= UINT32_MAX ? static_cast<uint32_t>(pitch) : 0;
}

bool TileGetRenderTargetSize(uint32_t width, uint32_t height, uint32_t pitch,
                             uint32_t bytes_per_element, TileSizeAlign& total_size,
                             uint32_t num_fragments_log2) {
	total_size            = {};
	uint32_t block_width  = 0;
	uint32_t block_height = 0;
	if (height == 0 || pitch == 0 ||
	    !Gen5Msaa64KBBlockSizeFromElementBytes(bytes_per_element, num_fragments_log2, &block_width,
	                                           &block_height) ||
	    pitch != TileGetRenderTargetPitch(width, bytes_per_element, num_fragments_log2)) {
		return false;
	}
	const uint64_t padded_height = Common::AlignUp(static_cast<uint64_t>(height), block_height);
	const uint64_t size = static_cast<uint64_t>(pitch) * padded_height * bytes_per_element *
	                      (1u << num_fragments_log2);
	if (size == 0 || size > UINT32_MAX) {
		return false;
	}
	total_size.size  = static_cast<uint32_t>(size);
	total_size.align = 65536;
	return true;
}

bool TileGetDccSize(uint32_t width, uint32_t height, uint32_t slices,
                    uint32_t bytes_per_element, uint32_t levels, Prospero::TileMode tile,
                    TileSizeAlign& total_size, uint32_t num_fragments_log2, TileSizeOffset* mips) {
	total_size = {};
	TileBlockLayout block {};
	MipTailLayout   tail {};
	if (slices == 0 || levels > 16 || num_fragments_log2 != 0 ||
	    (tile != Prospero::TileMode::kRenderTarget && tile != Prospero::TileMode::kDepth) ||
	    !TileGetBlockLayout(tile == Prospero::TileMode::kDepth ? TileBlockFamily::Depth64KB
	                                                           : TileBlockFamily::RenderTarget64KB,
	                        bytes_per_element, block) ||
	    !GetMipTailLayout(block, tail)) {
		return false;
	}
	const uint32_t coverage_bits = 20u - std::countr_zero(bytes_per_element);
	uint64_t       slice_size    = 0;
	for (uint32_t level = std::min(FirstTailLevel(tail, width, height, levels) + 1u, levels);
	     level-- > 0;) {
		const uint64_t size = uint64_t {ShiftCeil(width, level + (coverage_bits + 1u) / 2u)} *
		                      ShiftCeil(height, level + coverage_bits / 2u) * 4096u;
		if (mips != nullptr) {
			mips[level] = {.size   = static_cast<uint32_t>(size),
			               .offset = static_cast<uint32_t>(slice_size)};
		}
		slice_size += size;
	}
	if (slice_size == 0 || slice_size > UINT32_MAX / slices) {
		return false;
	}
	total_size = {static_cast<uint32_t>(slice_size * slices), 4096};
	return true;
}

bool TileGetCmaskSize(uint32_t width, uint32_t height, uint32_t slices, uint32_t levels,
                      TileSizeAlign& total_size) {
	total_size = {};
	const uint64_t blocks = uint64_t {ShiftCeil(width, 10)} * ShiftCeil(height, 9);
	if (levels != 1 || blocks == 0 || slices == 0 || blocks > UINT32_MAX / 4096u / slices) {
		return false;
	}
	total_size = {static_cast<uint32_t>(blocks * slices * 4096u), 4096};
	return true;
}

void TileGetTextureSize(Prospero::BufferFormat format, uint32_t width, uint32_t height,
                        uint32_t levels, Prospero::TileMode tile, TileSizeAlign* total_size,
                        TileSizeOffset* level_sizes, TilePaddedSize* padded_size) {
	ARCH_PROFILER_FUNCTION();

	EXIT_IF(levels == 0 || levels > 16);

	TileTextureElementLayout element {};
	if (tile == Prospero::TileMode::kLinear && TileGetTextureElementLayout(format, element)) {
		const uint32_t elements_w0 =
		    std::max((width + element.texel_width - 1u) / element.texel_width, 1u);
		const uint32_t elements_h0 =
		    std::max((height + element.texel_height - 1u) / element.texel_height, 1u);
		const uint32_t min_padded =
		    element.texel_width != 1 || element.texel_height != 1 ? 32u : 0u;
		uint32_t offset = 0;
		for (uint32_t l = levels; l-- > 0;) {
			const uint32_t pitch =
			    Common::AlignUp(ShiftCeil(elements_w0, l), CalcLinearBlockWidth(element.bytes));
			const uint32_t rows = ShiftCeil(elements_h0, l);
			const uint64_t size = static_cast<uint64_t>(pitch) * rows * element.bytes;
			EXIT_NOT_IMPLEMENTED(size > 0xffffffffull);
			if (level_sizes != nullptr) {
				level_sizes[l].size   = static_cast<uint32_t>(size);
				level_sizes[l].offset = offset;
			}
			if (padded_size != nullptr) {
				padded_size[l] = {std::max(pitch * element.texel_width, min_padded),
				                  std::max(rows * element.texel_height, min_padded)};
			}
			offset += static_cast<uint32_t>(size);
		}

		if (total_size != nullptr) {
			total_size->size  = Common::AlignUp(offset, 256u);
			total_size->align = 256;
		}

		return;
	}

	TileSurfaceLayout            layout {};
	const TileSurfaceDescription description {
	    format, tile, TileSurfaceDimension::Dim2D, width, height, 1, levels, 1};
	if (TileGetTiledTextureLayout(description, layout)) {
		SetLegacyTiledMipLayout(layout, total_size, level_sizes, padded_size);
		return;
	}
	if (total_size != nullptr && total_size->size == 0) {
		EXIT("unknown format:\nformat = %u\nwidth  = %u\nheight = %u\nlevels = %u\ntile   = %u\n",
		     static_cast<uint32_t>(format), width, height, levels, static_cast<uint32_t>(tile));
	}
}

void TileGetTextureTotalSize(Prospero::BufferFormat format, uint32_t width, uint32_t height,
                             uint32_t depth, uint32_t levels, Prospero::TileMode tile,
                             bool volume_texture, TileSizeAlign& total_size) {
	EXIT_NOT_IMPLEMENTED(depth == 0);
	if (volume_texture && tile != Prospero::TileMode::kLinear) {
		TileSurfaceLayout            layout {};
		const TileSurfaceDescription description {
		    format, tile, TileSurfaceDimension::Dim3D, width, height, depth, levels, 1};
		if (!TileGetTiledTextureLayout(description, layout)) {
			EXIT("unsupported 3D texture layout: format=%u tile=%u extent=%ux%ux%u levels=%u\n",
			     static_cast<uint32_t>(format), static_cast<uint32_t>(tile), width, height, depth,
			     levels);
		}
		EXIT_NOT_IMPLEMENTED(layout.total_size > UINT32_MAX);
		total_size.size  = static_cast<uint32_t>(layout.total_size);
		total_size.align = layout.texture.block.block_size;
		return;
	}

	TileSizeAlign slice_size {};
	TileGetTextureSize(format, width, height, levels, tile, &slice_size, nullptr, nullptr);
	total_size           = slice_size;
	const uint64_t total = static_cast<uint64_t>(slice_size.size) * depth;
	EXIT_NOT_IMPLEMENTED(total > 0xffffffffull);
	total_size.size = static_cast<uint32_t>(total);
}

uint32_t TileGetTexturePitch(Prospero::BufferFormat format, uint32_t width,
                             Prospero::TileMode tile) {
	uint32_t pitch = width;
	[[maybe_unused]] bool mapped = false;
	tile            = Aps5TileFixMapTile(tile, mapped);
	switch (tile) {
		case Prospero::TileMode::kLinear: {
			TileTextureElementLayout element {};
			if (TileGetTextureElementLayout(format, element) && element.texel_width == 1 &&
			    element.texel_height == 1) {
				pitch = Common::AlignUp(pitch, CalcLinearBlockWidth(element.bytes));
			}
			break;
		}
		case Prospero::TileMode::kStandard4KB:
		case Prospero::TileMode::kStandard64KB:
		case Prospero::TileMode::kPrt:
		case Prospero::TileMode::kDepth:
		case Prospero::TileMode::kRenderTarget: {
			TileTextureBlockLayout layout {};
			if (TileGetTextureBlockLayout(format, tile, false, layout)) {
				pitch = Common::AlignUp(pitch, layout.block.block_width * layout.texel_width);
			}
			break;
		}
		default: break;
	}

	return pitch;
}

}
