#pragma once

#include <cstdlib>
#include <type_traits>

namespace Host {

// Un thread_local dont le destructeur n'est pas trivial est detruit par le runtime
// mingw au retour du fil, alors que le stockage TLS du fil est deja libere : le
// destructeur relit puis libere de la memoire morte. C'est la cause des arrets
// intermittents du port (lecture dans std::__cxx11::basic_string::~basic_string
// appelee depuis run_thread_dtor_list, puis 0xc0000374 signale par ntdll).
//
// On alloue donc a la premiere utilisation et on ne detruit jamais : le bloc
// appartient au fil pour toute sa vie, le systeme le rend a la fin du processus.
//
// Le premier parametre est un TAG : une structure vide declaree au site d'appel.
// Il est obligatoire, sinon deux sites qui demandent le meme type T partageraient
// le meme slot thread_local (une seule variable statique par instantiation) et
// se marcheraient dessus. Le tag rend chaque site independant, sans avoir a
// nommer l'objet ni a le sortir de sa fonction.
//
//   struct SecondRangesTls {};
//   auto& second_ranges = Host::ThreadLocalLeak<SecondRangesTls, std::vector<GuestRange>>();
//
// Pas d'arguments : l'objet est construit une seule fois, par defaut, a la premiere
// utilisation. Un parametre serait evalue a chaque appel et recrerait la ressource
// (un handle par sommeil, par exemple) sans que ca se voie.
template <typename Tag, typename T>
[[nodiscard]] T& ThreadLocalLeak() {
    static_assert(!std::is_trivially_destructible_v<T>,
                  "ThreadLocalLeak ne sert qu'aux types a destructeur non trivial : "
                  "pour un type trivial, garder le thread_local et le prouver par static_assert");
    static_assert(std::is_empty_v<Tag>, "le tag doit etre une structure vide declaree au site d'appel");
    thread_local T* slot = new T();
    return *slot;
}

// Preuve a mettre a cote de chaque thread_local qui reste : le type n'a pas de
// destructeur, donc le runtime n'a rien a detruire au retour du fil.
template <typename T>
inline constexpr bool TriviallyDestructible = std::is_trivially_destructible_v<T>;

#ifndef NDEBUG
namespace Detail {
// Son destructeur est explicite : c'est le cas qui pose probleme dans le port.
struct SelfTestProbe {
    int v = 0;
    ~SelfTestProbe() {}
};

// Deux tags differents pour le meme T doivent donner deux adresses differentes,
// et deux appels avec le meme tag la meme adresse. Verifie au demarrage en debug :
// sans cela, une collision de slot repasserait inapercue jusqu'a une corruption.
inline bool SlotsAreDistinct() {
    struct SelfTestTagOne {};
    struct SelfTestTagTwo {};
    SelfTestProbe& a  = ThreadLocalLeak<SelfTestTagOne, SelfTestProbe>();
    SelfTestProbe& b  = ThreadLocalLeak<SelfTestTagTwo, SelfTestProbe>();
    SelfTestProbe& a2 = ThreadLocalLeak<SelfTestTagOne, SelfTestProbe>();
    return (&a != &b) && (&a == &a2);
}
// Verifie a l'initialisation du binaire (debug uniquement) : deux tags differents
// donnent bien deux blocs. Si un jour l'implementation repartage un slot, le
// programme s'arrete au demarrage au lieu de corrompre la memoire en jeu.
struct SelfTestRunner {
    SelfTestRunner() {
        if (!SlotsAreDistinct()) {
            std::abort();
        }
    }
};

[[maybe_unused]] static SelfTestRunner g_threadLocalLeakSelfTest;
} // namespace Detail
#endif

} // namespace Host
