#pragma once
// [essai-ram] Tests only: ARCHSTONE_RAM_ESSAI names a file holding a number of MiB. While it is there, the engine believes that
// little memory is left (never more than there really is), so a PC with plenty of it runs the low-memory paths for real,
// without filling its memory. Unset (every player): the real figure, nothing opened. Letters after the number keep it to some
// readers: g the read guard, r the freed-block giveback, u the emergency close ("800 g").
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

inline uint64_t RamEssai(uint64_t vrai_mio, char qui) {
	static const char* const fichier = std::getenv("ARCHSTONE_RAM_ESSAI");
	if (fichier == nullptr || *fichier == '\0') return vrai_mio;
	unsigned long long n = 0;
	int                lus = 0;
	char               lettres[8] = {};
	if (std::FILE* f = std::fopen(fichier, "rb")) {
		lus = std::fscanf(f, "%llu %7s", &n, lettres);
		std::fclose(f);
	}
	if (lus == 2 && std::strchr(lettres, qui) == nullptr) return vrai_mio;
	return lus >= 1 && n < vrai_mio ? n : vrai_mio;
}
