#pragma once
// [arret-0111] When the emergency close asks the game to shut down. 0.1.10 asked as soon as less than 650 MiB of RAM stayed available: on a
// 16 GiB PC that is every world load, and the same PC had played for minutes far below that in 0.1.9. RAM running low is not the end of memory: Windows
// pages out. What cannot be survived is the commit limit (RAM + page file): the next allocation fails and the game dies without saving.
// With the read guards on (every PC since 0.1.13), only the commit limit counts. Without them the RAM threshold stays (blue screen 0x1A seen at 460 MiB).
// ARCHSTONE_ARRET_MIO still sets the RAM threshold by hand for everybody, 0 turning the whole thing off.
#include <cstdint>
#include <cstdlib>

struct ArretMemoire {
	static constexpr uint64_t kRam = 650, kEngagee = 512, kPresque = 256;   // MiB
	static constexpr unsigned kFois = 3, kAttente = 50;     // samples in a row, 100 ms apart. [attente-0114] near the commit limit the memory
	                                                        // may come back (another program, the game's own frees): 5 s, unless almost nothing is left

	explicit ArretMemoire(const char* regle): impose(regle != nullptr && *regle != '\0') {
		if (!impose) return;
		char*      fin = nullptr;
		const auto n   = std::strtoull(regle, &fin, 10);
		if (fin == regle || n > 65536) impose = false;
		else seuil = n;
	}
	// 0: keep playing; 1: close, too little RAM; 2: close, commit limit reached
	int Juger(bool gardes, uint64_t ram_mio, uint64_t engagee_mio) {
		if (impose && seuil == 0) return 0;
		const uint64_t s = impose ? seuil : (gardes ? 0 : kRam);
		ram              = ram_mio < s ? ram + 1u : 0u;
		engagee          = engagee_mio < kEngagee ? engagee + 1u : 0u;
		presque          = engagee_mio < kPresque ? presque + 1u : 0u;
		return engagee >= kAttente || presque >= kFois ? 2 : ram >= kFois ? 1 : 0;
	}

private:
	bool     impose;
	uint64_t seuil = 0;
	unsigned ram = 0, engagee = 0, presque = 0;
};
