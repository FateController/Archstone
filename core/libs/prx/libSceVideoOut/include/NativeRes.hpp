#ifndef CORE_LIBS_PRX_LIBSCEVIDEOOUT_INCLUDE_NATIVERES_HPP
#define CORE_LIBS_PRX_LIBSCEVIDEOOUT_INCLUDE_NATIVERES_HPP

// Levier 36 : resolution native demandee a l'invite (APS5_NATIVE_RES, puis liaison\native-res.txt).
//
// Mesure de depart : le jeu demande 3840x2160 au VideoOut invite et le presentateur upscale vers
// l'ecran (2560x1440 chez le joueur : "guest 3840x2160 presented at 2560x1440, delta 1.5000").
// Patcher les descripteurs du binaire et la table de modes ne change rien : la taille vient de
// l'invite. Ce module substitue donc la taille AU POINT D'ENTREE de l'API, pour que ce soit
// l'invite qui alloue et rende a la taille choisie : plus de rendu 4K quand on demande 1440p.
//
// 0 (defaut) = inchange : une seule lecture de booleen, aucun journal, aucun cout.

#include <cstdint>

namespace VideoOut::NativeRes {

struct Mode {
    bool armed = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Lu une seule fois : env APS5_NATIVE_RES, sinon liaison\native-res.txt (memes chemins candidats
// que le lanceur : cwd, dossier de l'exe et ses parents). Ne jette jamais.
const Mode& Configured() noexcept;
// Only switch output modes between complete sets of main display buffers.
void RequestOutput(bool use1440) noexcept;
const Mode& NextOutput() noexcept;
void CommitOutput(const Mode& mode) noexcept;
bool SubstituteFor(const Mode& mode, std::uint32_t* width, std::uint32_t* height, const char* source) noexcept;

inline bool Armed() noexcept { return Configured().armed; }

// Remplace *width x *height par la taille du levier. Le ratio demande est conserve : si l'invite
// demande un ratio different de plus de 1 %, la cible est un "contain" dans la taille choisie.
// Refuse proprement (journal + false, taille inchangee) si la cible serait PLUS GRANDE que la
// demande : l'invite a alloue pour sa taille, on ne peut pas lui faire lire plus loin.
// Retourne false sans rien toucher si le levier est desarme ou si la taille est deja correcte.
bool Substitute(std::uint32_t* width, std::uint32_t* height, const char* source) noexcept;

// Instrumentation d'un point d'entree qui porte un mode et non une taille
// (sceVideoOutConfigureOutput) : une seule ligne, pour prouver qu'il a ete inspecte.
void ReportModeOnly(const char* source, std::uint64_t mode) noexcept;

// Taille REELLEMENT appliquee aux buffers (memoire du levier) : 0 = aucune substitution acceptee.
// Mise a jour par ApplyNativeRes (Buffer.cpp) UNIQUEMENT quand la substitution est acceptee,
// remise a 0 quand elle est refusee (pitch trop court, cible plus grande que la demande) : une
// cible refusee n'est pas une taille allouee par l'invite.
void SetAppliedSize(std::uint32_t width, std::uint32_t height) noexcept;
void ClearAppliedSize() noexcept;

// Statut de resolution (sceVideoOutGetResolutionStatus) : *width x *height entre avec la taille
// enregistree par l'invite et ressort avec la taille a ANNONCER, qui est toujours une taille
// reelle : la derniere taille appliquee si elle existe, sinon la taille enregistree inchangee.
// Jamais la cible demandee seule. Si le levier est desarme, ou arme sans qu'aucune substitution
// n'ait ete appliquee, la valeur ressort identique a l'octet pres a celle du code d'origine.
// Journalise une seule fois par valeur de statut :
//   [native-res] statut=WxH (applique=WxH, demande=WxH)     (applique=0x0 = aucune)
void StatusSize(std::uint32_t* width, std::uint32_t* height) noexcept;

// "[native-res] total substitutions=<n>" (fermeture de port + sortie du processus).
void ReportTotal() noexcept;

}

#endif
