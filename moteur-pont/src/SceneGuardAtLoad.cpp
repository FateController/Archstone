// SceneGuardAtLoad.cpp - gardes anti-plantage des scenes de Demon's Souls (Claude, 05/12).
//
// Logique reprise de KytyPS5 (loader/demonsSoulsSceneGuard.cpp, GPL-2) et reecrite pour KytyShim : pose au
// chargement du PRX, comme SpinBackoffAtLoad / GpuPagesAtLoad. Kyty a constate en jeu (1-1, Latria, Nexus,
// Shrine of Storms, "sauvegarder et quitter") des plantages de job workers sur des enfants NULS dans l'arbre de
// scene, un objet d'evenement nul, un personnage nul dans la boucle du ChrInsMan et un job physique sans objet.
// Ici, comme chez Kyty :
//   - 8 parcours de l'arbre (find / visit / collect) : un noeud nul = rien trouve / rien visite / compte du vecteur ;
//   - les dispatchs d'evenements : un objet nul = rien a dispatcher ;
//   - les boucles d'enfants (6 boucles de passage de bits, groupe, virtuelle, id, personnages) : un enfant nul
//     (ou un index hors du compte, pour les personnages) passe au suivant ;
//   - le pas d'un job physique sans objet sort par la sortie normale du pas (sans l'assert int 0x41).
// Difference avec Kyty : pas de vidage de fils (SCENE-NULL) ; des compteurs atomiques, imprimes toutes les 30 s
// s'ils ont bouge ([scene-guard]). Aucun registre non volatil n'est touche ; les chemins "nul" ne font qu'un
// `lock inc` sur un compteur adresse en RIP-relatif.
//
// Sites : trouves par motif dans .elf0 (memes motifs que Kyty, offsets .elf0 = offsets eboot 01.007.000).
// Tout ou rien par famille : un motif absent ou ambigu = famille non posee (journal), le reste continue.
// Stubs + compteurs : 2 pages allouees librement ; site -> tremplin (bourrage int3 de .elf0) -> stub.
//
// Levier : APS5_SCENE_GUARD_LOAD = 1 pour poser. 0 ou absent (DEFAUT) : inerte, aucune lecture, aucun journal.

#include <windows.h>

#include "../../moteur/contrat/ReglagesVif.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

namespace {

struct Section {
    unsigned char* base = nullptr;
    size_t         size = 0;
};

Section FindElf0() {
    Section s;
    auto* image = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    auto* dos   = reinterpret_cast<IMAGE_DOS_HEADER*>(image);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) { return s; }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { return s; }
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (std::memcmp(sec[i].Name, ".elf0", 6) == 0) {
            s.base = image + sec[i].VirtualAddress;
            s.size = sec[i].Misc.VirtualSize;
        }
    }
    return s;
}

struct Pattern {
    unsigned char b[96] = {};
    unsigned char m[96] = {};
    size_t        n     = 0;
    explicit Pattern(const char* text) {
        auto hexv = [](char c) -> int {
            if (c >= '0' && c <= '9') { return c - '0'; }
            if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
            return -1;
        };
        for (const char* p = text; *p != 0 && n < sizeof(b);) {
            if (*p == ' ') { p++; continue; }
            if (p[0] == '?' && p[1] == '?') { b[n] = 0; m[n] = 0; n++; p += 2; continue; }
            const int hi = hexv(p[0]), lo = hexv(p[1]);
            if (hi < 0 || lo < 0) { break; }
            b[n] = static_cast<unsigned char>((hi << 4) | lo);
            m[n] = 0xFF;
            n++;
            p += 2;
        }
    }
    bool Matches(const unsigned char* at) const {
        for (size_t i = 0; i < n; i++) {
            if ((at[i] & m[i]) != b[i]) { return false; }
        }
        return true;
    }
};

std::vector<unsigned char*> FindAll(const Section& s, const Pattern& p, size_t limit) {
    std::vector<unsigned char*> out;
    for (size_t i = 0; i + p.n <= s.size; i++) {
        if (s.base[i] != p.b[0]) { continue; }
        if (p.Matches(s.base + i)) {
            out.push_back(s.base + i);
            if (out.size() > limit) { break; }
        }
    }
    return out;
}

// ---- motifs (KytyPS5, demonsSoulsSceneGuard.cpp) ----
enum class Empty : uint8_t { Zero, Count8, Count32 };
struct Traversal {
    const char* code[2];
    Empty       empty;
};
const Traversal kTraversals[8] = {
    {{"55 48 89 e5 41 57 41 56 41 55 41 54 53 50 89 c8 89 d3 41 89 f6 49 89 ff 48 89 4d d0 83 e0 fd 83 f8 04 0f 84 ?? ?? "
      "?? ?? 4d 8b a7 98 00 00 00 4d 3b a7 a0 00 00 00 0f 84 ?? ?? ?? ?? 41 83 fe ff", nullptr}, Empty::Zero},
    {{"55 48 89 e5 41 57 41 56 41 55 41 54 53 48 83 ec 58 48 8b 87 a0 00 00 00 4c 8b bf 98 00 00 00 89 75 "
      "d4 48 89 7d c8 48 89 45 b0 49 39 c7 74 60 48 8d 45 10 48 8b 48 28 48 8b 10 4c 8b 60 08 4c 8b 68 10", nullptr}, Empty::Zero},
    {{"55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? ?? ?? 48 8b 05 ?? ?? ?? ?? 89 b5 5c ff ff ff 48 "
      "8b 00 48 89 45 d0 48 89 bd 50 ff ff ff 4c 8b af 98 00 00 00 4c 8b a7 a0 00 00 00 4d 39 e5", nullptr}, Empty::Zero},
    {{"55 48 89 e5 41 57 41 56 41 55 41 54 53 48 83 ec ?? 44 89 c0 48 89 cb 41 89 d4 41 89 f5 48 89 7d ?? 4c 89 45 ?? "
      "83 e0 fd 83 f8 04 0f 84 ?? ?? ?? ?? 48 8b 45 ?? 4c 8b b0 98 00 00 00 4c 3b b0 a0 00 00 00",
      "55 48 89 e5 41 57 41 56 41 55 41 54 53 48 83 ec ?? 44 89 c0 49 89 cd 41 89 d4 48 89 7d ?? 4c 89 45 ?? 89 75 ?? "
      "83 e0 fd 83 f8 04 0f 84 ?? ?? ?? ?? 48 8b 45 ?? 4c 8b b0 98 00 00 00 4c 3b b0 a0 00 00 00"}, Empty::Count8},
    {{"55 48 89 e5 41 57 41 56 41 55 41 54 53 48 83 ec ?? 44 89 c0 49 89 cc 41 89 d5 48 89 7d ?? 4c 89 45 ?? 89 75 ?? "
      "83 e0 fd 83 f8 04 0f 84 ?? ?? ?? ?? 48 8b 45 ?? 4c 8b b8 98 00 00 00 4c 3b b8 a0 00 00 00", nullptr}, Empty::Count32},
    {{"55 48 89 e5 41 57 41 56 53 50 48 8b 8f 98 00 00 00 48 8b 97 a0 00 00 00 48 89 f3 48 39 d1 74 ?? c5 fa 6f 03",
      "55 48 89 e5 41 57 41 56 41 54 53 48 8b 87 98 00 00 00 48 8b 8f a0 00 00 00 48 89 f3 48 39 c8 74 ?? c5 fa 6f 03"}, Empty::Zero},
    {{"55 48 89 e5 41 57 41 56 41 55 41 54 53 48 83 ec ?? 48 8b 05 ?? ?? ?? ?? 48 89 f3 48 8b 00 48 89 45 ?? 48 89 7d ?? "
      "4c 8b b7 98 00 00 00 4c 8b bf a0 00 00 00", nullptr}, Empty::Zero},
    {{"55 48 89 e5 41 57 41 56 41 55 41 54 53 48 83 ec ?? 4c 8b af 98 00 00 00 48 8b 87 a0 00 00 00 4c 89 c3 49 89 ce "
      "49 89 d7", nullptr}, Empty::Zero},
};
const unsigned char kPrologue[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};   // push rbp ; mov rbp,rsp ; push r15
const char* kDispatch = "55 48 89 e5 41 57 41 56 41 54 53 49 89 f6 48 89 fb 49 c7 c7 ff ff ff ff 31 c9 48 83 bb ?? ?? "
                        "00 00 00 74 ?? 66 66 66 2e 0f 1f 84 00 00 00 00 00 48 81 f9 10 27 00 00";
const char* kChildLoops[2] = {"49 83 c4 08 4d 3b ?? 38 74 ?? 4d 8b ?? 24",
                              "49 83 c4 08 4d 3b ?? 38 0f 84 ?? ?? ?? ?? 4d 8b ?? 24"};
const char* kGroupLoop     = "49 83 c6 08 4d 39 fe 74 ?? 49 8b 3e 8b 47 08";
const char* kVirtualLoop   = "49 8b 3e 48 8b 07 ff 50 ?? 49 83 c6 08 4d 39 fe 75 ee";
const char* kIdLoop        = "49 8b 37 4c 89 f7 e8 ?? ?? ?? ?? 49 83 c7 08 4d 39 e7 75 ec";
const char* kCharacterLoop = "49 ff c6 4d 39 f5 74 ?? 48 8b 4d d0 42 0f b7 04 73 48 8b 3d ?? ?? ?? ?? 48 8b 49 18 "
                             "4c 8b 24 c1 41 8b 74 24 08 e8 ?? ?? ?? ?? 84 c0 75 d2";
const char* kJobStep       = "48 8b 3b 41 89 c5 48 85 ff 74 0c 48 8d 35 ?? ?? ?? ?? e8 ?? ?? ?? ?? 49 8b 4c 24 38 48 8b 51 18 "
                             "48 63 81 34 01 00 00 48 89 55 80 48 8b 52 60 4c 8b 34 c2";
const char* kJobStepTest   = "49 89 44 24 40 48 85 c0 0f 84 ?? ?? ?? ??";
const char* kJobStepExit   = "cd 41 ?? ?? ?? ?? ?? ?? ?? ?? ?? 48 8d 80 c8 ff ff ff 48 8b 38 48 85 ff 0f 85 ?? ?? ?? ?? e9";

struct ChildLoop {
    unsigned char* increment;  // un enfant nul reprend ici (l'increment de la boucle)
    unsigned char* load;       // mov REG, [ITER]
    unsigned       reg;        // REG (numero x86-64)
    unsigned       moved;      // octets deplaces au stub (le chargement + l'instruction suivante)
    unsigned       loadSize;   // taille du chargement
    int            ownerFrame; // personnages : [rbp+ownerFrame] -> compte dword a +countOffset ; ITER = rax (index)
    unsigned       countOffset;
};

// Compteurs (page RW proche, adresses en RIP-relatif depuis les stubs).
struct Counters {
    volatile int64_t traversals;
    volatile int64_t dispatches;
    volatile int64_t children;
    volatile int64_t jobs;
    volatile int64_t displayMenu;
    volatile int64_t gameMenuOpen;
    volatile int64_t introDebut;    // [intro-0112] heure de la premiere attente du film d'intro (0 : pas encore)
    volatile int64_t introCouper;   // [intro-0113] 1 : le film peut etre coupe (CouperIntro). Juste apres introDebut : le stub lit les deux
};
static_assert(offsetof(Counters, introCouper) == offsetof(Counters, introDebut) + 8);
Counters* g_counters = nullptr;
bool      g_introCoupee = false;

struct Emit {
    unsigned char* p;
    unsigned char* start;
    void u8(unsigned v) { *p++ = static_cast<unsigned char>(v); }
    void bytes(std::initializer_list<unsigned> v) { for (unsigned x: v) { u8(x); } }
    void raw(const unsigned char* s, size_t n) { std::memcpy(p, s, n); p += n; }
    void imm64(uint64_t v) { std::memcpy(p, &v, 8); p += 8; }
    void jmpAbs(const void* to) { bytes({0xFF, 0x25, 0, 0, 0, 0}); imm64(reinterpret_cast<uint64_t>(to)); }
    // lock inc qword [rip+disp32]
    void lockInc(volatile int64_t* counter) {
        bytes({0xF0, 0x48, 0xFF, 0x05});
        const int64_t disp = reinterpret_cast<int64_t>(counter) - reinterpret_cast<int64_t>(p + 4);
        const auto    d32  = static_cast<int32_t>(disp);
        std::memcpy(p, &d32, 4);
        p += 4;
    }
    void testReg(unsigned r) {   // test r64, r64
        u8(0x48 | (r >= 8 ? 0x05 : 0x00));
        u8(0x85);
        u8(0xC0 | ((r & 7) << 3) | (r & 7));
    }
    unsigned char* jccShort(unsigned op) { u8(op); u8(0); return p - 1; }   // a corriger par Here()
    void           here(unsigned char* rel8) { *rel8 = static_cast<unsigned char>(p - (rel8 + 1)); }
    void           align16() { while ((reinterpret_cast<uintptr_t>(p) & 15) != 0) { u8(0xCC); } }
};

// [tremplins] Le jeu reserve deja tout l'espace a moins de 2 Gio de .elf0 (VirtualAlloc pres de l'image : 28 672
// essais refuses, journal du 05/12 18h20). Les stubs vont donc n'importe ou (VirtualAlloc libre) et chaque site saute
// (rel32, 5 octets) vers un TREMPLIN de 14 octets pris dans le bourrage int3 de .elf0 : un `ret` (C3) suivi d'au moins
// 15 octets CC (le bourrage entre deux fonctions, jamais execute). Le tremplin est `jmp [rip+0] ; dq stub`. Un tremplin
// ecrit n'a plus la forme C3 + 15 CC : il n'est jamais reutilise (aussi par TextureMipsAtLoad, pose dans le meme fil).
unsigned char* NextTrampoline(const Section& s) {
    for (size_t i = 0; i + 16 <= s.size; i++) {
        if (s.base[i] != 0xC3) { continue; }
        bool pad = true;
        for (size_t k = 1; k < 16 && pad; k++) { pad = s.base[i + k] == 0xCC; }
        if (pad) { return s.base + i + 1; }
    }
    return nullptr;
}

bool InRel32(const unsigned char* from, const unsigned char* to) {
    const int64_t d = reinterpret_cast<int64_t>(to) - reinterpret_cast<int64_t>(from + 5);
    return d >= INT32_MIN && d <= INT32_MAX;
}

bool PatchJump(const Section& s, unsigned char* site, const unsigned char* stub, unsigned size) {
    unsigned char* tramp = NextTrampoline(s);
    if (tramp == nullptr || !InRel32(site, tramp)) { return false; }
    unsigned char t[14] = {0xFF, 0x25, 0, 0, 0, 0};
    const auto    to    = reinterpret_cast<uint64_t>(stub);
    std::memcpy(t + 6, &to, 8);
    DWORD old = 0;
    if (::VirtualProtect(tramp, sizeof(t), PAGE_EXECUTE_READWRITE, &old) == 0) { return false; }
    std::memcpy(tramp, t, sizeof(t));
    ::VirtualProtect(tramp, sizeof(t), old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), tramp, sizeof(t));
    unsigned char code[16];
    std::memset(code, 0xCC, sizeof(code));   // octets deplaces jamais atteints
    code[0]      = 0xE9;
    const auto d = static_cast<int32_t>(reinterpret_cast<int64_t>(tramp) - reinterpret_cast<int64_t>(site + 5));
    std::memcpy(code + 1, &d, 4);
    if (::VirtualProtect(site, size, PAGE_EXECUTE_READWRITE, &old) == 0) { return false; }
    std::memcpy(site, code, size);
    ::VirtualProtect(site, size, old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), site, size);
    return true;
}

void Reporter() {
    int64_t last[4] = {0, 0, 0, 0};
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        const int64_t now[4] = {g_counters->traversals, g_counters->dispatches, g_counters->children, g_counters->jobs};
        if (std::memcmp(now, last, sizeof(now)) != 0) {
            std::fprintf(stderr, "[scene-guard] nuls sautes (cumul) : parcours=%lld evenements=%lld enfants=%lld jobs-physique=%lld\n",
                         static_cast<long long>(now[0]), static_cast<long long>(now[1]), static_cast<long long>(now[2]),
                         static_cast<long long>(now[3]));
            std::fflush(stderr);
            std::memcpy(last, now, sizeof(now));
        }
    }
}

// [intro-0112] a la place de `cmp qword [rip+d], 0` dans l'etape du jeu qui attend la fin du film d'intro : note la premiere attente, puis arrete le
// film par le chemin du jeu quand CouperIntro le permet, ou quand le joueur appuie.
unsigned char* IntroStub(Emit& e, unsigned char* site, Counters* c) {
    int32_t touche = 0;
    std::memcpy(&touche, site + 3, 4);
    e.align16();
    unsigned char* stub = e.p;
    e.bytes({0x48, 0xA1}); e.imm64(0x7FFE0008);                // mov rax, [KUSER_SHARED_DATA.InterruptTime] (unites de 100 ns)
    e.bytes({0x48, 0xB9}); e.imm64(reinterpret_cast<uint64_t>(&c->introDebut));   // mov rcx, &introDebut
    e.bytes({0x48, 0x83, 0x39, 0x00, 0x75, 0x03, 0x48, 0x89, 0x01});   // cmp qword [rcx], 0 ; jne +3 ; mov [rcx], rax
    e.bytes({0x48, 0x83, 0x79, 0x08, 0x00});                   // cmp qword [rcx+8], 0 : introCouper
    unsigned char* couper = e.jccShort(0x75);                  // jne couper
    e.bytes({0x48, 0xB9}); e.imm64(reinterpret_cast<uint64_t>(site + 8) + static_cast<int64_t>(touche));   // mov rcx, &touche appuyee
    e.bytes({0x48, 0x83, 0x39, 0x00});                         // cmp qword [rcx], 0 : l'instruction remplacee
    unsigned char* rien = e.jccShort(0x74);
    e.here(couper);
    e.jmpAbs(site + 10);                                       // le jeu arrete le film
    e.here(rien);
    e.jmpAbs(site + 21);
    return stub;
}

// [intro-0113] coupe le film d'intro quand la carte a decode ses premieres images (0,8 s au moins), sinon apres 3 s. Avant, toujours a 0,8 s : PC occupe
// (antivirus), rien n'etait encore decode et une page blanche passait avant le logo (partie47 ; decode avant la coupure 20 fois sur 20 avant elle).
// L'ecran reste noir jusqu'au logo.
void CouperIntro(Counters* c) {
    for (int i = 0; c->introDebut == 0; ++i) {
        if (i > 60000) { return; }                             // 10 min sans film : rien a couper
        ::Sleep(10);
    }
    const uint64_t debut = ReglagesVif::HorlogeMs();
    ReglagesVif::g_noir_jusqua_ms.store(debut + 4000, std::memory_order_release);
    uint64_t t = 0;
    bool     vu = false;
    for (;;) {
        t  = ReglagesVif::HorlogeMs() - debut;
        vu = ReglagesVif::g_film_decode.load(std::memory_order_acquire);
        if (t >= 3000 || (t >= 800 && vu)) { break; }
        ::Sleep(10);
    }
    ::InterlockedExchange64(&c->introCouper, 1);
    ReglagesVif::DeclencherFondu(320, 400);
    ReglagesVif::g_noir_jusqua_ms.store(ReglagesVif::HorlogeMs() + 400, std::memory_order_release);
    std::fprintf(stderr, "[intro-0113] film d'intro cache puis coupe a %llu ms, premieres images %s\n", static_cast<unsigned long long>(t), vu ? "decodees" : "PAS decodees");
}

void Install() {
    const char* text = std::getenv("APS5_SCENE_GUARD_LOAD");
    if (text == nullptr || std::atoi(text) != 1) { return; }   // inerte
    const Section s = FindElf0();
    if (s.base == nullptr) {
        std::fprintf(stderr, "[scene-guard] refuse : section .elf0 introuvable, code du jeu intact\n");
        return;
    }

    // 1) parcours (tout ou rien)
    unsigned char* entries[8] = {};
    bool           traversals = true;
    for (int i = 0; i < 8 && traversals; i++) {
        std::vector<unsigned char*> found;
        for (const char* code: kTraversals[i].code) {
            if (code == nullptr) { continue; }
            for (auto* at: FindAll(s, Pattern(code), 2)) { found.push_back(at); }
        }
        if (found.size() != 1 || std::memcmp(found[0], kPrologue, 6) != 0) {
            std::fprintf(stderr, "[scene-guard] parcours %d : %zu site(s), famille des parcours non posee\n", i, found.size());
            traversals = false;
        } else {
            entries[i] = found[0];
        }
    }
    // 2) dispatchs d'evenements
    std::vector<unsigned char*> dispatches;
    for (auto* at: FindAll(s, Pattern(kDispatch), 4)) {
        if (std::memcmp(at, kPrologue, 6) == 0) { dispatches.push_back(at); }
    }
    // 3) boucles d'enfants
    std::vector<ChildLoop> loops;
    for (const char* text2: kChildLoops) {
        const Pattern p(text2);
        for (auto* at: FindAll(s, p, 16)) {
            unsigned char* load = at + p.n - 4;
            const unsigned reg  = (load[2] >> 3) & 7u;
            if ((at[6] & 0xF8u) != 0x60u || (load[2] & 0xC7u) != 0x04u || reg == 4) { continue; }
            unsigned moved = 0;
            if (load[4] == 0x41 && load[5] == 0x8B && load[6] == (0x40u | reg) && load[7] == 0x08) { moved = 8; }
            else if (load[4] == 0xB9) { moved = 9; }
            else { continue; }
            loops.push_back({at, load, 8 + reg, moved, 4, 0, 0});
        }
    }
    {
        auto v = FindAll(s, Pattern(kGroupLoop), 2);
        if (v.size() == 1) { loops.push_back({v[0], v[0] + 9, 7, 6, 3, 0, 0}); }
        v = FindAll(s, Pattern(kVirtualLoop), 2);
        if (v.size() == 1) { loops.push_back({v[0] + 9, v[0], 7, 6, 3, 0, 0}); }
        v = FindAll(s, Pattern(kIdLoop), 2);
        if (v.size() == 1) { loops.push_back({v[0] + 11, v[0], 6, 6, 3, 0, 0}); }
        v = FindAll(s, Pattern(kCharacterLoop), 2);
        if (v.size() == 1) { loops.push_back({v[0], v[0] + 28, 12, 9, 4, -0x30, 0x24}); }
    }
    // 4) pas du job physique
    unsigned char* jobLoad = nullptr;
    unsigned char* jobExit = nullptr;
    {
        auto v = FindAll(s, Pattern(kJobStep), 2);
        if (v.size() == 1) {
            const Pattern test(kJobStepTest), wayOut(kJobStepExit);
            unsigned char* end = s.base + s.size;
            for (size_t i = 0; i < 0x100 && v[0] + i + test.n <= end; i++) {
                if (!test.Matches(v[0] + i)) { continue; }
                int32_t d = 0;
                std::memcpy(&d, v[0] + i + 10, 4);
                unsigned char* target = v[0] + i + test.n + d;
                if (target >= s.base && target + wayOut.n <= end && wayOut.Matches(target)) {
                    jobLoad = v[0] + 23;
                    jobExit = target + 2;   // apres l'int 0x41
                }
                break;
            }
        }
    }
    if (!traversals && dispatches.empty() && loops.empty() && jobLoad == nullptr) {
        std::fprintf(stderr, "[scene-guard] refuse : aucun site d'un build connu, code du jeu intact\n");
        return;
    }

    auto* mem = static_cast<unsigned char*>(::VirtualAlloc(nullptr, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (mem == nullptr) {
        std::fprintf(stderr, "[scene-guard] refuse : VirtualAlloc, code du jeu intact\n");
        return;
    }
    // [skip-attract] (24/12, demande Fate) : quand ARCHSTONE_SKIP_INTRO=1 :
    // 1) [intro-0112] le film d'intro s'ouvre, puis il est coupe au bout de 0,8 s, dans l'etape du jeu qui attend sa fin (0xbc7ae0), par le chemin
    //    du jeu quand le joueur appuie sur une touche. Avant, il ne s'ouvrait jamais (PlayMovie(0) rendu aussitot, `je` d'AdvertiseMovie efface) :
    //    la video du logo etait alors la premiere de la partie, et 26 fois sur 37 elle ne demarrait pas (ecran gris, vert, bleu ou noir). Avec un
    //    autre film avant elle : 8 fois sur 8 elle etait bonne (journaux du 26 et du 27/12).
    // 3) LoadGameStep::NetWorkCheck (0xbbe3a7) : `leaq 0x329e208(%rip), %rsi` (transparent) -> `0x329e20c` (noir, +4) pour eviter le flash 5 images entre Continuer et le brouillard.
    unsigned char* introWaitSite = nullptr;
    unsigned char* contFadeLea = nullptr;
    if (const char* si = std::getenv("ARCHSTONE_SKIP_INTRO"); si != nullptr && si[0] == '1') {
        // [intro-0110] ARCHSTONE_INTRO_SANS (essais) : les sauts a NE PAS faire, une lettre chacun (c = couper le film, n ici ; s, a, r dans libkernel).
        const auto IntroAvec = [](char quoi) { const char* sans = std::getenv("ARCHSTONE_INTRO_SANS"); return sans == nullptr || std::strchr(sans, quoi) == nullptr; };
        // cmp qword [rip+d], 0 (touche appuyee) ; je fin ; add rsp, 8 ; pop rbx ; pop rbp ; jmp StopMovie ; fin : add rsp, 8 ...
        const Pattern kIntroWaitPat("48 83 3d 53 8f 6d 02 00 74 0b 48 83 c4 08 5b 5d e9 ?? ?? ?? ?? 48 83 c4 08");
        if (auto found = FindAll(s, kIntroWaitPat, 2); found.size() == 1 && IntroAvec('c')) { introWaitSite = found[0]; }
        const Pattern kContFadePat("48 8d 35 5a fe 6d 02");
        if (auto found = FindAll(s, kContFadePat, 2); found.size() == 1 && IntroAvec('n')) { contFadeLea = found[0] + 3; }
    }
    // [menu-natif-etat] (24/12, demande Fate 20h27) : lit le retour de UISceneManager::IsAnySceneOnStack (0x11ea6c0,
    // appele a chaque image a .elf0+0x3fc8b) -> gameMenuOpen = 1 quand un menu du jeu est ouvert, 0 en gameplay.
    // Permet a F1 d'etre 100 % plein ecran opaque au menu du jeu et transparent avec apercu en gameplay.
    unsigned char* gameMenuSite = nullptr;
    {
        const Pattern kGameMenuPat("e8 30 aa da 00 4c 8b a3 e8 55 a1 00 4c 8d 6d a0");
        if (auto found = FindAll(s, kGameMenuPat, 2); found.size() == 1) { gameMenuSite = found[0] + 5; }
    }
    // Assez de tremplins pour tous les sites ? (compte avant toute ecriture : tout ou rien)
    {
        size_t need = (traversals ? 8 : 0) + dispatches.size() + loops.size() + (jobLoad != nullptr ? 1 : 0) + (introWaitSite != nullptr ? 1 : 0) + (gameMenuSite != nullptr ? 1 : 0) + 1, have = 0;
        for (size_t i = 0; i + 16 <= s.size && have < need; i++) {
            if (s.base[i] != 0xC3) { continue; }
            bool pad = true;
            for (size_t k = 1; k < 16 && pad; k++) { pad = s.base[i + k] == 0xCC; }
            if (pad) { have++; i += 15; }
        }
        if (have < need) {
            ::VirtualFree(mem, 0, MEM_RELEASE);
            std::fprintf(stderr, "[scene-guard] refuse : %zu tremplins trouves pour %zu sites, code du jeu intact\n", have, need);
            return;
        }
    }
    g_counters = reinterpret_cast<Counters*>(mem + 0x1000);
    Emit e{mem, mem};

    // Stub d'entree de fonction : rdi nul -> compteur, valeur vide, ret ; sinon prologue et retour a entree+6.
    auto nullStub = [&](unsigned char* entry, Empty empty, volatile int64_t* counter) {
        e.align16();
        unsigned char* stub = e.p;
        e.testReg(7);                                  // test rdi, rdi
        unsigned char* jz = e.jccShort(0x74);          // jz null
        e.raw(kPrologue, 6);
        e.jmpAbs(entry + 6);
        e.here(jz);
        e.lockInc(counter);
        if (empty == Empty::Zero) {
            e.bytes({0x31, 0xC0});                     // xor eax, eax
        } else {
            e.bytes({0x48, 0x8B, 0x41, 0x08});         // mov rax, [rcx+8]
            e.bytes({0x48, 0x2B, 0x01});               // sub rax, [rcx]
            e.bytes({0x48, 0xC1, 0xE8, empty == Empty::Count8 ? 3u : 5u});   // shr rax, 3|5
        }
        e.u8(0xC3);                                    // ret
        return stub;
    };
    unsigned char* travStubs[8] = {};
    if (traversals) {
        for (int i = 0; i < 8; i++) { travStubs[i] = nullStub(entries[i], kTraversals[i].empty, &g_counters->traversals); }
    }
    std::vector<unsigned char*> dispStubs;
    for (auto* at: dispatches) { dispStubs.push_back(nullStub(at, Empty::Zero, &g_counters->dispatches)); }

    std::vector<unsigned char*> loopStubs;
    for (const auto& l: loops) {
        e.align16();
        loopStubs.push_back(e.p);
        unsigned char* jaeFix = nullptr;
        if (l.ownerFrame != 0) {
            e.bytes({0x48, 0x8B, 0x55, static_cast<unsigned>(static_cast<uint8_t>(l.ownerFrame))});   // mov rdx, [rbp+d8]
            e.bytes({0x48, 0x63, 0x52, l.countOffset});                                               // movsxd rdx, [rdx+d8]
            e.bytes({0x48, 0x39, 0xD0});                                                              // cmp rax, rdx
            e.bytes({0x0F, 0x83, 0, 0, 0, 0});                                                        // jae null (rel32)
            jaeFix = e.p - 4;
        }
        e.raw(l.load, l.loadSize);                     // mov REG, [ITER]
        e.testReg(l.reg);                              // test REG, REG
        unsigned char* jz = e.jccShort(0x74);          // jz null
        e.raw(l.load + l.loadSize, l.moved - l.loadSize);
        e.jmpAbs(l.load + l.moved);
        e.here(jz);
        if (jaeFix != nullptr) {
            const auto d = static_cast<int32_t>(e.p - (jaeFix + 4));
            std::memcpy(jaeFix, &d, 4);
        }
        e.lockInc(&g_counters->children);
        e.jmpAbs(l.increment);
    }
    // [gpu-collision-guard] (24/12, crashs 01h46 & 02h09 a DSRemake.exe+0xa3e820 / .elf0+0xa2e820) :
    // GpuCollision Narrowphase lit scene=[rax+rsi*8], rsi=[rax+0xe0], rcx=[rax+0xb0] ; si un scene_idx est vide/reinitialise
    // pendant un chargement/mort, rsi==0 plante en 0xc0000005. On saute simplement cette entree vers inc rax (+0xe2e7d4).
    const Pattern kNarrowPat("48 8b 04 f0 48 8b b0 e0 00 00 00 48 8b 88 b0 00 00 00 89 f8 44 8b 2c 86");
    unsigned char* narrowSite = nullptr;
    if (auto found = FindAll(s, kNarrowPat, 2); found.size() == 1) {
        const unsigned char* inc = found[0] - 0x38;
        if (inc >= s.base && inc[0] == 0x48 && inc[1] == 0xFF && inc[2] == 0xC0) { narrowSite = found[0]; }
    }

    unsigned char* jobStub = nullptr;
    if (jobLoad != nullptr) {
        e.align16();
        jobStub = e.p;
        e.bytes({0x49, 0x8B, 0x4C, 0x24, 0x38});       // mov rcx, [r12+0x38]
        e.testReg(1);                                  // test rcx, rcx
        unsigned char* jz = e.jccShort(0x74);
        e.bytes({0x48, 0x8B, 0x51, 0x18});             // mov rdx, [rcx+0x18]
        e.jmpAbs(jobLoad + 9);
        e.here(jz);
        e.lockInc(&g_counters->jobs);
        e.jmpAbs(jobExit);
    }
    unsigned char* narrowStub = nullptr;
    if (narrowSite != nullptr) {
        e.align16();
        narrowStub = e.p;
        e.bytes({0x48, 0x8B, 0x04, 0xF0});                         // mov rax, [rax+rsi*8]
        e.testReg(0);                                              // test rax, rax
        unsigned char* jz1 = e.jccShort(0x74);
        e.bytes({0x48, 0x8B, 0xB0, 0xE0, 0x00, 0x00, 0x00});       // mov rsi, [rax+0xe0]
        e.testReg(6);                                              // test rsi, rsi
        unsigned char* jz2 = e.jccShort(0x74);
        e.bytes({0x48, 0x8B, 0x88, 0xB0, 0x00, 0x00, 0x00});       // mov rcx, [rax+0xb0]
        e.testReg(1);                                              // test rcx, rcx
        unsigned char* jz3 = e.jccShort(0x74);
        e.jmpAbs(narrowSite + 18);                                 // retour a mov eax, edi
        e.here(jz1); e.here(jz2); e.here(jz3);
        e.lockInc(&g_counters->children);
        e.bytes({0x48, 0x8B, 0x45, 0x88});                         // mov rax, [rbp-0x78]
        e.jmpAbs(narrowSite - 0x38);                               // saut vers inc rax
    }
    unsigned char* introWaitStub = nullptr;
    if (introWaitSite != nullptr) {
        introWaitStub = IntroStub(e, introWaitSite, g_counters);
    }
    unsigned char* gameMenuStub = nullptr;
    if (gameMenuSite != nullptr) {
        e.align16();
        gameMenuStub = e.p;
        e.bytes({0x88, 0x05});                                     // mov byte ptr [rip+disp32], al (0 ou 1)
        const int64_t disp = reinterpret_cast<int64_t>(&g_counters->gameMenuOpen) - reinterpret_cast<int64_t>(e.p + 4);
        const auto d32 = static_cast<int32_t>(disp);
        e.raw(reinterpret_cast<const unsigned char*>(&d32), 4);
        e.bytes({0x4C, 0x8B, 0xA3, 0xE8, 0x55, 0xA1, 0x00});       // mov r12, [rbx+0xa155e8]
        e.jmpAbs(gameMenuSite + 7);
    }
    const size_t codeSize = static_cast<size_t>(e.p - mem);
    if (codeSize > 0x1000) {
        ::VirtualFree(mem, 0, MEM_RELEASE);
        std::fprintf(stderr, "[scene-guard] refuse : stubs trop grands (%zu o), code du jeu intact\n", codeSize);
        return;
    }
    DWORD old = 0;
    if (::VirtualProtect(mem, 0x1000, PAGE_EXECUTE_READ, &old) == 0) {
        ::VirtualFree(mem, 0, MEM_RELEASE);
        std::fprintf(stderr, "[scene-guard] refuse : VirtualProtect, code du jeu intact\n");
        return;
    }
    ::FlushInstructionCache(::GetCurrentProcess(), mem, codeSize);

    // Pose : avant toute execution du code invite (initialisation statique du PRX).
    unsigned posed = 0, failed = 0;
    auto pose = [&](unsigned char* site, const unsigned char* stub, unsigned size) {
        (PatchJump(s, site, stub, size) ? posed : failed)++;
    };
    if (traversals) {
        for (int i = 0; i < 8; i++) { pose(entries[i], travStubs[i], 5); }
    }
    for (size_t i = 0; i < dispatches.size(); i++) { pose(dispatches[i], dispStubs[i], 5); }
    for (size_t i = 0; i < loops.size(); i++) { pose(loops[i].load, loopStubs[i], loops[i].moved); }
    if (jobLoad != nullptr) { pose(jobLoad, jobStub, 9); }
    if (narrowSite != nullptr) { pose(narrowSite, narrowStub, 18); }
    if (introWaitSite != nullptr) { pose(introWaitSite, introWaitStub, 8); }
    g_introCoupee = introWaitSite != nullptr;
    if (gameMenuSite != nullptr) { pose(gameMenuSite, gameMenuStub, 7); }
    auto patchInline = [](unsigned char* at, const unsigned char* bytes, size_t n) {
        DWORD prot = 0;
        if (::VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &prot) != 0) {
            std::memcpy(at, bytes, n);
            ::VirtualProtect(at, n, prot, &prot);
            ::FlushInstructionCache(::GetCurrentProcess(), at, n);
            return true;
        }
        return false;
    };
    const bool contOk = contFadeLea != nullptr && patchInline(contFadeLea, reinterpret_cast<const unsigned char*>("\x5e"), 1);
    if (failed != 0) {
        std::fprintf(stderr, "[scene-guard] ATTENTION : %u site(s) non poses (tremplin), %u poses\n", failed, posed);
    }

    std::fprintf(stderr, "[scene-guard] pose : parcours=%d evenements=%zu boucles=%zu job-physique=%d gpu-collision=%d intro-coupee=%d fondu=%d game-menu=%d, stubs %zu o a 0x%llx\n",
                 traversals ? 8 : 0, dispatches.size(), loops.size(), jobLoad != nullptr ? 1 : 0, narrowSite != nullptr ? 1 : 0, introWaitSite != nullptr ? 1 : 0, contOk ? 1 : 0, gameMenuSite != nullptr ? 1 : 0, codeSize,
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mem)));
    for (const auto& l: loops) {
        std::fprintf(stderr, "[scene-guard]   boucle .elf0+0x%llx (r%u, %u o deplaces)\n",
                     static_cast<unsigned long long>(l.load - s.base), l.reg, l.moved);
    }
    std::fflush(stderr);
    std::thread(Reporter).detach();
    if (introWaitSite != nullptr) { std::thread(CouperIntro, g_counters).detach(); }
}

struct SceneGuardAtLoad {
    SceneGuardAtLoad() { Install(); }
};
[[maybe_unused]] SceneGuardAtLoad g_sceneGuardAtLoad;

} // namespace

// [intro-0113] 1 : le film d'intro va etre coupe (VideoOut.cpp garde alors l'ecran noir).
extern "C" int ArchstoneIntroCoupee() { return g_introCoupee ? 1 : 0; }
extern "C" int64_t ArchstoneDisplayMenuSeq() {
    return g_counters != nullptr ? g_counters->displayMenu : 0;
}
extern "C" int64_t ArchstoneGameMenuOpen() {
    return g_counters != nullptr ? g_counters->gameMenuOpen : 0;
}
