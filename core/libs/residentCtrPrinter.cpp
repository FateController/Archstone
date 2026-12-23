// resident-keep (levier 31) : impression et pilotage des compteurs resident <-> partage.
//
// libc.prx ne peut pas imprimer (son stdio est le sien, verifie : zero ligne "alive" alors que
// arch_gpu ecrit normalement). Les compteurs vivent donc dans un bloc de memoire partagee nomme
// (residentCtr.h), ecrit par libc a chaque demote/evict, et imprimes ici toutes les 5 s.
// Le reglage est lu dans liaison\resident-keep.txt (relu toutes les 5 s) et publie dans le bloc :
// libc n'a donc AUCUN symbole a referencer (barriere 7), il lit un entier en memoire partagee.

#include "residentCtr.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" const char* Aps5ResolveAddress(std::uint64_t address, std::uint64_t* offset);

namespace {

std::int64_t ReadFileValue(const char* name, const char* fallback) {
	char path[MAX_PATH] = {};
	if (path[0] == '\0') {
		const char* dir = std::getenv("APS5_LEVER_DIR");
		if (dir != nullptr) {
			std::snprintf(path, sizeof(path), "%s\\%s", dir, name);
		} else {
			std::snprintf(path, sizeof(path), "%s", fallback);
		}
	}
	auto* file = std::fopen(path, "rb");
	if (file == nullptr) { return 0; }
	char buffer[32] = {};
	const auto read = std::fread(buffer, 1, sizeof(buffer) - 1, file);
	std::fclose(file);
	return read != 0 ? std::atoll(buffer) : 0;
}

DWORD WINAPI DumpThread(LPVOID) {
	for (;;) {
		Sleep(5000);
		auto* block = Aps5Resident::Block();
		if (block == nullptr) { continue; }
		block->lever   = ReadFileValue("resident-keep.txt", "D:\\Games\\DS-Remake-Recomp\\liaison\\resident-keep.txt");
		block->ceiling = ReadFileValue("map-ceiling.txt", "D:\\Games\\DS-Remake-Recomp\\liaison\\map-ceiling.txt");
		// vrai_renvoye : nombre de fois ou Ceiling() a REELLEMENT renvoye vrai, CUMULE depuis le boot.
		// sautes : nombre de re-protections reellement evitees, CUMULE aussi (jamais remis a zero : une
		// rafale de 200 ms serait invisible a l'echantillonnage de 5 s).
		const auto vrai_renvoye = static_cast<long long>(block->ceilingTrue);
		const auto sautes       = static_cast<long long>(block->ceilingSkips);
		const auto niveau_libc  = static_cast<long long>(block->ceilingLevel);
		const auto arme         = static_cast<long long>(block->ceilingArmed);
		const auto premier      = static_cast<long long>(block->ceilingFirstMs);
		const auto depuis_s     = premier != 0 ? (static_cast<long long>(GetTickCount64()) - premier) / 1000 : -1;
		// Le niveau publie par libc prime : c'est LUI qui prouve que l'environnement a atteint libc.
		if (niveau_libc != 0) { block->ceiling = niveau_libc; }
		std::fprintf(stderr,
		             "[map-range] alive frame=%lld lever=%lld ceiling=%lld sautes=%lld vrai=%lld arme=%lld niveau_libc=%lld depuis=%llds\n",
		             static_cast<long long>(block->frame), static_cast<long long>(block->lever),
		             static_cast<long long>(block->ceiling), sautes, vrai_renvoye, arme, niveau_libc, depuis_s);
		for (int site = 1; site <= 7; ++site) {
			const auto calls = InterlockedExchange64(&block->siteCalls[site], 0);
			const auto bytes = InterlockedExchange64(&block->siteBytes[site], 0);
			if (calls == 0) { continue; }
			const auto caller = static_cast<std::uint64_t>(block->siteCaller[site]);
			std::uint64_t offset = 0;
			const char*   module = caller != 0 ? Aps5ResolveAddress(caller, &offset) : "?";
			std::fprintf(stderr, "[map-range] site=%d appels=%lld Mio=%lld appelant=%s+0x%llx\n", site,
			             static_cast<long long>(calls), static_cast<long long>(bytes / (1024 * 1024)), module,
			             static_cast<unsigned long long>(offset));
		}
		std::fflush(stderr);
	}
	return 0;
}

struct Bootstrap {
	Bootstrap() {
		const auto handle = CreateThread(nullptr, 0, &DumpThread, nullptr, 0, nullptr);
		if (handle != nullptr) { CloseHandle(handle); }
	}
};

Bootstrap g_bootstrap;

}   // namespace

// Appele a chaque image par le fil d'attente : c'est l'horloge de l'hysteresis cote libc.
extern "C" void Aps5ResidentAdvanceFrame() {
	auto* block = Aps5Resident::Block();
	if (block != nullptr) { InterlockedIncrement64(&block->frame); }
}
