// ThreadTag.hpp - nomme les fils hote pour le debogage.
//
// Deux effets, tous les deux TOUJOURS actifs (c'est un journal, pas un reglage) :
//   1. SetThreadDescription(GetCurrentThread(), nom) : le nom apparait dans le debogueur,
//      Process Explorer, WPR/WPA et dans le CSV de `thread-prof` (colonne "nom").
//   2. une ligne `[fil] <nom> tid=<n>` sur stderr, donc dans l'err.log du run : le tid permet
//      de recoller un fil vu dans une trace ETW (CSwitch/ReadyThread/StackWalk) a son role.
//
// A appeler en PREMIERE instruction du corps du fil (pas avant la creation) : le tid n'existe
// qu'une fois le fil demarre.
//
// En-tete volontairement inline : aucun fichier ajoute a la compilation, donc aucun changement
// de CMake. Hors Windows, seule la ligne de journal est ecrite.
#pragma once

#include <cstdio>

// Pas de WIN32_LEAN_AND_MEAN ici : il retirerait mmsystem.h/timeapi.h de <windows.h>
// et casserait les fichiers qui utilisent timeBeginPeriod (ThreadProf, SpinYield).
#ifdef _WIN32
#  include <windows.h>
#endif

namespace Arch {

inline void NameCurrentThread(const char* name)
{
    if (name == nullptr || name[0] == 0) {
        return;
    }

#ifdef _WIN32
    // 1) nom lisible par les outils. SetThreadDescription n'existe qu'a partir de Windows 10
    //    1607 : on le resout a l'execution pour ne pas dependre de l'edition de link.
    using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const auto set_description = reinterpret_cast<SetThreadDescriptionFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")));
    if (set_description != nullptr) {
        wchar_t wide[64] = {};
        MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 63);
        set_description(GetCurrentThread(), wide);
    }
    const unsigned long tid = static_cast<unsigned long>(GetCurrentThreadId());
#else
    const unsigned long tid = 0;
#endif

    // 2) le journal : une ligne par fil, au demarrage.
    std::fprintf(stderr, "[fil] %s tid=%lu\n", name, tid);
    std::fflush(stderr);
}

} // namespace Arch
