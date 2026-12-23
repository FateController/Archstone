// [tresse] (22/12, Claude, accord de Fate) Preparation des dessins sur plusieurs fils.
// Idee reprise de « the weave » (ArchGPU-DSW, DevList1454, GPL-2) et adaptee a notre file d'operations.
//
// Une image contient une vingtaine de longues suites de dessins sans rien entre deux (80 % du temps des dessins).
// Des aides PREPARENT ces dessins a l'avance : elles lisent les caches, sans jamais les modifier, et ecrivent les blocs de
// constantes dans leur propre anneau. Le fil d'execution garde l'ordre, verifie que rien n'a bouge, puis enregistre.
// Un dessin que l'aide ne sait pas preparer est un « trou » : le fil d'execution arrete les aides, le fait normalement, puis reprend.
// tresse=0 : inerte. 1 : actif. 2 : comparaison (l'aide prepare, le dessin normal est fait, les deux sont compares).

struct RenderExecutor::TressePrepare {
	TablePair*                       pair    = nullptr;
	const NativeXprDrawState*        etat    = nullptr;
	TableImageSet*                   set     = nullptr;
	uint32_t                         variant = 0;
	uint64_t                         cle     = 0;
	std::array<vk::DeviceAddress, 2> blocs {};
	std::array<uint32_t, 32>         lod {};
	uint32_t                         lods = 0;
	uint64_t                         epoque = 0, memo = 0, generation = 0, mapping = 0, images = 0, inscriptions = 0, ecritures = 0;
	bool                             special = false;
	std::array<std::vector<uint32_t>, 2>       mots;       // bases des lectures par pointeur ; bloc entier en comparaison
	struct Tampon { uint64_t adresse, taille, cpu; };
	std::vector<Tampon>                        tampons;
	uint64_t                                   cpu_global = 0;
	std::array<uint64_t, 2>                    anneau {};  // un bit par tampon recopie dans l'anneau de l'aide
};

struct RenderExecutor::TresseFil {
	// Memes noms que TableXpr : TableScoutApply s'en sert tel quel.
	std::array<std::vector<uint32_t>, 2> blocks;
	std::array<std::vector<uint32_t>, 2> indirect;
	TableWords                           words;
	std::vector<uint32_t>                lod_stats;
	std::array<std::vector<std::pair<std::array<uint32_t, 4>, TableXpr::ResolvedBuffer*>>, 2> entries;
	TableXpr::ResolvedBuffer*            resolved = nullptr;
	const TablePair*                     gathered = nullptr;
	// lecture complete des descripteurs quand le billet du lecteur en avance n'est plus bon (la moitie des dessins le 22/12)
	std::vector<uint64_t>                addresses;
	std::array<uint64_t, 256>            mapped {};
	uint64_t                             mapping_epoch = UINT64_MAX;
#if ARCH_CX_INDIRECT
	ShaderRecompiler::IR::AddressProbeCandidates probe;
#endif
	std::array<std::pair<uint64_t, uint64_t>, 1024> sans_image {};
	uint64_t                             lectures = 0;

	struct Preuve { const TableXpr::ResolvedBuffer* tampon = nullptr; uint64_t cpu = 0, inscription = 0; };
	std::array<Preuve, 4096>             preuves {};
	struct Copie { uint64_t adresse = 0, taille = 0, cpu = 0, lot = 0; vk::DeviceAddress carte = 0; };
	std::array<Copie, 512>               copies {};
	uint64_t                             lot = 0;
	StateKeyCache                        cle;

	std::unique_ptr<StreamBuffer> anneau;
	uint64_t                      tete  = 0;
	std::atomic<uint64_t>         libre {0};
	uint64_t                      faits = 0, refus = 0;
	std::array<uint64_t, 24>      pourquoi {};
	std::jthread                  fil;

	std::pair<uint8_t*, vk::DeviceAddress> Place(uint64_t taille) {
		const uint64_t capacite = anneau->Size();
		tete = (tete + 15u) & ~uint64_t {15};
		if (tete % capacite + taille > capacite) tete += capacite - tete % capacite;
		if (tete + taille - libre.load(std::memory_order_acquire) > capacite) return {nullptr, 0};
		const auto ou = tete % capacite;
		tete += taille;
		return {anneau->Mapped().data() + ou, anneau->BufferDeviceAddress() + ou};
	}
};

struct RenderExecutor::Tresse {
	static constexpr uint32_t Lot = 16, FilsMax = 6;
	static constexpr uint64_t Anneau = 32ull << 20u;
	RenderExecutor&                            executor;
	std::array<TresseDessin, TresseMax>        dessins {};
	std::array<TressePrepare, TresseMax>       prepares {};
	std::array<std::atomic<uint8_t>, TresseMax> etats {};   // 0 a faire, 1 pret, 2 trou
	uint32_t                                   nombre = 0, courant = 0;
	bool                                       pause  = false;
	// tour << 32 | nombre << 16 | suivant
	alignas(64) std::atomic<uint64_t> billet {0};
	alignas(64) std::atomic<uint32_t> actifs {0};
	std::atomic<bool>                 arret {false};
	alignas(64) std::atomic<uint32_t> reveil {0};
	std::atomic<uint32_t>             endormis {0};
	std::atomic<bool>                 fin {false};
	vk::DeviceAddress                 vide = 0;
	std::vector<std::unique_ptr<TresseFil>> fils;   // le dernier est celui du fil d'execution
	struct Marque { uint64_t tick; std::array<uint64_t, FilsMax + 1> tete; };
	std::deque<Marque> marques;
	bool               valable = false;
	uint64_t suites = 0, prets = 0, trous = 0, perimes = 0, attentes = 0, pauses = 0, compares = 0, ecarts = 0, bilan = 0;
	std::array<uint64_t, 8> perime_de {};

	explicit Tresse(RenderExecutor& e): executor(e) {}
	~Tresse() {
		fin.store(true, std::memory_order_seq_cst);
		reveil.fetch_add(1, std::memory_order_seq_cst);
		Aps5Sync::WakeAll(reveil);
		for (auto& f: fils) if (f->fil.joinable()) f->fil.join();
	}
};

void RenderExecutor::TresseRegler(int mode) {
	mode = std::clamp(mode, 0, 2);
	if (s_tresse_mode.exchange(mode, std::memory_order_relaxed) != mode) {
		std::fprintf(stderr, "[tresse] mode=%d\n", mode);
		std::fflush(stderr);
	}
}

bool RenderExecutor::TresseEvaluer(TresseFil& fil, TablePair& pair, std::array<std::span<const uint32_t>, 2> user_data) {
	auto&      table     = fil;
	const auto stages    = pair.programs[1] != nullptr ? 2u : 1u;
	if (const auto epoch = m_context.MappedRangesVersion(); epoch != table.mapping_epoch) {
		table.mapped.fill(UINT64_MAX);
		table.mapping_epoch = epoch;
	}
	using Kind  = ShaderRecompiler::IR::TablePlan::Operand::Kind;
	auto& words = table.words;
	words.clear();
	table.lod_stats.clear();
	struct Reader {
		RenderContext&               context;
		const std::atomic<uint64_t>* granules = context.ReadGranules();
		uint64_t                     page     = UINT64_MAX;
		bool                         direct   = false;
		bool                         Read(uint64_t address, uint32_t count, uint32_t* out) {
            const uint64_t bytes = uint64_t {count} * 4u;
            const uint64_t first = address >> 12u;
            if ((address & 3u) == 0 && bytes != 0 && first == (address + bytes - 1u) >> 12u) {
                if (first != page) {
                    page               = first;
                    const auto granule = first >> (PageManager::READ_GRANULE_BITS - 12u);
                    direct             = (address < TRACKER_ADDRESS_SIZE &&
                              ((granules[granule / 64u].load(std::memory_order_acquire) >> (granule % 64u)) & 1u) == 0) ||
                             !context.HasReadWatchers(first << 12u, 4096);
                }
                if (direct) {
                    const auto* from = reinterpret_cast<const volatile uint32_t*>(address);
                    for (uint32_t i = 0; i < count; ++i) out[i] = from[i];
                    return true;
                }
            }
            return TableReadRun(address, count, out);
		}
	} reader {m_context};
	const auto locate = [&](uint64_t low, uint64_t high, uint32_t offset, int32_t immediate, uint32_t count,
	                        uint64_t& out, bool bounded = false, uint32_t records = 0) {
		if (bounded) {
			const auto stride = (static_cast<uint32_t>(high) >> 16u) & 0x3fffu;
			const auto size   = stride == 0 ? uint64_t {records} : uint64_t {stride} * records;
			if (immediate < 0 || static_cast<uint64_t>(immediate) + count * 4ull > size) return false;
		}
		const auto address = ((low | high << 32u) & 0x0000fffffffffffcull) + (offset & ~3u) +
		                     static_cast<uint64_t>(int64_t {immediate});
		for (auto page = address >> 14u; page <= (address + count * 4ull - 1) >> 14u; ++page) {
			auto& seen = table.mapped[page & 255u];
			if (seen == page) continue;
			if (!Libs::LibKernel::Memory::IsFullyMapped(page << 14u, 16384)) return false;
			seen = page;
		}
		for (auto line = address & ~63ull; line < address + count * 4ull; line += 64)
			__builtin_prefetch(reinterpret_cast<const void*>(line));
		out = address;
		return true;
	};
	const auto lod_stats = [&](const std::array<uint32_t, 8>& image, uint32_t count) {
		table.lod_stats.push_back(count >= 8u ? LodStatsReport::ImageField(image.data()) : LodStatsReport::NoCounterFlag);
	};
	const auto by_operands = [&](uint32_t st) {
		const auto& program = *pair.programs[st];
		const auto& plan    = program.table_plan;
		auto&       slots   = table.blocks[st];
		const auto  value   = [&](const ShaderRecompiler::IR::TablePlan::Operand& operand) -> uint32_t {
			if (operand.kind == Kind::Immediate) return operand.value;
			if (operand.kind == Kind::Slot) return slots[operand.value];
			if (TableCodeOperand(operand)) return TableCodeWord(operand, st == 0 ? pair.vs : pair.ps);
			const auto index = operand.value - program.user_data_base;
			return index < user_data[st].size() ? user_data[st][index] : 0;
		};
		const auto& runs = pair.runs[st];
		for (size_t begin = 0, end = 0; begin < runs.size(); begin = end) {
			for (end = begin; end < runs.size() && runs[end].level == runs[begin].level; ++end) {
				const auto& run = runs[end];
				if (!locate(value(run.read.low), value(run.read.high), value(run.read.offset), run.read.immediate, run.count,
				            table.addresses[end], run.read.bounded, run.read.bounded ? value(run.read.records) : 0))
					return false;
			}
			for (size_t i = begin; i < end; ++i)
				if (!reader.Read(table.addresses[i], runs[i].count, slots.data() + runs[i].first)) return false;
		}
		for (size_t i = 0; i < plan.images.size(); ++i) {
			const auto& descriptor = plan.images[i];
			std::array<uint32_t, 8> image {};
			for (uint32_t w = 0; w < descriptor.count; ++w) {
				image[w] = value(descriptor.words[w]);
				words.push_back(image[w] & ~NativeXprLodStatsMask[w]);
			}
			if (i < program.bindings.mip_stats_count) lod_stats(image, descriptor.count);
		}
		for (const auto& descriptor: plan.samplers)
			for (uint32_t w = 0; w < descriptor.count; ++w) words.push_back(value(descriptor.words[w]));
		return true;
	};
#if ARCH_CX_INDIRECT
	const auto indirect = [&](uint32_t st) {
		const auto& program = *pair.programs[st];
		auto&       out     = table.indirect[st];
		out.clear();
		if (program.table_plan.indirect.empty()) return true;
		thread_local const auto runtime = [] {
			ShaderRecompiler::IR::SrtRuntime value;
			MaterializationReaders(value);
			return value;
		}();
		const auto& slots   = table.blocks[st];
		const auto  operand = [&](const ShaderRecompiler::IR::TablePlan::Operand& value) -> uint32_t {
			if (value.kind == Kind::Immediate) return value.value;
			if (value.kind == Kind::Slot) return slots[value.value];
			if (TableCodeOperand(value)) return TableCodeWord(value, st == 0 ? pair.vs : pair.ps);
			const auto index = value.value - program.user_data_base;
			return index < user_data[st].size() ? user_data[st][index] : 0;
		};
		const auto address = [&](const ShaderRecompiler::IR::TablePlan::Operand& low,
		                         const ShaderRecompiler::IR::TablePlan::Operand& high) {
			return (uint64_t {operand(low)} | uint64_t {operand(high)} << 32u) & 0x0000ffffffffffffull;
		};
		using Plan = ShaderRecompiler::IR::TablePlan;
		for (const auto& entry: program.table_plan.indirect) {
			auto& found = table.probe;
			if (!ShaderRecompiler::IR::EnumerateAddressProbe(entry.probe, program.info.images[entry.root],
			                                                 address(entry.records_low, entry.records_high),
			                                                 address(entry.heap_low, entry.heap_high), runtime, found))
				return false;
			const auto count = static_cast<uint32_t>(found.descriptors.size());
			if (count == 0 || count > Plan::IndirectCapacity || found.keys.size() > Plan::IndirectMaxKeys ||
			    found.candidates.size() != found.keys.size())
				return false;
			std::array<uint32_t, Plan::IndirectCapacity> order {}, position {};
			for (uint32_t j = 0; j < count; ++j) order[j] = j;
			std::sort(order.begin() + 1, order.begin() + count,
			          [&](uint32_t a, uint32_t b) { return found.descriptors[a].dwords < found.descriptors[b].dwords; });
			for (uint32_t j = 0; j < count; ++j) position[order[j]] = j;
			for (uint32_t j = 0; j < count; ++j) out.push_back(found.descriptors[order[j]]);
			std::array<uint32_t, Plan::IndirectMaxKeys> by_key {};
			const auto keys = static_cast<uint32_t>(found.keys.size());
			for (uint32_t k = 0; k < keys; ++k) by_key[k] = k;
			std::sort(by_key.begin(), by_key.begin() + keys,
			          [&](uint32_t a, uint32_t b) { return found.keys[a] < found.keys[b]; });
			auto* mapping = table.blocks[st].data() + entry.mapping;
			mapping[0]    = keys;
			for (uint32_t k = 0; k < keys; ++k) {
				mapping[1 + 2 * k] = found.keys[by_key[k]];
				mapping[2 + 2 * k] = position[found.candidates[by_key[k]]];
			}
			words.push_back(count);
			for (const auto& candidate: out) words.insert(words.end(), candidate.dwords.begin(), candidate.dwords.end());
		}
		return true;
	};
#else
	const auto indirect = [&](uint32_t) { return true; };
#endif
	for (uint32_t st = 0; st < stages; ++st) {
		const auto& program = *pair.programs[st];
		const auto& form    = pair.packed[st];
		auto& slots = table.blocks[st];
		slots.resize(program.table_plan.BlockDwords());
		if (table.addresses.size() < pair.runs[st].size()) table.addresses.resize(pair.runs[st].size());
		if (!form.valid || form.runs.size() != pair.runs[st].size() || user_data[st].size() < form.user_words ||
		    user_data[st].size() > 64) {
			if (!by_operands(st) || !indirect(st)) return false;
			continue;
		}
		const std::array<const uint32_t*, 3> bases {user_data[st].data(), slots.data(), form.constants.data()};
		const auto get = [&](uint16_t operand) { return bases[operand >> 14u][operand & 0x3fffu]; };
		uint32_t   begin = 0;
		for (const auto end: form.level_ends) {
			for (auto i = begin; i < end; ++i) {
				const auto& run     = form.runs[i];
				const bool  bounded = run.records != TablePair::PackedRun::NotBounded;
				if (!locate(get(run.address[0]), get(run.address[1]), get(run.address[2]), run.immediate, run.count,
				            table.addresses[i], bounded, bounded ? get(run.records) : 0))
					return false;
			}
			for (auto i = begin; i < end; ++i)
				if (!reader.Read(table.addresses[i], form.runs[i].count, slots.data() + form.runs[i].first)) return false;
			begin = end;
		}
		const auto first = words.size();
		words.resize(first + form.image_words.size());
		auto*  out = words.data() + first;
		size_t at  = 0;
		for (size_t i = 0; i < form.image_counts.size(); ++i) {
			std::array<uint32_t, 8> image {};
			const uint32_t          count = form.image_counts[i];
			for (uint32_t w = 0; w < count; ++w) {
				image[w]    = get(form.image_words[at + w]);
				out[at + w] = image[w] & ~NativeXprLodStatsMask[w];
			}
			at += count;
			if (i < program.bindings.mip_stats_count) lod_stats(image, count);
		}
		for (; at < form.image_words.size(); ++at) out[at] = get(form.image_words[at]);
		if (!indirect(st)) return false;
	}
	return true;
}

void RenderExecutor::TresseRassembler(TresseFil& fil, const TablePair& pair, std::array<std::span<const uint32_t>, 2> user_data) {
	using Kind        = ShaderRecompiler::IR::TablePlan::Operand::Kind;
	auto&      table  = fil;
	const auto stages = pair.programs[1] != nullptr ? 2u : 1u;
	for (uint32_t st = 0; st < stages; ++st) {
		const auto& program = *pair.programs[st];
		const auto& plan    = program.table_plan;
		const auto& block   = table.blocks[st];
		auto&       entries = table.entries[st];
		entries.resize(plan.buffers.size());
		const auto& form = pair.packed[st];
		const bool  flat = form.valid && form.buffer_words.size() == 4 * plan.buffers.size() &&
		                  user_data[st].size() >= form.user_words && user_data[st].size() <= 64;
		const std::array<const uint32_t*, 3> bases {user_data[st].data(), block.data(), form.constants.data()};
		const bool memo = arch_local_table_gather_memo.load(std::memory_order_relaxed) != 0;
		uint32_t   memo_hits = 0;
		for (size_t i = 0; i < plan.buffers.size(); ++i) {
			auto& [words4, entry] = entries[i];
			std::array<uint32_t, 4> fresh;
			if (flat) {
				for (uint32_t w = 0; w < 4; ++w) {
					const auto operand = form.buffer_words[4 * i + w];
					fresh[w]           = bases[operand >> 14u][operand & 0x3fffu];
				}
			} else {
				for (uint32_t w = 0; w < 4; ++w) {
					const auto& operand = plan.buffers[i][w];
					fresh[w] = operand.kind == Kind::Immediate ? operand.value
					           : operand.kind == Kind::Slot    ? block[operand.value]
					           : TableCodeOperand(operand)     ? TableCodeWord(operand, st == 0 ? pair.vs : pair.ps)
					           : operand.value - program.user_data_base < user_data[st].size()
					               ? user_data[st][operand.value - program.user_data_base]
					               : 0;
				}
			}
			if (memo && entry != nullptr && words4 == fresh) {
				++memo_hits;
			} else {
				words4 = fresh;
				entry  = &table.resolved[XXH3_64bits(words4.data(), sizeof(words4)) & (TableXpr::ResolvedEntries - 1)];
			}
			__builtin_prefetch(entry);
		}
		if (memo_hits != 0) LiveCounters::Add(LiveCounters::TableGatherMemoHits, memo_hits);
	}
	table.gathered = &pair;
}

bool RenderExecutor::TressePreparer(const TresseDessin& d, TresseFil& fil, TressePrepare& p, TisseAide* aide) {
	const auto refuser = [&](uint32_t raison) { ++fil.pourquoi[raison]; return false; };
	auto*       table  = m_table_xpr.get();
	auto*       cache  = m_native_xpr.get();
	auto&       tampons_carte = m_context.GetBufferCache();
	auto&       textures      = m_context.GetTextureCache();
	const auto& vs     = d.shaders->GetVs();
	const auto& ps     = d.shaders->GetPs();
	if (vs.es_regs.data_addr == 0 || vs.ls_regs.data_addr != 0 || vs.hs_regs.data_addr != 0) return refuser(0);
	if (d.config->GetPrimType() != Prospero::PrimitiveType::kTriList || d.contexte->HasObjectPrimitiveIdOutput() ||
	    d.contexte->GetColorControl().mode > 1u || (d.config->GetPrimitiveResetControl() & 0x1u) != 0)
		return refuser(1);
	p.epoque       = table->epoch;
	p.memo         = table->memo_epoch;
	p.generation   = ShaderMapGeneration();
	p.mapping      = m_context.MappingEpoch();
	p.images       = textures.StartEpoch();
	p.inscriptions = tampons_carte.RegistrationEpoch();
	p.ecritures    = BufferCache::s_tresse_ecritures;
	p.cpu_global   = RegionManager::CpuDirtyEpoch();
	p.special      = false;
	p.tampons.clear();
	p.anneau = {};

	const std::array<uint64_t, 3> cle_paire {vs.es_regs.data_addr, ps.ps_regs.data_addr, static_cast<uint32_t>(d.decalages)};
	const auto trouve = table->pairs.find(XXH3_64bits(cle_paire.data(), sizeof(cle_paire)));
	if (trouve == table->pairs.end()) return refuser(2);
	auto& pair = trouve->second;
	if (pair.vs != cle_paire[0] || pair.ps != cle_paire[1] || pair.start_instance != d.decalages || pair.refused || pair.respecialize ||
	    pair.programs[0] == nullptr || pair.generation != p.generation)
		return refuser(3);

	// meme calcul que NativeXprStateKeyOf
	uint64_t cle = fil.cle.hash;
	if (d.contexte_id == 0 || d.config_id == 0 || fil.cle.context_id != d.contexte_id || fil.cle.user_config_id != d.config_id) {
		cle     = XXH3_64bits(d.contexte, sizeof(*d.contexte));
		cle     = XXH3_64bits_withSeed(d.config, sizeof(*d.config), cle);
		fil.cle = {d.contexte_id, d.config_id, cle};
	}
	cle   = XXH3_64bits_withSeed(&vs.es_regs, sizeof(vs.es_regs), cle);
	cle   = XXH3_64bits_withSeed(&vs.ls_regs, sizeof(vs.ls_regs), cle);
	cle   = XXH3_64bits_withSeed(&vs.hs_regs, sizeof(vs.hs_regs), cle);
	cle   = XXH3_64bits_withSeed(&vs.gs_regs, sizeof(vs.gs_regs), cle);
	cle   = XXH3_64bits_withSeed(&ps.ps_regs, sizeof(ps.ps_regs), cle);
	p.cle = cle;

	uint32_t variant = pair.variant_hint;
	if (variant >= pair.variants.size() || pair.variants[variant].state != cle) {
		for (variant = 0; variant < pair.variants.size() && pair.variants[variant].state != cle;) ++variant;
		if (variant == pair.variants.size()) return refuser(4);
	}
	if (pair.variants[variant].refused || pair.variants[variant].pipeline == nullptr) return refuser(4);
	const auto etat = cache->states.find(cle);
	if (etat == cache->states.end()) return refuser(5);

	const auto stages = pair.programs[1] != nullptr ? 2u : 1u;
	const std::array<std::span<const uint32_t>, 2> user_data {
	    std::span<const uint32_t>(vs.gs_user_sgpr.value, std::min<uint32_t>(vs.gs_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX)),
	    std::span<const uint32_t>(ps.ps_user_sgpr.value, std::min<uint32_t>(ps.ps_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX))};
	const auto* ticket = d.ticket == nullptr ? nullptr : TableScoutTicket(pair, user_data, stages, m_context, static_cast<const Scout::Ticket*>(d.ticket));
	fil.resolved = table->resolved.get();
	if (ticket != nullptr) {
		TableScoutApply(fil, pair, *ticket, stages);
	} else {
		if (!TresseEvaluer(fil, pair, user_data)) return refuser(6);
		TresseRassembler(fil, pair, user_data);
		++fil.lectures;
	}
	if (fil.lod_stats.size() > p.lod.size()) return refuser(7);

	auto* set = pair.last_set;
	if (set == nullptr || set->words != fil.words) {
		set = pair.previous_set;
		if (set == nullptr || set->words != fil.words) {
			const auto s = pair.sets.find(XXH3_64bits(fil.words.data(), fil.words.size() * sizeof(uint32_t)));
			set          = s != pair.sets.end() && s->second->words == fil.words ? s->second.get() : nullptr;
		}
	}
	if (set == nullptr || set->refused) return refuser(8);

	const auto range_of = [](const std::array<uint32_t, 4>& mots) -> std::pair<uint64_t, uint64_t> {
		ShaderBufferResource v;
		std::copy_n(mots.begin(), 4, v.fields);
		const auto taille = v.Stride() != 0 ? uint64_t {v.Stride()} * v.NumRecords() : uint64_t {v.NumRecords()};
		return {v.Base48(), v.Type() != 0 || v.Base48() == 0 ? 0 : taille};
	};
	for (uint32_t st = 0; st < stages; ++st) {
		const auto& programme = *pair.programs[st];
		const auto& plan      = programme.table_plan;
		if (programme.has_address_writes) return refuser(9);
		auto& bloc    = fil.blocks[st];
		auto& entrees = fil.entries[st];
		if (entrees.size() != plan.buffers.size()) return refuser(10);
		const auto& demandes = pair.tables[st]->specialization.buffers;
		for (size_t i = 0; i < plan.buffers.size(); ++i) {
			const auto& mots      = entrees[i].first;
			const auto& ressource = programme.info.buffers[i];
			if (ressource.written || ressource.atomic) return refuser(11);
			if (i >= demandes.size() ||
			    !TableBufferSpecialized(ressource, demandes[i], mots, i < 32 && ((plan.runtime_formats >> i) & 1u) != 0))
				return refuser(12);
			const auto tenu = *entrees[i].second;
			vk::DeviceAddress carte  = 0;
			uint32_t          dwords = 0;
			bool ok = tenu.words == mots && tenu.device != 0 && (tenu.registration & TableXpr::RingCopyMark) == 0;
			if (ok && tenu.special != 0) {
				ok = tenu.special == table->special_generation && table->resolved_start == p.images &&
				     table->resolved_mapping == table->mapping_epoch;
				p.special = true;
			}
			if (ok && tenu.size != 0) {
				auto&      preuve  = fil.preuves[(reinterpret_cast<uintptr_t>(entrees[i].second) >> 6u) & (fil.preuves.size() - 1)];
				const bool connue  = preuve.tampon == entrees[i].second;
				const auto inscrit = std::max(tenu.registration, connue ? preuve.inscription : 0);
				const auto derniere = (tenu.address + tenu.size - 1) / TRACKER_REGION_SIZE;
				if (inscrit != p.inscriptions)
					for (auto region = tenu.address / TRACKER_REGION_SIZE; ok && region <= derniere; ++region)
						ok = tampons_carte.RegionRegistrationEpoch(region * TRACKER_REGION_SIZE) <= inscrit;
				if (ok) {
					const auto epoque = tampons_carte.CpuModificationEpoch(tenu.address, tenu.size);
					if (epoque == 0 || (epoque != tenu.cpu_epoch && !(connue && epoque == preuve.cpu))) {
						for (auto region = tenu.address / TRACKER_REGION_SIZE; ok && region <= derniere; ++region)
							ok = !tampons_carte.DeferredProtectionPending(region * TRACKER_REGION_SIZE);
						ok = ok && !tampons_carte.IsRegionCpuModified(tenu.address, tenu.size);
					}
					if (ok) preuve = {entrees[i].second, epoque, p.inscriptions};
				}
				if (ok) p.tampons.push_back({tenu.address, tenu.size, preuve.cpu});
			}
			if (ok) {
				carte  = tenu.device;
				dwords = tenu.dwords;
			} else {
				const auto [adresse, taille] = range_of(mots);
				if (taille == 0) {
					carte = m_tresse_vide;
				} else if (aide != nullptr && adresse % 4 == 0 &&
				           !(taille <= BufferCache::CACHING_PAGESIZE && tampons_carte.IsRegionCpuDirty(adresse, taille) &&
				             !tampons_carte.IsRegionGpuModified(adresse, taille))) {
					// [tisse] (partie tisse3 : 47 % des dessins refuses ici) l'entree resolue est perimee, mais le tampon est sur la carte et a jour :
					// meme adresse que celle rendue par ObtainBuffer dans TableBlocks.
					if (ressource.formatted) {   // [tisse] 23/12 : c'etait 63 % des trous. Seule une image qui commence a cette adresse peut detenir les octets (SynchronizeBuffer)
						auto& connu = fil.sans_image[(adresse * 0x9e3779b97f4a7c15ull) >> 54u];
						if (connu.first != adresse || connu.second != p.images) {
							if (textures.HasImageStartingAt(adresse)) return refuser(13);
							connu = {adresse, p.images};
						}
						p.special = true;   // refuse au collage si une image est nee entre-temps
					}
					if (!Libs::LibKernel::Memory::IsFullyMapped(adresse, taille)) return refuser(18);   // a raccourcir (ClampRangeSize) : au fil d'execution
					vk::Buffer        poignee  = nullptr;
					uint64_t          decalage = 0;
					vk::DeviceAddress base     = 0;
					if (!TisseTampon(*aide, adresse, taille, poignee, decalage, &base)) return refuser(19);
					carte  = base + decalage;
					dwords = static_cast<uint32_t>(std::min<uint64_t>(taille / 4, UINT32_MAX));
				} else {
					// constantes que le jeu vient d'ecrire : recopiees, comme dans TableBlocks
					if (ressource.formatted) {   // meme refus que TableBlocks : une image commence a cette adresse
						auto& connu = fil.sans_image[(adresse * 0x9e3779b97f4a7c15ull) >> 54u];
						if (connu.first != adresse || connu.second != p.images) {
							if (textures.HasImageStartingAt(adresse)) return refuser(13);
							connu = {adresse, p.images};
						}
						p.special = true;
					}
					if (adresse % 4 != 0 || taille > BufferCache::CACHING_PAGESIZE) return refuser(14);
					if (!tampons_carte.IsRegionCpuDirty(adresse, taille) || tampons_carte.IsRegionGpuModified(adresse, taille)) return refuser(15);
					const auto cpu   = tampons_carte.CpuModificationEpoch(adresse, taille);
					auto&      copie = fil.copies[((adresse ^ (taille << 40u)) * 0x9e3779b97f4a7c15ull) >> 55u];
					if (cpu == 0 || copie.adresse != adresse || copie.taille != taille || copie.cpu != cpu || copie.lot != fil.lot) {
						const auto [ou, la] = fil.Place(taille);
						if (ou == nullptr) return refuser(16);
						if (!Libs::LibKernel::Memory::TryReadBacking(adresse, ou, taille)) return refuser(17);
						copie = {adresse, taille, cpu, fil.lot, la};
					}
					p.tampons.push_back({adresse, taille, cpu});
					carte  = copie.carte;
					dwords = static_cast<uint32_t>(taille / 4);
					if (i < 64) p.anneau[st] |= uint64_t {1} << i;
				}
			}
			ShaderBufferResource v;
			std::copy_n(mots.begin(), 4, v.fields);
			const bool valide = v.Type() == 0;
			auto*      ici    = bloc.data() + plan.BufferDword(i);
			ici[0]            = static_cast<uint32_t>(carte);
			ici[1]            = static_cast<uint32_t>(carte >> 32u);
			ici[2]            = dwords;
			ici[3]            = valide ? mots[3] : 0;
			ici[4]            = valide ? v.Stride() : 0;
		}
		p.blocs[st] = 0;
		if (plan.BlockDwords() != 0) {
			const auto [ou, la] = fil.Place(bloc.size() * sizeof(uint32_t));
			if (ou == nullptr) return refuser(16);
			std::memcpy(ou, bloc.data(), bloc.size() * sizeof(uint32_t));
			p.blocs[st] = la;
		}
		if (TresseMode() == 2 || TisseMode() == 2) {
			p.mots[st].assign(bloc.begin(), bloc.end());
		} else if (programme.info.uses_dma) {
			p.mots[st].assign(bloc.begin(), bloc.begin() + static_cast<std::ptrdiff_t>(plan.slots.size()));
		}
	}
	p.pair    = &pair;
	p.etat    = etat->second.get();
	p.set     = set;
	p.variant = variant;
	p.lods    = static_cast<uint32_t>(fil.lod_stats.size());
	std::copy(fil.lod_stats.begin(), fil.lod_stats.end(), p.lod.begin());
	return true;
}

// Prend un lot et le prepare. Renvoie faux s'il n'y a rien a prendre.
bool RenderExecutor::TresseLot(TresseFil& fil, bool fil_principal) {
	auto& t = *m_tresse;
	if (!fil_principal) t.actifs.fetch_add(1, std::memory_order_seq_cst);
	auto     billet  = t.billet.load(std::memory_order_seq_cst);
	uint32_t premier = 0, dernier = 0;
	for (;;) {
		const auto nombre = static_cast<uint32_t>(billet >> 16u) & 0xffffu;
		premier           = static_cast<uint32_t>(billet) & 0xffffu;
		if (premier >= nombre) {
			if (!fil_principal) t.actifs.fetch_sub(1, std::memory_order_release);
			return false;
		}
		dernier = std::min(premier + Tresse::Lot, nombre);
		if (t.billet.compare_exchange_weak(billet, (billet & ~uint64_t {0xffff}) | dernier, std::memory_order_seq_cst)) break;
	}
	fil.lot = billet >> 32u;   // une copie sert a toute la suite
	for (auto i = premier; i < dernier; ++i) {
		if (!fil_principal && t.arret.load(std::memory_order_relaxed)) break;
		if (t.etats[i].load(std::memory_order_relaxed) != 0) continue;
		const bool ok = TressePreparer(t.dessins[i], fil, t.prepares[i]);
		ok ? ++fil.faits : ++fil.refus;
		t.etats[i].store(ok ? 1 : 2, std::memory_order_release);
	}
	if (!fil_principal) t.actifs.fetch_sub(1, std::memory_order_release);
	return true;
}

void RenderExecutor::TresseBoucle(TresseFil& fil) {
	auto& t = *m_tresse;
	uint32_t vides = 0;
	while (!t.fin.load(std::memory_order_relaxed)) {
		const auto billet = t.billet.load(std::memory_order_relaxed);
		if ((billet & 0xffffu) < ((billet >> 16u) & 0xffffu) && TresseLot(fil, false)) {
			vides = 0;
			continue;
		}
		for (int k = 0; k < 16; ++k) Common::SpinPause();
		if (++vides < 400) continue;   // environ 0,2 ms avant de dormir
		vides = 0;
		t.endormis.fetch_add(1, std::memory_order_seq_cst);
		const auto signal = t.reveil.load(std::memory_order_seq_cst);
		const auto encore = t.billet.load(std::memory_order_seq_cst);
		if ((encore & 0xffffu) >= ((encore >> 16u) & 0xffffu) && !t.fin.load(std::memory_order_seq_cst)) Aps5Sync::WaitOnValue(t.reveil, signal);
		t.endormis.fetch_sub(1, std::memory_order_seq_cst);
	}
}

void RenderExecutor::TresseOuvrir(std::span<const TresseDessin> dessins) {
	if (!m_table_xpr || !m_native_xpr || !Scout::Running() || Scout::Mode() != 3) return;
	auto& programmateur = m_context.GetCommandScheduler();
	if (!m_tresse) {
		m_tresse = {new Tresse {*this}, [](Tresse* t) { delete t; }};
		const char* v      = std::getenv("ARCHSTONE_TRESSE_FILS");
		const auto  coeurs = std::max(1u, std::thread::hardware_concurrency());
		const auto  nombre = v != nullptr ? std::clamp(std::atoi(v), 0, static_cast<int>(Tresse::FilsMax)) : (coeurs >= 16 ? 5 : coeurs >= 12 ? 3 : coeurs >= 8 ? 1 : 0);
		m_tresse->valable  = true;
		for (int i = 0; i <= nombre; ++i) {
			auto fil    = std::make_unique<TresseFil>();
			fil->anneau = std::make_unique<StreamBuffer>(m_context.GetGraphics(), programmateur, MemoryUsage::Stream, Tresse::Anneau);
			if (fil->anneau->Mapped().empty() || !fil->anneau->IsCoherent()) m_tresse->valable = false;
			m_tresse->fils.push_back(std::move(fil));
		}
		if (m_tresse->valable)
			for (int i = 0; i < nombre; ++i) {
				auto* fil = m_tresse->fils[static_cast<size_t>(i)].get();
				fil->fil  = std::jthread([this, fil] { TresseBoucle(*fil); });
			}
		std::fprintf(stderr, "[tresse] %d aides + le fil d'execution, valable=%d\n", nombre, int(m_tresse->valable));
		std::fflush(stderr);
	}
	auto& t = *m_tresse;
	if (!t.valable) return;
	while (!t.marques.empty() && programmateur.IsFree(t.marques.front().tick)) {
		for (size_t i = 0; i < t.fils.size(); ++i) t.fils[i]->libre.store(t.marques.front().tete[i], std::memory_order_release);
		t.marques.pop_front();
	}
	m_tresse_vide = m_context.GetBufferCache().GetTableUploadBuffer().BufferDeviceAddress();
	t.nombre  = static_cast<uint32_t>(dessins.size());
	t.courant = 0;
	t.pause   = false;
	std::copy(dessins.begin(), dessins.end(), t.dessins.begin());
	for (uint32_t i = 0; i < t.nombre; ++i) t.etats[i].store(0, std::memory_order_relaxed);
	t.arret.store(false, std::memory_order_relaxed);
	m_tresse_ouverte = true;
	++t.suites;
	const auto tour = (t.billet.load(std::memory_order_relaxed) >> 32u) + 1;
	t.billet.store(tour << 32u | uint64_t {t.nombre} << 16u, std::memory_order_seq_cst);
	if (t.endormis.load(std::memory_order_seq_cst) != 0) {
		t.reveil.fetch_add(1, std::memory_order_seq_cst);
		Aps5Sync::WakeAll(t.reveil);
	}
	if ((t.suites & 0xffu) == 0) TresseBilan();
}

// Avant chaque dessin de la suite : attend sa preparation, ou l'aide a la finir.
void RenderExecutor::TresseSuivant() {
	auto& t       = *m_tresse;
	m_tresse_pret = nullptr;
	if (t.courant >= t.nombre) return TresseFermer();
	const auto i = t.courant++;
	if (t.pause && t.etats[i].load(std::memory_order_relaxed) == 0) {   // reprise apres un trou
		t.pause = false;
		t.arret.store(false, std::memory_order_relaxed);
		const auto tour = (t.billet.load(std::memory_order_relaxed) >> 32u) + 1;
		t.billet.store(tour << 32u | uint64_t {t.nombre} << 16u | i, std::memory_order_seq_cst);
		if (t.endormis.load(std::memory_order_seq_cst) != 0) {
			t.reveil.fetch_add(1, std::memory_order_seq_cst);
			Aps5Sync::WakeAll(t.reveil);
		}
	}
	uint8_t etat = 0;
	while ((etat = t.etats[i].load(std::memory_order_acquire)) == 0) {
		if (TresseLot(*t.fils.back(), true)) continue;
		++t.attentes;
		Common::SpinPause();
	}
	if (etat == 1) {
		m_tresse_pret = &t.prepares[i];
	} else {
		++t.trous;
		TressePause();
	}
}

// Les aides quittent les caches ; ce qui est deja pret reste utilisable si rien n'a bouge.
void RenderExecutor::TressePauseLente() {
	auto& t = *m_tresse;
	if (t.pause) return;
	t.pause = true;
	++t.pauses;
	t.arret.store(true, std::memory_order_relaxed);
	auto billet = t.billet.load(std::memory_order_relaxed);
	while (!t.billet.compare_exchange_weak(billet, billet | 0xffffu, std::memory_order_seq_cst)) {}
	while (t.actifs.load(std::memory_order_seq_cst) != 0) Common::SpinPause();
}

void RenderExecutor::TresseFermer() {
	if (!m_tresse_ouverte) return;
	auto& t = *m_tresse;
	TressePause();
	Tresse::Marque marque {m_context.GetCommandScheduler().CurrentTick(), {}};
	for (size_t i = 0; i < t.fils.size(); ++i) marque.tete[i] = t.fils[i]->tete;
	if (!t.marques.empty() && t.marques.back().tick == marque.tick) t.marques.back() = marque;
	else t.marques.push_back(marque);
	m_tresse_ouverte = false;
	m_tresse_pret    = nullptr;
}

void RenderExecutor::TresseBilan() {
	auto&      t        = *m_tresse;
	const auto maintenant = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	if (maintenant - t.bilan < 5000) return;
	t.bilan = maintenant;
	std::array<uint64_t, 24> pourquoi {};
	uint64_t aides = 0, lectures = 0, moi = t.fils.back()->faits;
	for (auto& f: t.fils) {
		aides += f->faits;
		lectures += f->lectures;
		for (size_t i = 0; i < pourquoi.size(); ++i) pourquoi[i] += f->pourquoi[i];
	}
	std::string raisons;
	for (size_t i = 0; i < pourquoi.size(); ++i) if (pourquoi[i] != 0) raisons += " " + std::to_string(i) + ":" + std::to_string(pourquoi[i]);
	std::string vieux;
	for (const auto n: t.perime_de) vieux += " " + std::to_string(n);
	std::fprintf(stderr, "[tresse] suites=%llu prets=%llu (aides %llu, moi %llu, lectures %llu) trous=%llu perimes=%llu [%s ] attentes=%llu pauses=%llu compares=%llu ecarts=%llu | refus%s\n",
	             (unsigned long long)t.suites, (unsigned long long)t.prets, (unsigned long long)(aides - moi), (unsigned long long)moi, (unsigned long long)lectures, (unsigned long long)t.trous,
	             (unsigned long long)t.perimes, vieux.c_str(), (unsigned long long)t.attentes, (unsigned long long)t.pauses, (unsigned long long)t.compares, (unsigned long long)t.ecarts, raisons.c_str());
	std::fflush(stderr);
}

// Comparaison : le dessin normal vient d'etre fait, son bloc est encore dans la table.
void RenderExecutor::TresseComparer(CommandBuffer&, const TressePrepare& p) {
	auto& t     = *m_tresse;
	auto& table = OwnTable();
	if (p.epoque != table.epoch || p.memo != table.memo_epoch || p.ecritures != BufferCache::s_tresse_ecritures) return;
	for (const auto& [adresse, taille, cpu]: p.tampons)
		if (cpu == 0 || m_context.GetBufferCache().CpuModificationEpoch(adresse, taille) != cpu) return;   // le mode 1 le referait aussi
	++t.compares;
	const char* ou = nullptr;
	uint32_t    a = 0, b = 0, c = 0;
	if (table.last_pair != p.pair) ou = "paire";
	else if (table.last_variant != p.variant) ou = "variante";
	else if (table.last_state != p.etat) ou = "etat";
	else if (table.last_set != p.set) ou = "images";
	else if (table.lod_stats.size() != p.lods || !std::equal(table.lod_stats.begin(), table.lod_stats.end(), p.lod.begin())) ou = "finesse";
	for (uint32_t st = 0; ou == nullptr && st < (p.pair->programs[1] != nullptr ? 2u : 1u); ++st) {
		const auto& plan = p.pair->programs[st]->table_plan;
		const auto& vrai = table.blocks[st];
		if (vrai.size() != p.mots[st].size()) { ou = "taille du bloc"; break; }
		for (size_t w = 0; w < vrai.size(); ++w) {
			if (vrai[w] == p.mots[st][w]) continue;
			const auto apres = static_cast<int64_t>(w) - static_cast<int64_t>(plan.BufferDword(0));
			if (apres >= 0 && apres % 5 < 2 && apres / 5 < 64 && ((p.anneau[st] >> (apres / 5)) & 1u) != 0) continue;   // copie dans l'anneau : autre adresse
			ou = "bloc"; a = static_cast<uint32_t>(w); b = vrai[w]; c = p.mots[st][w];
			break;
		}
	}
	if (ou == nullptr) return;
	if (++t.ecarts <= 40) {
		std::fprintf(stderr, "[tresse] ECART %s mot=%u normal=%08x prepare=%08x VS=%llx PS=%llx\n", ou, a, b, c, (unsigned long long)p.pair->vs, (unsigned long long)p.pair->ps);
		std::fflush(stderr);
	}
}

// Dessin prepare : controles, puis la meme emission que TableDraw (texte repris de tableXpr.inc par tresse.py).
RenderExecutor::TableResult RenderExecutor::TresseDessiner(CommandBuffer& buffer, TressePrepare& p, std::span<const uint64_t> commands,
                                                           uint64_t index_base, uint64_t index_bytes, vk::IndexType index_type,
                                                           const NativeXprDirectDraw* direct) {
	auto&      t      = *m_tresse;
	auto&      table  = *m_table_xpr;
	auto&      cache  = *m_native_xpr;
	const auto perime = [&](uint32_t raison) {
		++t.perimes;
		++t.perime_de[raison];
		return TableResult::Native;
	};
	if (p.epoque != table.epoch || p.memo != table.memo_epoch || p.generation != ShaderMapGeneration()) return perime(0);
	if (p.ecritures != BufferCache::s_tresse_ecritures) return perime(1);
	if (p.mapping != m_context.MappingEpoch() || (p.special && p.images != m_context.GetTextureCache().StartEpoch())) return perime(2);
	if (p.cpu_global != RegionManager::CpuDirtyEpoch())   // le jeu a ecrit depuis : ces tampons-ci ont-ils bouge ?
		for (const auto& [adresse, taille, cpu]: p.tampons)
			if (cpu == 0 || m_context.GetBufferCache().CpuModificationEpoch(adresse, taille) != cpu) return perime(6);
	auto& pair    = *p.pair;
	auto& variant = pair.variants[p.variant];
	auto* set     = p.set;
	const auto& draw_state = *p.etat;
	if (!NativeXprTargetsCurrent(draw_state)) return perime(3);
	if (!TableValidateSet(*set)) return perime(4);
	const auto frame = m_context.FrameNumber();
	pair.used_frame  = frame;
	set->used_frame.store(frame, std::memory_order_relaxed);
	table.lod_stats.assign(p.lod.begin(), p.lod.begin() + p.lods);
	table.gathered = nullptr;
	const auto& sh     = buffer.GetShaders();
	const auto  stages = pair.programs[1] != nullptr ? 2u : 1u;
	const std::array<std::span<const uint32_t>, 2> user_data {
	    std::span<const uint32_t>(sh.GetVs().gs_user_sgpr.value,
	                              std::min<uint32_t>(sh.GetVs().gs_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX)),
	    std::span<const uint32_t>(sh.GetPs().ps_user_sgpr.value,
	                              std::min<uint32_t>(sh.GetPs().ps_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX))};
	Spec::State* const                 spec_state = nullptr;
	std::optional<LiveCensus::Scope> phase;
	auto& buffer_cache = m_context.GetBufferCache();
	const bool     vertex_arguments = direct != nullptr && direct->indirect;
	const uint64_t stride = vertex_arguments ? sizeof(vk::DrawIndirectCommand) : sizeof(vk::DrawIndexedIndirectCommand);
	std::array<std::pair<uint64_t, uint64_t>, 4> region_epochs;
	region_epochs.fill({UINT64_MAX, 0});
	const auto cpu_epoch = [&](uint64_t address, uint64_t size) {
		const auto region = address / TRACKER_REGION_SIZE;
		if (region != (address + size - 1) / TRACKER_REGION_SIZE) return buffer_cache.CpuModificationEpoch(address, size);
		auto& known = region_epochs[region & 3u];
		if (known.first != region) known = {region, buffer_cache.CpuModificationEpoch(address, size)};
		return known.second;
	};
	const auto obtain = [&](TableXpr::HeldBuffer& held, uint64_t address, uint64_t size,
	                        auto&& prepare) -> std::pair<Buffer*, uint64_t> {
		const auto* spec = spec_state;
		if (held.buffer != nullptr && address >= held.begin && address + size <= held.end &&
		    held.registration == buffer_cache.RegistrationEpoch() && held.cpu_epoch != 0 &&
		    cpu_epoch(held.begin, held.end - held.begin) == held.cpu_epoch &&
		    (spec == nullptr || !spec->JournalIntersects(address, size))) {
			if (spec != nullptr) spec_state->NoteBufferRange(address, size);
			return {held.buffer, held.buffer->Offset(address)};
		}
		held = {};
		LiveCensus::Scope miss(LiveCensus::DrawPhase, 0x7ab1e, &held == &table.args ? 10 : 11);
		TressePause();   // un tampon manque : le chercher modifie les caches
		prepare();
		const auto registration_before = buffer_cache.RegistrationEpoch();
		const auto result = buffer_cache.ObtainBuffer(address, size, false);
		region_epochs.fill({UINT64_MAX, 0});
		const auto owner  = spec_state != nullptr ? buffer_cache.RegisteredBuffer(address, size)
		                                               : buffer_cache.FindBuffer(address, size);
		if (result.first != nullptr && buffer_cache.GetBufferIfLive(owner) == result.first) {
			const auto region = address & ~(TRACKER_REGION_SIZE - 1);
			auto       begin  = std::max(result.first->CpuAddress(), region);
			auto       end    = std::min(result.first->CpuAddress() + result.first->Size(), region + TRACKER_REGION_SIZE);
			if (address + size <= end) {
				const auto epoch = buffer_cache.CpuModificationEpoch(begin, end - begin);
				if (buffer_cache.IsRegionCpuModified(begin, end - begin)) {
					begin = address;
					end   = address + size;
				}
				if (epoch != 0 && !buffer_cache.IsRegionCpuDirty(begin, end - begin))
					held = {begin, end, epoch, spec_state != nullptr ? registration_before : buffer_cache.RegistrationEpoch(),
					        result.first};
			}
		}
		return result;
	};
	const auto& blocks = p.blocs;
	const bool  writes = false;
	bool        dma    = false;
	for (uint32_t st = 0; st < stages; ++st)
		if (pair.programs[st]->info.uses_dma) {
			dma               = true;
			table.blocks[st]  = p.mots[st];
		}
	if (dma) {   // touche aux tampons : les aides sortent des caches avant
		TressePause();
		TablePrepareBda(pair, user_data);
	}
	const auto registration = buffer_cache.RegistrationEpoch();
	if (registration != p.inscriptions)
		for (const auto& [adresse, taille, cpu]: p.tampons)
			for (auto region = adresse / TRACKER_REGION_SIZE; region <= (adresse + taille - 1) / TRACKER_REGION_SIZE; ++region)
				if (buffer_cache.RegionRegistrationEpoch(region * TRACKER_REGION_SIZE) > p.inscriptions) return perime(5);
	++t.prets;
	cache.state_key      = p.cle;
	cache.last_state_key = p.cle;
	cache.last_state     = p.etat;
	pair.variant_hint    = p.variant;
	std::array<std::pair<Buffer*, uint64_t>, 64> arguments;
	std::array<uint32_t, 64>                     group_sizes;
	uint32_t                                     groups = 0;
	for (size_t first = 0; first < commands.size();) {
		size_t count = 1;
		while (first + count < commands.size() && commands[first + count] == commands[first] + count * stride) ++count;
		const auto [owner, offset] = obtain(table.args, commands[first], count * stride, [] {});
		if (owner == nullptr) return TableResult::Native;
		arguments[groups]   = {owner, offset};
		group_sizes[groups] = static_cast<uint32_t>(count);
		++groups;
		first += count;
	}
	auto&      emit       = cache.emit;
	auto&      dynamic    = m_context.GetCommandScheduler().GetDynamicState();
	const bool indexed    = direct == nullptr || direct->indexed;
	const bool same_index = !indexed || (emit.generation == dynamic.Generation() &&
	                                     emit.index_base == index_base && emit.index_bytes == index_bytes &&
	                                     emit.index_type == index_type);
	std::pair<Buffer*, uint64_t> indices {};
	if (!same_index) {
		indices = obtain(table.indices[(index_base * 0x9e3779b97f4a7c15ull) >> 51u], index_base, index_bytes, [&] {
			if (index_bytes <= BufferCache::CACHING_PAGESIZE && buffer_cache.IsRegionCpuModified(index_base, index_bytes) &&
			    !buffer_cache.IsRegionGpuModified(index_base, index_bytes))
				buffer_cache.EnsureBufferContents(index_base, index_bytes);
		});
		if (indices.first == nullptr) return TableResult::Native;
	}
	if (buffer_cache.RegistrationEpoch() != registration)
		return LiveCounters::Add(LiveCounters::TableRegistered), TableResult::Native;
	if (spec_state != nullptr && spec_state->refused != nullptr) return TableResult::Native;
	phase.reset();
	phase.emplace(LiveCensus::DrawPhase, 0x7ab1e, 4);
	if (buffer.IsInvalid()) return Spec::Refuse("table: buffer"), TableResult::Native;
	auto       vk_buffer    = buffer.Handle();
	const bool same_command = emit.generation == dynamic.Generation();
	auto&      texture_cache = m_context.GetTextureCache();
	const auto images_epoch  = texture_cache.ImagesEpoch();
	const bool own           = spec_state == nullptr;
	const bool read_after_write =
	    set->read_after_write && arch_local_draw_read_after_write.load(std::memory_order_relaxed) != 0;
	const bool in_place      = same_command && emit.state == &draw_state && table.last_set == set &&
	                      table.images_epoch == images_epoch && own && !read_after_write;
	const auto serials = own ? TableSerialsMode() : 0u;
	(void)serials;
	if (!in_place) {
		const bool epoch_targets = !own || draw_state.emitted_epoch != images_epoch;
		const auto targets_sum   = serials != 0 ? TableTargetSerials(draw_state) : 0;
		const bool sum_targets   = !own || draw_state.emitted_serials != targets_sum;
		const bool due_targets   = serials == 1 ? sum_targets : epoch_targets;
		if (serials != 0 && epoch_targets != sum_targets)
			LiveCounters::Add(sum_targets ? LiveCounters::SerialsExtra : LiveCounters::SerialsSkipped);
		if (due_targets && !NativeXprEmitTargets(draw_state, vk_buffer, set)) {
			if (serials == 2 && !sum_targets) TableSerialsUnsafe("targets refused");
			return LiveCounters::Add(LiveCounters::TableDrawNative), Spec::Refuse("table: targets"), TableResult::Native;
		}
		if (serials == 2 && due_targets && !sum_targets && TableTargetSerials(draw_state) != targets_sum)
			TableSerialsUnsafe("targets moved");
		const bool epoch_transit = !own || set->transit_epoch != images_epoch || set->transit_state != &draw_state;
		const auto set_sum       = serials != 0 ? TableSetSerials(*set) : 0;
		const bool sum_transit   = !own || set->transit_serials != set_sum ||
		                         ((set->transit_state != &draw_state || set->transit_capture != draw_state.capture_id) &&
		                          !TableSetApart(*set, draw_state));
		const bool due_transit   = (serials == 1 ? sum_transit : epoch_transit) || read_after_write;
		if (serials != 0 && epoch_transit != sum_transit)
			LiveCounters::Add(sum_transit ? LiveCounters::SerialsExtra : LiveCounters::SerialsSkipped);
		if (due_transit && !TableTransit(*set, vk_buffer, &draw_state)) {
			if (serials == 2 && !sum_transit && !read_after_write) TableSerialsUnsafe("transit refused");
			return LiveCounters::Add(LiveCounters::TableDrawNative), Spec::Refuse("table: transit"), TableResult::Native;
		}
		if (serials == 2 && due_transit && !sum_transit && !read_after_write && TableSetSerials(*set) != set_sum)
			TableSerialsUnsafe("transit moved");
		if (own) {
			draw_state.emitted_epoch = set->transit_epoch = texture_cache.ImagesEpoch();
			set->transit_state       = &draw_state;
			set->transit_capture     = draw_state.capture_id;
			if (serials != 0) {
				draw_state.emitted_serials = due_targets || due_transit ? TableTargetSerials(draw_state) : targets_sum;
				set->transit_serials       = due_targets || due_transit ? TableSetSerials(*set) : set_sum;
			}
		}
	}
	if (variant.colors != draw_state.rendering.num_color_attachments ||
	    variant.has_depth != draw_state.rendering.depth_stencil_attachment.has_depth ||
	    variant.has_stencil != draw_state.rendering.depth_stencil_attachment.has_stencil) {
		variant.pipeline = nullptr;
		static std::atomic<uint32_t> reports {0};
		if (reports.fetch_add(1, std::memory_order_relaxed) < 16)
			std::printf("Table: VS 0x%llx PS 0x%llx variant made for %u color attachments, its draw state has %u\n",
			            static_cast<unsigned long long>(pair.vs), static_cast<unsigned long long>(pair.ps), variant.colors,
			            draw_state.rendering.num_color_attachments);
		return Spec::Refuse("table: variant colors"), TableResult::Native;
	}
	buffer.BeginRendering(draw_state.rendering);
	const bool query_bias = m_context.GetOcclusionQueries().Counting();
	if (!same_command || emit.state != &draw_state || emit.query_bias != query_bias)
		NativeXprEmitDynamic(cache, vk_buffer, draw_state, same_command, query_bias);
	const auto& pipeline = *variant.pipeline;
	if (!same_command || emit.pipeline != &pipeline)
		vk_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.pipeline);
	if (!same_command || emit.pipeline != &pipeline || table.last_set != set)
		vk_buffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline.pipeline_layout, 0, 1, &set->set, 0,
		                             nullptr);
	ShaderRecompiler::IR::PushData push_data;
	uint32_t                       push_dwords = 0;
	for (uint32_t st = 0; st < stages; ++st) {
		const auto& program  = *pair.programs[st];
		const auto& bindings = program.bindings;
		if (!bindings.UsesPushData()) continue;
		push_dwords = std::max(push_dwords, bindings.push_data_start_dword + bindings.ShaderDataDwords());
		for (size_t i = 0; i < program.info.user_data_registers.size(); ++i) {
			const auto index = program.info.user_data_registers[i] - program.user_data_base;
			push_data.dwords[bindings.push_data_start_dword + i] = index < user_data[st].size() ? user_data[st][index] : 0;
		}
		if (program.stage == ShaderType::Pixel)
			for (size_t i = 0; i < table.lod_stats.size(); ++i)
				push_data.dwords[bindings.push_data_start_dword + bindings.MipStatsDword() + i] = table.lod_stats[i];
		push_data.dwords[bindings.push_data_start_dword + bindings.TableBlockDword()]     = static_cast<uint32_t>(blocks[st]);
		push_data.dwords[bindings.push_data_start_dword + bindings.TableBlockDword() + 1] = static_cast<uint32_t>(blocks[st] >> 32u);
	}
	if (push_dwords != 0)
		vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages, 0, push_dwords * sizeof(uint32_t),
		                        push_data.dwords.data());
	if (!same_index) vk_buffer.bindIndexBuffer(indices.first->Handle(), indices.second, index_type);
	if (direct != nullptr && !vertex_arguments) {
		const auto& vertex = *pair.programs[0];
		const auto  word   = [&](int32_t sgpr) {
			const auto index = int64_t {sgpr} - vertex.user_data_base;
			return index >= 0 && index < static_cast<int64_t>(user_data[0].size()) ? user_data[0][index] : 0u;
		};
		const uint32_t index_offset   = buffer.GetUserConfig().GetIndexOffset();
		const uint32_t vertex_offset  = variant.fetch_embedded && index_offset == 0 ? word(vertex.info.vertex_offset_sgpr)
		                                                                            : index_offset;
		const uint32_t first_instance = variant.fetch_embedded ? word(vertex.info.instance_offset_sgpr) : 0u;
		if (indexed)
			vk_buffer.drawIndexed(direct->index_count, direct->instance_count, 0,
			                      static_cast<int32_t>(vertex_offset) + direct->base_vertex, first_instance);
		else
			vk_buffer.draw(direct->index_count, direct->instance_count, vertex_offset, first_instance);
	}
	for (uint32_t group = 0; group < groups; ++group) {
		if (vertex_arguments)
			vk_buffer.drawIndirect(arguments[group].first->Handle(), arguments[group].second, group_sizes[group],
			                       static_cast<uint32_t>(stride));
		else
			vk_buffer.drawIndexedIndirect(arguments[group].first->Handle(), arguments[group].second, group_sizes[group],
			                              static_cast<uint32_t>(stride));
	}
	if (writes) {
		m_context.GetCommandScheduler().EndRendering();
		ShaderWriteBarrier(vk_buffer, vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eFragmentShader);
	}
	emit.generation  = dynamic.Generation();
	emit.state       = &draw_state;
	emit.pipeline    = &pipeline;
	emit.query_bias  = query_bias;
	draw_state.Use(m_context.FrameNumber());
	if (indexed) {
		emit.index_base  = index_base;
		emit.index_bytes = index_bytes;
		emit.index_type  = index_type;
	}
	table.last_pair    = &pair;
	table.last_variant = static_cast<size_t>(&variant - pair.variants.data());
	table.last_state   = &draw_state;
	table.last_set     = set;
	table.images_epoch = texture_cache.ImagesEpoch();
	LiveCounters::Add(LiveCounters::TableDraws, std::max<size_t>(commands.size(), 1));
	return TableResult::Drawn;
}
