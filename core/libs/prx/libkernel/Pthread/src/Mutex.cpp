#include "prx/libkernel/include/Api.hpp"
#include "prx/libkernel/Pthread/include/Mutex.hpp"
#include "prx/libkernel/include/Api.hpp"
#include "../include/Pthread.hpp"
#include "../include/Mutex.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/Time/include/TimedWait.hpp"
#include "prx/libkernel/Pthread/include/MutexPark.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#if defined(_WIN32)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#include "mainWait.h"
#endif

namespace {

constexpr int sceNotPermitted = static_cast<int>(0x80020001u);
constexpr int sceDeadlock = static_cast<int>(0x8002000bu);
constexpr int sceBusy = static_cast<int>(0x80020010u);
constexpr int sceTimedOut = static_cast<int>(0x8002003cu);
constexpr std::int32_t posixFailure = -1;
constexpr int posixAgain = 35;
constexpr int posixFault = 14;
constexpr std::size_t maxMutexName = 1024;
std::mutex& InitializationMutex() {
    static std::mutex mutex;
    return mutex;
}

PthreadMutex destroyedMutex() {
    return reinterpret_cast<PthreadMutex>(std::uintptr_t{2});
}

PthreadMutex adaptiveInitializer() {
    return reinterpret_cast<PthreadMutex>(std::uintptr_t{1});
}

bool isInitializedMutex(PthreadMutex mutex) {
    return mutex && mutex != destroyedMutex() && mutex != adaptiveInitializer();
}

PthreadMutex resolveMutex(PthreadMutex* mutex, bool initialize) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    std::atomic_ref<PthreadMutex> slot(*mutex);
    if (const auto current = slot.load(std::memory_order_acquire); isInitializedMutex(current))
        return current;
    std::lock_guard lock(InitializationMutex());
    const auto current = slot.load(std::memory_order_acquire);
    if (current == destroyedMutex())
        return nullptr;
    if (current && current != adaptiveInitializer())
        return current;
    if (!initialize)
        throw std::runtime_error("Mutex is not initialized");
    auto* created = new PthreadMutexPrivate();
    if (current == adaptiveInitializer())
        created->SetType(MutexType::Adaptive);
    slot.store(created, std::memory_order_release);
    return created;
}

std::atomic<std::uint64_t> g_mutexYields{0};

#ifdef _WIN32
// ---------------------------------------------------------------------------------------------
// Levier 22 mtx-win : parking des mutex invites par WaitOnAddress (aucun objet noyau).
//
// Pourquoi ici et pas par Aps5TuneGet : Tune.cpp appartient a libSceAgcDriver, qui lie libkernel
// et non l'inverse ; depuis libkernel.prx l'appel ne resoudrait pas. Le niveau est donc lu dans
// ce module, en relisant le meme fichier de leviers par son nom (APS5_TUNE_FILE, ligne
// "mtx-win <v>") : c'est deja ce que fait regionManager.h cote rendu, pour le meme motif de
// deux copies du shim par module.
//
// A 0 (defaut) rien de tout ceci n'est appele sur le chemin chaud : pas d'attente, pas de
// compteur, pas de champ lu ni ecrit, pas de ligne de log. Le chemin reste celui de
// ef520db6dd. Le seul cout fixe est la garde de MtxWinEnsure(), une lecture de variable deja
// initialisee.
std::atomic<int>& MtxWinLevelStorage() noexcept {
    static std::atomic<int> level{0};
    return level;
}

// Vrai des que le levier a ete vu non nul, meme s'il repasse a 0 : un attende endormi dans
// WaitOnAddress avec un delai infini doit encore etre reveille par le deverrouilleur.
std::atomic<bool>& MtxWinArmed() noexcept {
    static std::atomic<bool> armed{false};
    return armed;
}

MutexPark::Counters& MtxWinCounters() noexcept {
    static MutexPark::Counters counters;
    return counters;
}

std::string& MtxWinTunePath() {
    static std::string path;
    return path;
}

unsigned long long MtxWinStartMs() noexcept {
    static unsigned long long started = GetTickCount64();
    return started;
}

int MtxWinLevel() noexcept {
    return MtxWinLevelStorage().load(std::memory_order_relaxed);
}

// Lit la ligne "mtx-win <v>" du fichier de leviers ; rend -1 si le fichier ou la ligne manque.
int MtxWinReadTune(const char* path) {
    if (path == nullptr || path[0] == 0)
        return -1;
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
        return -1;
    char line[256];
    int value = -1;
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        char name[64] = {};
        int parsed = 0;
        if (std::sscanf(line, "%63s %d", name, &parsed) == 2 && std::strcmp(name, "mtx-win") == 0)
            value = parsed;
    }
    std::fclose(file);
    return value;
}

void MtxWinReport() {
    const auto& counters = MtxWinCounters();
    const auto load = [](const std::atomic<std::uint64_t>& value) { return value.load(std::memory_order_relaxed); };
    const std::uint64_t acquires = load(counters.acquires);
    const std::uint64_t rounds = load(counters.rounds);
    const std::uint64_t waits = load(counters.waits);
    const std::uint64_t waitsNanos = load(counters.waitNanos);
    const std::uint64_t wakes = load(counters.wakes);
    const std::uint64_t timeouts = load(counters.timeouts);
    const double averageMicros = waits != 0 ? static_cast<double>(waitsNanos) / static_cast<double>(waits) / 1000.0 : 0.0;
    const double seconds = static_cast<double>(GetTickCount64() - MtxWinStartMs()) / 1000.0;
    char line[384];
    std::snprintf(line, sizeof(line),
                  "[mtx] mode=%d acq=%llu tours=%llu attentes=%llu attente_moy=%.2f us reveils=%llu delais=%llu t=%.1f s",
                  MtxWinLevel(), static_cast<unsigned long long>(acquires), static_cast<unsigned long long>(rounds),
                  static_cast<unsigned long long>(waits), averageMicros, static_cast<unsigned long long>(wakes),
                  static_cast<unsigned long long>(timeouts), seconds);
    std::fprintf(stderr, "%s\n", line);
    std::fflush(stderr);

    const char* dir = std::getenv("APS5_LEVER_DIR");
    if (dir == nullptr || dir[0] == 0)
        return;
    char path[MAX_PATH] = {};
    std::snprintf(path, sizeof(path), "%s\\mtx-%lu.txt", dir, static_cast<unsigned long>(GetCurrentProcessId()));
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr)
        return;
    std::fprintf(file, "# mtx - levier 22 (mtx-win) - pid=%lu - mode=%d - t=%.1f s\n",
                 static_cast<unsigned long>(GetCurrentProcessId()), MtxWinLevel(), seconds);
    std::fprintf(file, "# parking des mutex invites par WaitOnAddress/WakeByAddressAll : aucun objet noyau,\n");
    std::fprintf(file, "# aucun appel a winpthreads sur le chemin de contention.\n");
    std::fprintf(file, "%s\n", line);
    std::fclose(file);
}

void MtxWinAtExit() {
    if (MtxWinLevel() == 0)
        return;
    MtxWinReport();
}

// Relecture du fichier de leviers toutes les 500 ms, rapport toutes les 5 s : les deux sont
// lus ici et non sur le chemin chaud.
void MtxWinLoop() {
    unsigned long long lastReport = GetTickCount64();
    const std::string path = MtxWinTunePath();
    for (;;) {
        Sleep(500);
        const int value = MtxWinReadTune(path.c_str());
        if (value >= 0 && value != MtxWinLevel()) {
            MtxWinLevelStorage().store(value, std::memory_order_relaxed);
            if (value != 0)
                MtxWinArmed().store(true, std::memory_order_relaxed);
            std::fprintf(stderr, "[mtx] levier 22 mtx-win=%d (relu dans le fichier de leviers)\n", value);
            std::fflush(stderr);
        }
        if (MtxWinLevel() == 0)
            continue;
        if (GetTickCount64() - lastReport < 5000)
            continue;
        lastReport = GetTickCount64();
        MtxWinReport();
    }
}

void MtxWinStart() {
    int level = 0;
    if (const char* text = std::getenv("APS5_MTX_WIN"); text != nullptr && text[0] != 0)
        level = std::atoi(text);
    if (const char* path = std::getenv("APS5_TUNE_FILE"); path != nullptr && path[0] != 0) {
        MtxWinTunePath() = path;
        const int fromFile = MtxWinReadTune(path);
        if (fromFile >= 0)
            level = fromFile;
    }
    if (level < 0)
        level = 0;
    if (level != 0 && !MutexPark::Address().ok()) {
        std::fprintf(stderr, "[mtx] WaitOnAddress/WakeByAddressAll introuvables : levier 22 desactive, "
                             "chemin actuel conserve\n");
        std::fflush(stderr);
        level = 0;
    }
    MtxWinLevelStorage().store(level, std::memory_order_relaxed);
    if (level != 0) {
        MtxWinArmed().store(true, std::memory_order_relaxed);
        const char* dir = std::getenv("APS5_LEVER_DIR");
        std::fprintf(stderr,
                     "[mtx] levier 22 mtx-win=%d : parking par WaitOnAddress (0 objet noyau), rapport toutes "
                     "les 5 s ; fichier : %s\n",
                     level,
                     dir != nullptr && dir[0] != 0 ? "mtx-<pid>.txt dans APS5_LEVER_DIR"
                                                   : "(APS5_LEVER_DIR absent)");
        std::fflush(stderr);
        std::atexit(&MtxWinAtExit);
    }
    if (!MtxWinTunePath().empty()) {
        try {
            std::thread(&MtxWinLoop).detach();
        } catch (...) {
            std::fprintf(stderr, "[mtx] fil de relecture du fichier de leviers indisponible : niveau fige a %d\n",
                         level);
            std::fflush(stderr);
        }
    }
}

// Premier appel : lit APS5_MTX_WIN et le fichier de leviers, puis lance la relecture si un
// fichier est configure. Une seule fois, jamais sur le chemin chaud au-dela de la garde.
void MtxWinEnsure() {
    static const bool started = [] {
        MtxWinStart();
        return true;
    }();
    static_cast<void>(started);
}

std::atomic<std::uint32_t>& ParkWord(PthreadMutexPrivate& mutex, std::timed_mutex&) noexcept {
    return mutex._park;
}

std::atomic<std::uint32_t>& ParkWord(PthreadMutexPrivate& mutex, std::recursive_timed_mutex&) noexcept {
    return mutex._rpark;
}

// Levier 23 : les memes deux mots de reveil, pour les types natifs. Ils restent utilises si les
// deux leviers sont armes (22 et 23) : le parking et la destruction d'Event sont independants.
std::atomic<std::uint32_t>& ParkWord(PthreadMutexPrivate& mutex, NativeMutex&) noexcept {
    return mutex._park;
}

std::atomic<std::uint32_t>& ParkWord(PthreadMutexPrivate& mutex, NativeRecursiveMutex&) noexcept {
    return mutex._rpark;
}

// Parking du levier 22. deadlineNanos est dans la base de TimedWait::NowNanos(), nullptr = infini.
template<typename TNative, typename TTryLock>
bool parkMutex(PthreadMutexPrivate& mutex, TNative& native, TTryLock tryLock, const std::uint64_t* deadlineNanos) {
    return MutexPark::Acquire(ParkWord(mutex, native), tryLock, deadlineNanos,
                              [] { return TimedWait::NowNanos(); }, &MtxWinCounters());
}

// ---------------------------------------------------------------------------------------------
// Levier 23 mtx-destroy : les mutex invites sont des pthread_mutex_t a nous, detruits pour de
// vrai (NativeMutex.hpp). Meme motif que le levier 22 : le niveau est lu ici, depuis libkernel,
// en relisant le fichier de leviers par son nom (ligne "mtx-destroy <v>"), parce que Tune.cpp
// appartient a libSceAgcDriver qui lie libkernel et non l'inverse.
//
// A 0 (defaut) rien de tout ceci n'est appele : le type des membres est celui d'avant, aucun
// compteur, aucun fichier, aucune ligne de log. Le seul cout fixe est la garde de
// MtxDestroyEnsure(), une lecture de variable deja initialisee.
//
// Niveau 1 : mutex natif + pthread_mutex_destroy dans le destructeur (le point cle).
// Niveau 2 : idem, plus un pthread_mutex_destroy explicite dans scePthreadMutexDestroy, avant
//            le delete (idempotent : le destructeur ne detruit pas deux fois).
// ---------------------------------------------------------------------------------------------
std::string& MtxDestroyTunePath() {
    static std::string path;
    return path;
}

unsigned long long MtxDestroyStartMs() noexcept {
    static unsigned long long started = GetTickCount64();
    return started;
}

// Lit la ligne "mtx-destroy <v>" du fichier de leviers ; rend -1 si le fichier ou la ligne manque.
int MtxDestroyReadTune(const char* path) {
    if (path == nullptr || path[0] == 0)
        return -1;
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
        return -1;
    char line[256];
    int value = -1;
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        char name[64] = {};
        int parsed = 0;
        if (std::sscanf(line, "%63s %d", name, &parsed) == 2 && std::strcmp(name, "mtx-destroy") == 0)
            value = parsed;
    }
    std::fclose(file);
    return value;
}

void MtxDestroyReport() {
    const auto& counters = MtxDestroy::Global().counters;
    const std::uint64_t created = MtxDestroy::Load(counters.created);
    const std::uint64_t destroyed = MtxDestroy::Load(counters.destroyed);
    const std::uint64_t acquires = MtxDestroy::Load(counters.acquires);
    const std::uint64_t waits = MtxDestroy::Load(counters.waits);
    const std::uint64_t wakes = MtxDestroy::Load(counters.wakes);
    const std::uint64_t timeouts = MtxDestroy::Load(counters.timeouts);
    const std::uint64_t busy = MtxDestroy::Load(counters.busy);
    const std::uint64_t doubles = MtxDestroy::Load(counters.doubles);
    const std::uint64_t failures = MtxDestroy::Load(counters.failures);
    const double seconds = static_cast<double>(GetTickCount64() - MtxDestroyStartMs()) / 1000.0;
    char line[512];
    std::snprintf(line, sizeof(line),
                  "[mtx] mtx-destroy mode=%d crees=%llu detruits=%llu en_vie=%lld acq=%llu attentes=%llu "
                  "reveils=%llu delais=%llu busy=%llu doubles=%llu echecs=%llu t=%.1f s",
                  MtxDestroy::Level(), static_cast<unsigned long long>(created),
                  static_cast<unsigned long long>(destroyed),
                  static_cast<long long>(created) - static_cast<long long>(destroyed),
                  static_cast<unsigned long long>(acquires), static_cast<unsigned long long>(waits),
                  static_cast<unsigned long long>(wakes), static_cast<unsigned long long>(timeouts),
                  static_cast<unsigned long long>(busy), static_cast<unsigned long long>(doubles),
                  static_cast<unsigned long long>(failures), seconds);
    std::fprintf(stderr, "%s\n", line);
    std::fflush(stderr);

    // [ménage 14/12] le fichier mtxd-<pid>.txt n'est plus écrit à chaque lancement (76 fichiers dans le
    // dossier des réglages du joueur) : seulement si APS5_MTXD_FILE=1. La ligne [mtx] reste dans le journal.
    const char* mtxdFile = std::getenv("APS5_MTXD_FILE");
    if (mtxdFile == nullptr || mtxdFile[0] != '1')
        return;
    const char* dir = std::getenv("APS5_LEVER_DIR");
    if (dir == nullptr || dir[0] == 0)
        return;
    char path[MAX_PATH] = {};
    std::snprintf(path, sizeof(path), "%s\\mtxd-%lu.txt", dir, static_cast<unsigned long>(GetCurrentProcessId()));
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr)
        return;
    std::fprintf(file, "# mtx-destroy - levier 23 - pid=%lu - mode=%d - t=%.1f s\n",
                 static_cast<unsigned long>(GetCurrentProcessId()), MtxDestroy::Level(), seconds);
    std::fprintf(file, "# mutex invites portes par un pthread_mutex_t a nous, detruit dans le destructeur.\n");
    std::fprintf(file, "# preuve attendue : crees == detruits, en_vie proche de 0, et pente des handles ~0.\n");
    std::fprintf(file, "%s\n", line);
    std::fclose(file);
}

void MtxDestroyAtExit() {
    if (MtxDestroy::Level() == 0)
        return;
    MtxDestroyReport();
}

// Relecture du fichier de leviers toutes les 500 ms, rapport toutes les 5 s : hors chemin chaud.
// Le niveau ne s'applique qu'aux mutex CREES ensuite (le mode est fige a la construction), donc
// une bascule a chaud ne peut pas rompre l'exclusion mutuelle d'un mutex deja en service.
void MtxDestroyLoop() {
    unsigned long long lastReport = GetTickCount64();
    const std::string path = MtxDestroyTunePath();
    for (;;) {
        Sleep(500);
        const int value = MtxDestroyReadTune(path.c_str());
        if (value >= 0 && value != MtxDestroy::Level()) {
            MtxDestroy::SetLevel(value);
            std::fprintf(stderr, "[mtx] levier 23 mtx-destroy=%d (relu dans le fichier de leviers ; "
                                 "s'applique aux mutex crees ensuite)\n", MtxDestroy::Level());
            std::fflush(stderr);
        }
        if (MtxDestroy::Level() == 0)
            continue;
        if (GetTickCount64() - lastReport < 5000)
            continue;
        lastReport = GetTickCount64();
        MtxDestroyReport();
    }
}

void MtxDestroyStart() {
    // Defaut 1 depuis ev7 : le correctif de fuite est actif sans ligne de levier.
    // (les kDefaults de Tune.cpp ne peuvent pas le faire : libkernel ne lie pas libSceAgcDriver.)
    int level = 1;
    if (const char* text = std::getenv("APS5_MTX_DESTROY"); text != nullptr && text[0] != 0)
        level = std::atoi(text);
    if (const char* path = std::getenv("APS5_TUNE_FILE"); path != nullptr && path[0] != 0) {
        MtxDestroyTunePath() = path;
        const int fromFile = MtxDestroyReadTune(path);
        if (fromFile >= 0)
            level = fromFile;
    }
    if (level < 0)
        level = 0;
    if (level > 2)
        level = 2;
    MtxDestroy::SetLevel(level);
    if (level != 0) {
        const char* dir = std::getenv("APS5_LEVER_DIR");
        std::fprintf(stderr,
                     "[mtx] levier 23 mtx-destroy=%d : pthread_mutex_t a nous, detruit dans le destructeur%s, "
                     "rapport toutes les 5 s ; fichier : %s\n",
                     level, level >= 2 ? " ET explicitement dans scePthreadMutexDestroy" : "",
                     dir != nullptr && dir[0] != 0 ? "mtxd-<pid>.txt dans APS5_LEVER_DIR"
                                                   : "(APS5_LEVER_DIR absent)");
        std::fflush(stderr);
        std::atexit(&MtxDestroyAtExit);
    }
    if (!MtxDestroyTunePath().empty()) {
        try {
            std::thread(&MtxDestroyLoop).detach();
        } catch (...) {
            std::fprintf(stderr, "[mtx] fil de relecture du fichier de leviers indisponible : "
                                 "niveau mtx-destroy fige a %d\n", level);
            std::fflush(stderr);
        }
    }
}

// Premier appel : lit APS5_MTX_DESTROY et le fichier de leviers, puis lance la relecture si un
// fichier est configure. Une seule fois, jamais sur le chemin chaud au-dela de la garde.
void MtxDestroyEnsure() {
    static const bool started = [] {
        MtxDestroyStart();
        return true;
    }();
    static_cast<void>(started);
}
#endif

template<typename TNative>
bool spinAcquire(PthreadMutex mutex, TNative& native) {
    static const bool multiprocessor = std::thread::hardware_concurrency() > 1;
    const int spins = multiprocessor ? mutex->_spinloops.load(std::memory_order_relaxed) : 0;
    return MutexOperations::SpinAcquire(spins, mutex->_yieldloops.load(std::memory_order_relaxed), [&] {
        return mutex->_owner.load(std::memory_order_relaxed) == std::thread::id{} && native.try_lock();
    }, [] {
#if defined(__x86_64__) || defined(_M_X64)
        _mm_pause();
#endif
    }, [] {
        g_mutexYields.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
    });
}

template<typename TAcquire>
int acquireMutex(PthreadMutex mutex, TAcquire acquire, int unavailable, bool tryOnly) {
    if (!mutex)
        return SCE_KERNEL_ERROR_EINVAL;
    const auto thread = std::this_thread::get_id();
    const bool owned = mutex->_owner.load(std::memory_order_acquire) == thread;
    if (owned && mutex->_type != MutexType::Recursive) {
        if (tryOnly)
            return mutex->_type == MutexType::Adaptive ? SCE_KERNEL_ERROR_EINVAL : sceBusy;
        if (mutex->_type == MutexType::ErrorCheck || mutex->_type == MutexType::Adaptive)
            return sceDeadlock;
        throw std::runtime_error("Mutex is already owned by the current thread");
    }
    if (owned && mutex->_count == std::numeric_limits<int>::max())
        throw std::overflow_error("Recursive mutex lock count overflow");
    const auto take = [&](auto& native) {
        return (!tryOnly && !owned && spinAcquire(mutex, native)) || acquire(native);
    };
    if (mutex->_type == MutexType::Recursive) {
        if (!take(mutex->_rmtx))
            return unavailable;
        ++mutex->_count;
    } else {
        if (!take(mutex->_mtx))
            return unavailable;
    }
    mutex->_owner.store(thread, std::memory_order_release);
    return 0;
}

}

bool MutexOperations::SpinAcquire(PthreadMutex mutex, std::timed_mutex& native) {
    return spinAcquire(mutex, native);
}

bool MutexOperations::SpinAcquire(PthreadMutex mutex, std::recursive_timed_mutex& native) {
    return spinAcquire(mutex, native);
}

#ifdef _WIN32
// Levier 23 mtx-destroy : le meme tourniquet, sur le mutex natif.
bool MutexOperations::SpinAcquire(PthreadMutex mutex, NativeMutex& native) {
    return spinAcquire(mutex, native);
}

bool MutexOperations::SpinAcquire(PthreadMutex mutex, NativeRecursiveMutex& native) {
    return spinAcquire(mutex, native);
}
#endif

bool MutexOperations::IsOwned(const PthreadMutex* mutex) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    const auto current = std::atomic_ref<PthreadMutex>(*const_cast<PthreadMutex*>(mutex)).load(std::memory_order_acquire);
    if (!isInitializedMutex(current))
        return false;
    return current->_owner.load(std::memory_order_acquire) == std::this_thread::get_id();
}

int MutexOperations::LoadAttribute(const PthreadMutexattr* attr, PthreadMutexattr& handle) {
    if (!attr)
        return SCE_KERNEL_ERROR_EINVAL;
    if (!GuestCopyIn_nid_no_patch(&handle, attr, sizeof(handle)))
        return SCE_KERNEL_ERROR_EFAULT;
    return handle ? 0 : SCE_KERNEL_ERROR_EINVAL;
}

int MutexOperations::Timedlock(PthreadMutex* mutex, const KernelTimespec* abstime) {
    if (!abstime || abstime->tv_sec < 0 || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000)
        throw std::invalid_argument("Invalid absolute mutex timeout");
    const auto maximum = std::chrono::nanoseconds::max().count();
    if (abstime->tv_sec > (maximum - abstime->tv_nsec) / 1000000000)
        throw std::overflow_error("Absolute mutex timeout exceeds the host clock range");
    const auto duration = std::chrono::nanoseconds(abstime->tv_sec * 1000000000 + abstime->tv_nsec);
    if (std::chrono::duration<long double>(duration) >= std::chrono::duration<long double>(std::chrono::system_clock::duration::max()))
        throw std::overflow_error("Absolute mutex timeout exceeds the host clock range");
    const auto deadline = std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(duration));
    auto* current = resolveMutex(mutex, true);
#ifdef _WIN32
    MtxWinEnsure();
    MtxDestroyEnsure();
#endif
    return acquireMutex(current, [&](auto& native) {
#ifdef _WIN32
        for (;;) {
            const auto now = std::chrono::system_clock::now();
            if (now >= deadline) return native.try_lock();
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
            const std::uint64_t slice = TimedWait::NowNanos() + static_cast<std::uint64_t>(std::min<std::int64_t>(remaining, 100000000));
            if (MtxWinLevel() != 0) {
                if (parkMutex(*current, native, [&] { return native.try_lock(); }, &slice)) return true;
                continue;
            }
            if (TimedWait::ParkAcquire(current, [&] { return native.try_lock(); }, &slice)) return true;
        }
#else
        static_cast<void>(current);
        return native.try_lock_until(deadline);
#endif
    }, sceTimedOut, false);
}

extern "C" {

int APS5_VABI scePthreadMutexattrInit(PthreadMutexattr* attr) {
    auto created = std::make_unique<PthreadMutexattrPrivate>(PthreadMutexattrPrivate{MutexType::ErrorCheck});
    PthreadMutexattr handle = created.get();
    if (!GuestCopyOut_nid_no_patch(attr, &handle, sizeof(handle)))
        return SCE_KERNEL_ERROR_EFAULT;
    created.release();
    return 0;
}

int APS5_VABI scePthreadMutexattrDestroy(PthreadMutexattr* attr) {
    PthreadMutexattr handle = nullptr;
    if (const int error = MutexOperations::LoadAttribute(attr, handle))
        return error;
    const PthreadMutexattr cleared = nullptr;
    if (!GuestCopyOut_nid_no_patch(attr, &cleared, sizeof(cleared)))
        return SCE_KERNEL_ERROR_EFAULT;
    delete handle;
    return 0;
}

int APS5_VABI scePthreadMutexattrSetkind(PthreadMutexattr* attr, int kind) {
    return sceKernelError(pthread_mutexattr_setkind_np_nid_postfix(attr, kind));
}

int APS5_VABI scePthreadMutexattrGetkind(PthreadMutexattr attr) {
    return sceKernelError(attr ? static_cast<std::int32_t>(attr->type) : posixFailure);
}

int APS5_VABI scePthreadMutexattrSettype(PthreadMutexattr* attr, int type) {
    PthreadMutexattr handle = nullptr;
    if (const int error = MutexOperations::LoadAttribute(attr, handle))
        return error;
    switch (type) {
    case 1: handle->type = MutexType::ErrorCheck; break;
    case 2: handle->type = MutexType::Recursive; break;
    case 3: handle->type = MutexType::Normal; break;
    case 4: handle->type = MutexType::Adaptive; break;
    default: return SCE_KERNEL_ERROR_EINVAL;
    }
    return 0;
}

int APS5_VABI scePthreadMutexInit(PthreadMutex* mutex, const PthreadMutexattr* attr, const char*) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    if (attr && *attr && ((*attr)->type < MutexType::ErrorCheck || (*attr)->type > MutexType::Adaptive))
        return SCE_KERNEL_ERROR_EINVAL;
    auto replacement = std::make_unique<PthreadMutexPrivate>();
    if (attr && *attr) {
        replacement->SetType((*attr)->type);
        replacement->_protocol = (*attr)->protocol;
        replacement->_ceiling = (*attr)->ceiling;
    }
    std::lock_guard lock(InitializationMutex());
    std::atomic_ref<PthreadMutex>(*mutex).store(replacement.release(), std::memory_order_release);
    return 0;
}

int APS5_VABI scePthreadMutexDestroy(PthreadMutex* mutex) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    PthreadMutex probe = nullptr;
    if (!GuestCopyIn_nid_no_patch(&probe, mutex, sizeof(probe)))
        return SCE_KERNEL_ERROR_EFAULT;
    std::lock_guard lock(InitializationMutex());
    PthreadMutex destroyed = destroyedMutex();
    if (*mutex == destroyed)
        return SCE_KERNEL_ERROR_EINVAL;
    if (*mutex == adaptiveInitializer()) {
        if (!GuestCopyOut_nid_no_patch(mutex, &destroyed, sizeof(destroyed)))
            return SCE_KERNEL_ERROR_EFAULT;
        return 0;
    }
    if (*mutex && (*mutex)->_owner.load(std::memory_order_acquire) != std::thread::id{})
        return SCE_KERNEL_ERROR_EBUSY;
    PthreadMutex released = *mutex;
    if (!GuestCopyOut_nid_no_patch(mutex, &destroyed, sizeof(destroyed)))
        return SCE_KERNEL_ERROR_EFAULT;
#ifdef _WIN32
    // Levier 23 mtx-destroy, niveau 2 : destruction explicite du mutex natif AVANT le delete
    // (ceinture), le destructeur la refaisant sans effet (bretelles, idempotent par _alive).
    // A ce point le mutex n'a plus de proprietaire (controle EBUSY ci-dessus), donc aucun
    // pthread_mutex_destroy n'est emis pendant qu'un attende dort dessus.
    if (released && MtxDestroy::Level() >= 2) {
        if (!released->DestroyNativeMutex()) {
            static std::atomic<int> emitted{0};
            if (emitted.fetch_add(1, std::memory_order_relaxed) < 8) {
                std::fprintf(stderr, "[mtx] DESTRUCT actif=0 (niveau 2 : scePthreadMutexDestroy sur un mutex "
                                     "natif deja detruit, ignore)\n");
                std::fflush(stderr);
            }
        }
    }
#endif
    delete released;
    return 0;
}

int APS5_VABI scePthreadMutexLock(PthreadMutex* mutex) {
    MainWait::Scope mw_scope(2); // levier 45
    auto* current = resolveMutex(mutex, true);
#ifdef _WIN32
    MtxWinEnsure();
    MtxDestroyEnsure();
#endif
    return acquireMutex(current, [current](auto& native) {
#ifdef _WIN32
        if (MtxWinLevel() != 0)
            return parkMutex(*current, native, [&] { return native.try_lock(); }, nullptr);
        return TimedWait::ParkAcquire(current, [&] { return native.try_lock(); }, nullptr);
#else
        static_cast<void>(current);
        native.lock();
        return true;
#endif
    }, 0, false);
}

int APS5_VABI scePthreadMutexUnlock(PthreadMutex* mutex) {
    if (!mutex)
        throw std::invalid_argument("Mutex pointer is null");
    auto* current = std::atomic_ref<PthreadMutex>(*mutex).load(std::memory_order_acquire);
    if (current == destroyedMutex())
        return SCE_KERNEL_ERROR_EINVAL;
    if (!isInitializedMutex(current) || current->_owner.load(std::memory_order_acquire) != std::this_thread::get_id())
        return sceNotPermitted;
#ifdef _WIN32
    MtxWinEnsure();
    MtxDestroyEnsure();
#endif
    bool released = true;
    if (current->_type == MutexType::Recursive) {
        released = --current->_count == 0;
        if (released)
            current->_owner.store(std::thread::id{}, std::memory_order_release);
        current->_rmtx.unlock();
    } else {
        current->_owner.store(std::thread::id{}, std::memory_order_release);
        current->_mtx.unlock();
    }
#ifdef _WIN32
    if (released) {
        // Levier 22 : le mot de reveil est remis a 0 APRES le deverrouillage, et le reveil
        // n'a lieu que si un attende etait annonce. L'ordre inverse (0 avant unlock) laisse
        // une fenetre ou l'attende annonce juste apres la remise a 0 et s'endort sans que
        // personne ne le reveille ; ici, un attende qui annonce apres ce point trouve le
        // verrou libre a son dernier try_lock, et un attende deja endormi est reveille.
        // MtxWinArmed reste vrai apres un retour du levier a 0 : les attendes deja endormis
        // avec un delai infini doivent encore etre reveilles.
        if (MtxWinArmed().load(std::memory_order_relaxed)) {
            std::atomic<std::uint32_t>& park =
                current->_type == MutexType::Recursive ? current->_rpark : current->_park;
            MutexPark::WakeAfterUnlock(park, &MtxWinCounters());
        }
        TimedWait::Unpark(current);
    }
#else
    static_cast<void>(released);
#endif
    return 0;
}

int APS5_VABI scePthreadMutexTimedlock(PthreadMutex* mutex, KernelUseconds usec) {
    const auto deadline = TimedWait::DeadlineNanos(usec);
    auto* current = resolveMutex(mutex, true);
#ifdef _WIN32
    MtxWinEnsure();
    MtxDestroyEnsure();
#endif
    if (current && current->_type != MutexType::Recursive && current->_owner.load(std::memory_order_acquire) == std::this_thread::get_id()) {
        TimedWait::SleepUntil(deadline);
        return sceTimedOut;
    }
    return acquireMutex(current, [=](auto& native) {
#ifdef _WIN32
        if (MtxWinLevel() != 0)
            return parkMutex(*current, native, [&] { return native.try_lock(); }, &deadline);
#endif
        return TimedWait::AcquireUntil(current, deadline, [&] { return native.try_lock(); }, [&](std::uint64_t micros) { return native.try_lock_for(std::chrono::microseconds(micros)); });
    }, sceTimedOut, false);
}

int APS5_VABI scePthreadMutexTrylock(PthreadMutex* mutex) {
    return acquireMutex(resolveMutex(mutex, true), [](auto& native) { return native.try_lock(); }, sceBusy, true);
}

int APS5_VABI scePthreadMutexGetspinloops(PthreadMutex* mutex, int* count) {
    if (mutex) {
        PthreadMutex probe = nullptr;
        if (!GuestCopyIn_nid_no_patch(&probe, mutex, sizeof(probe)))
            return SCE_KERNEL_ERROR_EFAULT;
    }
    auto* current = resolveMutex(mutex, true);
    if (!current)
        return SCE_KERNEL_ERROR_EINVAL;
    const int value = current->_spinloops;
    if (!GuestCopyOut_nid_no_patch(count, &value, sizeof(value)))
        return SCE_KERNEL_ERROR_EFAULT;
    return 0;
}

int APS5_VABI scePthreadMutexSetspinloops(PthreadMutex* mutex, int count) {
    if (mutex) {
        PthreadMutex probe = nullptr;
        if (!GuestCopyIn_nid_no_patch(&probe, mutex, sizeof(probe)))
            return SCE_KERNEL_ERROR_EFAULT;
    }
    auto* current = resolveMutex(mutex, true);
    if (!current)
        return SCE_KERNEL_ERROR_EINVAL;
    current->_spinloops = count;
    return 0;
}

int APS5_VABI scePthreadMutexGetyieldloops(PthreadMutex* mutex, int* count) {
    if (mutex) {
        PthreadMutex probe = nullptr;
        if (!GuestCopyIn_nid_no_patch(&probe, mutex, sizeof(probe)))
            return SCE_KERNEL_ERROR_EFAULT;
    }
    auto* current = resolveMutex(mutex, true);
    if (!current)
        return SCE_KERNEL_ERROR_EINVAL;
    const int value = current->_yieldloops;
    if (!GuestCopyOut_nid_no_patch(count, &value, sizeof(value)))
        return SCE_KERNEL_ERROR_EFAULT;
    return 0;
}

int APS5_VABI scePthreadMutexSetyieldloops(PthreadMutex* mutex, int count) {
    if (mutex) {
        PthreadMutex probe = nullptr;
        if (!GuestCopyIn_nid_no_patch(&probe, mutex, sizeof(probe)))
            return SCE_KERNEL_ERROR_EFAULT;
    }
    auto* current = resolveMutex(mutex, true);
    if (!current)
        return SCE_KERNEL_ERROR_EINVAL;
    current->_yieldloops = count;
    return 0;
}

std::uint64_t MutexYieldsForTest_nid_no_patch() {
    return g_mutexYields.load(std::memory_order_relaxed);
}

int APS5_VABI pthread_mutex_setname_np_nid_postfix(PthreadMutex* mutex, const char* name) {
    if (!mutex)
        throw std::invalid_argument("pthread_mutex_setname_np: null mutex");
    PthreadMutex probe = nullptr;
    if (!GuestCopyIn_nid_no_patch(&probe, mutex, sizeof(probe)))
        return posixFault;
    std::lock_guard lock(InitializationMutex());
    const auto current = std::atomic_ref<PthreadMutex>(*mutex).load(std::memory_order_acquire);
    if (!isInitializedMutex(current))
        throw std::invalid_argument("pthread_mutex_setname_np: mutex is statically initialized or destroyed");
    if (current->_named)
        return posixAgain;
    if (name) {
        std::string copy;
        if (const int error = CopyGuestString_nid_no_patch(name, maxMutexName, copy))
            return error;
        current->_name = std::move(copy);
        current->_named = true;
    }
    return 0;
}

}
