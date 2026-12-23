#ifndef CORE_LIBS_PRX_LIBKERNEL_PTHREAD_NATIVEMUTEX_HPP
#define CORE_LIBS_PRX_LIBKERNEL_PTHREAD_NATIVEMUTEX_HPP

// Levier 23 mtx-destroy : rendre aux mutex invites un destructeur qui detruit vraiment.
//
// Ce que fait le chemin d'aujourd'hui, mesure sur l'hote (ucrt64 g++ 16.2, libwinpthread-1.dll
// du joueur, 1000 objets par ligne, GetProcessHandleCount) :
//
//   std::mutex                   new=+1000  premier lock=+1000  delete=  +0    -> rendu
//   std::timed_mutex             new=+1000  premier lock=+1000  delete=  +0    -> rendu
//   std::recursive_mutex         new=   +0  premier lock=+1000  delete=+1000   -> PERDU
//   std::recursive_timed_mutex   new=   +0  premier lock=+1000  delete=+1000   -> PERDU
//
// Autrement dit : winpthreads cree un objet noyau (un Event) par mutex, et un seul ; pour les
// types NON recursifs le destructeur de libstdc++ le rend ; pour les types RECURSIFS il ne le
// rend pas. `_rmtx` de PthreadMutexPrivate est un std::recursive_timed_mutex : chaque mutex
// invite de type recursif qui est verrouille puis detruit perd donc son Event, pour toujours.
// La fuite est proportionnelle au nombre de mutex recursifs crees et contestes, pas au nombre
// de prises : c'est bien la forme de la fuite mesuree (154 handles/s nets).
//
// (L'hypothese de depart - "le destructeur de std::timed_mutex est trivial" - est donc exacte
// pour les types recursifs et fausse pour std::timed_mutex sur ce toolchain : la sonde
// liaison/mtxdestroy-probe.cpp, jointe, tranche. Le levier n'en reste pas moins valable : il
// remplace les deux types par un mutex explicitement initialise et explicitement detruit, donc
// il ferme la fuite recursive et ne peut pas en ouvrir une autre.)
//
// A 0 (defaut) : rien ne change. Le type porte un std::timed_mutex / std::recursive_timed_mutex
// (hors _WIN32, NativeMutex EST std::timed_mutex), construit exactement comme aujourd'hui,
// appele exactement comme aujourd'hui. Aucun appel pthread_*, aucun objet noyau supplementaire,
// aucune allocation supplementaire, aucune ligne de log.
//
// A 1 : le mutex porte un pthread_mutex_t a nous, initialise a la construction avec le type
// POSIX equivalent (PTHREAD_MUTEX_NORMAL pour NativeMutex, PTHREAD_MUTEX_RECURSIVE pour
// NativeRecursiveMutex), et detruit dans le destructeur par pthread_mutex_destroy. Le
// std::timed_mutex n'est alors meme pas construit (il est dans un std::optional laisse vide) :
// un seul objet noyau par mutex, et il est rendu.
//
// A 2 : idem, plus une destruction explicite dans scePthreadMutexDestroy avant le delete
// (ceinture et bretelles). L'operation est idempotente (drapeau _alive) : un second
// pthread_mutex_destroy n'est jamais emis sur le meme objet.
//
// Le mode est fige a la CONSTRUCTION de l'objet et ne change plus : un objet cree a 0 reste a 0
// meme si le levier est arme ensuite, et un objet cree a 1 reste a 1 meme si le levier retombe
// a 0. C'est ce qui interdit qu'un mutex soit verrouille par un chemin et deverrouille par
// l'autre, donc le basculement a chaud (relecture 500 ms) ne peut pas casser l'exclusion
// mutuelle.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <optional>
#include <type_traits>

#ifdef _WIN32
#include <pthread.h>
#endif

namespace MtxDestroy {

// Compteurs du levier 23, lus seulement par le rapport periodique. Noms du rapport : crees,
// detruits, en_vie = crees - detruits, acq, attentes, reveils, delais.
struct Counters {
    std::atomic<std::uint64_t> created{0};       // pthread_mutex_init reussis
    std::atomic<std::uint64_t> destroyed{0};     // pthread_mutex_destroy reussis (rc == 0)
    std::atomic<std::uint64_t> acquires{0};      // prises reussies par le chemin natif
    std::atomic<std::uint64_t> waits{0};         // prises qui ont du attendre (try_lock a echoue)
    std::atomic<std::uint64_t> wakes{0};         // attentes sorties par un reveil (pas par expiration)
    std::atomic<std::uint64_t> timeouts{0};      // attentes sorties par expiration du delai
    std::atomic<std::uint64_t> busy{0};          // pthread_mutex_destroy -> EBUSY (mutex encore tenu)
    std::atomic<std::uint64_t> doubles{0};       // destroy demande sur un mutex deja detruit
    std::atomic<std::uint64_t> failures{0};      // init ou lock en echec inattendu
};

struct State {
    std::atomic<int> level{0};
    Counters counters;
};

// Jamais detruit : les destructeurs de PthreadMutexPrivate peuvent courir a la sortie du
// processus, apres la destruction des statiques d'un autre translation unit. Un objet de
// 150 octets fuit volontairement pour que les compteurs restent lisibles jusqu'au bout.
inline State& Global() noexcept {
    static State* state = new State();
    return *state;
}

inline int Level() noexcept {
    return Global().level.load(std::memory_order_relaxed);
}

inline void SetLevel(int level) noexcept {
    Global().level.store(level < 0 ? 0 : level, std::memory_order_relaxed);
}

inline std::uint64_t Load(const std::atomic<std::uint64_t>& value) noexcept {
    return value.load(std::memory_order_relaxed);
}

} // namespace MtxDestroy

#ifdef _WIN32

// Verrou d'initialisation des mutex natifs. Il n'est touche qu'a la construction d'un mutex
// natif (jamais a 0), et il est le seul std::mutex supplementaire du processus.
inline std::mutex& MtxDestroyInitGate() {
    static std::mutex gate;
    return gate;
}

// Journal limite : les 8 premiers evenements de chaque espece, pour ne pas noyer la console.
inline void MtxDestroyLog(const char* what, const void* object) {
    static std::atomic<int> emitted{0};
    if (emitted.fetch_add(1, std::memory_order_relaxed) >= 8)
        return;
    std::fprintf(stderr, "[mtx] %s %p\n", what, object);
    std::fflush(stderr);
}

template <bool kRecursive>
class NativeTimedMutexImpl {
public:
    NativeTimedMutexImpl() {
        // Mode fige ici, pour toute la vie de l'objet (voir l'en-tete).
        if (MtxDestroy::Level() != 0 && InitializeNative())
            return;
        // Chemin 0, ou repli si l'initialisation native a echoue : le mutex standard, celui
        // d'aujourd'hui, construit au meme endroit et de la meme facon.
        _std.emplace();
    }

    ~NativeTimedMutexImpl() {
        DestroyNative();
    }

    NativeTimedMutexImpl(const NativeTimedMutexImpl&) = delete;
    NativeTimedMutexImpl& operator=(const NativeTimedMutexImpl&) = delete;

    bool try_lock() noexcept {
        if (!_native)
            return _std->try_lock();
        if (pthread_mutex_trylock(&_mutex) == 0) {
            MtxDestroy::Global().counters.acquires.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    void lock() {
        if (!_native) {
            _std->lock();
            return;
        }
        if (pthread_mutex_trylock(&_mutex) == 0) {
            MtxDestroy::Global().counters.acquires.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        MtxDestroy::Global().counters.waits.fetch_add(1, std::memory_order_relaxed);
        const int rc = pthread_mutex_lock(&_mutex);
        if (rc != 0) {
            // N'arrive pas avec un mutex NORMAL/RECURSIVE valide (ni EINVAL ni EDEADLK ne sont
            // atteignables ici, le shim gere la recursion par son propre compteur). On compte
            // et on rend la main : mieux vaut un compteur non nul qu'un blocage silencieux.
            MtxDestroy::Global().counters.failures.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        MtxDestroy::Global().counters.acquires.fetch_add(1, std::memory_order_relaxed);
        MtxDestroy::Global().counters.wakes.fetch_add(1, std::memory_order_relaxed);
    }

    void unlock() noexcept {
        if (!_native) {
            _std->unlock();
            return;
        }
        if (pthread_mutex_unlock(&_mutex) != 0)
            MtxDestroy::Global().counters.failures.fetch_add(1, std::memory_order_relaxed);
    }

    // pthread_mutex_timedlock attend un timespec ABSOLU en CLOCK_REALTIME : on convertit le
    // point d'echeance de n'importe quelle horloge en "maintenant reel + restant".
    template <class TClock, class TDuration>
    bool try_lock_until(const std::chrono::time_point<TClock, TDuration>& deadline) {
        if (!_native)
            return _std->try_lock_until(deadline);
        if (pthread_mutex_trylock(&_mutex) == 0) {
            MtxDestroy::Global().counters.acquires.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        const auto remaining = deadline - TClock::now();
        if (remaining <= decltype(remaining)::zero())
            return false;
        timespec absolute{};
        if (!RealtimeIn(std::chrono::duration_cast<std::chrono::nanoseconds>(remaining), absolute))
            return false;
        return TimedAcquire(absolute);
    }

    template <class TRep, class TPeriod>
    bool try_lock_for(const std::chrono::duration<TRep, TPeriod>& timeout) {
        if (!_native)
            return _std->try_lock_for(timeout);
        if (pthread_mutex_trylock(&_mutex) == 0) {
            MtxDestroy::Global().counters.acquires.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (timeout <= std::chrono::duration<TRep, TPeriod>::zero())
            return false;
        timespec absolute{};
        if (!RealtimeIn(std::chrono::duration_cast<std::chrono::nanoseconds>(timeout), absolute))
            return false;
        return TimedAcquire(absolute);
    }

    // Destruction idempotente : un second appel ne fait rien (jamais deux
    // pthread_mutex_destroy sur le meme objet). Rend true si CET appel a detruit quelque chose.
    bool DestroyNative() noexcept {
        if (!_native)
            return false;                       // objet reste sur std::timed_mutex : rien a detruire
        if (!_alive.load(std::memory_order_acquire)) {
            // Deja detruit : c'est le cas " bretelles " du niveau 2 (destroy explicite puis
            // destructeur), ou un destroy demande deux fois cote invite.
            MtxDestroy::Global().counters.doubles.fetch_add(1, std::memory_order_relaxed);
            MtxDestroyLog("DESTRUCT actif=0 (deja detruit, ignore)", &_mutex);
            return false;
        }
        const int rc = pthread_mutex_destroy(&_mutex);
        if (rc == 0) {
            _alive.store(false, std::memory_order_release);
            MtxDestroy::Global().counters.destroyed.fetch_add(1, std::memory_order_relaxed);
            MtxDestroyLog("DESTRUCT actif=1 (pthread_mutex_destroy effectif)", &_mutex);
            return true;
        }
        if (rc == EBUSY) {
            // Mutex encore tenu : on ne detruit pas, on le dit. Un EBUSY ne doit pas se
            // transformer en corruption silencieuse.
            MtxDestroy::Global().counters.busy.fetch_add(1, std::memory_order_relaxed);
            MtxDestroyLog("DESTRUCT EBUSY (mutex encore tenu, non detruit)", &_mutex);
            return false;
        }
        MtxDestroy::Global().counters.failures.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bool NativeAlive() const noexcept { return _alive.load(std::memory_order_acquire); }
    bool NativeMode() const noexcept { return _native; }
    pthread_mutex_t* native_handle() noexcept { return _native ? &_mutex : nullptr; }

private:
    bool TimedAcquire(const timespec& absolute) {
        MtxDestroy::Global().counters.waits.fetch_add(1, std::memory_order_relaxed);
        const int rc = pthread_mutex_timedlock(&_mutex, &absolute);
        if (rc == 0) {
            MtxDestroy::Global().counters.acquires.fetch_add(1, std::memory_order_relaxed);
            MtxDestroy::Global().counters.wakes.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        // MinGW : ETIMEDOUT vaut 138 (valeur MSVCRT), pas 110. Les deux formes sont couvertes.
        if (rc == ETIMEDOUT || rc == 110 || rc == 138) {
            MtxDestroy::Global().counters.timeouts.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        MtxDestroy::Global().counters.failures.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bool InitializeNative() noexcept {
        std::lock_guard lock(MtxDestroyInitGate());
        if (_native)
            return true;
        pthread_mutexattr_t attr;
        if (pthread_mutexattr_init(&attr) != 0) {
            MtxDestroy::Global().counters.failures.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        pthread_mutexattr_settype(&attr, kRecursive ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_NORMAL);
        const int rc = pthread_mutex_init(&_mutex, &attr);
        pthread_mutexattr_destroy(&attr);
        if (rc != 0) {
            MtxDestroy::Global().counters.failures.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        _alive.store(true, std::memory_order_release);
        _native = true;                        // fige le mode de cet objet
        MtxDestroy::Global().counters.created.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    static bool RealtimeIn(std::chrono::nanoseconds ahead, timespec& out) noexcept {
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch());
        const long double total = static_cast<long double>(now.count()) + static_cast<long double>(ahead.count());
        const auto seconds = static_cast<long long>(total / 1000000000.0L);
        long long nanos = static_cast<long long>(total) - seconds * 1000000000LL;
        if (nanos < 0) {
            out.tv_sec = static_cast<decltype(out.tv_sec)>(seconds - 1);
            out.tv_nsec = static_cast<long>(nanos + 1000000000LL);
        } else {
            out.tv_sec = static_cast<decltype(out.tv_sec)>(seconds);
            out.tv_nsec = static_cast<long>(nanos);
        }
        return true;
    }

    using StdType = std::conditional_t<kRecursive, std::recursive_timed_mutex, std::timed_mutex>;

    std::optional<StdType> _std;              // chemin 0 : l'objet d'aujourd'hui, intact
    pthread_mutex_t _mutex{};                 // chemin 1/2 : notre mutex, detruit pour de vrai
    bool _native = false;                     // fige a la construction, jamais modifie ensuite
    std::atomic<bool> _alive{false};          // garde d'idempotence de la destruction
};

using NativeMutex = NativeTimedMutexImpl<false>;
using NativeRecursiveMutex = NativeTimedMutexImpl<true>;

#else // !_WIN32

// Hors Windows le handle par mutex n'existe pas : les types restent ceux d'aujourd'hui, mot pour
// mot, et le levier n'a rien a corriger.
using NativeMutex = std::timed_mutex;
using NativeRecursiveMutex = std::recursive_timed_mutex;

#endif

#endif
