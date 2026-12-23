#pragma once
// (Claude 20/12) Leviers de reconstruction lus a chaque image, 0 ou absent = inerte (comportement d'avant).
// Ecrits par le menu (APS5 process env) ; meme lecture que les signes de temporalSigns.h.
//  ARCHSTONE_MV_JITTERED   0 = vecteurs donnes sans jitter (avant), 1 = vecteurs qui contiennent le jitter
//                           (Streamline motionVectorsJittered ; FSR : annulation du jitter, prise a la creation)
//  ARCHSTONE_JITTER_SCALE  0 = x1, 1 = x0,5, 2 = x2 (ampleur du jitter transmis)
//  ARCHSTONE_DLSS_EXPOSURE 0 = exposition du jeu, 1 = exposition auto sans texture, 2 = couleur LDR sans exposition (DEFAUT depuis 20/12 20h)
//                           (comme Longshot : DLSS cree en LDR, sans exposition)
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
#include <chrono>
namespace Libs::Graphics::Pssr {
inline unsigned ReadLever(const char* key, unsigned max) {
    char v[4]{};
    return GetEnvironmentVariableA(key, v, sizeof(v)) == 1 && v[0] >= '0' && v[0] <= char('0' + max)
               ? unsigned(v[0] - '0') : 0u;
}
inline unsigned MvJittered() { return ReadLever("ARCHSTONE_MV_JITTERED", 1); }
inline unsigned JitterScale() { return ReadLever("ARCHSTONE_JITTER_SCALE", 4); }   // 3 = x2/3, 4 = x1,5 (Claude 20/12 23h30 : sortie PSSR 4K contre 1440p)
inline unsigned ResetToken() { return ReadLever("ARCHSTONE_DLSS_RESET", 9); }   // (Claude 20/12 23h45) chaque changement = historique remis a zero
inline unsigned MvScale() { return ReadLever("ARCHSTONE_MV_SCALE", 2); }           // 0 = x1, 1 = x2/3, 2 = x1,5 (vecteurs de mouvement)
// [trainee] (Claude 21/12) DEFAUT = 1 (couleur lineaire, exposition auto). L'ancien defaut 2 (LDR) etait la cause de la
// trainee derriere le personnage : la couleur du jeu est lineaire et sombre, en LDR le DLSS ne voyait plus la difference
// entre le personnage et le decor et gardait l'ancienne image (essai hors jeu trainees-2112 : 65 % d'erreur, 2 % ainsi).
// Il ecrasait aussi les tons sombres avec les modeles L et M (modeles-2112). La grille venait de l'historique, pas de ceci.
inline unsigned DlssExposure() {
    char v[4]{};
    return GetEnvironmentVariableA("ARCHSTONE_DLSS_EXPOSURE", v, sizeof(v)) == 1 && v[0] >= '0' && v[0] <= '2'
               ? unsigned(v[0] - '0') : 1u;
}
// [trainee] (Claude 21/12) DLSS : vecteurs declares SANS gigue. Le jeu ajoute la meme gigue a la position actuelle et a la
// precedente (shader 24b08d400) : elle s'annule. ARCHSTONE_MV_JITTERED=1 = ancien defaut, moins bon hors jeu.
inline unsigned MvJitteredDlss() {
    char v[4]{};
    return GetEnvironmentVariableA("ARCHSTONE_MV_JITTERED", v, sizeof(v)) == 1 && v[0] == '1' ? 1u : 0u;
}
// (Claude 21/12 00h15) Remise a zero automatique de l'historique : apres toute interruption (> 300 ms sans
// reconstruction : chargement, menu) puis a +2, 5, 10, 20, 40, 80, 160 s (registre 00h06 : la grille = historique
// pollue au demarrage, videe par une remise a zero). ARCHSTONE_DLSS_AUTO_RESET=0 la coupe.
inline bool AutoResetEnabled() {
    char v[4]{};
    return !(GetEnvironmentVariableA("ARCHSTONE_DLSS_AUTO_RESET", v, sizeof(v)) == 1 && v[0] == '0');
}
struct AutoReset {
    std::chrono::steady_clock::time_point start{}, last{};
    unsigned step = 0;
    bool init = false;
    bool due() {
        if (!AutoResetEnabled()) return false;
        const auto now = std::chrono::steady_clock::now();
        const bool gap = !init || (now - last) > std::chrono::milliseconds(300);
        last = now;
        if (gap) { init = true; start = now; step = 0; return true; }
        static constexpr int marks[] = {2, 5, 10, 20, 40, 80, 160};
        if (step < 7 && now - start >= std::chrono::seconds(marks[step])) { ++step; return true; }
        return false;
    }
};
// One state per upscaler instance, as TemporalSigns. Apply to a fresh copy, never to the guest packet.
struct TemporalLevers {
    unsigned mv_jittered{}, jitter_scale{}, exposure{}, mv_scale{}, reset_token{};
    AutoReset auto_reset;
    template<class RequestLike>
    bool apply(RequestLike& sample) {
        const unsigned a = MvJittered(), b = JitterScale(), c = DlssExposure(), d = MvScale(), e = ResetToken();
        const bool changed = mv_jittered != a || jitter_scale != b || exposure != c || mv_scale != d || reset_token != e;
        mv_jittered = a;
        jitter_scale = b;
        exposure = c;
        mv_scale = d;
        reset_token = e;
        const float k = b == 1 ? 0.5f : b == 2 ? 2.0f : b == 3 ? (2.0f / 3.0f) : b == 4 ? 1.5f : 1.0f;
        const float m = d == 1 ? (2.0f / 3.0f) : d == 2 ? 1.5f : 1.0f;
        sample.motion_scale[0] *= m;
        sample.motion_scale[1] *= m;
        sample.jitter[0] *= k;
        sample.jitter[1] *= k;
        const bool automatic = auto_reset.due();
        return changed || automatic;
    }
};
}
