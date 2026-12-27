// [depart-2612] (Archstone) A new player's recording starts with the programs of our own play instead of nothing: depart-<game>.seeds (made on the
// player's PC from his copy, by the launcher) and those the hints name whose code is in no shader file: Bink's video programs are inside eboot.bin.
// Without them the title's video froze at its first frames on a first launch. Nothing of the game is shipped: the hints hold sizes and hashes only.
// (Hint file format: local/shader-hints.cpp.)
struct ArchstoneDepart {
	using Lists = std::vector<std::vector<uint32_t>>;
	struct Named {
		LocalShaderWarmup::Record record;
		uint32_t                  words = 0;
		uint64_t                  hash  = 0;
	};
	static uint64_t Hash(std::span<const uint32_t> w) { return XXH3_64bits(w.data(), w.size_bytes()); }

	// The hints without a back code, by the hash they name.
	static std::vector<Named> ReadHints(const std::filesystem::path& path) {
		constexpr std::string_view Identity = "KytyShaderHints1:";
		std::vector<Named>         out;
		const auto                 identity = LocalShaderWarmup::Cache::FileIdentity(path);
		std::ifstream              in(path, std::ios::binary);
		std::vector<char>          file(std::istreambuf_iterator<char>(in), {});
		if (!identity.starts_with(Identity) || file.size() < identity.size() + 8) return out;
		uint64_t checksum = 0;
		std::memcpy(&checksum, file.data() + identity.size(), 8);
		const char* packed = file.data() + identity.size() + 8;
		const auto  bytes  = file.size() - identity.size() - 8;
		const auto  size   = ZSTD_getFrameContentSize(packed, bytes);
		if (size == ZSTD_CONTENTSIZE_UNKNOWN || size == ZSTD_CONTENTSIZE_ERROR || size > LocalShaderWarmup::Cache::MaxBytes || size % 4 != 0) return out;
		std::vector<uint32_t> body(static_cast<size_t>(size) / 4);
		if (ZSTD_decompress(body.data(), static_cast<size_t>(size), packed, bytes) != size || Hash(body) != checksum) return out;
		LocalShaderWarmup::Reader reader {body};
		uint32_t                  count = 0;
		reader(count);
		if (!reader.Good() || count > LocalShaderWarmup::Cache::MaxPipelines) return out;
		for (uint32_t i = 0; i < count; ++i) {
			std::vector<uint32_t> words;
			if (!LocalShaderWarmup::Words(reader, words, 1024 * 1024)) return {};
			Named                     n;
			LocalShaderWarmup::Reader one {words};
			if (!LocalShaderWarmup::Visit(one, n.record) || n.record.code.size() != 3 || n.record.back_code.size() != 3 || n.record.back_code[0] != 0) continue;
			n.words = n.record.code[0];
			n.hash  = n.record.code[1] | (static_cast<uint64_t>(n.record.code[2]) << 32u);
			if (n.words != 0 && n.words <= 1024 * 1024) out.push_back(std::move(n));
		}
		return out;
	}

	static void Key(LocalShaderWarmup::Record& r, uint32_t subgroup) {
		r.static_key.clear();
		if (r.stage == ShaderType::Compute) {
			r.compute.host_subgroup_size = subgroup;
			BuildStageStaticKey(r.compute, r.static_key);
		} else if (r.stage == ShaderType::Pixel) {
			BuildStageStaticKey(r.pixel, r.static_key);
		} else {
			BuildStageStaticKey(r.vertex, r.static_key);
		}
	}

	// Adds them to `cache` (an empty recording). `all`: our play's programs too; else (a PC short of RAM) the executable's only.
	static void Fill(LocalShaderWarmup::Cache& cache, const std::string& game_id, uint32_t subgroup, bool all) {
		const char* hints = std::getenv("ARCHSTONE_DEPART");
		if (hints == nullptr || *hints == '\0' || !cache.records.empty()) return;
		const auto begin = std::chrono::steady_clock::now();
		Lists      records, recipes;
		const auto seeds = std::filesystem::path("depart-" + game_id + ".seeds");
		std::error_code error;
		if (!std::filesystem::exists(seeds, error) || !LocalShaderWarmup::Cache::ReadInputs(seeds, records, recipes)) {
			PipelineCacheLog("[depart] no {}", Common::PathToString(seeds));
			return;
		}
		std::unordered_set<uint64_t> known;
		std::vector<uint32_t>        numbers(records.size(), LocalShaderWarmup::NoShader);
		for (size_t i = 0; i < records.size(); ++i) {
			LocalShaderWarmup::Record r;
			LocalShaderWarmup::Reader reader {records[i]};
			if (!LocalShaderWarmup::Visit(reader, r)) continue;
			known.insert(Hash(r.code));
			if (!all) continue;
			Key(r, subgroup);
			numbers[i] = cache.Add(r);
		}
		size_t pipelines = 0;
		for (const auto& words: recipes) {
			LocalShaderWarmup::PipelineRecord p;
			LocalShaderWarmup::Reader         reader {words};
			if (!all || !LocalShaderWarmup::VisitPipeline(reader, p)) continue;
			bool good = true;
			for (auto* n: {&p.vertex, &p.pixel, &p.compute}) {
				if (*n == LocalShaderWarmup::NoShader) continue;
				*n = *n < numbers.size() ? numbers[*n] : LocalShaderWarmup::NoShader;
				good &= *n != LocalShaderWarmup::NoShader;
			}
			if (!good) continue;
			cache.AddPipeline(p);
			pipelines++;
		}
		// The rest: the executable, at the 256-byte steps a shader's address has.
		auto                  named = ReadHints(std::filesystem::path(hints));
		std::vector<uint32_t> exe;
		if (std::ifstream in("eboot.bin", std::ios::binary | std::ios::ate); in) {
			const auto size = static_cast<uint64_t>(in.tellg());
			if (size < (uint64_t {256} << 20u)) {
				exe.resize(static_cast<size_t>(size / 4));
				in.seekg(0);
				in.read(reinterpret_cast<char*>(exe.data()), static_cast<std::streamsize>(exe.size() * 4));
			}
		}
		std::unordered_map<uint64_t, size_t> places;
		size_t                               found = 0, missing = 0;
		for (auto& n: named) {
			if (known.contains(n.hash)) continue;
			auto [place, fresh] = places.try_emplace(n.hash, SIZE_MAX);
			if (fresh)
				for (size_t at = 0; at + n.words <= exe.size(); at += 64)
					if (Hash(std::span(exe).subspan(at, n.words)) == n.hash) {
						place->second = at;
						break;
					}
			if (place->second == SIZE_MAX) {
				missing++;
				continue;
			}
			n.record.code.assign(exe.begin() + static_cast<std::ptrdiff_t>(place->second), exe.begin() + static_cast<std::ptrdiff_t>(place->second + n.words));
			n.record.back_code.clear();
			Key(n.record, subgroup);
			const auto id = cache.Add(n.record);
			if (id == LocalShaderWarmup::NoShader) continue;
			found++;
			if (n.record.stage != ShaderType::Compute) continue;
			LocalShaderWarmup::PipelineRecord p;
			p.compute = id;
			cache.AddPipeline(p);
		}
		PipelineCacheLog("[depart] new recording: {} programs and {} pipelines, {} of the executable's ({} not found), in {} ms", cache.records.size(),
		                 cache.pipelines.size(), found, missing,
		                 std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
	}
};
