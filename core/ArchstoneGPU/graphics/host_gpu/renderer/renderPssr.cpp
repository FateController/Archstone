#include "../../../../ModesUpscaling.hpp"
#include "graphics/guest_gpu/temporalSigns.h"
#include "graphics/guest_gpu/temporalLevers.h"   // (Claude 20/12)
#include "common/assert.h"
#include "DepthConvention.hpp"
#include "../../../../ResolutionTrace.hpp"
#include "../../../../RenderRenewal.hpp"
#include "common/threads.h"
#include "gpu_blit_shaders/gpu_pssr_linear_spv.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/photoRecon.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/upscaler/fsr.h"
#include "graphics/host_gpu/renderer/upscaler/frameGen.h"
#include "common/logging/log.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace Libs::Graphics {
extern "C" void Aps5BeginImageRenewal(uint32_t width, uint32_t height, bool pro) {
	RenderRenewal::begin(width, height, Image::serials.load(std::memory_order_relaxed), pro);
}
namespace {

// Count the actual recorded commands, including the two linear fallback paths.
static void TraceReconstruction(const Pssr::Request& request, const char* path, bool reset, bool exposure,
                                uint64_t renewal) {
	static const bool enabled = [] {
		const char* v = std::getenv("ARCHSTONE_TRACE_RECONSTRUCTION");
		return v && v[0] == '1' && !v[1];
	}();
	if (!enabled) return;
	struct Sample {
		unsigned frames{}, resets{}, stationary{}, withExposure{};
		float x{}, y{}, lo{}, hi{};
	};
	// Split samples on actual execution, including fallback and return to a previous path.
	static thread_local Sample s;
	static thread_local const char* previous = nullptr;
	static thread_local uint64_t generation{};
	static thread_local uint32_t width{}, height{};
	if (!previous || std::strcmp(previous, path) || generation != renewal ||
	    width != request.width || height != request.height) {
		s = {};
		previous = path;
		generation = renewal;
		width = request.width;
		height = request.height;
		std::fprintf(stderr, "[reconstruction-switch] generation=%llu path=%s input=%ux%u reset=%u\n",
		             static_cast<unsigned long long>(generation), path, width, height, unsigned(reset));
	}
	if (!s.frames) s.lo = s.hi = request.pre_exposure;
	s.lo = std::min(s.lo, request.pre_exposure);
	s.hi = std::max(s.hi, request.pre_exposure);
	s.resets += reset;
	s.withExposure += exposure;
	s.stationary += s.frames && s.x == request.jitter[0] && s.y == request.jitter[1];
	s.x = request.jitter[0];
	s.y = request.jitter[1];
	if (++s.frames == 1 || s.frames == 300) {
		std::fprintf(stderr, "[reconstruction] %s n=%u reset=%u fixedJitter=%u exposure=%u pre=%.4g..%.4g flags=%x mv=%.4g,%.4g\n",
		             path, s.frames, s.resets, s.stationary, s.withExposure, s.lo, s.hi,
		             request.flags, request.motion_scale[0], request.motion_scale[1]);
		if (s.frames == 300) s = {};
	}
}

struct PssrParameters {
	uint32_t input_size[2];
	uint32_t output_size[2];
	uint32_t output_channels[4];
};

void MemoryBarrier(vk::CommandBuffer command) {
	const vk::MemoryBarrier2 barrier {.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands,
	                                  .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
	                                  .dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands,
	                                  .dstAccessMask = vk::AccessFlagBits2::eMemoryRead |
	                                                   vk::AccessFlagBits2::eMemoryWrite};
	command.pipelineBarrier2(
	    vk::DependencyInfo {.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

std::mutex g_upscaler_mutex;

struct LinearPssr {
	vk::PipelineLayout layout;
	vk::Pipeline       pipeline;
	vk::ImageView      input;
	vk::ImageView      output;
	PssrParameters     parameters;

	void Record(vk::CommandBuffer command) const {
		const std::array images {
		    vk::DescriptorImageInfo {nullptr, input, vk::ImageLayout::eGeneral},
		    vk::DescriptorImageInfo {nullptr, output, vk::ImageLayout::eGeneral}};
		std::array<vk::WriteDescriptorSet, 2> writes {};
		for (uint32_t i = 0; i < writes.size(); ++i) {
			writes[i].dstBinding = i;
			writes[i].descriptorCount = 1;
			writes[i].descriptorType = i == 0 ? vk::DescriptorType::eSampledImage
			                                 : vk::DescriptorType::eStorageImage;
			writes[i].pImageInfo = &images[i];
		}
		command.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes.size(),
		                             writes.data());
		command.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
		command.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(parameters),
		                      &parameters);
		command.dispatch((parameters.output_size[0] + 7) / 8, (parameters.output_size[1] + 7) / 8,
		                 1);
		ShaderAccessBarrier(CommandRecorder {command}, vk::PipelineStageFlagBits::eComputeShader);
	}
};

}

extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
static unsigned ReadTemporalSign(const char* key) {
    char v[4]{};
    return GetEnvironmentVariableA(key, v, sizeof(v)) == 1 && v[0] >= '0' && v[0] <= '3' ? unsigned(v[0] - '0') : 0;
}

struct RenderExecutor::UpscalerFeature {
	Pssr::TemporalSigns signs{};
	Pssr::TemporalLevers levers{};   // (Claude 20/12) vecteurs avec jitter, ampleur du jitter, exposition
	Dlss::Creation                     creation;
	uint64_t                           renewal = 0;
	std::unique_ptr<Upscaler::Feature> feature;
	bool                               created = false;
	bool                               failed  = false;
	bool                               reported = false;
};

RenderExecutor::~RenderExecutor() {
	for (const auto& context: m_upscaler_contexts) {
		ReleaseUpscalerFeature(context.feature);
	}
	const auto device = m_context.GetGraphics().device;
	device.destroyPipeline(m_pssr_pipeline, nullptr);
	device.destroyPipelineLayout(m_pssr_pipeline_layout, nullptr);
	device.destroyDescriptorSetLayout(m_pssr_descriptor_layout, nullptr);
	for (const auto& [hash, update_template]: m_commit_templates) {
		device.destroyDescriptorUpdateTemplate(update_template, nullptr);
	}
}

static constexpr int kPetiteVue = -1;   // [fond-menu] marque de la petite vue dans Creation::requested_mode

RenderExecutor::UpscalerFeature* RenderExecutor::UpscalerFeatureFor(const Pssr::Request& request,
                                                                    const Dlss::Inputs&  inputs,
                                                                    bool&                reset, bool petite) {
	const auto release = [&](UpscalerFeature* feature) {
		m_context.GetCommandScheduler().DeferOperation(
		    [feature] { ReleaseUpscalerFeature(feature); });
	};
	auto context =
	    std::ranges::find(m_upscaler_contexts, request.context, &UpscalerContext::context);
	reset = (request.flags & Pssr::kReset) != 0;
	// [hot-switch] Retour au traitement natif demande : l'ancienne ressource DLSS/FSR est liberee par
	// DeferOperation (apres la fin du travail GPU qui l'utilise) et le contexte est oublie, donc un
	// retour ulterieur vers DLSS/FSR recree une ressource neuve avec reset de l'historique.
	if (Upscaler::HotSwitch() && Upscaler::NativeRequested()) {
		if (context != m_upscaler_contexts.end()) {
			std::fprintf(stderr, "[hot-switch] natif demande, liberation differee du contexte\n");
			release(context->feature);
			m_upscaler_contexts.erase(context);
		}
		return nullptr;
	}
	const auto renewal = RenderRenewal::epoch.load();
	if (petite) {   // [fond-menu] creation directe : rien n'est publie pour le menu F1, aucun mode n'est change
		const Dlss::Creation voulue {.output_width = inputs.output.width, .output_height = inputs.output.height, .flags = request.flags & Dlss::FIXED_FLAGS,
		                             .mode = 0, .min_width = request.width, .min_height = request.height, .max_width = request.width, .max_height = request.height,
		                             .use_fsr = true, .requested_mode = kPetiteVue};
		if (context == m_upscaler_contexts.end() || context->feature->renewal != renewal || !(context->creation == voulue)) {
			if (context != m_upscaler_contexts.end()) {
				release(context->feature);
			} else {
				if (m_upscaler_contexts.size() == 4) {
					release(m_upscaler_contexts.front().feature);
					m_upscaler_contexts.erase(m_upscaler_contexts.begin());
				}
				context = m_upscaler_contexts.insert(m_upscaler_contexts.end(), {request.context, {}, nullptr});
			}
			context->creation = voulue;
			context->feature  = new UpscalerFeature {.creation = voulue, .renewal = renewal};
			reset             = true;
		}
		return context->feature;
	}
	if (context == m_upscaler_contexts.end() || context->feature->renewal != renewal ||
	    context->creation.use_fsr != Upscaler::UseFsr() ||
	    context->creation.requested_mode != Upscaler::RequestedMode() ||
	    context->creation.requested_preset != Upscaler::RequestedPreset() || !Dlss::Takes(context->creation, request, inputs)) {
		std::optional<Dlss::Creation> creation;
		{
			std::lock_guard lock(g_upscaler_mutex);
			creation = Upscaler::Choose(request, inputs);
		}
		if (!creation) {
			// [hot-switch] Le nouveau traitement refuse ces entrees : ne pas garder l'ancien contexte
			// (mauvais moteur/taille) ; liberation differee, repli lineaire pour cette image.
			if (Upscaler::HotSwitch() && context != m_upscaler_contexts.end()) {
				std::fprintf(stderr, "[hot-switch] nouveau traitement indisponible, repli lineaire\n");
				release(context->feature);
				m_upscaler_contexts.erase(context);
			}
			return nullptr;
		}
		if (context != m_upscaler_contexts.end()) {
			release(context->feature);
		} else {
			if (m_upscaler_contexts.size() == 4) {
				release(m_upscaler_contexts.front().feature);
				m_upscaler_contexts.erase(m_upscaler_contexts.begin());
			}
			context = m_upscaler_contexts.insert(m_upscaler_contexts.end(),
			                                     {request.context, {}, nullptr});
		}
		context->creation = *creation;
		context->feature  = new UpscalerFeature {.creation = *creation, .renewal = renewal};
		reset             = true;
	}
	return context->feature;
}

bool RenderExecutor::EvaluateUpscaler(vk::CommandBuffer command, UpscalerFeature& feature,
                                      const Pssr::Request& request, Dlss::Inputs& inputs,
                                      bool reset) {
	std::lock_guard lock(g_upscaler_mutex);
	if (!feature.created) {
		feature.created = true;
		feature.feature = Upscaler::Create(command, feature.creation);
		if (!feature.feature && feature.creation.requested_mode == kPetiteVue) std::fprintf(stderr, "[fond-menu] indisponible, simple agrandissement\n");   // l'image principale n'est pas concernee
        else if (!feature.feature && !feature.creation.use_fsr) Upscaler::DlssFailed();
        else if (!feature.feature) Upscaler::FsrFailed();
	}
	if (feature.feature == nullptr || feature.failed) {
		return false;
	}
	MemoryBarrier(command);
	if (!feature.feature->Evaluate(command, request, inputs, reset)) {
		feature.failed = true;
		if (feature.creation.requested_mode == kPetiteVue) std::fprintf(stderr, "[fond-menu] refus du calcul, simple agrandissement\n");
        else if (!feature.creation.use_fsr) Upscaler::DlssFailed(); else Upscaler::FsrFailed();
		return false;
	}
	if (!feature.reported) {
		feature.reported = true;
		std::fprintf(stderr, "[upscaler-live] %s commande acceptee %ux%u -> %ux%u\n",
		             feature.creation.use_fsr ? "FSR" : "DLSS", request.width, request.height,
		             inputs.output.width, inputs.output.height);
		std::fflush(stderr);
	}
	MemoryBarrier(command);
	return true;
}

void RenderExecutor::ReleaseUpscalerFeature(UpscalerFeature* feature) {
	if (feature == nullptr) {
		return;
	}
	{
		std::lock_guard lock(g_upscaler_mutex);
		feature->feature.reset();
	}
	delete feature;
}

void RenderExecutor::CreatePssrPipeline() {
	auto& graphics = m_context.GetGraphics();
	const std::array bindings {
	    vk::DescriptorSetLayoutBinding {0, vk::DescriptorType::eSampledImage, 1,
	                                    vk::ShaderStageFlagBits::eCompute},
	    vk::DescriptorSetLayoutBinding {1, vk::DescriptorType::eStorageImage, 1,
	                                    vk::ShaderStageFlagBits::eCompute}};
	vk::DescriptorSetLayoutCreateInfo descriptor_info {};
	descriptor_info.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	descriptor_info.bindingCount = bindings.size();
	descriptor_info.pBindings = bindings.data();
	RequireVulkanSuccess(graphics.device.createDescriptorSetLayout(
	                         &descriptor_info, nullptr, &m_pssr_descriptor_layout),
	                     "create upscaling descriptor layout");
	const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0,
	                                  sizeof(PssrParameters)};
	vk::PipelineLayoutCreateInfo layout_info {};
	layout_info.setLayoutCount = 1;
	layout_info.pSetLayouts = &m_pssr_descriptor_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges = &push;
	RequireVulkanSuccess(graphics.device.createPipelineLayout(
	                         &layout_info, nullptr, &m_pssr_pipeline_layout),
	                     "create upscaling pipeline layout");
	m_pssr_pipeline =
	    CreateComputePipeline(graphics.device, GPU_PSSR_LINEAR_SPV, m_pssr_pipeline_layout,
		                      "create upscaling pipeline");
}

void RenderExecutor::ProcessPssr(CommandBuffer& buffer, const Pssr::Request& sourceRequest) {
	auto request = sourceRequest;
	m_context.GetCommandScheduler().PopPendingOperations();
	Common::LockGuard lock(m_context.GetMutex());
	ShaderTextureResource input_descriptor {}, output_descriptor {};
	std::copy_n(request.input, 8, input_descriptor.fields);
	std::copy_n(request.output, 8, output_descriptor.fields);
	const auto is_2d = [](const ShaderTextureResource& descriptor) {
		return !descriptor.IsNull() &&
		       (descriptor.Type() == Prospero::ImageType::kColor2D ||
		        descriptor.Type() == Prospero::ImageType::kColor2DArray) &&
		       descriptor.TileMode() != Prospero::TileMode::kDepth;
	};
	EXIT_IF(!is_2d(input_descriptor) || !is_2d(output_descriptor) ||
	        !Pssr::IsColorFormat(input_descriptor.Format()) ||
	        // [taa-alpha] (Claude 22/12) sortie 16_16_16_16 acceptee aussi, avec le rangement que le jeu lui donne
	        (output_descriptor.Format() != Prospero::BufferFormat::k16_16_16_16Float &&
	         (output_descriptor.Format() != Prospero::BufferFormat::k11_11_10Float ||
	          output_descriptor.TileMode() != Prospero::TileMode::kStandard256B)) ||
	        output_descriptor.BaseLevel() != 0 || output_descriptor.LastLevel() != 0 ||
	        output_descriptor.MaxMip() != 0 || output_descriptor.BaseArray5() != 0 ||
	        output_descriptor.Depth() != 0 || request.width == 0 || request.height == 0);
	const auto input_width = std::max(1u, (input_descriptor.Width5() + 1u) >>
	                                         input_descriptor.BaseLevel());
	const auto input_height = std::max(1u, (input_descriptor.Height5() + 1u) >>
	                                          input_descriptor.BaseLevel());
	if (request.width > input_width || request.height > input_height) {
		// [region] (Claude 21/12) libScePsml lit la taille de la 3D dans une paire EXACTEMENT 16:9 ; en 1968x1108, 1704x960, 1488x835 et
		// 856x480 (largeur arrondie a 8) il n'en trouve pas et rend 70 % de la sortie, soit 2688x1512. La vraie taille est celle
		// de la texture. Avant : arret du jeu (23h22), puis image agrandie sans DLSS / FSR, donc tremblante (23h40).
		const bool connue = ModesUpscaling::HauteurPermise(input_height) && ModesUpscaling::Largeur(input_height) == input_width;
		static thread_local uint64_t derniere = 0;
		const uint64_t cle = uint64_t(input_width) << 32 | input_height;
		if (std::exchange(derniere, cle) != cle)
			std::fprintf(stderr, "[region] demande %ux%u, texture %ux%u : %s\n", request.width, request.height, input_width, input_height,
			             connue ? "taille de la texture utilisee" : "taille inconnue, image agrandie sans reconstruction");
		request.width  = input_width;
		request.height = input_height;
		if (!connue) request.flags |= Pssr::kSpatialOnly;
	}
	// [petite-vue] (Fate, 22/12 16h51 : contours qui scintillent et peu d'images par seconde dans l'equipement) Dans ses menus, le jeu fait reduire
	// en plus un petit fond flou (320x180). Il prenait la place de l'image principale : DLSS etait detruit et recree deux fois par image, donc sans
	// memoire des images precedentes. Une vue au moins deux fois plus petite que la plus grande est simplement agrandie, sans DLSS ni FSR.
	bool petite = false;
	{
		static const bool on = [] { const char* v = std::getenv("ARCHSTONE_PETITE_VUE"); return v == nullptr || v[0] != '0'; }();
		const auto sortie = output_descriptor.Height5() + 1u;
		// [sortie-direct] (Fate, 22/12 22h52 : toute l'image zigzague) la taille actuelle, pas la plus grande jamais vue : apres 1440p, l'image
		// principale en 720p passait pour un fond de menu et restait sans DLSS / FSR, donc tremblante.
		const uint32_t plus_grande = ModesUpscaling::Sortie();
		if (on && sortie * 2u <= plus_grande) {
			// [fond-menu] (Fate, 22/12 17h59 : le fond vu en transparence derriere le personnage clignote) Sans memoire des images precedentes, cette petite vue
			// tremblait. Elle a la sienne, en FSR taille reelle (livre avec Archstone, toutes cartes), sans rien changer a l'image principale ni au menu.
			static const bool fond = [] { const char* v = std::getenv("ARCHSTONE_FOND_MENU"); return v == nullptr || v[0] != '0'; }();
			if (fond && request.width == output_descriptor.Width5() + 1u && request.height == sortie) {
				petite = true;
				request.flags &= ~Pssr::kSpatialOnly;   // 426x240 en Qualite : pas une taille du menu ([region]), mais entree et sortie sont egales, donc sure
				request.context ^= 0x9e3779b97f4a7c15ull;
			} else {
				request.flags |= Pssr::kSpatialOnly;
			}
			static bool dit = false;
			if (!std::exchange(dit, true)) std::fprintf(stderr, "[petite-vue] %ux%u -> %ux%u a cote d'une sortie de %u lignes : %s\n", request.width, request.height,
			                                           output_descriptor.Width5() + 1u, sortie, plus_grande, petite ? "lissee a part, en FSR" : "agrandie sans DLSS / FSR");
		} else {
			m_context.GetSamplerCache().ObserveRenderSize(request.width, request.height);
		}
	}
	// [cumul-menu] (Fate, 22/12 17h02 : contours en escalier et qui clignotent dans l'equipement) Dans ses menus avec personnage, le jeu demande a CHAQUE image
	// d'oublier les precedentes (releve de neuf11 : 100 % des images). DLSS / FSR repartaient donc de zero sans arret et ne lissaient rien. Les vecteurs de
	// mouvement et la gigue y sont pourtant justes. La premiere demande est respectee (changement de vue), les suivantes, sans interruption, sont ignorees.
	// « cumul=0 » (acb-image.txt) remet l'ancien comportement en pleine partie.
	if ((request.flags & Pssr::kSpatialOnly) == 0) {
		static thread_local std::array<std::pair<uint64_t, bool>, 4> suivis {};   // un etat par vue
		static thread_local unsigned suivant = 0;
		auto etat = std::ranges::find(suivis, request.context, &std::pair<uint64_t, bool>::first);
		if (etat == suivis.end()) { etat = suivis.begin() + (suivant++ % suivis.size()); *etat = {request.context, false}; }
		const bool demande = (request.flags & Pssr::kReset) != 0;
		if (demande && etat->second && PhotoRecon::g_cumul.load(std::memory_order_relaxed) != 0) {
			request.flags &= ~Pssr::kReset;
			static bool dit = false;
			if (!std::exchange(dit, true)) std::fprintf(stderr, "[cumul-menu] remise a zero demandee a chaque image : ignoree apres la premiere\n");
		}
		etat->second = demande;
	}
	PssrParameters parameters {{request.width, request.height},
	                           {output_descriptor.Width5() + 1u, output_descriptor.Height5() + 1u},
	                           {4, 4, 4, 4}};
	if (ResolutionTrace::Enabled()) {
		static thread_local uint32_t w = 0, h = 0, ow = 0, oh = 0;
		if (w != request.width || h != request.height ||
		    ow != parameters.output_size[0] || oh != parameters.output_size[1]) {
			w = request.width;
			h = request.height;
			ow = parameters.output_size[0];
			oh = parameters.output_size[1];
			std::fprintf(stderr, "[res-trace] t=%lld pssr input=%ux%u output=%ux%u\n",
			             ResolutionTrace::TimeMs(), w, h, ow, oh);
		}
	}
	// [pssr-log] Levier : la sonde s'active par la PRESENCE du fichier <lever dir>\pssr-log.txt.
	// Aucune variable d'environnement a propager jusqu'au jeu, aucun tune.txt a modifier (regle
	// maison : tune.txt vide avant et apres chaque run). Absent = une seule comparaison de chaine
	// par appel, zero entree/sortie, zero ligne de log.
	// Emission 1 image sur 120 seulement : cout nul, aucun impact sur le rendu.
	// in  = region effectivement mise a l'echelle (request.width/height)
	// out = taille de l'image de sortie (descripteur de sortie)
	// tex = taille complete de la texture d'entree : tex > in = le jeu ne met a l'echelle qu'une
	//       sous-region ; tex == in = mise a l'echelle pleine image.
	static const std::string pssr_log_path = []() -> std::string {
		const char* dir = std::getenv("APS5_LEVER_DIR");
		if (dir == nullptr || *dir == '\0') { dir = std::getenv("LEVER_DIR"); }
		if (dir == nullptr || *dir == '\0') { return std::string(); }
		return std::string(dir) + "\\pssr-log.txt";
	}();
	static std::atomic<uint32_t> pssr_frames {0};
	if (!pssr_log_path.empty() &&
	    (pssr_frames.fetch_add(1, std::memory_order_relaxed) % 120u) == 0u) {
		std::FILE* pssr_lever = std::fopen(pssr_log_path.c_str(), "r");
		if (pssr_lever != nullptr) {
			std::fclose(pssr_lever);
			const auto in_w  = parameters.input_size[0];
			const auto in_h  = parameters.input_size[1];
			const auto out_w = parameters.output_size[0];
			const auto out_h = parameters.output_size[1];
			LOGF("[pssr] in=%ux%u out=%ux%u factor=%.3f jitter=%.3f,%.3f flags=0x%08x tex=%ux%u\n",
			     static_cast<unsigned>(in_w), static_cast<unsigned>(in_h),
			     static_cast<unsigned>(out_w), static_cast<unsigned>(out_h),
			     static_cast<double>(out_w) / static_cast<double>(std::max(1u, in_w)),
			     static_cast<double>(request.jitter[0]),
			     static_cast<double>(request.jitter[1]),
			     static_cast<unsigned>(request.flags), static_cast<unsigned>(input_width),
			     static_cast<unsigned>(input_height));
		}
	}
	for (uint32_t component = 0; component < 3; ++component) {
		for (uint32_t source = 0; source < 4; ++source) {
			if (GetDstSel(output_descriptor.DstSelXYZW(), source) == 4u + component) {
				parameters.output_channels[component] = source;
				break;
			}
		}
	}
	const auto resolve = [&](const uint32_t* words, bool output) {
		ShaderRecompiler::IR::ImageResource resource {};
		resource.resource_class = output ? ShaderRecompiler::IR::ImageResourceClass::Storage
		                                 : ShaderRecompiler::IR::ImageResourceClass::Sampled;
		resource.numeric_class = Prospero::TextureNumericClass::Float;
		resource.dimension = ShaderRecompiler::Decoder::ImageDimension::Dim2D;
		resource.read = !output;
		resource.written = output;
		ShaderRecompiler::IR::DescriptorValue value {};
		std::copy_n(words, 8, value.dwords.begin());
		value.dword_count = 8;
		auto binding = ResolveTexture(resource, value);
		binding.desc.view_info.level_count = 1;
		binding.desc.view_info.min_lod = 0;
		return binding;
	};
	auto& cache = m_context.GetTextureCache();
	auto input = resolve(request.input, false);
	BindImage(input.image_id, false);
	auto output = resolve(request.output, true);
	BindImage(output.image_id, true);
	EXIT_IF(input.desc.info.data.address < output.desc.info.data.End() &&
	        output.desc.info.data.address < input.desc.info.data.End());
	const std::array<const uint32_t*, 3>         dlss_words {request.depth, request.motion,
	                                                         request.exposure};
	std::array<std::optional<TextureBinding>, 3> dlss_bindings;
	Upscaler::PollSelection();
	if (Upscaler::Enabled() && Dlss::Accepts(request) && parameters.output_channels[0] == 0 &&
	    parameters.output_channels[1] == 1 && parameters.output_channels[2] == 2) {
		for (size_t i = 0; i < dlss_words.size(); ++i) {
			ShaderTextureResource descriptor {};
			std::copy_n(dlss_words[i], 8, descriptor.fields);
			if (!descriptor.IsNull()) {
				dlss_bindings[i] = resolve(dlss_words[i], false);
				BindImage(dlss_bindings[i]->image_id, false);
			}
		}
	}
	const auto acquire = [&](TextureBinding& binding, const uint32_t* words, bool storage) {
		auto& previous = cache.GetImage(binding.image_id);
		if (!previous.registered || previous.binding.needs_rebind) {
			previous.binding = {};
			binding = resolve(words, storage);
			BindImage(binding.image_id, storage);
		}
		binding.image_view = cache.FindTexture(binding.image_id, binding.desc);
	};
	for (size_t i = 0; i < dlss_words.size(); ++i) {
		if (dlss_bindings[i]) {
			acquire(*dlss_bindings[i], dlss_words[i], false);
		}
	}
	acquire(input, request.input, false);
	acquire(output, request.output, true);
	auto& source = cache.GetImage(input.image_id);
	auto& destination = cache.GetImage(output.image_id);
	const auto& source_view = input.desc.view_info;
	const auto& destination_view = output.desc.view_info;
	EXIT_IF(source.info.IsDepth() || destination.info.IsDepth() ||
	        source.backing.samples != 1 || destination.backing.samples != 1 ||
	        (input.image_id == output.image_id &&
	         source_view.base_level == destination_view.base_level &&
	         source_view.base_layer == destination_view.base_layer));

	buffer.EndRendering();
	if (PhotoRecon::g_restantes.load(std::memory_order_relaxed) > 0 && dlss_bindings[0] && dlss_bindings[1]) {   // [photo-recon]
		static const char* const dossier = std::getenv("ARCHSTONE_PHOTO_DIR");
		const int reste = PhotoRecon::g_restantes.fetch_sub(1);
		if (dossier != nullptr && dossier[0] != 0) {
			struct Part { const char* nom; Image* image; uint32_t w, h, octets; bool depth; uint64_t debut; };
			auto& depth_image  = cache.GetImage(dlss_bindings[0]->image_id);
			auto& motion_image = cache.GetImage(dlss_bindings[1]->image_id);
			const auto octets = [](const Image& i) { return i.backing.format == vk::Format::eR16G16B16A16Sfloat ? 8u : 4u; };
			std::array<Part, 4> parts {{{"couleur", &source, request.width, request.height, octets(source), false, 0},
			                            {"vecteurs", &motion_image, request.width, request.height, octets(motion_image), false, 0},
			                            {"profondeur", &depth_image, request.width, request.height, 4, true, 0},
			                            {"sortie", &destination, parameters.output_size[0], parameters.output_size[1], octets(destination), false, 0}}};
			uint64_t total = 0;
			for (auto& p: parts) { p.debut = total; total += (uint64_t(p.w / 2) * (p.h * 4 / 5) * p.octets + 255) & ~uint64_t {255}; }
			auto& scheduler = m_context.GetCommandScheduler();
			auto  tampon    = std::make_shared<Buffer>(m_context.GetGraphics(), scheduler, MemoryUsage::Download, 0, vk::BufferUsageFlagBits::eTransferDst, total);
			std::string noms;
			for (auto& p: parts) {   // moitie centrale en largeur, 4/5 du bas en hauteur
				vk::BufferImageCopy c {};
				c.bufferOffset     = p.debut;
				c.imageSubresource = {p.depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor, 0, 0, 1};
				c.imageOffset      = vk::Offset3D {int32_t(p.w / 4), int32_t(p.h / 5), 0};
				c.imageExtent      = vk::Extent3D {p.w / 2, p.h * 4 / 5, 1};
				p.image->Download(std::span(&c, 1), tampon->Handle(), p.debut, uint64_t(p.w / 2) * (p.h * 4 / 5) * p.octets);
				noms += std::string(p.nom) + " " + std::to_string(p.w / 2) + " " + std::to_string(p.h * 4 / 5) + " " + std::to_string(p.octets) + " " + std::to_string(p.debut) + " " + vk::to_string(p.image->backing.format) + "\n";
			}
			noms += "gigue " + std::to_string(request.jitter[0]) + " " + std::to_string(request.jitter[1]) + "\nechelle " + std::to_string(request.motion_scale[0]) + " " + std::to_string(request.motion_scale[1]) + "\n";
			const std::string base = std::string(dossier) + "\\recon-" + std::to_string(PhotoRecon::g_numero.load()) + "-" + std::to_string(6 - reste);
			scheduler.DeferHostOperation([tampon, base, noms, total] {
				tampon->Invalidate(0, total);
				if (auto* f = std::fopen((base + ".bin").c_str(), "wb")) { std::fwrite(tampon->Mapped().data(), 1, total, f); std::fclose(f); }
				if (auto* f = std::fopen((base + ".txt").c_str(), "wb")) { std::fwrite(noms.data(), 1, noms.size(), f); std::fclose(f); }
				std::fprintf(stderr, "[photo-recon] %s\n", base.c_str());
			});
		}
	}
	const auto command = buffer.Handle();
	const auto range   = [](const ImageViewInfo& view) {
		return ImageSubresourceRange {view.base_level, 1, view.base_layer, 1};
	};
	source.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead, range(source_view),
	               command);
	destination.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite,
	                    range(destination_view), command);
	if (m_pssr_pipeline == nullptr) {
		CreatePssrPipeline();
	}
	const LinearPssr linear {m_pssr_pipeline_layout, m_pssr_pipeline, input.image_view,
	                         output.image_view, parameters};
	if (dlss_bindings[0] && dlss_bindings[1]) {
		if (ArchDepth::enabled()) {
			const auto serial = cache.GetImage(dlss_bindings[0]->image_id).serial;
			auto& e = ArchDepth::get(serial);
			const int direction = serial ? e.resolve() : 0;
			if (direction == 1) request.flags |= Pssr::kReverseDepth;
			static thread_local unsigned samples = 0;
			if ((samples++ % 240) == 0)
				std::fprintf(stderr,"[depth-check] greater=%u less=%u clear=%d direction=%d\n",
				             e.greater, e.less, e.clear, direction);
		}
		if (ImageGen::Enabled()) {
			const auto& depth=*dlss_bindings[0];
			const auto& motion=*dlss_bindings[1];
			ImageGen::OnReconstruction(m_context,depth.image_id,depth.desc.info.data.address,
			                           motion.image_id,motion.desc.info.data.address);
		}
		const auto raw = [&](const TextureBinding& binding, uint32_t channels) {
			const auto&      image  = cache.GetImage(binding.image_id);
			const auto&      view   = binding.desc.view_info;
			const auto       extent = binding.desc.info.MipExtent(view.base_level);
			const std::array swizzles {view.mapping.r, view.mapping.g, view.mapping.b};
			for (uint32_t i = 0; i < channels; ++i) {
				if (swizzles[i] != vk::ComponentSwizzle::eIdentity &&
				    swizzles[i] != static_cast<vk::ComponentSwizzle>(VK_COMPONENT_SWIZZLE_R + i)) {
					return false;
				}
			}
			return view.base_level == 0 && view.base_layer == 0 && image.backing.layers == 1 &&
			       image.backing.mip_levels == 1 && image.backing.samples == 1 &&
			       image.backing.extent.width == extent.width &&
			       image.backing.extent.height == extent.height;
		};
		const auto resource = [&](const TextureBinding& binding, bool write) {
			const auto& image  = cache.GetImage(binding.image_id);
			const auto& view   = binding.desc.view_info;
			const auto  extent = binding.desc.info.MipExtent(view.base_level);
			const bool depth  = image.info.IsDepth();
			const auto aspect = depth ? vk::ImageAspectFlagBits::eDepth : view.aspect;
			return Dlss::Resource {
			    .view       = static_cast<VkImageView>(binding.image_view),
			    .image      = static_cast<VkImage>(image.backing.image),
			    .range      = {static_cast<VkImageAspectFlags>(aspect), view.base_level, 1,
			                   view.base_layer, 1},
			    .format     = static_cast<VkFormat>(depth ? image.backing.format : view.format),
			    .width      = extent.width,
			    .height     = extent.height,
			    .read_write = write};
		};
		for (const auto& binding: dlss_bindings) {
			if (binding) {
				cache.GetImage(binding->image_id)
				    .Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead,
					         range(binding->desc.view_info), command);
			}
		}
		auto exposure = dlss_bindings[2] ? resource(*dlss_bindings[2], false) : Dlss::Resource {};
		Dlss::Inputs inputs {resource(input, false), resource(*dlss_bindings[0], false),
		                     resource(*dlss_bindings[1], false),
		                     dlss_bindings[2] ? &exposure : nullptr, resource(output, true)};
		if (RenderRenewal::watching.load(std::memory_order_relaxed)) {
			const auto tracked = [&](const TextureBinding& binding, const Dlss::Resource& view) {
				const auto& image = cache.GetImage(binding.image_id);
				const auto& backing = image.backing;
				const auto& extent = backing.extent;
				return RenderRenewal::Image{backing.image ? image.serial : 0, std::min(view.width, extent.width),
				                            std::min(view.height, extent.height), backing.reused_from_pool,
				                            view.width != extent.width || view.height != extent.height || extent.depth != 1};
			};
			RenderRenewal::observe(request.width, request.height, request.x, request.y,
			    tracked(*dlss_bindings[0], inputs.depth), tracked(*dlss_bindings[1], inputs.motion),
			    tracked(input, inputs.color));
		}
		const bool sl = !Upscaler::UseFsr() && Upscaler::StreamlineEnabled();
		if (sl) {
			const auto metadata = [&](const TextureBinding& binding) {
				const auto& backing = cache.GetImage(binding.image_id).backing;
				return Dlss::Inputs::Metadata{VkImageUsageFlags(backing.usage), VkImageCreateFlags(backing.flags)};
			};
			inputs.metadata[0] = metadata(input);
			inputs.metadata[1] = metadata(*dlss_bindings[0]);
			inputs.metadata[2] = metadata(*dlss_bindings[1]);
			inputs.metadata[3] = metadata(output);
			if (dlss_bindings[2]) inputs.metadata[4] = metadata(*dlss_bindings[2]);
		}
		const bool   readable =
		    (!petite && !Upscaler::UseFsr() && !sl) || (((sl && !petite) || Fsr::Reads(request, inputs)) && raw(input, 3) &&
		                        raw(*dlss_bindings[0], 1) && raw(*dlss_bindings[1], 2) &&
		                        (!dlss_bindings[2] || raw(*dlss_bindings[2], 1)) && raw(output, 3));
		bool reset = false;
		if (auto* feature = readable ? UpscalerFeatureFor(request, inputs, reset, petite) : nullptr;
		    feature != nullptr) {
			command.Custom([feature, request = request, inputs, exposure,
			                has_exposure = dlss_bindings[2].has_value(), reset,
			                linear](vk::CommandBuffer vk_command) {
				auto replayed      = inputs;
				auto exposure_copy = exposure;
				replayed.exposure  = has_exposure ? &exposure_copy : nullptr;
				// Both axes and the trace use the same signs. Discard incompatible history once.
				auto sample = request;
				const auto j = ReadTemporalSign("ARCHSTONE_JITTER_SIGN");
				const auto m = ReadTemporalSign("ARCHSTONE_MV_SIGN");
				const bool changed = feature->signs.apply(sample, j, m);
				const bool levers_changed = feature->levers.apply(sample);   // (Claude 20/12)
				if (levers_changed) {
					std::fprintf(stderr, "[temporal-levers] path=%s mv_jittered=%u jitter_scale=%u exposure=%u mv_scale=%u reset=1\n",
								 feature->creation.use_fsr ? "FSR" : "DLSS", feature->levers.mv_jittered,
								 feature->levers.jitter_scale, feature->levers.exposure, feature->levers.mv_scale);
				}
				const bool restart = reset || changed || levers_changed;
				if (changed) {
					std::fprintf(stderr, "[temporal-signs] path=%s jitter=%u mv=%u reset=1\n",
								 feature->creation.use_fsr ? "FSR" : "DLSS", j, m);
				}
				const bool evaluated = EvaluateUpscaler(vk_command, *feature, sample, replayed, restart);
				TraceReconstruction(sample, evaluated ? (feature->creation.use_fsr ? "FSR" : "DLSS") : "linear-failed",
				                    restart, has_exposure, feature->renewal);
				if (!evaluated) {
					linear.Record(vk_command);
				}
			});
			ResetBindings();
			return;
		}
	}
	command.Custom([linear, request, renewal = RenderRenewal::epoch.load()](vk::CommandBuffer vk_command) {
		TraceReconstruction(request, "linear", false, false, renewal);
		linear.Record(vk_command);
	});
	ResetBindings();
}

}
