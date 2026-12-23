#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_LODSTATSREPORT_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_LODSTATSREPORT_H_

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace Libs::Graphics::LodStatsReport {

constexpr uint32_t Counters   = 256;
constexpr uint32_t Entries    = Counters + 1;
constexpr uint32_t ReportSize = 64 + Counters * 8;
constexpr uint32_t Unsampled  = 0xffffffffu;
constexpr uint32_t NoCounterFlag = 0x8000u;

[[nodiscard]] inline bool HasCounter(const uint32_t* tsharp) {
	return ((tsharp[5] >> 25u) & 1u) != 0u;
}

[[nodiscard]] inline uint32_t ImageField(const uint32_t* tsharp) {
	if (!HasCounter(tsharp)) {
		return NoCounterFlag;
	}
	const uint32_t id         = tsharp[6] & 0xffu;
	const uint32_t base_level = (tsharp[3] >> 12u) & 0xfu;
	const uint32_t min_lod    = (tsharp[1] >> 8u) & 0xfffu;
	return id | (base_level << 8u) | (min_lod << 16u);
}

inline void RecordSample(uint32_t* words, uint32_t field, float lod) {
	if ((field & NoCounterFlag) != 0u) {
		return;
	}
	const uint32_t counter   = field & 0xffu;
	const float    absolute  = lod + static_cast<float>((field >> 8u) & 0xfu);
	const float    clamped   = std::clamp(absolute, 0.0f, 14.0f);
	const auto     level     = static_cast<uint32_t>(clamped);
	const float    threshold = static_cast<float>((field >> 16u) & 0xfffu) / 256.0f;
	words[counter]           = std::min(words[counter], level);
	if (clamped < threshold) {
		words[Entries + counter]++;
	}
}

// [finesse] Lu dans le programme du jeu (0xac91ff, puis 0xac5b70) : bits 56 a 59 = niveau le plus fin vu (15 = jamais vu),
// bits 32 a 55 = nombre de lectures. Un nombre nul interdit tout chargement plus fin ; la valeur maximale fait calculer
// la priorite par le jeu lui-meme, d'apres la surface du niveau demande. L'ancien format mettait le nombre dans les bits bas.
constexpr uint64_t CountSaturated = 0xffffffu;

[[nodiscard]] inline uint64_t PackEntry(uint32_t finest) {
	if (finest == Unsampled) {
		return uint64_t {0xfu} << 56u;
	}
	return (uint64_t {std::min<uint32_t>(finest, 14u)} << 56u) | (CountSaturated << 32u);
}

inline void PackReport(const uint32_t* words, uint8_t* report) {
	std::memset(report, 0, ReportSize);
	const uint32_t valid = 1;
	std::memcpy(report, &valid, sizeof(valid));
	for (uint32_t counter = 0; counter < Counters; counter++) {
		const auto entry = PackEntry(words[counter]);
		std::memcpy(report + 64 + counter * sizeof(uint64_t), &entry, sizeof(entry));
	}
}

}

#endif
