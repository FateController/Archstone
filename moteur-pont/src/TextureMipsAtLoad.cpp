// TextureMipsAtLoad.cpp - le streamer de textures de Demon's Souls ne charge plus les 1 ou 2 plus grands niveaux
// des grosses textures compressees (Claude, 05/12).
//
// Logique reprise de ArchGPU (loader/demonsSoulsTextureMips.cpp, GPL-2), reecrite pour ArchShim. Chez Arch
// (RTX 2060, une heure de changements de monde) : 163 images lentes -> 31, pire image 149 ms -> 60 ms,
// 33,2 -> 35,6 fps.
//
// Le streamer (01.007.000 .elf0+0xac5c8a, rdx = la texture) choisit le premier niveau a garder (r15d), puis
// l'override textureForceWantTopMip peut le remplacer. Ici, apres le "niveau de plus" (sub r15d, esi), pour une
// texture 2D compressee BC d'une couche, de plus de N niveaux, d'au moins 1024 texels de cote et dont le T# a la
// hauteur de la texture, le premier niveau garde est force a >= N. Le GPU doit alors tenir la texture SANS ces N
// niveaux (cote moteur graphique : APS5_TEXTURE_REDUCE, chantier Hermes) : ne JAMAIS activer ce levier seul,
// sinon le GPU lirait des niveaux jamais streames.
//
// Site : 10 octets (sub r15d, esi ; mov rsi, [rip+d]) remplaces par un saut rel32 vers un stub a moins de 2 Gio.
// Le chargement RIP-relatif deplace est reemis en absolu. esi et r8 sont libres a cet endroit (Arch, verifie :
// le code apres le site les recharge avant usage).
//
// Levier : APS5_TEXTURE_MIPS_LOAD = 1 ou 2 (niveaux retires). 0 ou absent (DEFAUT) : inerte, aucun journal.

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace {

const char* kPick = "45 85 ff 41 0f 9f c0 85 c9 41 89 4e 18 41 0f 95 c1 41 20 f1 45 20 c1 41 0f b6 f1 4c 8b 4a 78 "
                    "41 29 f7 48 8b 35 ?? ?? ?? ?? 8b 36 85 f6 44 0f 49 fe";
constexpr size_t   kSiteOffset = 31;
constexpr unsigned kSiteSize   = 10;
constexpr unsigned kBcFirst = 169, kBcLast = 182;   // BufferFormat kBc1UNorm .. kBc7Srgb

struct Emit {
    unsigned char* p;
    void u8(unsigned v) { *p++ = static_cast<unsigned char>(v); }
    void bytes(std::initializer_list<unsigned> v) { for (unsigned x: v) { u8(x); } }
    void u32(uint32_t v) { std::memcpy(p, &v, 4); p += 4; }
    void imm64(uint64_t v) { std::memcpy(p, &v, 8); p += 8; }
    unsigned char* jcc(unsigned op) { u8(op); u8(0); return p - 1; }
};

// [tremplins] meme methode que SceneGuardAtLoad : l'espace a moins de 2 Gio de .elf0 est deja reserve par le jeu ;
// stub n'importe ou, site -> tremplin de 14 octets dans le bourrage int3 de .elf0 (ret + 15 x CC) -> stub.
unsigned char* NextTrampoline(unsigned char* base, size_t size) {
    for (size_t i = 0; i + 16 <= size; i++) {
        if (base[i] != 0xC3) { continue; }
        bool pad = true;
        for (size_t k = 1; k < 16 && pad; k++) { pad = base[i + k] == 0xCC; }
        if (pad) { return base + i + 1; }
    }
    return nullptr;
}

void Install() {
    const char* text   = std::getenv("APS5_TEXTURE_MIPS_LOAD");
    const int   levels = text != nullptr ? std::atoi(text) : 0;
    if (levels != 1 && levels != 2) { return; }   // inerte
    auto refuse = [](const char* why) {
        std::fprintf(stderr, "[mips-load] refuse : %s, textures streamees entieres\n", why);
        std::fflush(stderr);
    };
    auto* image = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos   = reinterpret_cast<IMAGE_DOS_HEADER*>(image);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return refuse("en-tete DOS"); }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    unsigned char* section = nullptr;
    size_t         size    = 0;
    auto*          sec     = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (std::memcmp(sec[i].Name, ".elf0", 6) == 0) {
            section = image + sec[i].VirtualAddress;
            size    = sec[i].Misc.VirtualSize;
        }
    }
    if (section == nullptr) { return refuse("section .elf0 introuvable"); }

    unsigned char pat[64] = {}, msk[64] = {};
    size_t        n = 0;
    for (const char* p = kPick; *p != 0 && n < sizeof(pat);) {
        if (*p == ' ') { p++; continue; }
        if (p[0] == '?') { msk[n++] = 0; p += 2; continue; }
        unsigned v = 0;
        std::sscanf(p, "%2x", &v);
        pat[n] = static_cast<unsigned char>(v);
        msk[n] = 0xFF;
        n++;
        p += 2;
    }
    unsigned char* pick = nullptr;
    unsigned       hits = 0;
    for (size_t i = 0; i + n <= size; i++) {
        if (section[i] != pat[0]) { continue; }
        size_t j = 1;
        while (j < n && (section[i + j] & msk[j]) == pat[j]) { j++; }
        if (j == n) { hits++; pick = section + i; }
    }
    if (hits != 1) {
        char why[64];
        std::snprintf(why, sizeof(why), "%u site(s) au lieu de 1", hits);
        return refuse(why);
    }
    unsigned char* site = pick + kSiteOffset;
    int32_t        disp = 0;
    std::memcpy(&disp, site + 6, 4);
    const uint64_t overridePointer = reinterpret_cast<uint64_t>(site + kSiteSize) + static_cast<int64_t>(disp);

    auto* mem = static_cast<unsigned char*>(::VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (mem == nullptr) { return refuse("VirtualAlloc"); }
    unsigned char* tramp = NextTrampoline(section, size);
    if (tramp == nullptr) {
        ::VirtualFree(mem, 0, MEM_RELEASE);
        return refuse("aucun tremplin dans .elf0");
    }
    const int64_t jumpDisp = reinterpret_cast<int64_t>(tramp) - reinterpret_cast<int64_t>(site + 5);
    if (jumpDisp < INT32_MIN || jumpDisp > INT32_MAX) {
        ::VirtualFree(mem, 0, MEM_RELEASE);
        return refuse("tremplin hors de portee rel32");
    }
    const unsigned N = static_cast<unsigned>(levels);
    Emit e{mem};
    unsigned char* keeps[8];
    int            k = 0;
    e.bytes({0x41, 0x29, 0xF7});                               // sub r15d, esi        (deplace)
    e.bytes({0x41, 0x83, 0xFF, N});                            // cmp r15d, N
    keeps[k++] = e.jcc(0x7D);                                  // jge keep
    e.bytes({0x83, 0xBA, 0x6C, 0x02, 0x00, 0x00, 0x01});       // cmp dword [rdx+0x26c], 1   (une couche)
    keeps[k++] = e.jcc(0x75);                                  // jne keep
    e.bytes({0x83, 0xBA, 0x74, 0x02, 0x00, 0x00, N});          // cmp dword [rdx+0x274], N   (plus de N niveaux)
    keeps[k++] = e.jcc(0x76);                                  // jbe keep
    e.bytes({0x8B, 0xB2, 0x64, 0x02, 0x00, 0x00});             // mov esi, [rdx+0x264]       (largeur)
    e.bytes({0x44, 0x8B, 0x82, 0x68, 0x02, 0x00, 0x00});       // mov r8d, [rdx+0x268]       (hauteur)
    e.bytes({0x44, 0x39, 0xC6});                               // cmp esi, r8d
    e.bytes({0x41, 0x0F, 0x42, 0xF0});                         // cmovb esi, r8d             (le plus grand cote)
    e.bytes({0x81, 0xFE}); e.u32(1024);                        // cmp esi, 1024
    keeps[k++] = e.jcc(0x72);                                  // jb keep
    e.bytes({0x8B, 0xB2, 0xC4, 0x00, 0x00, 0x00});             // mov esi, [rdx+0xc4]        (T# dword 2)
    e.bytes({0xC1, 0xEE, 0x0E});                               // shr esi, 14
    e.bytes({0x81, 0xE6}); e.u32(0x3FFF);                      // and esi, 0x3fff
    e.bytes({0xFF, 0xC6});                                     // inc esi                    (hauteur du T#)
    e.bytes({0x44, 0x39, 0xC6});                               // cmp esi, r8d
    keeps[k++] = e.jcc(0x75);                                  // jne keep
    e.bytes({0x8B, 0xB2, 0xC8, 0x00, 0x00, 0x00});             // mov esi, [rdx+0xc8]        (T# dword 3)
    e.bytes({0xC1, 0xEE, 0x1C});                               // shr esi, 28
    e.bytes({0x83, 0xFE, 0x09});                               // cmp esi, 9                 (2D)
    keeps[k++] = e.jcc(0x75);                                  // jne keep
    e.bytes({0x8B, 0xB2, 0xC0, 0x00, 0x00, 0x00});             // mov esi, [rdx+0xc0]        (T# dword 1)
    e.bytes({0xC1, 0xEE, 0x14});                               // shr esi, 20
    e.bytes({0x81, 0xE6}); e.u32(0x1FF);                       // and esi, 0x1ff             (format)
    e.bytes({0x81, 0xFE}); e.u32(kBcFirst);                    // cmp esi, 169
    keeps[k++] = e.jcc(0x72);                                  // jb keep
    e.bytes({0x81, 0xFE}); e.u32(kBcLast);                     // cmp esi, 182
    keeps[k++] = e.jcc(0x77);                                  // ja keep
    e.bytes({0x41, 0xBF}); e.u32(N);                           // mov r15d, N
    for (int i = 0; i < k; i++) { *keeps[i] = static_cast<unsigned char>(e.p - (keeps[i] + 1)); }   // keep:
    e.bytes({0x48, 0xBE}); e.imm64(overridePointer);           // mov rsi, &pointeur d'override (deplace, en absolu)
    e.bytes({0x48, 0x8B, 0x36});                               // mov rsi, [rsi]
    e.bytes({0xFF, 0x25, 0, 0, 0, 0}); e.imm64(reinterpret_cast<uint64_t>(site + kSiteSize));   // jmp site+10
    const size_t stubSize = static_cast<size_t>(e.p - mem);
    DWORD        old      = 0;
    if (::VirtualProtect(mem, 0x1000, PAGE_EXECUTE_READ, &old) == 0) {
        ::VirtualFree(mem, 0, MEM_RELEASE);
        return refuse("VirtualProtect stub");
    }
    ::FlushInstructionCache(::GetCurrentProcess(), mem, stubSize);

    {
        unsigned char t[14] = {0xFF, 0x25, 0, 0, 0, 0};
        const auto    to    = reinterpret_cast<uint64_t>(mem);
        std::memcpy(t + 6, &to, 8);
        if (::VirtualProtect(tramp, sizeof(t), PAGE_EXECUTE_READWRITE, &old) == 0) { return refuse("VirtualProtect tremplin"); }
        std::memcpy(tramp, t, sizeof(t));
        ::VirtualProtect(tramp, sizeof(t), old, &old);
        ::FlushInstructionCache(::GetCurrentProcess(), tramp, sizeof(t));
    }
    unsigned char code[kSiteSize];
    std::memset(code, 0xCC, sizeof(code));
    code[0]          = 0xE9;
    const auto d32   = static_cast<int32_t>(jumpDisp);
    std::memcpy(code + 1, &d32, 4);
    if (::VirtualProtect(site, kSiteSize, PAGE_EXECUTE_READWRITE, &old) == 0) { return refuse("VirtualProtect site"); }
    std::memcpy(site, code, kSiteSize);
    ::VirtualProtect(site, kSiteSize, old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), site, kSiteSize);
    std::fprintf(stderr, "[mips-load] pose : grosses textures BC streamees sans leurs %d plus grands niveaux (.elf0+0x%llx, stub %zu o)\n",
                 levels, static_cast<unsigned long long>(site - section), stubSize);
    std::fflush(stderr);
}

struct TextureMipsAtLoad {
    TextureMipsAtLoad() { Install(); }
};
[[maybe_unused]] TextureMipsAtLoad g_textureMipsAtLoad;

} // namespace
