#pragma once
// [shaders-pro] (Claude 21/12) En mode PS5 Pro (necessaire au DLSS / FSR) le jeu charge xxx_trinity.csdr au lieu de xxx.csdr.
// Ses versions d'eclairage sont environ 10 fps plus lentes sur RTX 5060 Ti (parties du 21/12 22h56 et 23h20). On rend donc la
// version PS5 normale, SAUF pour les etapes d'apres la reconstruction : elles seules appliquent l'exposition a l'image
// que rend le DLSS (sinon image presque noire). Comparaison des 546 paires : Archstone-Essais/shaders-pro-2112.
// ARCHSTONE_SHADERS_PRO=1 : tout garder en version PS5 Pro.
#include <cctype>
#include <string>
#include <string_view>
namespace ShadersPro {
inline std::string VersionNormale(std::string_view chemin) {   // vide = garder le fichier demande
    std::string bas(chemin);
    for (auto& c : bas) c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    constexpr std::string_view fin = "_trinity.csdr";
    if (bas.size() <= fin.size() || bas.compare(bas.size() - fin.size(), fin.size(), fin) != 0) return {};
    for (const char* garde : {"/bloom/", "/postprocessing/", "/depthoffield/", "/temporalaa/", "/displaytexture/",
                              "/preparereactivemask/", "/shaderuicompose/", "/particle-translucent/"})
        if (bas.find(garde) != std::string::npos) return {};
    return std::string(chemin.substr(0, chemin.size() - fin.size())) + ".csdr";
}
}
