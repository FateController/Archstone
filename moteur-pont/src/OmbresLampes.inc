// [ombres-moyen] (Claude 22/12, accord de Fate 12h46) Ombres des lampes calculees une image sur N au lieu de chaque image.
// Le jeu dessine chaque lampe qui fait de l'ombre dans sa propre image de profondeur (boucle « SpotShadows », VA jeu 0xa10e20, une tache
// « RenderSingleSpotShadow » par lampe). Une lampe qui n'a pas bouge peut garder son image : on saute alors toute la tache.
// Jamais saute : premiere fois, lampe differente dans la meme image, lampe qui a bouge depuis son dernier DESSIN de plus que la tolerance
// (0 = un seul octet), reglage a 1. Partie ombres1 (22/12 13h) : au Nexus, presque toutes les lampes changent d'octets a chaque image.
// [ombres-diag] dit de combien elles bougent, et si ce sont les memes lampes qui changent simplement de place.
// Seule difference visible attendue : l'ombre d'un objet qui bouge se met a jour N fois moins souvent.
extern "C" void Aps5OmbresLampes_nid_no_patch(int n);
namespace Ombres {
std::atomic<int> periode {1};
std::atomic<int> tolerance {0};   // en dixiemes de millieme (unites du jeu : position en metres, axes sans unite)
std::atomic<bool> releve {false};
std::array<uint64_t, 8> ecarts {}; uint64_t permutees = 0; uint64_t champs[64] {};
struct Image { const void* lot = nullptr; uint32_t rang = 0; std::array<unsigned char, 0x100> matrice {}; uint32_t visites = 0; uint32_t encore = 0; uint64_t passage = 0; uint64_t heure = 0; };
std::array<Image, 64> images {};   // une seule tache du jeu parcourt la boucle
// plus grand ecart sur ce qui place la lampe : axes et position (+0x88 a +0xb7), portee et angle (+0xe8, +0xec), groupes et reglages (+0xf0 a +0xff) a l'octet
float Ecart(const unsigned char* a, const unsigned char* b) {
    if (std::memcmp(a + 0xf0, b + 0xf0, 16) != 0) { return 1e9f; }
    float x[14], y[14], m = 0;
    std::memcpy(x, a + 0x88, 48); std::memcpy(x + 12, a + 0xe8, 8);
    std::memcpy(y, b + 0x88, 48); std::memcpy(y + 12, b + 0xe8, 8);
    for (int k = 0; k < 14; k++) { const float d = x[k] < y[k] ? y[k] - x[k] : x[k] - y[k]; if (!(d <= m)) { m = d; } }
    return m == m ? m : 1e9f;
}
uint64_t dessinees = 0, sautees = 0, changees = 0, dite = 0, passage = 0, revenues = 0;

// [stable] (Fate, 22/12 21h45 : encore du noir sur Moyen) On ne saute plus rien tant que l'ensemble des lampes n'est pas reste le meme
// pendant plusieurs images : memes lampes, memes rangs, memes textures, memes descriptions de texture (donc meme memoire sur la carte).
// Le moindre changement fait redessiner TOUTES les ombres, quelle que soit la facon dont le jeu reutilise ses images.
constexpr uint32_t kCalme = 6;
uint32_t calme = 0;
uint64_t signature = 0, ensembles = 0, textures = 0, signature_tex = 0;
void Observer(const unsigned char* table, const unsigned char* lampes) {
    int nombre = 0;
    std::memcpy(&nombre, lampes + 0x1a20, 4);
    uint64_t h = 0xcbf29ce484222325ull ^ static_cast<uint32_t>(nombre), t = h;
    const auto meler = [](uint64_t& x, uint64_t v) { x = (x ^ v) * 0x100000001b3ull; x ^= x >> 29; };
    for (int i = 0; i < nombre && i < 16; i++) {   // 16 places : 0x9e0 + 16 x 0x104 = 0x1a20
        const auto* l = lampes + 0x9e0 + static_cast<size_t>(i) * 0x104;
        uint32_t rang = 0; std::memcpy(&rang, l + 0xf0, 4);
        const unsigned char* tex = nullptr;
        if (table != nullptr && rang < 64) { std::memcpy(&tex, table + 0x798 + static_cast<size_t>(rang) * 0x50, 8); }
        meler(h, rang); meler(h, reinterpret_cast<uint64_t>(tex));
        for (int k = 0; k < 2; k++) { uint64_t v; std::memcpy(&v, l + 0xf0 + 8 * k, 8); meler(h, v); }
        // une lampe qui bouge un peu garde sa place ; une autre lampe est a plus de 25 cm ou a une autre portee
        float f[12]; std::memcpy(f, l + 0x88, 48);
        for (int k = 9; k < 12; k++) { meler(h, static_cast<uint64_t>(static_cast<int64_t>(f[k] * 4.0f + 0.5f))); }
        if (tex != nullptr) { for (size_t o = 0xdc; o < 0x17c; o += 8) { uint64_t v; std::memcpy(&v, tex + o, 8); meler(t, v); } }
    }
    if (h != signature || t != signature_tex) {
        ensembles += h != signature; textures += t != signature_tex;
        signature = h; signature_tex = t; calme = 0;
    } else if (calme < kCalme) { ++calme; }
}

float Noter(const Image& image, const unsigned char* lampe) {
    const float e = Ecart(image.matrice.data(), lampe);
    if (releve.load(std::memory_order_relaxed)) {
        constexpr float bornes[7] {0.0f, 1e-5f, 1e-4f, 1e-3f, 1e-2f, 1e-1f, 1e8f};
        size_t k = 0;
        while (k < 7 && e > bornes[k]) { ++k; }
        ++ecarts[k];
        for (int c = 0; c < 64; c++) { champs[c] += std::memcmp(image.matrice.data() + c * 4, lampe + c * 4, 4) != 0; }
        for (const auto& autre: images) { if (&autre != &image && autre.lot != nullptr && std::memcmp(autre.matrice.data() + 0x88, lampe + 0x88, 48) == 0) { ++permutees; break; } }
    }
    return e;
}

// contexte : +0x38 images de profondeur, +0x40 lampes. Lampe (0x104 octets) : matrices, +0xf0 rang de l'image, +0xf4 groupes, +0xf8 reglages.
extern "C" __attribute__((used)) int Aps5SauterOmbre(const unsigned char* contexte, uint32_t i) {
    const int n = periode.load(std::memory_order_relaxed);
    const void* lot = nullptr;
    const unsigned char* lampes = nullptr;
    std::memcpy(&lot, contexte + 0x38, 8);
    std::memcpy(&lampes, contexte + 0x40, 8);
    const auto* lampe = lampes + 0x9e0 + static_cast<size_t>(i) * 0x104;
    uint32_t rang = 0;
    std::memcpy(&rang, lampe + 0xf0, 4);
    if (i == 0) { ++passage; Observer(static_cast<const unsigned char*>(lot), lampes); }
    if (lot == nullptr || rang >= 64) { return 0; }
    std::memcpy(&lot, static_cast<const unsigned char*>(lot) + 0x798 + static_cast<size_t>(rang) * 0x50, 8);   // la texture de profondeur elle-meme
    if (lot == nullptr) { return 0; }
    Image* image = nullptr;
    Image* vieille = &images[0];
    for (auto& e: images) {
        // [place] (Fate, video du 22/12 21h19) La texture SEULE compte : le jeu peut la donner a une lampe a un autre rang, puis revenir.
        // Avant, texture + rang : l'ancienne fiche disait « rien n'a bouge » alors que l'image contenait l'ombre d'une autre lampe.
        if (e.lot == lot) { image = &e; break; }
        if (e.lot == nullptr) { vieille = &e; break; }
        if (e.passage < vieille->passage) { vieille = &e; }
    }
    const auto heure = ::GetTickCount64();
    bool       sauter = false;
    if (image == nullptr) {
        image       = vieille;
        image->lot  = lot;
        image->rang = rang;
        std::memcpy(image->matrice.data(), lampe, image->matrice.size());
        image->visites = i;
        image->encore  = 1;
    } else if (image->passage + 1 < passage || heure - image->heure > 100) {   // absente a l'image d'avant : le jeu a pu y mettre autre chose
        ++revenues;
        std::memcpy(image->matrice.data(), lampe, image->matrice.size());
        image->visites = i;
        image->encore  = 1;
    } else if (std::memcmp(image->matrice.data(), lampe, image->matrice.size()) != 0 && !(Noter(*image, lampe) <= static_cast<float>(tolerance.load(std::memory_order_relaxed)) * 1e-4f)) {
        ++changees;
        if (image->rang != rang || !(Ecart(image->matrice.data(), lampe) <= 0.1f)) { image->encore = 1; }   // une autre lampe, pas un petit mouvement
        std::memcpy(image->matrice.data(), lampe, image->matrice.size());
        image->visites = i;
    } else {
        ++image->visites;
        sauter = n > 1 && image->visites % static_cast<uint32_t>(n) != 0 && image->encore == 0 && calme >= kCalme;   // decalees entre elles : le travail reste egal d'une image a l'autre
        image->encore = 0;   // une lampe neuve est dessinee deux images de suite : la premiere peut etre incomplete
        if (!sauter) { std::memcpy(image->matrice.data(), lampe, image->matrice.size()); }   // la tolerance se compte depuis le dernier dessin
    }
    image->rang    = rang;
    image->passage = passage;
    image->heure   = heure;
    ++(sauter ? sautees : dessinees);
    if (i == 0) {
        const auto t = ::GetTickCount64();
        if (t - dite > 10000) {
            dite = t;
            std::fprintf(stderr, "[ombres] une image sur %d : dessinees %llu, sautees %llu, lampes qui ont bouge %llu, revenues %llu, ensembles changes %llu, textures changees %llu\n", n, static_cast<unsigned long long>(dessinees),
                         static_cast<unsigned long long>(sautees), static_cast<unsigned long long>(changees), static_cast<unsigned long long>(revenues), static_cast<unsigned long long>(ensembles), static_cast<unsigned long long>(textures));
            if (releve.load()) {
                std::fprintf(stderr, "[ombres-diag] tolerance %d ; ecarts 0/1e-5/1e-4/1e-3/1e-2/1e-1/plus/reglages :", tolerance.load());
                for (const auto v: ecarts) { std::fprintf(stderr, " %llu", static_cast<unsigned long long>(v)); }
                std::fprintf(stderr, " ; deja dans une autre place %llu ; champs :", static_cast<unsigned long long>(permutees));
                for (const auto v: champs) { std::fprintf(stderr, " %llu", static_cast<unsigned long long>(v)); }
                std::fprintf(stderr, "\n");
            }
            std::fflush(stderr);
        }
    }
    return sauter ? 1 : 0;
}

bool Poser() {
    auto* base = reinterpret_cast<unsigned char*>(::GetModuleHandleW(nullptr));
    constexpr uint32_t kSite = 0xa20f03, kSuite = 0xa20f0b, kSuivante = 0xa20ed0, kPlace = 0x3b71100;
    constexpr unsigned char site[] {0x4a, 0x8b, 0x84, 0xe2, 0xf8, 0x0d, 0x00, 0x00, 0xc5, 0xf8, 0x57, 0xc0};
    constexpr unsigned char suivante[] {0x48, 0x8b, 0x85, 0x20, 0xfe, 0xff, 0xff, 0x48, 0x8b, 0x95, 0x10, 0xfe, 0xff, 0xff, 0x49, 0xff, 0xc4};
    MEMORY_BASIC_INFORMATION page {};
    if (base == nullptr || ::VirtualQuery(base + kSite, &page, sizeof(page)) == 0 || page.State != MEM_COMMIT || std::memcmp(base + kSite, site, sizeof(site)) != 0 ||
        std::memcmp(base + kSuivante, suivante, sizeof(suivante)) != 0 || ::VirtualQuery(base + kPlace, &page, sizeof(page)) == 0 || page.State != MEM_COMMIT) {
        std::fprintf(stderr, "[ombres] code du jeu non reconnu : les ombres des lampes restent calculees a chaque image\n");
        return false;
    }
    for (int i = 0; i < 0x80; i++) { if (base[kPlace + i] != 0) { return false; } }
    std::vector<unsigned char> c;
    const auto octets = [&](std::initializer_list<int> l) { for (const int v: l) { c.push_back(static_cast<unsigned char>(v)); } };
    const auto saut   = [&](uint32_t vers) { const int32_t d = static_cast<int32_t>(vers) - static_cast<int32_t>(kPlace + c.size() + 4); for (int k = 0; k < 4; k++) { c.push_back(static_cast<unsigned char>(d >> (8 * k))); } };
    octets({0x50, 0x51, 0x52, 0x56, 0x57, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});   // push rax rcx rdx rsi rdi r8 r9 r10 r11
    octets({0x48, 0x83, 0xec, 0x28, 0x48, 0x89, 0xd9, 0x44, 0x89, 0xe2, 0x48, 0xb8});         // sub rsp,28h ; mov rcx,rbx ; mov edx,r12d ; mov rax,imm64
    const auto f = reinterpret_cast<uint64_t>(&Aps5SauterOmbre);
    for (int k = 0; k < 8; k++) { c.push_back(static_cast<unsigned char>(f >> (8 * k))); }
    octets({0xff, 0xd0, 0x48, 0x83, 0xc4, 0x28, 0x85, 0xc0});                                 // call rax ; add rsp,28h ; test eax,eax
    octets({0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x41, 0x58, 0x5f, 0x5e, 0x5a, 0x59, 0x58});   // pop, sans toucher au resultat du test
    octets({0x0f, 0x85}); saut(kSuivante);                                                    // jnz lampe suivante
    octets({0x4a, 0x8b, 0x84, 0xe2, 0xf8, 0x0d, 0x00, 0x00, 0xe9}); saut(kSuite);             // instruction remplacee, puis retour
    DWORD avant = 0, ignore = 0;
    if (c.size() > 0x80 || !::VirtualProtect(base + kPlace, c.size(), PAGE_EXECUTE_READWRITE, &avant)) { return false; }
    std::memcpy(base + kPlace, c.data(), c.size());
    ::VirtualProtect(base + kPlace, c.size(), avant, &ignore);
    unsigned char appel[8] {0xe9, 0, 0, 0, 0, 0x0f, 0x1f, 0x00};
    const int32_t d = static_cast<int32_t>(kPlace) - static_cast<int32_t>(kSite + 5);
    std::memcpy(appel + 1, &d, 4);
    if (!::VirtualProtect(base + kSite, sizeof(appel), PAGE_EXECUTE_READWRITE, &avant)) { return false; }
    std::memcpy(base + kSite, appel, sizeof(appel));
    ::VirtualProtect(base + kSite, sizeof(appel), avant, &ignore);
    ::FlushInstructionCache(::GetCurrentProcess(), base + kSite, sizeof(appel));
    ::FlushInstructionCache(::GetCurrentProcess(), base + kPlace, c.size());
    return true;
}

void Installer() {
    const char* v = std::getenv("ARCHSTONE_OMBRES_LAMPES");   // absent ou 0 : le code du jeu n'est pas touche ; 1 : pose, chaque image ; sinon comme Aps5OmbresLampes_nid_no_patch (102 = Moyen)
    const int   n = v == nullptr ? 0 : std::atoi(v);
    if (n < 1) { return; }
    if (Poser()) {
        Aps5OmbresLampes_nid_no_patch(n);
        SetEnvironmentVariableA("ARCHSTONE_OMBRES_PRET", "1");
        std::fprintf(stderr, "[ombres] pose, une image sur %d\n", periode.load());
    }
}
} // namespace Ombres

// en direct : F1 et essais. Sans effet si le code du jeu n'a pas ete reconnu.
// n = periode + 10 x tolerance (dixiemes de millieme) + 1000000 x releve. Exemple : 102 = une image sur 2, tolerance 1 mm.
extern "C" void Aps5OmbresLampes_nid_no_patch(int n) {
    if (n < 0) { n = 1; }
    Ombres::releve.store(n >= 1000000);
    n %= 1000000;
    Ombres::tolerance.store(n / 10);
    const int p = n % 10;
    Ombres::periode.store(p < 1 ? 1 : (p > 4 ? 4 : p));
}
