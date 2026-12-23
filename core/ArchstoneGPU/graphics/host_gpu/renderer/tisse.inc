// [tisse] (22/12, Claude, demande de Fate 23h26) Etapes 3 et 4 : une aide fait le vrai dessin dans son carnet, le fil d'execution le colle.
// D'apres « the weave » (ArchGPU-DSW, DevList1454, GPL-2), adapte : pas de second lecteur, et les aides ne lisent les caches que dans une
// Zone (tisseArret.h), quand le fil d'execution ne fait que coller. La preparation est celle de la tresse (TressePreparer, exacte sur 2,3
// millions de comparaisons le 22/12) ; ce qui est neuf : tampons d'index et d'arguments, enregistrement, controles groupes, collage.
//
// Un MORCEAU = des dessins qui se suivent, meme cible de rendu (etat), sans trou. Il se colle entier ou pas du tout ; refuse, ses dessins sont
// faits normalement. `complet` : il pose lui-meme tout l'etat Vulkan ; sinon il suppose que le morceau d'avant vient d'etre colle.

struct RenderExecutor::TisseAide {
	TresseFil     fil;
	TressePrepare p;
	struct Tenu {
		uint64_t   debut = 0, fin = 0, cpu = 0, inscription = 0, decal = 0;
		vk::Buffer carte = nullptr;
		vk::DeviceAddress base = 0;
	};
	std::array<Tenu, 2048> tenus {};
	// ce que le carnet a deja pose
	DynamicState                   dynamique;
	bool                           pose     = false;
	const NativeXprDrawState*      etat     = nullptr;
	const PipelineCache::Pipeline* pipeline = nullptr;
	const TableImageSet*           set      = nullptr;
	uint64_t                       index_base = 0, index_bytes = 0;
	vk::IndexType                  index_type = vk::IndexType::eUint16;
	// tampons deja notes dans le morceau en cours
	struct Vu {
		uint64_t adresse = 0, taille = 0, cpu = 0, morceau = 0;
	};
	std::array<Vu, 512>      vus {};
	uint64_t                 morceaux = 0;
	std::array<uint64_t, 12> trous {};
};

struct RenderExecutor::TisseCarnet {
	static constexpr uint32_t Aucun = UINT32_MAX;
	struct Morceau {
		uint32_t                  premier = 0, nombre = 0;
		const NativeXprDrawState* etat    = nullptr;   // le premier ; les autres (listes `etats`) ont les memes cibles
		CommandFragment::Repere   debut, fin;
		bool                      complet = false, special = false;
		uint32_t                  tampons = 0, sets = 0, paires = 0, etats = 0, commandes = 0;   // debuts dans les listes ; fins = debut du morceau suivant
		uint64_t epoque = 0, memo = 0, generation = 0, mapping = 0, images = 0, inscriptions = 0, ecritures = 0, cpu_global = 0;
	};
	struct Preuve {   // comparaison seulement
		TressePrepare p;
		vk::Buffer    index        = nullptr;
		uint64_t      index_offset = 0, index_base = 0;
		bool          valide       = false;   // le mode peut changer au milieu d'un paquet
	};
	CommandFragment*                   carnet = nullptr;
	uint64_t                           numero = 0;
	std::vector<uint32_t>              morceau_de;
	std::vector<Morceau>               morceaux;
	std::vector<TressePrepare::Tampon> tampons;
	std::vector<TableImageSet*>        sets;
	std::vector<TablePair*>            paires;
	std::vector<const NativeXprDrawState*> etats;
	std::vector<Preuve>                preuves;
	uint32_t                           commandes = 0;
	bool                               comparer  = false, ouvert = false;
};

struct RenderExecutor::TisseAtelier {
	std::vector<std::unique_ptr<TisseAide>> aides;
	CommandFragment::Reserve&               reserve = *new CommandFragment::Reserve;   // jamais detruite : le fil d'enregistrement rend les carnets
	std::atomic<uint64_t>                   numeros {1};
	struct Marque {
		uint64_t                              tick = 0;
		std::array<uint64_t, Tisse::AidesMax> tete {};
	};
	std::deque<Marque> marques;
	// dernier collage
	uint64_t carnet = 0, generation = 0;
	uint32_t morceau = 0;
	std::array<uint64_t, 12> refus {};
	uint64_t compares = 0, ecarts = 0, passes = 0;
};

std::shared_ptr<RenderExecutor::TisseCarnet> RenderExecutor::TisseNouveauCarnet() { return std::make_shared<TisseCarnet>(); }

bool RenderExecutor::TisseDemarrer(uint32_t aides) {
	if (!m_table_xpr || !m_native_xpr) return false;   // pas encore un seul dessin par les tables
	auto  atelier       = std::shared_ptr<TisseAtelier>(new TisseAtelier);
	auto& programmateur = m_context.GetCommandScheduler();
	for (uint32_t i = 0; i < std::min(aides, Tisse::AidesMax); ++i) {
		auto aide        = std::make_unique<TisseAide>();
		aide->fil.anneau = std::make_unique<StreamBuffer>(m_context.GetGraphics(), programmateur, MemoryUsage::Stream, 32ull << 20u);
		if (aide->fil.anneau->Mapped().empty() || !aide->fil.anneau->IsCoherent()) return false;
		atelier->aides.push_back(std::move(aide));
	}
	m_tisse = std::move(atelier);
	return true;
}

// Fil d'execution, zone fermee, avant d'en ouvrir une pour une NOUVELLE suite : tout ce que les aides ont pose avant n'est plus colle que
// par des commandes deja enregistrees, donc libre quand le tick courant sera fini.
void RenderExecutor::TisseSuite() {
	auto& t             = *m_tisse;
	auto& programmateur = m_context.GetCommandScheduler();
	TisseAtelier::Marque marque {programmateur.CurrentTick(), {}};
	for (size_t i = 0; i < t.aides.size(); ++i) marque.tete[i] = t.aides[i]->fil.tete;
	if (!t.marques.empty() && t.marques.back().tick == marque.tick) t.marques.back() = marque;
	else t.marques.push_back(marque);
	while (!t.marques.empty() && programmateur.IsFree(t.marques.front().tick)) {
		for (size_t i = 0; i < t.aides.size(); ++i) t.aides[i]->fil.libre.store(t.marques.front().tete[i], std::memory_order_release);
		t.marques.pop_front();
	}
	m_tresse_vide = m_context.GetBufferCache().GetTableUploadBuffer().BufferDeviceAddress();
}

// --- aide ---

void RenderExecutor::TisseCommencer(uint32_t aide, TisseCarnet& c, uint32_t nombre, uint64_t suite, bool comparer) {
	auto& a = *m_tisse->aides[aide];
	c.carnet    = m_tisse->reserve.Prendre();
	c.numero    = m_tisse->numeros.fetch_add(1, std::memory_order_relaxed);
	c.commandes = 0;
	c.comparer  = comparer;
	c.ouvert    = false;
	c.morceau_de.assign(nombre, TisseCarnet::Aucun);
	c.morceaux.clear();
	c.tampons.clear();
	c.sets.clear();
	c.paires.clear();
	c.etats.clear();
	if (comparer) c.preuves.resize(std::max<size_t>(c.preuves.size(), nombre));
	for (auto& preuve: c.preuves) preuve.valide = false;
	a.pose    = false;
	a.fil.lot = suite;   // une copie de constantes sert a toute la suite (son epoque est verifiee a chaque dessin)
}

void RenderExecutor::TisseFinir(TisseCarnet& c) {
	if (c.ouvert) {
		c.morceaux.back().fin = c.carnet->Ici();
		c.ouvert              = false;
	}
	c.carnet->Fermer();
}

void RenderExecutor::TisseRendre(TisseCarnet& c) {
	if (c.carnet != nullptr) std::exchange(c.carnet, nullptr)->Lacher();
}

// Un tampon deja dans le cache et a jour, sans rien y changer. Meme regle que `obtain` dans TableDraw, moins la creation.
bool RenderExecutor::TisseTampon(TisseAide& a, uint64_t adresse, uint64_t taille, vk::Buffer& carte, uint64_t& decalage,
                                 vk::DeviceAddress* adresse_carte) {
	auto& tampons = m_context.GetBufferCache();
	auto& tenu    = a.tenus[(adresse * 0x9e3779b97f4a7c15ull) >> 53u];
	const auto noter = [&] {
		a.p.tampons.push_back({tenu.debut, tenu.fin - tenu.debut, tenu.cpu});
		carte    = tenu.carte;
		decalage = tenu.decal + (adresse - tenu.debut);
		if (adresse_carte != nullptr) *adresse_carte = tenu.base;
		return true;
	};
	if (tenu.carte != nullptr && adresse >= tenu.debut && adresse + taille <= tenu.fin) {
		bool ok = true;
		if (tampons.RegistrationEpoch() != tenu.inscription)
			for (auto region = tenu.debut / TRACKER_REGION_SIZE; ok && region <= (tenu.fin - 1) / TRACKER_REGION_SIZE; ++region)
				ok = tampons.RegionRegistrationEpoch(region * TRACKER_REGION_SIZE) <= tenu.inscription;
		if (ok && tampons.CpuModificationEpoch(tenu.debut, tenu.fin - tenu.debut) == tenu.cpu) return noter();
	}
	tenu                   = {};
	const auto inscription = tampons.RegistrationEpoch();
	const auto id          = tampons.RegisteredBuffer(adresse, taille);
	auto*      tampon      = id ? tampons.GetBufferIfLive(id) : nullptr;
	if (tampon == nullptr) return ++a.trous[1], false;
	const auto region = adresse & ~(TRACKER_REGION_SIZE - 1);
	uint64_t   debut  = std::max(tampon->CpuAddress(), region);
	uint64_t   fin    = std::min(tampon->CpuAddress() + tampon->Size(), region + TRACKER_REGION_SIZE);
	if (adresse + taille > fin) {
		debut = adresse;
		fin   = adresse + taille;
	}
	const auto epoque = tampons.CpuModificationEpoch(debut, fin - debut);
	for (auto r = debut / TRACKER_REGION_SIZE; r <= (fin - 1) / TRACKER_REGION_SIZE; ++r)
		if (tampons.DeferredProtectionPending(r * TRACKER_REGION_SIZE)) return ++a.trous[2], false;
	if (epoque == 0) return ++a.trous[2], false;
	if (tampons.IsRegionCpuModified(debut, fin - debut)) {
		debut = adresse;
		fin   = adresse + taille;
		if (tampons.IsRegionCpuModified(debut, fin - debut)) return ++a.trous[3], false;   // a envoyer : au fil d'execution
	}
	tenu = {debut, fin, tampons.CpuModificationEpoch(debut, fin - debut), inscription, tampon->Offset(debut), tampon->Handle(), tampon->BufferDeviceAddress()};
	if (tenu.cpu == 0) return tenu = {}, ++a.trous[2], false;
	return noter();
}

// Memes cibles, dans la meme disposition : un seul rendu ouvert, donc un seul morceau. Tout le reste d'un etat est de l'etat dynamique.
bool RenderExecutor::TisseMemesCibles(const NativeXprDrawState& a, const NativeXprDrawState& b) {
	if (&a == &b) return true;
	if (a.targets.size() != b.targets.size() || !(a.rendering == b.rendering)) return false;
	for (size_t i = 0; i < a.targets.size(); ++i) {
		const auto &x = a.targets[i], &y = b.targets[i];
		if (x.id != y.id || x.serial != y.serial || x.layout != y.layout || x.access != y.access || !(x.range == y.range)) return false;
	}
	return true;
}
// Une cible lue par le dessin. Bit 8 : acceptee des que TableDraw n'y met lui-meme aucune barriere entre deux dessins (TableTransit ne
// fait rien pour une cible sans target_read) ; un morceau donne alors exactement les memes commandes. Sinon : profondeur en lecture seule.
bool RenderExecutor::TisseCiblesLues(const TableImageSet& set) {
	for (const auto& dep: set.images)
		if (TissePlus(8) ? dep.target && static_cast<bool>(dep.target_read) : dep.target && ((dep.access & (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eDepthStencilAttachmentWrite)) ||
		                   (dep.layout != vk::ImageLayout::eDepthStencilReadOnlyOptimal && dep.layout != vk::ImageLayout::eDepthReadOnlyOptimal)))
			return false;
	return true;
}

bool RenderExecutor::TisseEnPlace(const TableImageSet& set) {
	auto& textures = m_context.GetTextureCache();
	for (const auto& dep: set.images) {
		const auto* image = textures.m_slot_images.try_get(dep.id);
		if (image == nullptr) return false;
		const auto& sous = image->backing.subresource_states;
		if (sous.empty()) {
			if (image->backing.state.layout != dep.layout) return false;
			continue;
		}
		const uint32_t couches = image->info.resources.layers, niveaux = image->info.resources.levels;
		const bool     tout    = dep.whole || dep.target;
		const uint32_t n0 = tout ? 0 : dep.range.base_level, n1 = tout ? niveaux : std::min(niveaux, dep.range.base_level + dep.range.level_count);
		const uint32_t c0 = tout || image->info.IsVolume() ? 0 : dep.range.base_layer;
		const uint32_t c1 = tout ? couches : image->info.IsVolume() ? 1 : std::min(couches, dep.range.base_layer + dep.range.layer_count);
		for (uint32_t n = n0; n < n1; ++n)
			for (uint32_t c = c0; c < c1; ++c)
				if (sous[n * couches + c].layout != dep.layout) return false;
	}
	return true;
}

// Le dessin `rang` du paquet, dans une zone. Faux : un trou, a faire par le fil d'execution.
bool RenderExecutor::TisseUn(uint32_t aide, TisseCarnet& c, uint32_t rang, const TisseDemande& d) {
	auto& a = *m_tisse->aides[aide];
	auto& p = a.p;
	const auto trou = [&](uint32_t raison) {
		if (raison != 0) ++a.trous[raison];
		if (c.ouvert) {
			c.morceaux.back().fin = c.carnet->Ici();
			c.ouvert              = false;
		}
		a.pose = false;   // le fil d'execution va dessiner entre les deux : tout reposer
		return false;
	};
	const TresseDessin td {d.contexte, d.config, d.shaders, nullptr, d.contexte_id, d.config_id, d.decalages};
	if (!TressePreparer(td, a.fil, p, &a)) return ++a.trous[4], trou(0);
	auto&       pair       = *p.pair;
	const auto& variant    = pair.variants[p.variant];
	const auto& draw_state = *p.etat;
	const auto  stages     = pair.programs[1] != nullptr ? 2u : 1u;
	for (uint32_t st = 0; st < stages; ++st)
		if (pair.programs[st]->info.uses_dma) return trou(5);
	if (p.set->read_after_write) {   // [raw] sans synchronisation du jeu, aucune barriere entre deux dessins d'une meme suite
		const auto raw = arch_local_draw_read_after_write.load(std::memory_order_relaxed);
		if (raw == 1 || (raw == 2 && d.contexte->GetShaderRegisters().db_shader_control.pops)) return trou(8);
	}
	if (p.set->holds_target && !(TissePlus(2) && TisseCiblesLues(*p.set))) return trou(TissePlus(2) ? 9 : 6);
	if (variant.colors != draw_state.rendering.num_color_attachments ||
	    variant.has_depth != draw_state.rendering.depth_stencil_attachment.has_depth ||
	    variant.has_stencil != draw_state.rendering.depth_stencil_attachment.has_stencil)
		return trou(7);
	const auto& pipeline = *variant.pipeline;
	const vk::Pipeline poignee = pipeline.pipeline;
	if (!poignee) return trou(7);

	constexpr uint64_t stride = sizeof(vk::DrawIndexedIndirectCommand);
	struct Groupe { vk::Buffer carte; uint64_t decalage; uint32_t nombre; };
	std::array<Groupe, 64> groupes;
	uint32_t               nombre = 0;
	for (size_t premier = 0; premier < d.commandes.size();) {
		size_t n = 1;
		while (premier + n < d.commandes.size() && d.commandes[premier + n] == d.commandes[premier] + n * stride) ++n;
		auto& g = groupes[nombre++];
		g.nombre = static_cast<uint32_t>(n);
		if (!TisseTampon(a, d.commandes[premier], n * stride, g.carte, g.decalage)) return trou(0);
		premier += n;
	}
	vk::Buffer index        = nullptr;
	uint64_t   index_offset = 0;
	if (!TisseTampon(a, d.index_base, d.index_bytes, index, index_offset)) return trou(0);

	// morceau : meme cible, memes epoques
	const auto suit = [&] {
		if (!c.ouvert) return false;
		const auto& m = c.morceaux.back();
		return (m.etat == p.etat || (TissePlus(4) && TisseMemesCibles(*m.etat, *p.etat))) && m.epoque == p.epoque && m.memo == p.memo && m.generation == p.generation && m.mapping == p.mapping &&
		       m.images == p.images && m.ecritures == p.ecritures;
	};
	if (!suit()) {
		if (c.ouvert) c.morceaux.back().fin = c.carnet->Ici();
		auto& m        = c.morceaux.emplace_back();
		m.premier      = rang;
		m.etat         = p.etat;
		m.debut        = c.carnet->Ici();
		m.complet      = !a.pose;
		m.tampons      = static_cast<uint32_t>(c.tampons.size());
		m.sets         = static_cast<uint32_t>(c.sets.size());
		m.paires       = static_cast<uint32_t>(c.paires.size());
		m.etats        = static_cast<uint32_t>(c.etats.size());
		m.commandes    = c.commandes;
		m.epoque       = p.epoque;
		m.memo         = p.memo;
		m.generation   = p.generation;
		m.mapping      = p.mapping;
		m.images       = p.images;
		m.inscriptions = p.inscriptions;
		m.ecritures    = p.ecritures;
		m.cpu_global   = p.cpu_global;
		c.ouvert       = true;
		++a.morceaux;
	}
	auto& m = c.morceaux.back();
	c.morceau_de[rang] = static_cast<uint32_t>(c.morceaux.size() - 1);
	++m.nombre;
	m.special |= p.special;
	c.commandes += static_cast<uint32_t>(std::max<size_t>(d.commandes.size(), 1));
	for (const auto& t: p.tampons) {
		auto& vu = a.vus[((t.adresse ^ (t.taille << 32u)) * 0x9e3779b97f4a7c15ull) >> 55u];
		if (vu.morceau == a.morceaux && vu.adresse == t.adresse && vu.taille == t.taille && vu.cpu == t.cpu) continue;
		vu = {t.adresse, t.taille, t.cpu, a.morceaux};
		c.tampons.push_back(t);
	}
	if (std::find(c.sets.begin() + m.sets, c.sets.end(), p.set) == c.sets.end()) c.sets.push_back(p.set);
	if (std::find(c.paires.begin() + m.paires, c.paires.end(), p.pair) == c.paires.end()) c.paires.push_back(p.pair);
	if (std::find(c.etats.begin() + m.etats, c.etats.end(), p.etat) == c.etats.end()) c.etats.push_back(p.etat);
	if (c.comparer && TisseMode() == 2) {
		auto& preuve        = c.preuves[rang];
		preuve.valide       = true;
		preuve.p            = p;
		preuve.index        = index;
		preuve.index_offset = index_offset;
		preuve.index_base   = d.index_base;
	}

	// enregistrement : la meme suite de commandes que TableDraw
	const CommandRecorder flux(c.carnet->Flux());
	const bool pose = a.pose;
	if (!pose) a.dynamique.Invalidate();
	if (!pose || a.etat != p.etat) {
		a.dynamique.Assign(draw_state.dynamic);
		a.dynamique.Commit(m_context.GetGraphics(), flux);
	}
	if (!pose || a.pipeline != &pipeline) flux.bindPipeline(vk::PipelineBindPoint::eGraphics, poignee);
	if (!pose || a.pipeline != &pipeline || a.set != p.set)
		flux.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline.pipeline_layout, 0, 1, &p.set->set, 0, nullptr);
	const auto& vs = d.shaders->GetVs();
	const auto& ps = d.shaders->GetPs();
	const std::array<std::span<const uint32_t>, 2> user_data {
	    std::span<const uint32_t>(vs.gs_user_sgpr.value, std::min<uint32_t>(vs.gs_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX)),
	    std::span<const uint32_t>(ps.ps_user_sgpr.value, std::min<uint32_t>(ps.ps_regs.rsrc2.user_sgpr, HW::UserSgprInfo::SGPRS_MAX))};
	ShaderRecompiler::IR::PushData push_data;
	uint32_t                       push_dwords = 0;
	for (uint32_t st = 0; st < stages; ++st) {
		const auto& program  = *pair.programs[st];
		const auto& bindings = program.bindings;
		if (!bindings.UsesPushData()) continue;
		push_dwords = std::max(push_dwords, bindings.push_data_start_dword + bindings.ShaderDataDwords());
		for (size_t i = 0; i < program.info.user_data_registers.size(); ++i) {
			const auto n = program.info.user_data_registers[i] - program.user_data_base;
			push_data.dwords[bindings.push_data_start_dword + i] = n < user_data[st].size() ? user_data[st][n] : 0;
		}
		if (program.stage == ShaderType::Pixel)
			for (uint32_t i = 0; i < p.lods; ++i) push_data.dwords[bindings.push_data_start_dword + bindings.MipStatsDword() + i] = p.lod[i];
		push_data.dwords[bindings.push_data_start_dword + bindings.TableBlockDword()]     = static_cast<uint32_t>(p.blocs[st]);
		push_data.dwords[bindings.push_data_start_dword + bindings.TableBlockDword() + 1] = static_cast<uint32_t>(p.blocs[st] >> 32u);
	}
	if (push_dwords != 0) flux.pushConstants(pipeline.pipeline_layout, pipeline.push_stages, 0, push_dwords * sizeof(uint32_t), push_data.dwords.data());
	if (!pose || a.index_base != d.index_base || a.index_bytes != d.index_bytes || a.index_type != d.index_type)
		flux.bindIndexBuffer(index, index_offset, d.index_type);
	if (d.commandes.empty()) {
		const auto& vertex = *pair.programs[0];
		const auto  mot    = [&](int32_t sgpr) {
			const auto n = int64_t {sgpr} - vertex.user_data_base;
			return n >= 0 && n < static_cast<int64_t>(user_data[0].size()) ? user_data[0][n] : 0u;
		};
		const uint32_t index_depart   = d.config->GetIndexOffset();
		const uint32_t vertex_offset  = variant.fetch_embedded && index_depart == 0 ? mot(vertex.info.vertex_offset_sgpr) : index_depart;
		const uint32_t first_instance = variant.fetch_embedded ? mot(vertex.info.instance_offset_sgpr) : 0u;
		flux.drawIndexed(d.index_count, d.instance_count, 0, static_cast<int32_t>(vertex_offset) + d.base_vertex, first_instance);
	}
	for (uint32_t g = 0; g < nombre; ++g)
		flux.drawIndexedIndirect(groupes[g].carte, groupes[g].decalage, groupes[g].nombre, static_cast<uint32_t>(stride));
	a.pose        = true;
	a.etat        = p.etat;
	a.pipeline    = &pipeline;
	a.set         = p.set;
	a.index_base  = d.index_base;
	a.index_bytes = d.index_bytes;
	a.index_type  = d.index_type;
	return true;
}

// --- fil d'execution ---

// Le morceau qui COMMENCE a ce rang, et son nombre de dessins ; Aucun (UINT32_MAX) : un trou, ou le milieu d'un morceau refuse.
uint32_t RenderExecutor::TisseMorceau(const TisseCarnet& c, uint32_t rang, uint32_t& nombre) const {
	const auto k = c.morceau_de[rang];
	if (k == TisseCarnet::Aucun || c.morceaux[k].premier != rang) return TisseCarnet::Aucun;
	nombre = c.morceaux[k].nombre;
	return k;
}

bool RenderExecutor::TisseColler(CommandBuffer& buffer, TisseCarnet& c, uint32_t k) {
	auto&       t     = *m_tisse;
	auto&       table = *m_table_xpr;
	auto&       cache = *m_native_xpr;
	const auto& m     = c.morceaux[k];
	const auto  refus = [&](uint32_t raison) { return ++t.refus[raison], false; };
	const bool  dernier  = k + 1 == c.morceaux.size();
	const auto  tampons  = std::span(c.tampons).subspan(m.tampons, (dernier ? c.tampons.size() : c.morceaux[k + 1].tampons) - m.tampons);
	const auto  sets     = std::span(c.sets).subspan(m.sets, (dernier ? c.sets.size() : c.morceaux[k + 1].sets) - m.sets);
	const auto  paires   = std::span(c.paires).subspan(m.paires, (dernier ? c.paires.size() : c.morceaux[k + 1].paires) - m.paires);
	const auto  etats    = std::span(c.etats).subspan(m.etats, (dernier ? c.etats.size() : c.morceaux[k + 1].etats) - m.etats);
	auto&       tampons_carte = m_context.GetBufferCache();
	auto&       textures      = m_context.GetTextureCache();
	auto&       dynamic       = m_context.GetCommandScheduler().GetDynamicState();
	if (buffer.IsInvalid() || buffer.Handle().IsDirect() || m_context.GetOcclusionQueries().Counting()) return refus(0);
	const auto enchaine = [&] { return m.complet || (t.carnet == c.numero && t.morceau + 1 == k && t.generation == dynamic.Generation()); };
	if (!enchaine()) return refus(1);
	if (m.epoque != table.epoch || m.memo != table.memo_epoch || m.generation != ShaderMapGeneration()) return refus(2);
	if (m.ecritures != BufferCache::s_tresse_ecritures) return refus(3);
	if (m.mapping != m_context.MappingEpoch() || (m.special && m.images != textures.StartEpoch())) return refus(4);
	if (m.cpu_global != RegionManager::CpuDirtyEpoch())
		for (const auto& [adresse, taille, cpu]: tampons)
			if (cpu == 0 || tampons_carte.CpuModificationEpoch(adresse, taille) != cpu) return refus(5);
	if (m.inscriptions != tampons_carte.RegistrationEpoch())
		for (const auto& [adresse, taille, cpu]: tampons)
			for (auto region = adresse / TRACKER_REGION_SIZE; region <= (adresse + taille - 1) / TRACKER_REGION_SIZE; ++region)
				if (tampons_carte.RegionRegistrationEpoch(region * TRACKER_REGION_SIZE) > m.inscriptions) return refus(6);
	const auto& etat = *m.etat;
	for (const auto* e: etats)
		if (!NativeXprTargetsCurrent(*e)) return refus(7);
	for (auto* set: sets)
		if (!TableValidateSet(*set)) return refus(8);

	auto       vk_buffer = buffer.Handle();
	const auto images    = textures.ImagesEpoch();
	const auto serials   = TableSerialsMode();
	const TableImageSet* lisant = nullptr;
	for (const auto* set: sets)
		if (set->holds_target) { lisant = set; break; }
	for (const auto* e: etats) {
		const bool du = serials == 1 ? e->emitted_serials != TableTargetSerials(*e) : e->emitted_epoch != images;
		if (du && !NativeXprEmitTargets(*e, vk_buffer, lisant)) return refus(9);
	}
	uint32_t transites = 0;
	for (auto* set: sets) {
		const bool du = serials == 1 ? set->transit_serials != TableSetSerials(*set) ||
		                                   ((set->transit_state != &etat || set->transit_capture != etat.capture_id) && !TableSetApart(*set, etat))
		                             : set->transit_epoch != images || set->transit_state != &etat;
		m_raw_ordonne = false;
		const bool raw = set->read_after_write && RawDue(*set, false);   // [raw] une seule fois, avant le morceau
		if ((du || raw) && !TableTransit(*set, vk_buffer, &etat)) return refus(10);
		transites += du || raw;
	}
	// Toutes les transitions sont faites AVANT le morceau : une image demandee dans deux dispositions par deux de ses dessins n'y tient pas.
	if (transites > 1)
		for (const auto* set: sets)
			if (!TisseEnPlace(*set)) return refus(8);
	// Tout est en place : le noter comme TableDraw le fait apres chaque dessin.
	const auto apres = textures.ImagesEpoch();
	for (const auto* e: etats) {
		e->emitted_epoch = apres;
		if (serials != 0) e->emitted_serials = TableTargetSerials(*e);
	}
	for (auto* set: sets) {
		set->transit_epoch   = apres;
		set->transit_state   = &etat;
		set->transit_capture = etat.capture_id;
		if (serials != 0) set->transit_serials = TableSetSerials(*set);
	}
	buffer.BeginRendering(etat.rendering);
	if (!enchaine()) return refus(11);   // une transition a change l'etat Vulkan
	c.carnet->Coller(*vk_buffer.Flux(), m.debut, m.fin);

	// Ce que le fil d'execution croyait pose ne l'est plus : son prochain dessin repose tout.
	dynamic.Invalidate();
	t.carnet              = c.numero;
	t.morceau             = k;
	t.generation          = dynamic.Generation();
	cache.emit.generation = UINT64_MAX;
	cache.last_state      = nullptr;
	cache.last_state_key  = 0;
	table.last_pair       = nullptr;
	table.last_state      = nullptr;
	table.last_set        = nullptr;
	table.gathered        = nullptr;
	const auto image = m_context.FrameNumber();
	for (const auto* e: etats) e->Use(image);
	for (auto* set: sets) set->used_frame.store(image, std::memory_order_relaxed);
	for (auto* paire: paires) paire->used_frame = image;
	LiveCounters::Add(LiveCounters::TableDraws, (dernier ? c.commandes : c.morceaux[k + 1].commandes) - m.commandes);
	return true;
}

// Comparaison : le dessin normal vient d'etre fait par les tables (appele par TableXprTry), ses valeurs sont encore la.
void RenderExecutor::TisseComparer() {
	const auto [carnet, rang] = std::exchange(m_tisse_compare, {nullptr, 0});
	if (carnet == nullptr || carnet->morceau_de[rang] == TisseCarnet::Aucun || rang >= carnet->preuves.size() || !carnet->preuves[rang].valide) return;
	auto&       t      = *m_tisse;
	auto&       table  = OwnTable();
	const auto& preuve = carnet->preuves[rang];
	const auto& p      = preuve.p;
	if (p.epoque != table.epoch || p.memo != table.memo_epoch || p.ecritures != BufferCache::s_tresse_ecritures) { ++t.passes; return; }
	for (const auto& [adresse, taille, cpu]: p.tampons)
		if (cpu == 0 || m_context.GetBufferCache().CpuModificationEpoch(adresse, taille) != cpu) { ++t.passes; return; }   // le collage le refuserait aussi
	// comme TisseColler : un tampon re-inscrit entre-temps change d'adresse, le collage le refuse (les 6 ecarts de tisse4)
	if (p.inscriptions != m_context.GetBufferCache().RegistrationEpoch())
		for (const auto& [adresse, taille, cpu]: p.tampons)
			for (auto region = adresse / TRACKER_REGION_SIZE; region <= (adresse + taille - 1) / TRACKER_REGION_SIZE; ++region)
				if (m_context.GetBufferCache().RegionRegistrationEpoch(region * TRACKER_REGION_SIZE) > p.inscriptions) { ++t.passes; return; }
	if (p.special && p.images != m_context.GetTextureCache().StartEpoch()) { ++t.passes; return; }
	++t.compares;
	const char* ou = nullptr;
	uint32_t    a = 0, b = 0, c = 0;
	if (table.last_pair != p.pair) ou = "paire";
	else if (table.last_variant != p.variant) ou = "variante";
	else if (table.last_state != p.etat) ou = "etat";
	else if (table.last_set != p.set) ou = "images";
	else if (table.lod_stats.size() != p.lods || !std::equal(table.lod_stats.begin(), table.lod_stats.end(), p.lod.begin())) ou = "finesse";
	if (ou == nullptr) {
		const auto& tenu = table.indices[(preuve.index_base * 0x9e3779b97f4a7c15ull) >> 51u];
		if (tenu.buffer != nullptr && preuve.index_base >= tenu.begin && preuve.index_base < tenu.end &&
		    (tenu.buffer->Handle() != preuve.index || tenu.buffer->Offset(preuve.index_base) != preuve.index_offset))
			ou = "index";
	}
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
	if (ou != nullptr && ++t.ecarts <= 40) {
		std::fprintf(stderr, "[tisse] ECART %s mot=%u normal=%08x aide=%08x VS=%llx PS=%llx\n", ou, a, b, c, (unsigned long long)p.pair->vs, (unsigned long long)p.pair->ps);
		std::fflush(stderr);
	}
}

// Zone fermee.
std::string RenderExecutor::TisseBilan() const {
	const auto& t = *m_tisse;
	std::array<uint64_t, 12> trous {};
	std::array<uint64_t, 24> pourquoi {};
	for (const auto& a: t.aides) {
		for (size_t i = 0; i < trous.size(); ++i) trous[i] += a->trous[i];
		for (size_t i = 0; i < pourquoi.size(); ++i) pourquoi[i] += a->fil.pourquoi[i];
	}
	std::string texte = "compares=" + std::to_string(t.compares) + " ecarts=" + std::to_string(t.ecarts) + " non-comparables=" + std::to_string(t.passes);
	const auto  liste = [&](const char* nom, const auto& valeurs) {
		texte += std::string(" | ") + nom;
		for (size_t i = 0; i < valeurs.size(); ++i)
			if (valeurs[i] != 0) texte += " " + std::to_string(i) + ":" + std::to_string(valeurs[i]);
	};
	liste("refus", t.refus);
	liste("trous", trous);
	liste("preparation", pourquoi);
	return texte;
}
