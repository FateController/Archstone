#include "graphics/host_gpu/renderer/pipeline/spirvCache.h"

#include "common/file.h"
#include "common/stringUtils.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/shader/recompiler/ir/Serialize.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>
#include <zstd.h>

#if defined(ARCHPC_ARCH)
#include "archShaderStoreStamp.h"
#endif

namespace Libs::Graphics::SpirvCache {

namespace {

constexpr char     FileMagic[8]     = {'K', 'Y', 'T', 'Y', 'S', 'P', 'V', '1'};
constexpr uint32_t HeaderBytes      = 48;
constexpr int      CompressionLevel = 3;
constexpr uint32_t MaxEntryBytes    = 64u << 20u;

std::atomic<uint64_t> g_hits {0};
std::atomic<uint64_t> g_misses {0};
std::atomic<uint64_t> g_written {0};
std::atomic<uint64_t> g_rejected {0};

void Reject(int reason) {
	g_rejected.fetch_add(1, std::memory_order_relaxed);
	static std::atomic<int> printed {0};
	if (printed.fetch_add(1, std::memory_order_relaxed) < 3) {
		std::fprintf(stderr, "[spirv-cache] rejet raison=%d (1 entete lu, 2 magic, 3 champs, 4 taille fichier, "
		                     "5 seek, 6 lecture corps, 7 zstd/crc, 8 payload)\n", reason);
		std::fflush(stderr);
	}
}

std::atomic<uint64_t> g_hit_ns {0};
std::atomic<uint64_t> g_miss_ns {0};
std::atomic<uint64_t> g_temp_serial {0};

// Leviers d'environnement lus par le traducteur ou l'emetteur et qui changent la SORTIE sans
// passer ni par ProgramKey ni par le profil SPIR-V. REGLE : tout nouveau getenv lu par
// recompiler/** doit etre ajoute ici, sinon une entree ecrite avec une valeur sera servie avec
// l'autre.
[[nodiscard]] bool EnvironmentFlag(const char* name) {
	const char* value = std::getenv(name);
	return value == nullptr || value[0] != '0';
}

[[nodiscard]] uint32_t LeverFingerprint() {
	uint32_t bits = 0;
	if (EnvironmentFlag("ARCH_UNIFORM_BUFFERS")) bits |= 1u << 0u;  // spirvEmitterModule.cpp
	if (EnvironmentFlag("ARCH_NATIVE_F16")) bits |= 1u << 1u;       // frontend/translate/Float.cpp
	{
		const char* inv = std::getenv("APS5_INVARIANT_POS");  // spirvEmitterModule.cpp / Mesh.cpp
		if (inv != nullptr && inv[0] == '1') bits |= 1u << 2u;
	}
	return bits;
}

[[nodiscard]] uint64_t BuildStamp() {
#if defined(ARCHPC_ARCH)
	return static_cast<uint64_t>(ARCH_SHADER_STORE_STAMP);
#else
	return 0;
#endif
}

[[nodiscard]] std::filesystem::path CacheDirectory() {
	const auto title_id = PipelineCacheTitleId();
	return std::filesystem::path("_PipelineCache") / "spirv" /
	       (title_id.empty() ? std::string("unknown") : title_id);
}

// 8 bits de tete en sous-dossier : 2900 shaders tiennent dans 256 dossiers au lieu d'un seul.
[[nodiscard]] std::filesystem::path EntryPath(uint64_t key) {
	return CacheDirectory() / fmt::format("{:02x}", (key >> 56u) & 0xffu) /
	       fmt::format("{:016x}.spvz", key);
}

[[nodiscard]] uint64_t NowNs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()
	                                                             .time_since_epoch())
	        .count());
}

// En-tete fixe, ecrit tel quel (little endian natif) : le cache est local a une machine.
struct Header {
	uint32_t version         = 0;
	uint32_t header_bytes    = 0;
	uint64_t key             = 0;
	uint64_t stamp           = 0;
	uint32_t raw_size        = 0;
	uint32_t compressed_size = 0;
	uint64_t checksum        = 0;
};

static_assert(sizeof(Header) == HeaderBytes - sizeof(FileMagic), "entete de cache SPIR-V");

void WritePayload(ShaderRecompiler::IR::Writer& writer, std::span<const uint32_t> spirv,
                  std::span<const uint32_t> plain_spirv,
                  const ShaderRecompiler::IR::CompiledShaderInfo& info) {
	// Les deux blocs de mots sont prefixes par leur longueur : sans cela, deplacer un mot d'un bloc
	// a l'autre ne changerait pas les octets hoches.
	ShaderRecompiler::IR::IoAll(writer, static_cast<uint32_t>(spirv.size()));
	if (!spirv.empty()) {
		writer.Raw(spirv.data(), spirv.size_bytes());
	}
	ShaderRecompiler::IR::IoAll(writer, static_cast<uint32_t>(plain_spirv.size()));
	if (!plain_spirv.empty()) {
		writer.Raw(plain_spirv.data(), plain_spirv.size_bytes());
	}
	ShaderRecompiler::IR::IoAll(writer, info);
}

bool ReadPayload(ShaderRecompiler::IR::Reader& reader, std::vector<uint32_t>& spirv,
                 std::vector<uint32_t>& plain_spirv, ShaderRecompiler::IR::CompiledShaderInfo& info) {
	const auto read_words = [&reader](std::vector<uint32_t>& words) {
		uint32_t count = 0;
		ShaderRecompiler::IR::IoAll(reader, count);
		if (!reader.ok || count > MaxEntryBytes / sizeof(uint32_t)) {
			reader.ok = false;
			return;
		}
		words.resize(count);
		if (count != 0) {
			reader.Raw(words.data(), words.size() * sizeof(uint32_t));
		}
	};
	read_words(spirv);
	read_words(plain_spirv);
	if (!reader.ok) {
		return false;
	}
	ShaderRecompiler::IR::IoAll(reader, info);
	return reader.ok;
}

} // namespace

bool Enabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("APS5_SPIRV_CACHE");
		const int   lever = value != nullptr ? std::atoi(value) : 0;
		if (lever != 0) {
			const auto folder = Common::PathToString(CacheDirectory());
			std::fprintf(stderr, "[spirv-cache] levier=%d version=%llu dossier=%s\n", lever,
			             static_cast<unsigned long long>(kSpirvCacheVersion), folder.c_str());
			std::fflush(stderr);
		}
		return lever != 0;
	}();
	return enabled;
}

uint64_t MakeKey(ShaderType                                              stage,
                 uint64_t                                                program_hash,
                 uint32_t                                                user_data_count,
                 std::span<const uint32_t>                                static_state,
                 const ShaderRecompiler::CompileOptions&                  options,
                 const ShaderRecompiler::TranslateResult&                 translated,
                 const ShaderRecompiler::IR::ResourceSpecialization&      specialization,
                 std::span<const uint32_t>                                function_code,
                 uint32_t                                                push_data_start_dword) {
	ShaderRecompiler::IR::Writer writer;
	// 1. Identite du programme et de la variante : ce que ProgramKey distingue deja.
	ShaderRecompiler::IR::IoAll(writer, kSpirvCacheVersion, BuildStamp(), LeverFingerprint(), stage,
	                            program_hash, user_data_count);
	// IoAll ne connait pas std::span : chaque bloc de mots est prefixe par sa longueur.
	ShaderRecompiler::IR::IoAll(writer, static_cast<uint32_t>(static_state.size()));
	if (!static_state.empty()) {
		writer.Raw(static_state.data(), static_state.size_bytes());
	}
	// 2. Mots du programme hors code principal : queue d'expansion des appels et code "back".
	ShaderRecompiler::IR::IoAll(writer, static_cast<uint32_t>(function_code.size()));
	if (!function_code.empty()) {
		writer.Raw(function_code.data(), function_code.size_bytes());
	}
	ShaderRecompiler::IR::IoAll(writer, static_cast<uint32_t>(options.back_code.size()));
	if (!options.back_code.empty()) {
		writer.Raw(options.back_code.data(), options.back_code.size_bytes());
	}
	// 3. Etat d'emission qui n'est pas porte par l'IR.
	const auto& profile =
	    options.profile != nullptr ? *options.profile : ShaderRecompiler::Spirv::DefaultProfile;
	ShaderRecompiler::IR::IoAll(writer, push_data_start_dword, specialization, options.shader_hash,
	                            options.wave_size, options.user_data_base, options.emit_debug_info,
	                            options.native_ray_tracing, options.ray_stats, options.table_mode,
	                            options.plain_mip_stats_variant, profile);
	// 4. L'IR post-traduction lui-meme : il capture les mots invites, l'expansion des appels, les
	//    valeurs SRT lues et l'effet des user_data, sans hacher user_data brut (pointeurs de draw
	//    qui changent a chaque draw : 0 % de hits). Si la traduction n'est pas deterministe, la cle
	//    change et on rate la lecture : jamais de faux hit.
	const auto ir   = ShaderRecompiler::IR::ProgramToString(translated.program);
	uint64_t   hash = XXH3_64bits(writer.bytes.data(), writer.bytes.size());
	hash            = XXH3_64bits_withSeed(ir.data(), ir.size(), hash);
	return hash;
}

bool Load(uint64_t key, Entry& entry) {
	if (!Enabled() || key == 0) {
		return false;
	}
	const auto      started = NowNs();
	const auto      path    = EntryPath(key);
	std::error_code error;
	if (!std::filesystem::is_regular_file(path, error)) {
		g_misses.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	std::array<uint8_t, HeaderBytes> bytes {};
	Header                           header {};
	uint32_t                         read = 0;
	{
		Common::File file(path);
		if (file.IsInvalid()) {
			g_misses.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		file.Read(bytes.data(), HeaderBytes, &read);
		if (read != HeaderBytes) {
			static std::atomic<int> shown {0};
			if (shown.fetch_add(1, std::memory_order_relaxed) < 3) {
				std::fprintf(stderr, "[spirv-cache] DIAG r1 path=%s taille=%llu lu=%u invalide=%d\n",
				             path.string().c_str(),
				             static_cast<unsigned long long>(Common::File::Size(path)),
				             read, static_cast<int>(file.IsInvalid()));
				std::fflush(stderr);
			}
			Reject(1);
			return false;
		}
	}
	if (std::memcmp(bytes.data(), FileMagic, sizeof(FileMagic)) != 0) {
		Reject(2);
		return false;
	}
	std::memcpy(&header, bytes.data() + sizeof(FileMagic), sizeof(Header));
	if (header.version != kSpirvCacheVersion || header.header_bytes != HeaderBytes ||
	    header.key != key || header.stamp != BuildStamp() || header.compressed_size == 0 ||
	    header.raw_size == 0 || header.raw_size > MaxEntryBytes ||
	    Common::File::Size(path) != uint64_t {HeaderBytes} + header.compressed_size) {
		Reject(3);
		return false;
	}
	std::vector<uint8_t> compressed(header.compressed_size);
	std::vector<uint8_t> raw(header.raw_size);
	{
		Common::File payload(path);
		if (payload.IsInvalid() || !payload.Seek(HeaderBytes)) {
			Reject(4);
			return false;
		}
		read = 0;
		payload.Read(compressed.data(), header.compressed_size, &read);
		if (read != header.compressed_size) {
			Reject(5);
			return false;
		}
	}
	const auto got = ZSTD_decompress(raw.data(), raw.size(), compressed.data(), compressed.size());
	if (ZSTD_isError(got) || got != header.raw_size ||
	    XXH3_64bits(raw.data(), raw.size()) != header.checksum) {
		Reject(6);
		return false;
	}
	ShaderRecompiler::IR::Reader reader {.bytes = std::span<const uint8_t>(raw)};
	if (!ReadPayload(reader, entry.spirv, entry.plain_spirv, entry.info) ||
	    !reader.bytes.empty() || entry.spirv.size() < 5u || entry.spirv[0] != 0x07230203u) {
		entry = {};
		Reject(7);
		return false;
	}
	g_hits.fetch_add(1, std::memory_order_relaxed);
	g_hit_ns.fetch_add(NowNs() - started, std::memory_order_relaxed);
	return true;
}


void Save(uint64_t key, std::span<const uint32_t> spirv, std::span<const uint32_t> plain_spirv,
          const ShaderRecompiler::IR::CompiledShaderInfo& info) {
	if (!Enabled() || key == 0 || spirv.size() < 5u) {
		return;
	}
	ShaderRecompiler::IR::Writer writer;
	WritePayload(writer, spirv, plain_spirv, info);
	if (writer.bytes.empty() || writer.bytes.size() > MaxEntryBytes) {
		return;
	}
	std::vector<uint8_t> compressed(ZSTD_compressBound(writer.bytes.size()));
	const auto           compressed_size = ZSTD_compress(compressed.data(), compressed.size(),
	                                                     writer.bytes.data(), writer.bytes.size(),
	                                                     CompressionLevel);
	if (ZSTD_isError(compressed_size)) {
		return;
	}
	compressed.resize(compressed_size);
	const Header header {
	    .version         = static_cast<uint32_t>(kSpirvCacheVersion),
	    .header_bytes    = HeaderBytes,
	    .key             = key,
	    .stamp           = BuildStamp(),
	    .raw_size        = static_cast<uint32_t>(writer.bytes.size()),
	    .compressed_size = static_cast<uint32_t>(compressed_size),
	    .checksum        = XXH3_64bits(writer.bytes.data(), writer.bytes.size()),
	};
	const auto path = EntryPath(key);
	if (!Common::File::CreateDirectories(path.parent_path())) {
		return;
	}
	// Ecriture dans un temporaire puis renommage : un arret brutal, ou deux fils qui compilent la
	// meme cle, ne laissent jamais un fichier tronque a la place d'une entree valide.
	// Nom de temporaire unique : les 6 fils de compilation du manifeste peuvent ecrire la meme cle
	// en meme temps et ne doivent pas partager le meme fichier temporaire.
	const auto temporary = fmt::format("{}.{}.tmp", path.string(),
	                                   g_temp_serial.fetch_add(1, std::memory_order_relaxed));
	Common::File file;
	if (!file.Create(temporary)) {
		return;
	}
	file.Write(FileMagic, sizeof(FileMagic));
	file.Write(&header, sizeof(header));
	file.Write(compressed.data(), static_cast<uint32_t>(compressed.size()));
	file.Flush();
	file.Close();
	std::error_code error;
	std::filesystem::rename(temporary, path, error);
	if (error) {
		std::filesystem::remove(temporary, error);
		return;
	}
	g_written.fetch_add(1, std::memory_order_relaxed);
}

void NoteCompileNanoseconds(uint64_t nanoseconds) {
	g_miss_ns.fetch_add(nanoseconds, std::memory_order_relaxed);
}

Stats GetStats() {
	return {.hits     = g_hits.load(std::memory_order_relaxed),
	        .misses   = g_misses.load(std::memory_order_relaxed),
	        .written  = g_written.load(std::memory_order_relaxed),
	        .rejected = g_rejected.load(std::memory_order_relaxed),
	        .hit_ns   = g_hit_ns.load(std::memory_order_relaxed),
	        .miss_ns  = g_miss_ns.load(std::memory_order_relaxed)};
}

} // namespace Libs::Graphics::SpirvCache
