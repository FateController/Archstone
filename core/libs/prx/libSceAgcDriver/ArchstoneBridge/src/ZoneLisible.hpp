#pragma once
// [zones] Une page lisible existe-t-elle dans [start, end) ? Windows repond pour toute une zone
// homogene : on saute de zone en zone au lieu de reposer la question tous les 4 Kio.
#ifdef _WIN32
#include <cstdint>
#include <windows.h>
namespace ZoneLisible {
template <typename Lisible>
bool Existe(uint64_t start, uint64_t end, Lisible&& lisible) {
	constexpr uint64_t Masque = 0xfffu;
	for (auto cursor = start; cursor < end;) {
		MEMORY_BASIC_INFORMATION memory {};
		auto suite = (cursor | Masque) + 1u;
		if (VirtualQuery(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(cursor)), &memory, sizeof(memory)) == sizeof(memory)) {
			if (lisible(memory)) return true;
			const auto fin = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
			if (fin > suite) suite = fin;
		}
		cursor = suite;
	}
	return false;
}
}
#endif
