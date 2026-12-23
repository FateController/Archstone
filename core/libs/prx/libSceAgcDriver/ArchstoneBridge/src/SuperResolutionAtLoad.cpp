// SuperResolutionAtLoad.cpp - portage de ArchGPU loader/demonsSoulsSuperResolution.cpp (Arch, GPL-2, InoriRus ;
// ref-65433d2) : le chemin PS5 Pro du jeu. Le constructeur du renderer de Demon's Souls 01.007.000 fait
// `if (IsTrinity()) mSuperResolution = new SuperResolution` (eboot+0x9e4b33). On remplace l'appel (5 o) par
// `mov al, 1 ; nop dword [rax]` : le renderer cree son objet SuperResolution, et rien d'autre de la PS5 Pro
// (shaders, memoire, reglages restent ceux de la PS5). Le mode Performance demande ensuite le mode d'affichage 5
// (rendu 2688x1512 puis PSSR au lieu du TAA) grace a la copie de RenderConfig_PS5_Perf.txt servie par libkernel
// (r_Wants4K = WantsTrinity, meme levier). Le PSSR arrive dans notre renderPssr.cpp, qui le confie a DLSS ou FSR
// (ARCH_TRINITY=1, ARCH_PSSR_UPSCALER=dlss|fsr, ARCH_DLSS_FOLDER).
//
// Levier APS5_SUPER_RES_LOAD=1 (absent ou autre = code du jeu intact). Pose au chargement du PRX, avant tout fil
// invite. Octets verifies contre le motif de Arch avant d'ecrire ; sinon refus et rien ne change.
// Version Claude (05/12) : site verifie sur test-107\DSRemake.exe (unique occurrence du motif dans .elf0).

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr size_t kExeOffset = 0x10000;     // RVA exe = RVA eboot + 0x10000 (.elf0)
constexpr size_t kSite      = 0x9e4b33;    // 01.007.000
// Motif de Arch (CreateCheck) : l'appel, son test, l'allocation de 0x88 o et l'appel du constructeur.
constexpr int kPattern[] = {0xe8, -1, -1, -1, -1, 0x84, 0xc0, 0x74, -1, 0xbf, 0x88, 0x00, 0x00, 0x00,
                            0xe8, -1, -1, -1, -1, 0x48, 0x89, 0xc7, 0x49, 0x89, 0xc7, 0xe8};
constexpr unsigned char kTaken[5] = {0xb0, 0x01, 0x0f, 0x1f, 0x00};   // mov al, 1 ; nop dword [rax]

int g_active = 0;

void Refuse(const char* why) {
    std::fprintf(stderr, "[super-res] refuse : %s, code du jeu intact\n", why);
    std::fflush(stderr);
}

void Install() {
    const char* text = std::getenv("APS5_SUPER_RES_LOAD");
    if (text == nullptr || std::atoi(text) != 1) { return; }   // inerte

    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return Refuse("en-tete DOS"); }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return Refuse("en-tete NT"); }
    size_t elf0Va = 0, elf0Size = 0;
    auto*  sec    = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (std::memcmp(sec[i].Name, ".elf0", 6) == 0) {
            elf0Va   = sec[i].VirtualAddress;
            elf0Size = sec[i].Misc.VirtualSize;
            break;
        }
    }
    if (elf0Va != kExeOffset || elf0Size < kSite + sizeof(kPattern) / sizeof(kPattern[0])) {
        return Refuse("section .elf0 inattendue");
    }
    unsigned char* site = base + kExeOffset + kSite;
    for (size_t i = 0; i < sizeof(kPattern) / sizeof(kPattern[0]); i++) {
        if (kPattern[i] >= 0 && site[i] != static_cast<unsigned char>(kPattern[i])) {
            return Refuse("octets differents du motif de Arch (pas le build 01.007.000)");
        }
    }
    DWORD old = 0;
    if (::VirtualProtect(site, sizeof(kTaken), PAGE_EXECUTE_READWRITE, &old) == 0) { return Refuse("VirtualProtect"); }
    std::memcpy(site, kTaken, sizeof(kTaken));
    ::VirtualProtect(site, sizeof(kTaken), old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), site, sizeof(kTaken));
    g_active = 1;
    std::fprintf(stderr,
                 "[super-res] pose : le renderer cree son objet SuperResolution (exe+0x%llx), le mode Performance "
                 "demandera le mode d'affichage 5 (PSSR -> notre upscaler)\n",
                 static_cast<unsigned long long>(kExeOffset + kSite));
    std::fflush(stderr);
}

struct SuperResolutionAtLoad {
    SuperResolutionAtLoad() { Install(); }
};
[[maybe_unused]] SuperResolutionAtLoad g_superResolutionAtLoad;

} // namespace

extern "C" int Aps5SuperResActive() {
    return g_active;
}
