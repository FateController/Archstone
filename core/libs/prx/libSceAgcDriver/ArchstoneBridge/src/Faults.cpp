#include "prx/libSceAgcDriver/ArchstoneBridge/src/Faults.hpp"
#include "prx/libSceAgcDriver/ArchstoneBridge/src/MemoryShim.hpp"

#include "common/debugCounters.h"
#include "common/guardedCopy.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "kernel/memory.h"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#ifdef _WIN32
#include <windows.h>
#else
#include <ucontext.h>
#endif
#include "../../../../aps5FrameTrace.h"   // [frame-trace]

#if !defined(ARCHPC_ARCH)
#error "ArchShim is built only with ARCHPC_GPU_BACKEND=arch"
#endif

namespace ArchShim {
namespace {

using GpuAccess = Libs::Graphics::PageFaultAccess;

#ifdef _WIN32
using FaultContext = CONTEXT;

void CompleteWalkerLoad(FaultContext& context, std::uint32_t length, std::uint32_t value) {
    context.Rax = value;
    context.Rip += length;
}

void RearmGuardPage(std::uintptr_t address) {
    MEMORY_BASIC_INFORMATION page{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &page, sizeof(page)) != sizeof(page) || page.State != MEM_COMMIT || (page.Protect & PAGE_GUARD) != 0) return;
    DWORD previous = 0;
    VirtualProtect(page.BaseAddress, 1, page.Protect | PAGE_GUARD, &previous);
}
#else
using FaultContext = ucontext_t;

constexpr std::uint64_t PageFaultWrite = 1u << 1;
constexpr std::uint64_t PageFaultFetch = 1u << 4;

GpuAccess DecodeAccess(const ucontext_t& context) {
    const auto error = static_cast<std::uint64_t>(context.uc_mcontext.gregs[REG_ERR]);
    if ((error & PageFaultFetch) != 0) return GpuAccess::Execute;
    if ((error & PageFaultWrite) != 0) return GpuAccess::Write;
    return GpuAccess::Read;
}

void CompleteWalkerLoad(FaultContext& context, std::uint32_t length, std::uint32_t value) {
    context.uc_mcontext.gregs[REG_RAX] = static_cast<greg_t>(value);
    context.uc_mcontext.gregs[REG_RIP] += static_cast<greg_t>(length);
}
#endif

bool PrepareHostWrite(std::uintptr_t address, std::size_t bytes) {
    return Libs::LibKernel::Memory::TryPrepareHostWrite(address, bytes);
}

// --- compteurs de faute (mesure, levier gpu-op-prof) -------------------------
// av        : EXCEPTION_ACCESS_VIOLATION 0xC0000005 traitees
// guard     : STATUS_GUARD_PAGE_VIOLATION 0x80000001 traitees
// non_traite: faute vue mais non traitee par ResolveFault (aurait tue le jeu)
// handler_us: temps passe DANS ResolveFault, cumule (le passage noyau -> handler, qui coute
//             l'essentiel, n'est pas mesurable d'ici : c'est dit dans le rapport)
std::atomic<std::uint64_t> g_aps5_fault_av {0};
std::atomic<std::uint64_t> g_aps5_fault_guard {0};
std::atomic<std::uint64_t> g_aps5_fault_unhandled {0};
std::atomic<std::uint64_t> g_aps5_fault_us {0};

bool Aps5FaultTimingOn() {
    static const bool on = [] {
        const char* raw = std::getenv("APS5_GPU_OP_PROF");
        return raw != nullptr && raw[0] == '1';
    }();
    return on;
}

std::uint64_t Aps5SteadyUs() {
    LARGE_INTEGER counter {};
    LARGE_INTEGER frequency {};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return static_cast<std::uint64_t>((counter.QuadPart * 1000000ll) / frequency.QuadPart);
}

// --- srt-noexc : lecture sans faute, exactement la resolution du handler -------------
// Uniquement le cas qui declenche les 112 000 fautes/s : page dont une ecriture GPU est en
// attente. Renvoie false si la page n'est pas dans ce cas (l'appelant garde son propre chemin).
extern "C" bool ARCH_SYSV_ABI Aps5FaultFreeRead(std::uint64_t address, std::uint32_t* out) {
    namespace Memory = Libs::LibKernel::Memory;
    if (out == nullptr) { return false; }
    std::uint32_t value = 0;
    if (Memory::MayFaultOnGpuRead(address, sizeof(value)) &&
        Memory::TryReadAroundGpuWrites(address, &value, sizeof(value))) {
        *out = value;
        return true;
    }
    return false;
}

// --- srt-stale (levier APS5_SRT_STALE), 0 par defaut : inerte. -----------------------------------
// Cause mesuree du plafond ~41 fps (rip1, 07/12) : le walker SRT JIT (fil archGpuExecute) lit un mot
// d'une page dont une ecriture GPU est EN ATTENTE (m_pending_writes : ressource atomique liee en
// entier par TableBlocks). Aps5FaultFreeRead refuse -> lecture directe -> faute -> ReadMemory
// synchrone -> vidange complete du pipeline (s26/s8, ~6,3 ms, ~17-20 fois/s).
// ArchGPU ne paie jamais cette attente (lecture refusee -> variante non specialisee).
// 1 = on lit la copie hote (backing) sans attendre.
// 2 = VERIFICATION : copie hote, puis vraie valeur par le chemin synchrone (meme cout qu'avant),
//     on compte les ecarts et on rend la vraie valeur. diff=0 => le mot lu n'est pas celui ecrit.
static int Aps5SrtStaleMode() {
    static const int mode = [] {
        const char* v = std::getenv("APS5_SRT_STALE");
        return v != nullptr ? std::atoi(v) : 1; // defaut 1 depuis 07/12 (Fate : garder, +3,5 fps, rendu identique)
    }();
    return mode;
}
namespace {
std::atomic<std::uint64_t> g_stale_n {0};
std::atomic<std::uint64_t> g_stale_diff {0};
std::atomic<std::uint64_t> g_stale_fail {0};
std::atomic<std::uint64_t> g_stale_first {0};
std::atomic<std::uint64_t> g_stale_zdiff {0};
std::atomic<std::uint32_t> g_stale_smp[16] {};
}
extern "C" bool ARCH_SYSV_ABI Aps5SrtStaleRead(std::uint64_t address, std::uint32_t* out) {
    namespace Memory = Libs::LibKernel::Memory;
    const int mode = Aps5SrtStaleMode();
    if (mode == 0 || out == nullptr || !Memory::MayFaultOnGpuRead(address, sizeof(std::uint32_t))) { return false; }
    std::uint32_t stale = 0;
    if (!Memory::TryReadBacking(address, &stale, sizeof(stale))) {
        g_stale_fail.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::uint32_t value = stale;
    if (mode == 2) {
        if (!Memory::TryReadBufferBacking(address, &value, sizeof(value))) {
            g_stale_fail.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (value != stale) {
            const auto d = g_stale_diff.fetch_add(1, std::memory_order_relaxed);
            if (d == 0) { g_stale_first.store(address, std::memory_order_relaxed); }
            if ((value == 0u) != (stale == 0u)) { g_stale_zdiff.fetch_add(1, std::memory_order_relaxed); }
            if (d < 8u) { g_stale_smp[d * 2u].store(stale); g_stale_smp[d * 2u + 1u].store(value); }
        }
    }
    const auto n = g_stale_n.fetch_add(1, std::memory_order_relaxed) + 1u;
    if ((n & 0x3ffu) == 0u) {
        std::fprintf(stderr, "[srt-stale] mode=%d n=%llu diff=%llu fail=%llu first=%llx zdiff=%llu smp=%x/%x %x/%x %x/%x %x/%x\n", mode,
                     static_cast<unsigned long long>(n),
                     static_cast<unsigned long long>(g_stale_diff.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stale_fail.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stale_first.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_stale_zdiff.load()), g_stale_smp[0].load(), g_stale_smp[1].load(),
                     g_stale_smp[2].load(), g_stale_smp[3].load(), g_stale_smp[4].load(), g_stale_smp[5].load(),
                     g_stale_smp[6].load(), g_stale_smp[7].load());
    }
    *out = value;
    return true;
}

// --- fault-site v2 : ou fautent les fautes que le chemin rapide ne sert pas ? -------------
// Levier APS5_FAULT_SITE (liaison\fault-site.txt), 0 par defaut : inerte (aucun compteur,
// aucune lecture memoire, aucun appel systeme). 1 = v1 (RIP + 12 octets, 64 sites).
// 2 = v2 : 256 sites, nom du module + offset resolus AU PREMIER HIT (GetModuleHandleExW avec
// FROM_ADDRESS, tant que le processus est vivant), rafales par page (fautes d'ecriture sur une
// page deja vue il y a moins de 1 ms / moins de 16 ms) et tailles des plages contiguës ecrites.
namespace {
constexpr int kSiteSlots = 256;
constexpr int kPageSlots = 256;

struct SiteSlot {
	std::atomic<std::uint64_t> rip {0};
	std::atomic<std::uint64_t> count {0};
	std::atomic<std::uint64_t> module_base {0};
	char                       module[40] {};
};
struct PageSlot {
	std::atomic<std::uint64_t> page {0};
	std::atomic<std::uint64_t> count {0};
	std::atomic<std::uint64_t> last_us {0};
	std::atomic<std::uint64_t> rep1 {0};
	std::atomic<std::uint64_t> rep16 {0};
};

SiteSlot                   g_sites[kSiteSlots];
PageSlot                   g_pages[kPageSlots];
std::atomic<std::uint64_t> g_site_total {0};
std::atomic<std::uint64_t> g_rep1_total {0};
std::atomic<std::uint64_t> g_rep16_total {0};
std::atomic<std::uint64_t> g_range_hist[8] {};
std::atomic<std::uint64_t> g_range_max {0};
std::atomic<std::uint64_t> g_range_closed {0};
std::atomic<std::uint64_t> g_range_run {0};
std::atomic<std::uint64_t> g_range_last_page {0};
std::atomic<std::uint64_t> g_range_last_us {0};

int Aps5FaultSiteLevel() {
	static const int level = [] {
		const char* dir = std::getenv("APS5_LEVER_DIR");
		if (dir != nullptr) {
			std::string path = std::string(dir) + "\\fault-site.txt";
			std::FILE*  file = std::fopen(path.c_str(), "rb");
			if (file != nullptr) {
				char         buf[16] = {};
				const size_t n       = std::fread(buf, 1, sizeof(buf) - 1, file);
				std::fclose(file);
				if (n > 0) {
					return std::atoi(buf);
				}
			}
		}
		const char* v = std::getenv("APS5_FAULT_SITE");
		return v != nullptr ? std::atoi(v) : 0;
	}();
	return level;
}

// Nom du module + base, resolus une seule fois, au premier hit, dans le processus vivant.
void Aps5ResolveModule(std::uint64_t rip, SiteSlot& slot) {
	HMODULE module = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       reinterpret_cast<LPCWSTR>(static_cast<std::uintptr_t>(rip)), &module) && module != nullptr) {
		slot.module_base.store(reinterpret_cast<std::uint64_t>(module), std::memory_order_relaxed);
		wchar_t path[MAX_PATH] = {};
		if (GetModuleFileNameW(module, path, MAX_PATH) > 0) {
			const wchar_t* name = wcsrchr(path, L'\\');
			name                = name != nullptr ? name + 1 : path;
			WideCharToMultiByte(CP_UTF8, 0, name, -1, slot.module, sizeof(slot.module), nullptr, nullptr);
			return;
		}
	}
	std::snprintf(slot.module, sizeof(slot.module), "?");
}

void Aps5NoteRange(std::uint64_t page, std::uint64_t now) {
	const std::uint64_t last_page = g_range_last_page.load(std::memory_order_relaxed);
	const std::uint64_t last_us   = g_range_last_us.load(std::memory_order_relaxed);
	if (last_page == page) {
		return;
	}
	const bool contiguous = last_page != 0 && page == last_page + 0x1000u && now - last_us < 16000u;
	if (contiguous) {
		const std::uint64_t run = g_range_run.fetch_add(1, std::memory_order_relaxed) + 2;
		std::uint64_t       cur = g_range_max.load(std::memory_order_relaxed);
		while (run > cur && !g_range_max.compare_exchange_weak(cur, run, std::memory_order_relaxed)) {}
	} else {
		const std::uint64_t run = g_range_run.exchange(0, std::memory_order_relaxed) + 1;
		if (run > 1) {
			const int bucket = run == 2 ? 0 : run <= 4 ? 1 : run <= 16 ? 2 : run <= 64 ? 3 : run <= 256 ? 4 : run <= 1024 ? 5 : run <= 4096 ? 6 : 7;
			g_range_hist[bucket].fetch_add(1, std::memory_order_relaxed);
			g_range_closed.fetch_add(1, std::memory_order_relaxed);
			std::uint64_t cur = g_range_max.load(std::memory_order_relaxed);
			while (run > cur && !g_range_max.compare_exchange_weak(cur, run, std::memory_order_relaxed)) {}
		}
	}
	g_range_last_page.store(page, std::memory_order_relaxed);
	g_range_last_us.store(now, std::memory_order_relaxed);
}

void Aps5NotePageBurst(std::uint64_t address, std::uint64_t now) {
	const std::uint64_t page  = address & ~static_cast<std::uint64_t>(0xFFF);
	const int           start = static_cast<int>((page >> 12) & (kPageSlots - 1));
	for (int i = 0; i < kPageSlots; ++i) {
		const int           idx = (start + i) & (kPageSlots - 1);
		std::uint64_t       cur = g_pages[idx].page.load(std::memory_order_relaxed);
		if (cur == page) {
			const std::uint64_t last = g_pages[idx].last_us.exchange(now, std::memory_order_relaxed);
			if (last != 0) {
				const std::uint64_t dt = now - last;
				if (dt < 1000u) {
					g_pages[idx].rep1.fetch_add(1, std::memory_order_relaxed);
					g_rep1_total.fetch_add(1, std::memory_order_relaxed);
				} else if (dt < 16000u) {
					g_pages[idx].rep16.fetch_add(1, std::memory_order_relaxed);
					g_rep16_total.fetch_add(1, std::memory_order_relaxed);
				}
			}
			g_pages[idx].count.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (cur == 0) {
			std::uint64_t expected = 0;
			if (g_pages[idx].page.compare_exchange_strong(expected, page, std::memory_order_relaxed) || expected == page) {
				g_pages[idx].last_us.store(now, std::memory_order_relaxed);
				g_pages[idx].count.fetch_add(1, std::memory_order_relaxed);
				return;
			}
		}
	}
}

void Aps5DumpFaultSites(int level) {
	struct Row {
		std::uint64_t rip;
		std::uint64_t n;
		std::uint64_t base;
		int           slot;
	};
	Row  rows[kSiteSlots];
	int  used = 0;
	for (int i = 0; i < kSiteSlots; ++i) {
		const std::uint64_t n = g_sites[i].count.load(std::memory_order_relaxed);
		if (n == 0) {
			continue;
		}
		rows[used].rip  = g_sites[i].rip.load(std::memory_order_relaxed);
		rows[used].n    = n;
		rows[used].base = g_sites[i].module_base.load(std::memory_order_relaxed);
		rows[used].slot = i;
		++used;
	}
	for (int i = 1; i < used; ++i) {
		const Row key = rows[i];
		int       j   = i - 1;
		while (j >= 0 && rows[j].n < key.n) {
			rows[j + 1] = rows[j];
			--j;
		}
		rows[j + 1] = key;
	}
	std::fprintf(stderr, "[fault-site] total=%llu sites=%d level=%d\n",
	             static_cast<unsigned long long>(g_site_total.load(std::memory_order_relaxed)), used, level);
	const int top = used < 30 ? used : 30;
	for (int i = 0; i < top; ++i) {
		unsigned char bytes[12] = {};
		std::memcpy(bytes, reinterpret_cast<const void*>(rows[i].rip), sizeof(bytes));
		const char* module = g_sites[rows[i].slot].module;
		if (module[0] == '\0') {
			module = "?";
		}
		std::fprintf(stderr,
		             "[fault-site] #%d %s+0x%llx rip=0x%016llx n=%llu bytes=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
		             i + 1, module, static_cast<unsigned long long>(rows[i].base != 0 ? rows[i].rip - rows[i].base : rows[i].rip),
		             static_cast<unsigned long long>(rows[i].rip), static_cast<unsigned long long>(rows[i].n), bytes[0],
		             bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9], bytes[10],
		             bytes[11]);
	}
	if (level >= 2) {
		std::uint64_t rep1_pages = 0;
		std::uint64_t rep16_pages = 0;
		for (int i = 0; i < kPageSlots; ++i) {
			if (g_pages[i].rep1.load(std::memory_order_relaxed) != 0) {
				++rep1_pages;
			}
			if (g_pages[i].rep16.load(std::memory_order_relaxed) != 0) {
				++rep16_pages;
			}
		}
		std::fprintf(stderr,
		             "[fault-site] rafales : pages suivies=%llu rep<1ms=%llu (pages %llu) rep<16ms=%llu (pages %llu)\n",
		             static_cast<unsigned long long>(g_site_total.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(g_rep1_total.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(rep1_pages),
		             static_cast<unsigned long long>(g_rep16_total.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(rep16_pages));
		static const char* const bucket_name[8] = {"2", "3-4", "5-16", "17-64", "65-256", "257-1024", "1025-4096", ">4096"};
		std::fprintf(stderr, "[fault-site] plages contiguës (pages) : plages=%llu max=%llu\n",
		             static_cast<unsigned long long>(g_range_closed.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(g_range_max.load(std::memory_order_relaxed)));
		for (int i = 0; i < 8; ++i) {
			const std::uint64_t n = g_range_hist[i].load(std::memory_order_relaxed);
			if (n != 0) {
				std::fprintf(stderr, "[fault-site]   plage %s pages : %llu\n", bucket_name[i], static_cast<unsigned long long>(n));
			}
		}
	}
	std::fflush(stderr);
}

void Aps5NoteFaultSite(std::uint64_t rip, std::uint64_t address, bool write) {
	const int level = Aps5FaultSiteLevel();
	if (level <= 0) {
		return;
	}
	const int start = static_cast<int>((rip >> 2) & (kSiteSlots - 1));
	for (int i = 0; i < kSiteSlots; ++i) {
		const int           idx = (start + i) & (kSiteSlots - 1);
		const std::uint64_t cur = g_sites[idx].rip.load(std::memory_order_relaxed);
		if (cur == rip) {
			g_sites[idx].count.fetch_add(1, std::memory_order_relaxed);
			break;
		}
		if (cur == 0) {
			std::uint64_t expected = 0;
			if (g_sites[idx].rip.compare_exchange_strong(expected, rip, std::memory_order_relaxed)) {
				if (level >= 2) {
					Aps5ResolveModule(rip, g_sites[idx]);
				}
				g_sites[idx].count.fetch_add(1, std::memory_order_relaxed);
				break;
			}
			if (expected == rip) {
				g_sites[idx].count.fetch_add(1, std::memory_order_relaxed);
				break;
			}
		}
	}
	const std::uint64_t total = g_site_total.fetch_add(1, std::memory_order_relaxed) + 1;
	if (level >= 2 && write) {
		const std::uint64_t now = Aps5SteadyUs();
		Aps5NotePageBurst(address, now);
		Aps5NoteRange(address & ~static_cast<std::uint64_t>(0xFFF), now);
	}
	if ((total & 0xffffu) == 0) {
		Aps5DumpFaultSites(level);
	}
}
} // namespace

bool ResolveFault(FaultContext& context, GpuAccess access, std::uint64_t address, std::uint64_t rip) {
    namespace Memory = Libs::LibKernel::Memory;
    namespace Walker = Libs::Graphics::ShaderRecompiler::IR;
    if (access == GpuAccess::Read) {
        if (const auto length = Walker::SrtWalkerLoadLength(rip); length != 0) {
            std::uint32_t value = 0;
            if (Memory::MayFaultOnGpuRead(address, sizeof(value)) && Memory::TryReadAroundGpuWrites(address, &value, sizeof(value))) {
                Walker::Aps5SrtNoteExecFault();
                CompleteWalkerLoad(context, length, value);
                return true;
            }
        }
    }
    if (const auto length = Walker::SrtWalkerAheadLoadLength(rip, address); length != 0) {
        CompleteWalkerLoad(context, length, 0);
        return true;
    }
    Aps5NoteFaultSite(rip, address, access != GpuAccess::Read);   // levier fault-site, inerte a 0
    Libs::Graphics::NoteFam2Fault(rip, address, access != GpuAccess::Read);   // levier fault-fam2, inerte a 0
    if (Memory::HandleGpuFault(access, address)) {
        Common::DebugCounters::Add(Common::DebugCounters::Counter::GpuFaults);
        return true;
    }
    if (const auto length = Walker::SrtWalkerLoadLength(rip); length != 0) {
        Walker::Aps5SrtNoteExecFault();
        CompleteWalkerLoad(context, length, 0);
        return true;
    }
    return false;
}

}

#ifdef _WIN32
// [read-rip] (Claude, 06/12) : QUELLE instruction lit une page protegee (site 26). APS5_READ_FAULT_RIP=1 ;
// 0/absent = inerte. Table de 32 RIP (module+offset), chaque RIP imprime a 1, 2, 4, 8 ... occurrences.
extern "C" void Aps5SetFaultRip(std::uint64_t rip);   // [s26] implemente dans bufferCache.cpp

static void Aps5NoteReadRip(std::uint64_t rip, std::uint64_t addr) {
    static const bool on = [] { const char* v = std::getenv("APS5_READ_FAULT_RIP"); return v != nullptr && v[0] == '1'; }();
    if (!on) return;
    static std::atomic<std::uint64_t> rips[32];
    static std::atomic<std::uint64_t> counts[32];
    for (int i = 0; i < 32; i++) {
        std::uint64_t cur = rips[i].load(std::memory_order_relaxed);
        if (cur == 0 && !rips[i].compare_exchange_strong(cur, rip)) {}
        if (rips[i].load(std::memory_order_relaxed) != rip) continue;
        const std::uint64_t n = counts[i].fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0) {
            HMODULE mod = nullptr; char name[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(rip), &mod) && mod != nullptr) {
                GetModuleFileNameA(mod, name, sizeof(name));
            }
            const char* base = std::strrchr(name, '\\');
            std::fprintf(stderr, "[read-rip] rip=%llx %s+0x%llx adresse=%llx n=%llu fil=%lu\n", static_cast<unsigned long long>(rip),
                         base != nullptr ? base + 1 : name,
                         static_cast<unsigned long long>(mod != nullptr ? rip - reinterpret_cast<std::uint64_t>(mod) : 0),
                         static_cast<unsigned long long>(addr), static_cast<unsigned long long>(n), GetCurrentThreadId());
            std::fflush(stderr);
            {
                // [read-rip] 2e ligne : 32 octets autour de l'instruction fautive + cible d'un `call
                // qword [rip+disp]` (ff 15) juste avant, si le slot est lisible.
                const auto* code = reinterpret_cast<const unsigned char*>(rip);
                MEMORY_BASIC_INFORMATION zone{};
                if (VirtualQuery(reinterpret_cast<LPCVOID>(rip), &zone, sizeof(zone)) != 0)
                {
                    std::fprintf(stderr, "[read-rip]   zone base=%llx taille=%llx type=%lu protect=%lx alloc=%llx\n",
                                 static_cast<unsigned long long>(reinterpret_cast<std::uint64_t>(zone.BaseAddress)),
                                 static_cast<unsigned long long>(zone.RegionSize),
                                 static_cast<unsigned long>(zone.Type),
                                 static_cast<unsigned long>(zone.Protect),
                                 static_cast<unsigned long long>(reinterpret_cast<std::uint64_t>(zone.AllocationBase)));
                    if (zone.Type == MEM_IMAGE)
                    {
                        wchar_t path[260] = {};
                        if (GetModuleFileNameW(static_cast<HMODULE>(zone.AllocationBase), path, 260) != 0)
                        {
                            std::fprintf(stderr, "[read-rip]   image=%ls\n", path);
                        }
                    }
                }
                std::fprintf(stderr, "[read-rip]   code=");
                for (int b = -32; b < 16; b++) { std::fprintf(stderr, "%02x", code[b]); }
                std::fprintf(stderr, "\n");
                for (int b = -32; b <= -2; b++) {
                    if (code[b] == 0xFF && code[b + 1] == 0x15) {
                        std::int32_t disp = 0;
                        std::memcpy(&disp, code + b + 2, sizeof(disp));
                        const std::uint64_t slot = rip + static_cast<std::uint64_t>(static_cast<std::int64_t>(b)) + 6u +
                                                   static_cast<std::uint64_t>(static_cast<std::int64_t>(disp));
                        MEMORY_BASIC_INFORMATION mbi{};
                        std::uint64_t target = 0;
                        const bool ok = VirtualQuery(reinterpret_cast<LPCVOID>(slot), &mbi, sizeof(mbi)) != 0 &&
                                        mbi.State == MEM_COMMIT;
                        if (ok) { std::memcpy(&target, reinterpret_cast<const void*>(slot), sizeof(target)); }
                        std::fprintf(stderr, "[read-rip]   ff15 rip%+d slot=%llx cible=%llx\n", b,
                                     static_cast<unsigned long long>(slot), static_cast<unsigned long long>(target));
                    }
                }
                std::fflush(stderr);
            }
        }
        return;
    }
}

// [a1-trace] levier APS5_A1_TRACE : TOUS les lecteurs de la page 0x248f87000 (donc de
// 0x248f87004, l adresse que 3 992 fautes du run D relisent), avec une pile courte
// `module+offset`. Attribution identique a [read-rip] (GetModuleHandleExA + base du module).
// Aps5A1NoteReader est implemente dans bufferCache.cpp ; inerte a 0.
__attribute__((visibility("hidden"))) extern "C" void Aps5A1NoteReader(std::uint64_t addr, std::uint64_t rip, const char* pile);

static void Aps5A1Frame(std::uintptr_t a, char* out, std::size_t size) {
    HMODULE mod = nullptr;
    char    name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(a), &mod) && mod != nullptr) {
        GetModuleFileNameA(mod, name, sizeof(name));
    }
    const char* base = std::strrchr(name, '\\');
    std::snprintf(out, size, "%s+0x%llx", base != nullptr ? base + 1 : name,
                  static_cast<unsigned long long>(mod != nullptr ? a - reinterpret_cast<std::uintptr_t>(mod) : 0));
}

static void Aps5A1NoteGuestRead(std::uint64_t addr, std::uint64_t rip) {
    if (addr < 0x248f87000ull || addr >= 0x248f88000ull) return;
    void*        frames[6] = {};
    const USHORT depth     = ::RtlCaptureStackBackTrace(1, 6, frames, nullptr);
    char         pile[6 * 96] = {};
    for (USHORT i = 0; i < depth && i < 6; i++) {
        char one[96] = {};
        Aps5A1Frame(reinterpret_cast<std::uintptr_t>(frames[i]), one, sizeof(one));
        if (i != 0) std::strncat(pile, " ", sizeof(pile) - std::strlen(pile) - 1);
        std::strncat(pile, one, sizeof(pile) - std::strlen(pile) - 1);
    }
    Aps5A1NoteReader(addr, rip, pile);
}

extern "C" void Aps5SetFaultOverwrite(int on);   // [fault-overwrite] bufferCache.cpp
// [fault-overwrite] (Claude 20/12) : ecriture rep stos/movs qui recouvre TOUTE la page fautive -> l'ecriture de la
// carte est jetee au lieu d'etre relue (1,5-2 ms d'attente). ARCHSTONE_FAULT_OVERWRITE=1 ; 0/absent = inerte.
// [fault-overwrite-simd] (Claude 20/12) : le jeu copie surtout par les boucles SIMD de SA libc (libc.prx.guest.prx :
// memcpy et memset, desassembles hors jeu). Dans les boucles par blocs, RDI = debut du bloc courant et RCX = blocs
// restants (bloc courant compris) : la copie ecrira encore au moins [RDI, RDI + RCX*bloc + extra). Une faute au DEBUT
// d'une page (premiere ecriture dans la page, ecritures croissantes) dont la page entiere tient dans ce reste = page
// entierement reecrite -> on jette l'ecriture de la carte au lieu de la relire. Deux versions de la libc connues
// (v1 = donnees d'origine, v2 = test-107 refaite le 05/12, celle chargee en jeu) ; empreinte du code verifiee une fois,
// sinon le levier reste inerte (message unique).
struct Aps5LibcSig { std::uint32_t off; unsigned char n; unsigned char o[12]; };
struct Aps5LibcBoucle { std::uint32_t debut, fin, bloc, extra; };
struct Aps5LibcProfil { const char* nom; const Aps5LibcSig* sigs; std::size_t nsigs; const Aps5LibcBoucle* boucles; std::size_t nboucles; };
static const Aps5LibcSig kSigV1[] = {
    {0x13950, 10, {0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xf8, 0x48, 0x01, 0xd0}},
    {0x13a54, 7, {0x48, 0x89, 0xd1, 0x48, 0xc1, 0xe9, 0x08}},
    {0x13ad5, 4, {0xc5, 0xf9, 0x7f, 0x07}},
    {0x13b43, 7, {0x48, 0x81, 0xc7, 0x00, 0x01, 0x00, 0x00}},
    {0x13c62, 4, {0xc5, 0xf9, 0xe7, 0x07}},
    {0x13db1, 4, {0xc5, 0xf9, 0xe7, 0x07}},
    {0x203e0, 10, {0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xf8, 0x48, 0x01, 0xd0}},
    {0x2045e, 7, {0x48, 0x89, 0xd1, 0x48, 0xc1, 0xe9, 0x06}},
    {0x20470, 4, {0xc5, 0xf9, 0x7f, 0x07}},
    {0x204ad, 11, {0x48, 0x89, 0xd1, 0x48, 0xc1, 0xe9, 0x04, 0xc5, 0xf9, 0xe7, 0x07}},
};
static const Aps5LibcBoucle kBclV1[] = {
    {0x13ad5, 0x13b3c, 0x100, 0x0},
    {0x13c62, 0x13cc9, 0x100, 0x0},
    {0x13db1, 0x13e18, 0x100, 0x0},
    {0x20470, 0x20483, 0x40, 0x0},
    {0x204b4, 0x204b5, 0x10, 0x0},
};
static const Aps5LibcSig kSigV2[] = {
    {0x13c00, 10, {0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xf8, 0x48, 0x01, 0xd0}},
    {0x13d77, 7, {0x48, 0x89, 0xd1, 0x48, 0xc1, 0xe9, 0x08}},
    {0x13dba, 4, {0xc5, 0xfe, 0x7f, 0x07}},
    {0x13ded, 9, {0x48, 0x81, 0xc7, 0x00, 0x01, 0x00, 0x00, 0xe2, 0x8a}},
    {0x13f26, 11, {0x48, 0x8d, 0x8a, 0x00, 0xf0, 0xff, 0xff, 0x48, 0xc1, 0xe9, 0x08}},
    {0x13fb0, 4, {0xc5, 0xfa, 0x7f, 0x07}},
    {0x14017, 7, {0x48, 0x81, 0xc7, 0x00, 0x01, 0x00, 0x00}},
    {0x14028, 7, {0x48, 0xc7, 0xc1, 0x10, 0x00, 0x00, 0x00}},
    {0x140fb, 4, {0x48, 0xc1, 0xe9, 0x07}},
    {0x14142, 4, {0xc5, 0xf9, 0xe7, 0x07}},
    {0x14193, 4, {0xc5, 0xfd, 0xe7, 0x07}},
    {0x14224, 8, {0x48, 0xc1, 0xe9, 0x08, 0xc5, 0xfe, 0x6f, 0x06}},
    {0x1425b, 4, {0xc5, 0xfd, 0xe7, 0x07}},
    {0x20710, 10, {0x55, 0x48, 0x89, 0xe5, 0x48, 0x89, 0xf8, 0x48, 0x01, 0xd0}},
    {0x2078e, 7, {0x48, 0x89, 0xd1, 0x48, 0xc1, 0xe9, 0x06}},
    {0x207a0, 4, {0xc5, 0xf9, 0x7f, 0x07}},
    {0x207dd, 11, {0x48, 0x89, 0xd1, 0x48, 0xc1, 0xe9, 0x04, 0xc5, 0xf9, 0xe7, 0x07}},
};
static const Aps5LibcBoucle kBclV2[] = {
    {0x13dba, 0x13ded, 0x100, 0x0},
    {0x13fb0, 0x14017, 0x100, 0x1000},
    {0x14069, 0x1409c, 0x100, 0x0},
    {0x14142, 0x14169, 0x80, 0x0},
    {0x14193, 0x141a6, 0x80, 0x0},
    {0x1425b, 0x1428e, 0x100, 0x0},
    {0x207a0, 0x207b3, 0x40, 0x0},
    {0x207e4, 0x207e5, 0x10, 0x0},
};
static const Aps5LibcProfil kLibcProfils[] = {
    {"v1 (donnees 21/11)", kSigV1, sizeof(kSigV1) / sizeof(kSigV1[0]), kBclV1, sizeof(kBclV1) / sizeof(kBclV1[0])},
    {"v2 (test-107 05/12)", kSigV2, sizeof(kSigV2) / sizeof(kSigV2[0]), kBclV2, sizeof(kBclV2) / sizeof(kBclV2[0])},
};

static std::atomic<int> g_libc_profil{-1};

static bool Aps5LibcVerifie(std::uint64_t m, const Aps5LibcProfil& p) {
    for (std::size_t i = 0; i < p.nsigs; i++) {
        if (std::memcmp(reinterpret_cast<const void*>(m + p.sigs[i].off), p.sigs[i].o, p.sigs[i].n) != 0) return false;
    }
    return true;
}

static std::uint64_t Aps5GuestLibcBase(std::uint64_t rip) {
    static std::atomic<std::uint64_t> base{0};   // 0 = inconnu, 1 = absente/differente
    static std::atomic<std::uint32_t> essais{0};
    const std::uint64_t b = base.load(std::memory_order_acquire);
    if (b != 0) return b == 1 ? 0 : b;
    if ((essais.fetch_add(1, std::memory_order_relaxed) & 255) != 0) return 0;
    const int nprof = static_cast<int>(sizeof(kLibcProfils) / sizeof(kLibcProfils[0]));
    auto cherche = [&](std::uint64_t m) -> int {
        for (int k = 0; k < nprof; k++) if (Aps5LibcVerifie(m, kLibcProfils[k])) return k;
        return -1;
    };
    HMODULE mod = GetModuleHandleW(L"libc.prx.guest.prx");
    int k = -1;
    if (mod == nullptr) {
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(static_cast<std::uintptr_t>(rip)), &mod) || mod == nullptr) return 0;
        MEMORY_BASIC_INFORMATION mbi{};
        const auto m = reinterpret_cast<std::uint64_t>(mod);
        if (VirtualQuery(reinterpret_cast<LPCVOID>(m + 0x20800), &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT ||
            reinterpret_cast<std::uint64_t>(mbi.AllocationBase) != m) return 0;
        k = cherche(m);
        if (k < 0) return 0;   // autre module : on reessaiera
    } else {
        k = cherche(reinterpret_cast<std::uint64_t>(mod));
        if (k < 0) {
            base.store(1, std::memory_order_release);
            std::fprintf(stderr, "[fault-overwrite] libc invitee differente : copies SIMD non reconnues\n"); std::fflush(stderr);
            return 0;
        }
    }
    g_libc_profil.store(k, std::memory_order_relaxed);
    base.store(reinterpret_cast<std::uint64_t>(mod), std::memory_order_release);
    std::fprintf(stderr, "[fault-overwrite] libc invitee reconnue %s base=%llx\n", kLibcProfils[k].nom,
                 static_cast<unsigned long long>(reinterpret_cast<std::uint64_t>(mod)));
    std::fflush(stderr);
    return reinterpret_cast<std::uint64_t>(mod);
}

static bool Aps5SimdOverwrite(const CONTEXT& ctx, std::uint64_t fault) {
    const std::uint64_t page = fault & ~0xFFFull;
    if (fault != page) return false;   // pas la premiere ecriture dans la page
    const std::uint64_t base = Aps5GuestLibcBase(ctx.Rip);
    if (base == 0 || ctx.Rip < base) return false;
    const int k = g_libc_profil.load(std::memory_order_relaxed);
    if (k < 0) return false;
    const auto& p = kLibcProfils[k];
    const std::uint64_t off = ctx.Rip - base;
    const Aps5LibcBoucle* bc = nullptr;
    for (std::size_t i = 0; i < p.nboucles; i++) {
        if (off >= p.boucles[i].debut && off < p.boucles[i].fin) { bc = &p.boucles[i]; break; }
    }
    if (bc == nullptr) return false;
    if (ctx.Rcx == 0 || ctx.Rcx > (1ull << 36) || (ctx.Rdi & 0xF) != 0) return false;
    if (fault < ctx.Rdi || fault >= ctx.Rdi + bc->bloc) return false;   // l'ecriture fautive est dans le bloc courant
    return ctx.Rdi + ctx.Rcx * bc->bloc + bc->extra >= page + 0x1000;
}

static bool Aps5PageOverwritten(const CONTEXT& ctx, std::uint64_t fault) {
    static const bool on = [] { const char* v = std::getenv("ARCHSTONE_FAULT_OVERWRITE"); return v != nullptr && v[0] == '1'; }();
    if (!on) return false;
    if (Aps5SimdOverwrite(ctx, fault)) {
        static std::atomic<std::uint64_t> simd{0};
        const auto n = simd.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0 && n >= 64) { std::fprintf(stderr, "[fault-overwrite] simd_servies=%llu\n", static_cast<unsigned long long>(n)); std::fflush(stderr); }
        return true;
    }
    if ((ctx.EFlags & 0x400) != 0) return false;
    const auto* ip = reinterpret_cast<const unsigned char*>(ctx.Rip);
    int i = 0;
    if (ip[i] != 0xF3) return false;
    i++;
    std::uint64_t size = 4;
    if (ip[i] == 0x66) { size = 2; i++; }
    if ((ip[i] & 0xF8) == 0x48) { if (ip[i] & 0x08) size = 8; i++; }
    if (ip[i] == 0xAA || ip[i] == 0xA4) size = 1;
    else if (ip[i] != 0xAB && ip[i] != 0xA5) return false;
    const std::uint64_t page = fault & ~0xFFFull;
    const std::uint64_t end  = ctx.Rdi + ctx.Rcx * size;
    const bool ok = ctx.Rdi <= page && end >= page + 0x1000 && fault >= ctx.Rdi;
    static std::atomic<std::uint64_t> servies{0}, refus{0};
    const auto n = (ok ? servies : refus).fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0 && n >= 64) { std::fprintf(stderr, "[fault-overwrite] %s=%llu\n", ok ? "servies" : "trop_court", static_cast<unsigned long long>(n)); std::fflush(stderr); }
    return ok;
}

// [invlect-rip] (Claude 20/12) : QUI ecrit dans une page que la carte a ecrite (fautes inv_lecture, ~1,5-2 ms
// d'attente de relecture chacune) ? ARCHSTONE_INVLECT_RIP=1 ; 0/absent = inerte. Faults.cpp retient la RIP fautive et
// l'adresse de retour [RBP+8] (cadres RBP du code invite) ; bufferCache.cpp appelle Aps5NoteInvLect quand la page est
// ecrite par la carte. Table de 64 couples (rip, retour), chaque couple imprime a 1, 2, 4, 8 ... occurrences.
static thread_local std::uint64_t t_wf_rip = 0;
static thread_local std::uint64_t t_wf_ret = 0;
static bool Aps5InvLectOn() {
    static const bool on = [] { const char* v = std::getenv("ARCHSTONE_INVLECT_RIP"); return v != nullptr && v[0] == '1'; }();
    return on;
}
static void Aps5InvLectFrame(std::uint64_t a, char* out, std::size_t size) {
    HMODULE mod = nullptr;
    char    name[MAX_PATH] = "?";
    if (a != 0 && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     reinterpret_cast<LPCSTR>(a), &mod) && mod != nullptr) {
        GetModuleFileNameA(mod, name, sizeof(name));
    }
    const char* base = std::strrchr(name, '\\');
    std::snprintf(out, size, "%s+0x%llx", base != nullptr ? base + 1 : name,
                  static_cast<unsigned long long>(mod != nullptr ? a - reinterpret_cast<std::uint64_t>(mod) : a));
}
extern "C" void Aps5NoteInvLect(std::uint64_t addr) {
    if (!Aps5InvLectOn() || t_wf_rip == 0) return;
    static std::atomic<std::uint64_t> rips[64], rets[64], counts[64];
    static std::atomic<std::uint64_t> total{0}, deborde{0};
    const std::uint64_t rip = t_wf_rip, ret = t_wf_ret;
    const std::uint64_t tot = total.fetch_add(1, std::memory_order_relaxed) + 1;
    for (int i = 0; i < 64; i++) {
        std::uint64_t cur = rips[i].load(std::memory_order_acquire);
        if (cur == 0) {
            std::uint64_t zero = 0;
            if (rips[i].compare_exchange_strong(zero, rip, std::memory_order_acq_rel)) { rets[i].store(ret, std::memory_order_release); cur = rip; }
            else cur = zero;
        }
        if (cur != rip || rets[i].load(std::memory_order_acquire) != ret) continue;
        const std::uint64_t n = counts[i].fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0 && (n >= 4 || n == 1)) {
            char a[160], b[160];
            Aps5InvLectFrame(rip, a, sizeof(a));
            Aps5InvLectFrame(ret, b, sizeof(b));
            const auto* ip = reinterpret_cast<const unsigned char*>(rip);
            std::fprintf(stderr, "[invlect-rip] #%d n=%llu total=%llu rip=%s retour=%s adresse=%llx octets=%02x %02x %02x %02x %02x %02x %02x %02x\n", i,
                         static_cast<unsigned long long>(n), static_cast<unsigned long long>(tot), a, b, static_cast<unsigned long long>(addr),
                         ip[0], ip[1], ip[2], ip[3], ip[4], ip[5], ip[6], ip[7]);
            std::fflush(stderr);
        }
        return;
    }
    const auto d = deborde.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((d & (d - 1)) == 0 && d >= 64) { std::fprintf(stderr, "[invlect-rip] table pleine, hors table=%llu total=%llu\n", static_cast<unsigned long long>(d), static_cast<unsigned long long>(tot)); std::fflush(stderr); }
}
static void Aps5InvLectSetRip(const CONTEXT& ctx) {
    if (!Aps5InvLectOn()) return;
    t_wf_rip = ctx.Rip;
    t_wf_ret = 0;
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    const std::uint64_t slot = ctx.Rbp + 8;
    if (slot >= lo && slot + 8 <= hi) {
        t_wf_ret = *reinterpret_cast<const std::uint64_t*>(slot);
    } else {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(slot), &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) != 0 && (mbi.Protect & PAGE_GUARD) == 0 &&
            slot + 8 <= reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + mbi.RegionSize) {
            t_wf_ret = *reinterpret_cast<const std::uint64_t*>(slot);
        }
    }
}

bool HandleHostFault(void* exceptionPointers) {
    APS5_FT_SCOPE(10, 11, 0);   // [frame-trace] faute geree
    auto* exception = static_cast<EXCEPTION_POINTERS*>(exceptionPointers);
    if (exception == nullptr || exception->ExceptionRecord == nullptr || exception->ContextRecord == nullptr) return false;
    const auto& record = *exception->ExceptionRecord;
    const bool guardPage = record.ExceptionCode == STATUS_GUARD_PAGE_VIOLATION;
    if ((record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION && !guardPage) || record.NumberParameters < 2) return false;
    const auto access = record.ExceptionInformation[0] == 8 ? GpuAccess::Execute : record.ExceptionInformation[0] == 1 ? GpuAccess::Write : GpuAccess::Read;
    if (!guardPage && Common::ResumeGuardedCopy(exception->ContextRecord)) return true;
    const DWORD lastError = GetLastError();
    if (Aps5FrameTrace::EnCapture()) {   // [relecture] diagnostic, seulement pendant un enregistrement : adresse lue, code du jeu, octets
        const std::uint64_t rip = exception->ContextRecord->Rip;
        APS5_FT_E(70, static_cast<std::uint64_t>(record.ExceptionInformation[1]) | (static_cast<std::uint64_t>(record.ExceptionInformation[0] & 0xfu) << 60u));
        APS5_FT_E(71, rip - reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr)));
        if (access != GpuAccess::Execute) APS5_FT_E(72, *reinterpret_cast<const std::uint64_t*>(rip));
    }
    const bool measure = Aps5FaultTimingOn();
    const std::uint64_t t0 = measure ? Aps5SteadyUs() : 0;
    // [label-emu] (Claude, 06/12) : le thunk d'import genere lit une etiquette apres l'appel hote : `mov eax, [r10]`
    // (41 8b 02). Sur une page protegee parce que le GPU a ecrit AILLEURS dans la page, la faute relisait toute la page
    // depuis la carte (~6 ms, site 26). Si ces 4 octets ne sont pas sales cote GPU, on emule l'instruction depuis le
    // backing (eax = valeur, rip += 3). APS5_LABEL_EMU=1 ; 0/absent = inerte.
    if (access == GpuAccess::Read) {
        static const bool labelEmu = [] { const char* v = std::getenv("APS5_LABEL_EMU"); return v != nullptr && v[0] == '1'; }();
        auto& ctx = *exception->ContextRecord;
        const auto fault = static_cast<std::uint64_t>(record.ExceptionInformation[1]);
        const auto* ip = reinterpret_cast<const unsigned char*>(ctx.Rip);
        if (labelEmu && !guardPage && ip[0] == 0x41 && ip[1] == 0x8b && ip[2] == 0x02 && ctx.R10 == fault) {
            std::uint32_t value = 0;
            if (Libs::LibKernel::Memory::TryReadLabelBacking(fault, &value, sizeof(value))) {
                ctx.Rax = value;   // mov r32 : les 32 bits hauts a zero
                ctx.Rip += 3;
                SetLastError(lastError);
                static std::atomic<std::uint64_t> served{0};
                const auto n = served.fetch_add(1, std::memory_order_relaxed) + 1;
                if ((n & (n - 1)) == 0 && n >= 16) { std::fprintf(stderr, "[label-emu] servies=%llu\n", static_cast<unsigned long long>(n)); std::fflush(stderr); }
                return true;
            }
        }
    }
    // [vis-allones] (Claude 20/12, piste N4) : les deux lectures A2 du jeu (DSRemake.exe+0xAE8C20 `mov rsi,[r15]`
    // 49 8b 37 ; +0xAEA270 `mov r9,[r11]` 4d 8b 0b) parcourent des masques de visibilite par vue, bornes par le
    // nombre d'objets (mot16 [rdi+0x64]). Si la page attend une ecriture de la carte, on rend un mot plein (~0 =
    // tout visible) au lieu d'attendre la relecture (~5-6 ms) : aucun objet ne peut disparaitre, il y a seulement plus
    // de draws. ARCHSTONE_VIS_ALLONES=1 ; 0/absent = inerte. Compteur [vis-allones] aux puissances de 2.
    if (access == GpuAccess::Read && !guardPage) {
        // Levier en direct : ARCHSTONE_VIS_ALLONES=1 au lancement, ou %LOCALAPPDATA%\Archstone\visall.txt (0/1) relu
        // au plus une fois par seconde (le fichier, s'il existe, prime). Journal [vis-allones] etat= a chaque changement.
        static std::atomic<int> visState{ [] { const char* v = std::getenv("ARCHSTONE_VIS_ALLONES"); return (v != nullptr && v[0] == '1') ? 1 : 0; }() };
        {
            static const std::uint64_t exeBase = reinterpret_cast<std::uint64_t>(GetModuleHandleW(L"DSRemake.exe"));
            auto& ctx = *exception->ContextRecord;
            const auto fault = static_cast<std::uint64_t>(record.ExceptionInformation[1]);
            const auto* ip = reinterpret_cast<const unsigned char*>(ctx.Rip);
            const std::uint64_t off = ctx.Rip - exeBase;
            DWORD64* dst = nullptr;
            if (off == 0xAE8C20ull && ip[0] == 0x49 && ip[1] == 0x8b && ip[2] == 0x37 && ctx.R15 == fault) dst = &ctx.Rsi;
            else if (off == 0xAEA270ull && ip[0] == 0x4d && ip[1] == 0x8b && ip[2] == 0x0b && ctx.R11 == fault) dst = &ctx.R9;
            if (dst != nullptr) {
            static std::atomic<std::uint64_t> visNext{0};
            const std::uint64_t nowMs = GetTickCount64();
            std::uint64_t due = visNext.load(std::memory_order_relaxed);
            if (nowMs >= due && visNext.compare_exchange_strong(due, nowMs + 1000)) {
                char path[MAX_PATH] = {};
                const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", path, MAX_PATH);
                if (n > 0 && n < MAX_PATH - 32) {
                    std::strcat(path, "\\Archstone\\visall.txt");
                    if (FILE* f = std::fopen(path, "rb")) {
                        const int c = std::fgetc(f);
                        std::fclose(f);
                        const int want = (c == '1') ? 1 : 0;
                        if (visState.exchange(want) != want) { std::fprintf(stderr, "[vis-allones] etat=%d\n", want); std::fflush(stderr); }
                    }
                }
            }
            }
            if (dst != nullptr && visState.load(std::memory_order_relaxed) != 0 && Libs::LibKernel::Memory::MayFaultOnGpuRead(fault, 8)) {
                *dst = ~static_cast<DWORD64>(0);
                ctx.Rip += 3;
                SetLastError(lastError);
                static std::atomic<std::uint64_t> served{0};
                const auto n = served.fetch_add(1, std::memory_order_relaxed) + 1;
                if ((n & (n - 1)) == 0 && n >= 16) { std::fprintf(stderr, "[vis-allones] servies=%llu site=%llx\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(off)); std::fflush(stderr); }
                return true;
            }
        }
    }
    if (access == GpuAccess::Read) Aps5NoteReadRip(static_cast<std::uint64_t>(exception->ContextRecord->Rip), static_cast<std::uint64_t>(record.ExceptionInformation[1]));
    if (access == GpuAccess::Read) Aps5SetFaultRip(static_cast<std::uint64_t>(exception->ContextRecord->Rip));   // [s26] levier APS5_S26_TRACE
    if (access == GpuAccess::Read) Aps5A1NoteGuestRead(static_cast<std::uint64_t>(record.ExceptionInformation[1]), static_cast<std::uint64_t>(exception->ContextRecord->Rip));   // [a1-trace]
    const bool overwrite = access == GpuAccess::Write && !guardPage &&
                           Aps5PageOverwritten(*exception->ContextRecord, static_cast<std::uint64_t>(record.ExceptionInformation[1]));
    if (overwrite) Aps5SetFaultOverwrite(1);
    if (access == GpuAccess::Write && !guardPage) Aps5InvLectSetRip(*exception->ContextRecord);   // [invlect-rip]
    const bool handled = ResolveFault(*exception->ContextRecord, access, static_cast<std::uint64_t>(record.ExceptionInformation[1]), static_cast<std::uint64_t>(exception->ContextRecord->Rip));
    if (access == GpuAccess::Write) t_wf_rip = 0;   // [invlect-rip]
    if (overwrite) Aps5SetFaultOverwrite(0);
    if (measure) {
        g_aps5_fault_us.fetch_add(Aps5SteadyUs() - t0, std::memory_order_relaxed);
        if (guardPage) {
            g_aps5_fault_guard.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_aps5_fault_av.fetch_add(1, std::memory_order_relaxed);
        }
        if (!handled) { g_aps5_fault_unhandled.fetch_add(1, std::memory_order_relaxed); }
    }
    if (handled && guardPage) RearmGuardPage(static_cast<std::uintptr_t>(record.ExceptionInformation[1]));
    SetLastError(lastError);
    return handled;
}

extern "C" std::uint64_t Aps5FaultStat(int what) {
    switch (what) {
        case 0: return g_aps5_fault_av.load(std::memory_order_relaxed);
        case 1: return g_aps5_fault_guard.load(std::memory_order_relaxed);
        case 2: return g_aps5_fault_unhandled.load(std::memory_order_relaxed);
        case 3: return g_aps5_fault_us.load(std::memory_order_relaxed);
        default: return 0;
    }
}

void InstallFaultChain() {
    GuestArena::GuestArenaSetHostWritePreparer_nid_no_patch(&PrepareHostWrite);
    GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(&HandleHostFault);
}

void RemoveFaultChain() {
    GuestArena::GuestArenaSetGpuFaultHandler_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetHostWritePreparer_nid_no_patch(nullptr);
}
#else
bool HandleHostFault(int signal, siginfo_t* info, void* native) {
    if ((signal != SIGSEGV && signal != SIGBUS) || info == nullptr || native == nullptr) return false;
    auto& context = *static_cast<ucontext_t*>(native);
    return ResolveFault(context, DecodeAccess(context), reinterpret_cast<std::uint64_t>(info->si_addr), static_cast<std::uint64_t>(context.uc_mcontext.gregs[REG_RIP]));
}

void InstallFaultChain() {
    GuestArena::GuestArenaSetHostWriteHold_nid_no_patch(&Libs::LibKernel::Memory::Shim::HoldHostWrite, &Libs::LibKernel::Memory::Shim::ReleaseHostWrite);
    GuestArena::GuestArenaSetHostWritePreparer_nid_no_patch(&PrepareHostWrite);
    GuestWriteWatch::GuestWriteWatchSetGpuFaultHandler_nid_no_patch(&HandleHostFault);
}

void RemoveFaultChain() {
    GuestWriteWatch::GuestWriteWatchSetGpuFaultHandler_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetHostWritePreparer_nid_no_patch(nullptr);
    GuestArena::GuestArenaSetHostWriteHold_nid_no_patch(nullptr, nullptr);
}
#endif

}
