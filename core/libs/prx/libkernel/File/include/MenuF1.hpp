#pragma once
// [menu-f1] (Claude 22/12, decision de Fate 01h31) Le reglage « Mode visuel » du jeu (Performance / Cinematique) charge un autre
// renderconfig_ps5_*.txt, dont r_Wants4K : « Cinematique » passe en 4K (mode 4) et sort du chemin DLSS / FSR / TAA du port.
// 1) quel que soit ce choix, le jeu recoit la configuration Performance ; 2) les textes de ce reglage renvoient au menu F1.
// Les fichiers du jeu ne sont jamais modifies : copies dans le dossier temporaire. ARCHSTONE_MENU_F1=0 coupe tout.
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
namespace MenuF1 {
inline bool Actif() {
    static const bool on = [] { const char* v = std::getenv("ARCHSTONE_MENU_F1"); return v == nullptr || v[0] != '0'; }();
    return on;
}
inline std::string Bas(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline std::string Textes(const std::string& texte, bool francais, int* changes) {
    struct Ligne { std::string_view cle, fr, en; };
    static constexpr Ligne lignes[] = {
        {"VISUAL_MODE_OPTION_PERFORMANCE:", "F1", "F1"},
        {"VISUAL_MODE_OPTION_CINEMATIC:", "F1", "F1"},
        {"VISUAL_MODE_OPTION_TRINITY:", "F1", "F1"},
        {"VISUAL_MODE_OPTION_LOWENERGY:", "F1", "F1"},
        {"SETTINGS_ENTRY_VISUAL_MODE:", "Graphismes PC", "PC graphics"},
        {"SETTINGS_TOOLTIP_DISPLAY_VISUAL_MODE:", "Tous les r\xc3\xa9glages graphiques sont dans le menu Archstone : touche F1, ou Start + Select \xc3\xa0 la manette.",
         "All graphics settings are in the Archstone menu: press F1, or Start + Select on a controller."}};
    std::string out;
    out.reserve(texte.size() + 128);
    *changes = 0;
    for (std::size_t at = 0; at < texte.size();) {
        auto end = texte.find('\n', at);
        if (end == std::string::npos) end = texte.size();
        const std::string_view ligne(texte.data() + at, end - at);
        const Ligne* trouve = nullptr;
        for (const auto& l : lignes) if (ligne.substr(0, l.cle.size()) == l.cle) trouve = &l;
        const auto egal = ligne.find('=');
        if (trouve != nullptr && egal != std::string_view::npos) {
            out.append(ligne.substr(0, egal + 1));
            out.append(francais ? trouve->fr : trouve->en);
            ++*changes;
        } else {
            out.append(ligne);
        }
        if (end < texte.size()) out += '\n';
        at = end + 1;
    }
    return out;
}
// Remplace le chemin reel d'un fichier ouvert en lecture. Echec = fichier d'origine.
inline void Rediriger(std::filesystem::path& native) {
    if (!Actif()) return;
    const std::string nom = Bas(native.filename().string());
    if (nom == "renderconfig_ps5_high.txt" || nom == "renderconfig_ps5_lowenergy.txt") {
        std::error_code e;
        auto perf = native.parent_path() / "renderconfig_ps5_perf.txt";
        if (!std::filesystem::exists(perf, e)) return;
        std::fprintf(stderr, "[menu-f1] %s demande : configuration Performance gardee\n", nom.c_str());
        std::fflush(stderr);
        native = std::move(perf);
        return;
    }
    if (nom.size() < 9 || nom.compare(0, 3, "ui.") != 0 || nom.compare(nom.size() - 5, 5, ".ctxt") != 0) return;
    static std::mutex verrou;
    static std::map<std::string, std::filesystem::path> copies;
    std::lock_guard garde(verrou);
    const auto cle = native.string();
    if (const auto deja = copies.find(cle); deja != copies.end()) { native = deja->second; return; }
    auto& resultat = copies[cle];
    resultat = native;
    std::ifstream in(native, std::ios::binary);
    if (!in) return;
    const std::string texte((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    int changes = 0;
    const std::string nouveau = Textes(texte, nom == "ui.fr.ctxt" || nom == "ui.fr-ca.ctxt", &changes);
    if (changes == 0) return;
    std::error_code e;
    const auto copie = std::filesystem::temp_directory_path(e) / ("archstone-menu-f1-" + nom);
    if (e) return;
    {
        std::ofstream out(copie, std::ios::binary | std::ios::trunc);
        out.write(nouveau.data(), static_cast<std::streamsize>(nouveau.size()));
        out.close();
        if (!out) return;
    }
    std::fprintf(stderr, "[menu-f1] %s : %d textes du mode visuel renvoient a F1\n", nom.c_str(), changes);
    std::fflush(stderr);
    resultat = copie;
    native = copie;
}
}
