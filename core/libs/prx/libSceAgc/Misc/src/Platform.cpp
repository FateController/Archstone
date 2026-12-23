#include "prx/libSceAgc/Misc/include/Platform.hpp"
#include "prx/libSceAgc/Command/include/Packet.hpp"

#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

namespace {

// Le mode PS5 Pro (Trinity) n'est pas offert au jeu par defaut : la reponse est false en dur,
// ce qui masque le chemin PSSR (upscaler/dlss.cpp et upscaler/fsr.cpp du renderer hote).
// Deux leviers, tous deux a 0 par defaut : APS5_TRINITY (cote portage) et ARCH_TRINITY (le nom
// qu'emploie la reference amont). Absents ou "0" : comportement inchange a l'octet pres.
[[nodiscard]] bool TrinityRequested() {
#ifdef _WIN32
    static const bool value = [] {
        const wchar_t* port  = _wgetenv(L"APS5_TRINITY");
        const wchar_t* amont = _wgetenv(L"ARCH_TRINITY");
        const bool     par_port  = port != nullptr && port[0] == L'1';
        const bool     par_amont = amont != nullptr && amont[0] == L'1';
        return par_port || par_amont;
    }();
#else
    static const bool value = [] {
        const char* port  = std::getenv("APS5_TRINITY");
        const char* amont = std::getenv("ARCH_TRINITY");
        const bool  par_port  = port != nullptr && port[0] == '1';
        const bool  par_amont = amont != nullptr && amont[0] == '1';
        return par_port || par_amont;
    }();
#endif
    return value;
}

} // namespace

int APS5_VABI sceAgcGetIsTrinityMode(bool* isTrinityMode) {
    Agc::Command::CheckAddress(reinterpret_cast<std::uintptr_t>(isTrinityMode), alignof(bool), __func__);
    const bool trinity = TrinityRequested();
    Agc::Command::Require(GuestCopyOut_nid_no_patch(isTrinityMode, &trinity, sizeof(trinity)), __func__, "destination pointer is not writable");
    return 0;
}

}
