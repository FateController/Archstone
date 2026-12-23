#ifndef CORE_LIBS_PRX_LIBKERNEL_PTHREAD_MUTEXPARK_HPP
#define CORE_LIBS_PRX_LIBKERNEL_PTHREAD_MUTEXPARK_HPP

// Levier 22 mtx-win : mise en attente des mutex invites SANS objet noyau.
//
// Pourquoi. Sous MinGW, std::timed_mutex et std::recursive_timed_mutex passent par
// winpthreads : ce n'est pas l'acquisition qui coute, c'est la MISE EN ATTENTE (contention),
// ou winpthreads cree un objet noyau. Le jeu prend scePthreadMutexLock ~4 fois par image avec
// contention : ~275 a 409 creations/s mesurees, dont ~150/s ne sont jamais refermees
// (fuite de type Event : 47 102 handles sur 51 319, +154/s de croissance nette).
//
// Ce que fait ce fichier. Il ne remplace PAS le verrou : native.try_lock() reste le seul
// moyen d'acquerir, et il ne cree aucun objet noyau tant qu'il reussit. On remplace
// uniquement le parking, c'est-a-dire ce qui se passe quand try_lock echoue, par un motif
// futex WaitOnAddress : un mot de 4 octets par mutex, aucune allocation, aucun handle,
// aucun appel a winpthreads.
//
// Motif anti-reveil-perdu. L'attende annonce _park = 1 AVANT son dernier essai de
// try_lock ; WaitOnAddress compare ensuite ce mot a 1 de facon atomique cote noyau. Si le
// deverrouilleur a remis le mot a 0 entre-temps, la comparaison echoue et l'attente rend la
// main immediatement : l'annonce ne peut donc pas etre perdue entre le dernier essai et
// l'endormissement. Cote deverrouilleur, le mot est remis a 0 APRES le deverrouillage et
// WakeByAddressAll n'est appele que si un attende etait annonce (voir Mutex.cpp).
//
// Hors Windows (auto-test hote seulement) le meme motif utilise atomic::wait/notify_all,
// qui a exactement la semantique de WaitOnAddress/WakeByAddressAll. Les deux implementations
// sont dans ce fichier pour que l'auto-test execute la MEME boucle que le PRX.
//
// Hors levier (niveau 0) rien de ce fichier n'est appele : ni attente, ni compteur, ni champ.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#include <windows.h>
#else
#include <thread>
#endif

namespace MutexPark {

// Valeur annoncee dans le mot de reveil : "quelqu'un va s'endormir".
constexpr std::uint32_t kAnnounced = 1;
// Essais avant la premiere annonce : le meme ordre de grandeur que les PARK_SPINS de
// TimedWait (1000) serait inutile ici, try_lock a deja ete tente par spinAcquire en amont.
constexpr unsigned kFirstSpins = 64;
// Plafond d'une attente quand il y a un delai : le code actuel (Mutex.cpp, Timedlock)
// redecoupe deja le delai en tranches de 100 ms, on garde ce comportement.
constexpr unsigned kSliceMs = 100;
// INFINITE, sans inclure windows.h dans l'auto-test hote.
constexpr unsigned long kInfinite = 0xFFFFFFFFul;

// Compteurs du levier. Jamais lus ni ecrits quand le levier est a 0 : le pointeur passe a
// Acquire() est alors nul.
struct Counters {
    std::atomic<std::uint64_t> acquires {0};   // acquisitions reussies par cette boucle
    std::atomic<std::uint64_t> rounds {0};     // tours de boucle de parking
    std::atomic<std::uint64_t> waits {0};      // WaitOnAddress effectifs
    std::atomic<std::uint64_t> waitNanos {0};  // duree cumulee des attentes
    std::atomic<std::uint64_t> wakes {0};      // appels a WakeByAddressAll
    std::atomic<std::uint64_t> timeouts {0};   // sorties par delai expire
};

inline void Pause() noexcept {
#if defined(_WIN32)
    YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}

#if defined(_WIN32)

using WaitOnAddressFn = BOOL(WINAPI*)(volatile void*, const void*, SIZE_T, DWORD);
using WakeByAddressFn = void(WINAPI*)(volatile void*);

struct AddressApi {
    WaitOnAddressFn wait = nullptr;
    WakeByAddressFn wakeAll = nullptr;

    [[nodiscard]] bool ok() const noexcept { return wait != nullptr && wakeAll != nullptr; }
};

// Resolution a l'execution, volontairement : libkernel.prx importe deja GetModuleHandleW et
// GetProcAddress (KERNEL32.dll), alors qu'une reference directe a WaitOnAddress aurait ajoute
// une importation a api-ms-win-core-synch-l1-2-0.dll (absent de la table d'importations
// actuelle du PRX, et absent de libkernel32.a de ce toolchain). Aucune importation n'est donc
// ajoutee au PRX ; si la resolution echoue, le levier se desactive (voir MtxWinLevel).
//
// WakeByAddressSingle n'est volontairement pas utilise comme repli : reveiller un seul
// attende alors que plusieurs sont endormis sur un delai infini les bloquerait pour de bon.
inline const AddressApi& Address() {
    static const AddressApi api = [] {
        AddressApi resolved {};
        HMODULE module = GetModuleHandleW(L"kernelbase.dll");
        if (module == nullptr) module = GetModuleHandleW(L"kernel32.dll");
        if (module == nullptr) return resolved;
        resolved.wait = reinterpret_cast<WaitOnAddressFn>(reinterpret_cast<void*>(GetProcAddress(module, "WaitOnAddress")));
        resolved.wakeAll = reinterpret_cast<WakeByAddressFn>(reinterpret_cast<void*>(GetProcAddress(module, "WakeByAddressAll")));
        return resolved;
    }();
    return api;
}

// Attente sur le mot. Rend true si reveille (ou si l'attente a echoue faute d'API, auquel cas
// la boucle retente : aucun blocage possible).
inline bool Wait(std::atomic<std::uint32_t>& park, std::uint32_t expected, unsigned long millis) noexcept {
    const AddressApi& api = Address();
    if (!api.ok()) return false;
    return api.wait(reinterpret_cast<volatile void*>(&park), &expected, sizeof(expected),
                    static_cast<DWORD>(millis)) != 0;
}

inline void WakeAll(std::atomic<std::uint32_t>& park, Counters* counters) noexcept {
    const AddressApi& api = Address();
    if (!api.ok()) return;
    api.wakeAll(reinterpret_cast<volatile void*>(&park));
    if (counters != nullptr) counters->wakes.fetch_add(1, std::memory_order_relaxed);
}

#else

// Auto-test hote uniquement : meme semantique que WaitOnAddress, sans noyau Windows.
// L'attente infinie passe par atomic::wait, qui bloque et reveille comme le noyau. L'attente
// bornee, elle, ne peut pas etre exprimee avec libc++ d'Apple (pas de wait_for/wait_until) :
// on veille la tranche demandee puis on rend la main. La boucle reste identique et correcte
// (elle reessaie try_lock apres chaque tranche) ; seule la granularite du reveil differe, et
// elle ne concerne QUE cet auto-test : dans le PRX c'est WaitOnAddress qui borne l'attente.
inline bool Wait(std::atomic<std::uint32_t>& park, std::uint32_t expected, unsigned long millis) noexcept {
    if (millis == kInfinite) {
        park.wait(expected, std::memory_order_relaxed);
        return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(millis));
    return false;
}

inline void WakeAll(std::atomic<std::uint32_t>& park, Counters* counters) noexcept {
    park.notify_all();
    if (counters != nullptr) counters->wakes.fetch_add(1, std::memory_order_relaxed);
}

#endif

// Boucle d'acquisition : try_lock d'abord (aucun objet noyau), annonce + attente ensuite.
//
// deadlineNanos a la meme base que now() (monotone, en nanosecondes) ; nullptr = attente
// infinie. Une attente est plafonnee a kSliceMs quand il y a un delai. Rend false seulement
// quand le delai est expire et que le dernier try_lock echoue (meme contrat que
// TimedWait::ParkAcquire : le dernier essai a toujours lieu).
template <class TTryLock, class TNow>
bool Acquire(std::atomic<std::uint32_t>& park, TTryLock tryLock, const std::uint64_t* deadlineNanos,
             TNow now, Counters* counters = nullptr) {
    for (unsigned spin = 0; spin < kFirstSpins; ++spin) {
        if (tryLock()) {
            if (counters != nullptr) counters->acquires.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        Pause();
    }
    for (;;) {
        if (counters != nullptr) counters->rounds.fetch_add(1, std::memory_order_relaxed);
        // Annonce AVANT le dernier essai : c'est ce qui interdit le reveil perdu.
        park.store(kAnnounced, std::memory_order_relaxed);
        if (tryLock()) {
            park.store(0, std::memory_order_relaxed);
            if (counters != nullptr) counters->acquires.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        unsigned long slice = kInfinite;
        if (deadlineNanos != nullptr) {
            const std::uint64_t at = now();
            if (at >= *deadlineNanos) {
                park.store(0, std::memory_order_relaxed);
                if (counters != nullptr) counters->timeouts.fetch_add(1, std::memory_order_relaxed);
                return tryLock();
            }
            const std::uint64_t remainingMs = (*deadlineNanos - at + 999999ULL) / 1000000ULL;
            slice = static_cast<unsigned long>(remainingMs < kSliceMs ? (remainingMs == 0 ? 1 : remainingMs) : kSliceMs);
        }
        const std::uint64_t before = counters != nullptr ? now() : 0;
        const bool woken = Wait(park, kAnnounced, slice);
        park.store(0, std::memory_order_relaxed);
        if (counters != nullptr) {
            counters->waits.fetch_add(1, std::memory_order_relaxed);
            const std::uint64_t after = now();
            if (after > before) counters->waitNanos.fetch_add(after - before, std::memory_order_relaxed);
        }
        static_cast<void>(woken);
        if (tryLock()) {
            if (counters != nullptr) counters->acquires.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (deadlineNanos != nullptr && now() >= *deadlineNanos) {
            if (counters != nullptr) counters->timeouts.fetch_add(1, std::memory_order_relaxed);
            return tryLock();
        }
    }
}

// Deverrouillage : a appeler le mot deja remis a 0 par le deverrouilleur, juste apres le
// deverrouillage lui-meme. Un reveil de trop ne coute rien, un reveil manque bloque.
inline void WakeAfterUnlock(std::atomic<std::uint32_t>& park, Counters* counters) noexcept {
    if (park.exchange(0, std::memory_order_relaxed) != 0) WakeAll(park, counters);
}

}  // namespace MutexPark

#endif
