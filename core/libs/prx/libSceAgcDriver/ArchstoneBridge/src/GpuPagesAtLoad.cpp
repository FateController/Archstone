// GpuPagesAtLoad.cpp - portage de ArchGPU loader/demonsSoulsGpuPages.cpp (ARCH_GPU_BUFFER_PAGES, actif par defaut
// chez Arch) : les deux allocations de CBuffer du jeu et le bloc du render-context recoivent un debut aligne sur
// 4 Kio et une taille arrondie a 4 Kio, pour qu'aucun autre objet ne partage leur derniere page protegee
// (faux partage CPU/GPU des pages suivies -> fautes, relectures, attentes de fence).
//
// Version Claude (05/12) : memes builds audites que Arch (01.007.000 et 01.005.000, RVA de l'eboot ; notre exe =
// RVA + 0x10000), memes empreintes FNV-1a des fonctions (create, destroy, deferred free, constructeur du
// render-context, wrapper ; l'allocateur et le desallocateur sont exclus : notre relinker y remplace les lectures
// FS autrement que Arch), memes 3 sites d'appel verifies (E8 vers l'allocateur ou le wrapper).
// Pont SANS compteurs (ceux de Arch ecrivent dans une page RW ; ici le pont vit dans la fin de .elf0, RX) :
//   test rdi,rdi ; jz go ; cmp edx,0x1000 ; jae a ; mov edx,0x1000 ; a: add rdi,0xfff ; and rdi,-0x1000 ;
//   go: jmp <allocateur | wrapper>
// Les ponts sont ecrits dans les 0x100 derniers octets de .elf0, au-dela de la fin du segment ELF (zone remplie
// de zeros par le chargeur, jamais utilisee par le jeu : verifiee nulle avant ecriture), a portee rel32 des sites.
//
// Pose UNIQUEMENT au chargement du PRX (avant toute execution du code invite).
// Levier : APS5_GPU_PAGES_LOAD = 1 pour poser ; 0/absent = inerte (DEFAUT), aucune lecture, aucun journal.

#include <windows.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct Function {
    uint64_t rva, size, hash;
};
struct Build {
    const char*             version;
    uint64_t                allocate_rva;
    std::array<uint64_t, 2> sites;
    uint64_t                context_site, context_target;
    std::array<Function, 5> audited;   // allocateur et desallocateur exclus (lectures FS du relinker)
};
constexpr uint64_t kExeOffset = 0x10000;   // RVA exe = RVA eboot + 0x10000 (.elf0)

constexpr std::array<Build, 2> kBuilds {{
    {"01.007.000", 0x7f9cf0, {0x909509, 0x909537}, 0x903d2d, 0x80a510,
     {{
         {0x909460, 990, 0x551381ceb6002115ull},   // create : taille logique et les deux appels
         {0x909410, 74, 0x0310824bfaa60e06ull},    // destroy : ne passe que la base
         {0x903460, 361, 0x380005cc9ab9ca19ull},   // deferred free : garde cette base
         {0x903bb0, 923, 0x6c9f9b4d877a80d5ull},   // constructeur complet du render-context
         {0x80a510, 10, 0xd175875203953d78ull},    // wrapper
     }}},
    {"01.005.000", 0x7df290, {0x8ed949, 0x8ed977}, 0x8e832d, 0x7efa90,
     {{
         {0x8ed8a0, 971, 0x3416fcc8f8da37a1ull},
         {0x8ed850, 68, 0x4439dc74f79ca146ull},
         {0x8e7a70, 361, 0x177bf12faf349de4ull},
         {0x8e81c0, 965, 0xc8e44e36fdd2385bull},
         {0x7efa90, 10, 0x5061864aea21c198ull},
     }}},
}};

uint64_t Fingerprint(const unsigned char* bytes, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) { hash = (hash ^ bytes[i]) * 0x100000001b3ull; }
    return hash;
}

int64_t Rel32Target(const unsigned char* call) {   // cible d'un E8 rel32, relative a l'adresse du call
    int32_t d = 0;
    std::memcpy(&d, call + 1, 4);
    return 5 + static_cast<int64_t>(d);
}

// Pont de 47 octets : test rdi,rdi ; jz go ; cmp edx,0x1000 ; jae a ; mov edx,0x1000 ;
// a: add rdi,0xfff ; and rdi,-0x1000 ; go: jmp rel32 <cible>
constexpr unsigned char kBridge[] = {
    0x48, 0x85, 0xFF,                           // +0x00 test rdi, rdi
    0x74, 0x1D,                                 // +0x03 jz +0x1d -> +0x22 (go)
    0x81, 0xFA, 0x00, 0x10, 0x00, 0x00,         // +0x05 cmp edx, 0x1000
    0x73, 0x05,                                 // +0x0b jae +5 -> +0x12
    0xBA, 0x00, 0x10, 0x00, 0x00,               // +0x0d mov edx, 0x1000
    0x48, 0x81, 0xC7, 0xFF, 0x0F, 0x00, 0x00,   // +0x12 add rdi, 0xfff
    0x48, 0x81, 0xE7, 0x00, 0xF0, 0xFF, 0xFF,   // +0x19 and rdi, -0x1000
    0x90,                                       // +0x20 nop
    0x90,                                       // +0x21 nop
    0xE9, 0x00, 0x00, 0x00, 0x00,               // +0x22 jmp rel32 (ecrit a la pose)
};
constexpr size_t kBridgeJmpAt = 0x22;
constexpr size_t kBridgeSlot  = 0x40;   // pont A a +0x00, pont B (render-context) a +0x40

void Refuse(const char* why) {
    std::fprintf(stderr, "[gpu-pages] refuse : %s, code du jeu intact\n", why);
    std::fflush(stderr);
}

void Install() {
    const char* text = std::getenv("APS5_GPU_PAGES_LOAD");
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
    if (elf0Va != kExeOffset || elf0Size < 0x100000) { return Refuse("section .elf0 inattendue"); }

    const Build* build = nullptr;
    for (const auto& b: kBuilds) {
        bool ok = true;
        for (const auto& f: b.audited) {
            ok = ok && kExeOffset + f.rva + f.size <= elf0Va + elf0Size &&
                 Fingerprint(base + kExeOffset + f.rva, f.size) == f.hash;
        }
        if (ok) {
            build = &b;
            break;
        }
    }
    if (build == nullptr) { return Refuse("aucun build audite (01.005.000 / 01.007.000) reconnu"); }

    // Les 3 sites : E8 vers l'allocateur (CBuffer) ou vers le wrapper (render-context).
    unsigned char* sites[3]   = {base + kExeOffset + build->sites[0], base + kExeOffset + build->sites[1],
                                 base + kExeOffset + build->context_site};
    unsigned char* targets[3] = {base + kExeOffset + build->allocate_rva, base + kExeOffset + build->allocate_rva,
                                 base + kExeOffset + build->context_target};
    for (int i = 0; i < 3; i++) {
        if (sites[i][0] != 0xE8 || sites[i] + Rel32Target(sites[i]) != targets[i]) { return Refuse("site d'appel inattendu"); }
    }

    // Ponts dans les 0x100 derniers octets de .elf0 (zeros au-dela du segment ELF), verifies nuls.
    unsigned char* cave = base + elf0Va + elf0Size - 0x100;
    for (size_t i = 0; i < 0x100; i++) {
        if (cave[i] != 0) { return Refuse("fin de .elf0 non nulle"); }
    }

    unsigned char image[0x80] = {};
    std::memset(image, 0xCC, sizeof(image));
    std::memcpy(image, kBridge, sizeof(kBridge));
    std::memcpy(image + kBridgeSlot, kBridge, sizeof(kBridge));
    auto writeRel = [&](size_t at, unsigned char* target) {
        const int64_t d = target - (cave + at + 5);
        if (d < INT32_MIN || d > INT32_MAX) { return false; }
        const int32_t d32 = static_cast<int32_t>(d);
        std::memcpy(image + at + 1, &d32, 4);
        return true;
    };
    if (!writeRel(kBridgeJmpAt, targets[0]) || !writeRel(kBridgeSlot + kBridgeJmpAt, targets[2])) {
        return Refuse("pont hors de portee rel32");
    }
    unsigned char calls[3][5] = {};
    for (int i = 0; i < 3; i++) {
        unsigned char* bridge = cave + (i == 2 ? kBridgeSlot : 0);
        const int64_t  d      = bridge - (sites[i] + 5);
        if (d < INT32_MIN || d > INT32_MAX) { return Refuse("site hors de portee rel32"); }
        const int32_t d32 = static_cast<int32_t>(d);
        calls[i][0]       = 0xE8;
        std::memcpy(calls[i] + 1, &d32, 4);
    }

    DWORD old = 0;
    if (::VirtualProtect(cave, 0x100, PAGE_EXECUTE_READWRITE, &old) == 0) { return Refuse("VirtualProtect ponts"); }
    std::memcpy(cave, image, sizeof(image));
    ::VirtualProtect(cave, 0x100, old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), cave, sizeof(image));
    for (int i = 0; i < 3; i++) {
        DWORD o = 0;
        if (::VirtualProtect(sites[i], 5, PAGE_EXECUTE_READWRITE, &o) == 0) {
            // Les sites deja poses restent coherents (pont valide) ; on arrete la.
            return Refuse("VirtualProtect site");
        }
        std::memcpy(sites[i], calls[i], 5);
        ::VirtualProtect(sites[i], 5, o, &o);
        ::FlushInstructionCache(::GetCurrentProcess(), sites[i], 5);
    }
    std::fprintf(stderr,
                 "[gpu-pages] pose build %s : 3 appels (CBuffer exe+0x%llx, +0x%llx, render-context +0x%llx), ponts a "
                 ".elf0 fin-0x100 (pages de 4096 o)\n",
                 build->version, static_cast<unsigned long long>(kExeOffset + build->sites[0]),
                 static_cast<unsigned long long>(kExeOffset + build->sites[1]),
                 static_cast<unsigned long long>(kExeOffset + build->context_site));
    std::fflush(stderr);
}

struct GpuPagesAtLoad {
    GpuPagesAtLoad() { Install(); }
};
[[maybe_unused]] GpuPagesAtLoad g_gpuPagesAtLoad;

} // namespace
