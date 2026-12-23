// Auto-test hote du levier 23 mtx-destroy (NativeMutex.hpp), executable SANS le PRX.
//
// Il n'appelle rien de libkernel : il instancie directement NativeMutex / NativeRecursiveMutex,
// les dispute, les detruit, et verifie cinq choses :
//   0) a 0 (defaut) le type delegue a std::timed_mutex : aucune prise ne se perd, aucun compteur
//      ne bouge, aucune allocation ;
//   1) 10 000 NativeMutex puis 10 000 NativeRecursiveMutex crees, contestes par 4 fils, detruits :
//      aucune corruption (exclusion mutuelle verifiee par un compteur "inside" deterministe),
//      aucun blocage, et crees == detruits ;
//   2) 4 fils x 200 000 prises sur un seul mutex : aucune perte, et des attentes reelles (sinon
//      le test ne prouve rien) ;
//   3) le nombre de handles du processus NE MONTE PAS sur les 10 000 cycles creation/contention/
//      destruction (GetProcessHandleCount ; /proc/self/fd ailleurs) ;
//   4) temoins : les memes cycles avec std::timed_mutex (rendu : +0 handle) et avec
//      std::recursive_timed_mutex (rendu : +1 handle par mutex). Le second est la fuite.
//
// Sous Windows le mutex natif passe par winpthreads (la meme libwinpthread-1.dll que le jeu).

#include "prx/libkernel/Pthread/include/NativeMutex.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#endif

namespace {

constexpr int kThreads = 4;
constexpr int kIterations = 200000;
constexpr int kCycles = 10000;
constexpr int kWitnessCycles = 2000;

void Require(bool value, const char* message) {
    if (!value) {
        std::fprintf(stderr, "ECHEC : %s\n", message);
        std::fflush(stderr);
        std::abort();
    }
}

long Handles() {
#ifdef _WIN32
    DWORD count = 0;
    GetProcessHandleCount(GetCurrentProcess(), &count);
    return static_cast<long>(count);
#else
    long count = 0;
    if (DIR* dir = opendir("/proc/self/fd")) {
        while (readdir(dir) != nullptr)
            ++count;
        closedir(dir);
    }
    return count;
#endif
}

std::uint64_t Counter(const std::atomic<std::uint64_t>& value) {
    return value.load(std::memory_order_relaxed);
}

// Verifie l'exclusion mutuelle de facon deterministe : avec un mutex correct, "inside" ne
// depasse jamais 1. Une seule entree concurrente suffit a faire echouer le test.
struct Crit {
    std::atomic<int> inside{0};
    std::uint64_t sum = 0;
    std::atomic<bool> corrupt{false};

    void Enter() {
        if (inside.fetch_add(1, std::memory_order_acq_rel) != 0)
            corrupt.store(true, std::memory_order_relaxed);
        ++sum;
    }
    void Leave() { inside.fetch_sub(1, std::memory_order_acq_rel); }
};

// ---------------------------------------------------------------------------------------------
// 10 000 mutex crees, contestes par 4 fils, detruits. Rendez-vous par generation : le fil
// principal tient le mutex, les 4 fils se bloquent dessus, puis il relache et attend que les 4
// aient fini AVANT de detruire. Aucun fil n'est donc endormi dans un mutex detruit (c'est la
// limite POSIX : detruire un mutex ou dort un attende est indefini).
// ---------------------------------------------------------------------------------------------
template <class TMutex>
struct Round {
    std::atomic<TMutex*> slot{nullptr};
    std::atomic<int> generation{0};
    std::atomic<int> arrived{0};
    std::atomic<int> finished{0};
    std::atomic<bool> quit{false};
};

template <class TMutex>
void Worker(Round<TMutex>& round, Crit& crit) {
    int seen = 0;
    for (;;) {
        if (round.quit.load(std::memory_order_acquire))
            return;
        if (round.generation.load(std::memory_order_acquire) == seen) {
            std::this_thread::yield();
            continue;
        }
        seen = round.generation.load(std::memory_order_acquire);
        TMutex* mutex = round.slot.load(std::memory_order_acquire);
        if (mutex == nullptr)
            continue;
        round.arrived.fetch_add(1, std::memory_order_acq_rel);
        mutex->lock();
        crit.Enter();
        crit.Leave();
        mutex->unlock();
        round.finished.fetch_add(1, std::memory_order_acq_rel);
    }
}

// Rend le nombre de prises observees dans les sections critiques.
template <class TMutex>
std::uint64_t PhaseCreateContendDestroy(const char* label) {
    Round<TMutex> round;
    Crit crit;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i)
        workers.emplace_back(Worker<TMutex>, std::ref(round), std::ref(crit));

    for (int cycle = 0; cycle < kCycles; ++cycle) {
        {
            TMutex mutex;                      // cree ici
            mutex.lock();                      // tenu par le fil principal
            round.arrived.store(0);
            round.finished.store(0);
            round.slot.store(&mutex, std::memory_order_release);
            round.generation.fetch_add(1, std::memory_order_acq_rel);   // les fils entrent en lock()
            while (round.arrived.load(std::memory_order_acquire) != kThreads)
                std::this_thread::yield();
            mutex.unlock();                    // ils passent un par un
            while (round.finished.load(std::memory_order_acquire) != kThreads)
                std::this_thread::yield();
            round.slot.store(nullptr, std::memory_order_release);
        }                                      // detruit ici
    }

    round.quit.store(true, std::memory_order_release);
    round.generation.fetch_add(1, std::memory_order_acq_rel);
    for (auto& worker : workers)
        worker.join();

    Require(!crit.corrupt.load(), "exclusion mutuelle rompue pendant la creation/destruction");
    Require(crit.sum == static_cast<std::uint64_t>(kCycles) * kThreads,
            "un fil a perdu une prise pendant la creation/destruction");
    std::printf("%s : %d cycles, %llu prises, aucune perdue\n", label, kCycles,
                static_cast<unsigned long long>(crit.sum));
    std::fflush(stdout);
    return crit.sum;
}

// ---------------------------------------------------------------------------------------------
// 4 fils x 200 000 prises du meme mutex natif (contention chaude).
// ---------------------------------------------------------------------------------------------
template <class TMutex>
std::uint64_t PhaseHotContention() {
    TMutex mutex;
    Crit crit;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int iteration = 0; iteration < kIterations; ++iteration) {
                mutex.lock();
                crit.Enter();
                crit.Leave();
                mutex.unlock();
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& thread : threads)
        thread.join();

    Require(!crit.corrupt.load(), "exclusion mutuelle rompue sous contention chaude");
    Require(crit.sum == static_cast<std::uint64_t>(kThreads) * kIterations,
            "prise perdue sous contention chaude");
    return crit.sum;
}

// ---------------------------------------------------------------------------------------------
// Temoin : un mutex de la bibliotheque standard cree, conteste, puis detruit - exactement ce que
// porte PthreadMutexPrivate aujourd'hui (_mtx est un std::timed_mutex, _rmtx un
// std::recursive_timed_mutex). Mesure de ce que le destructeur rend, ou ne rend pas.
// ---------------------------------------------------------------------------------------------
template <class TMutex>
long WitnessLeak(const char* name) {
    const long before = Handles();
    for (int cycle = 0; cycle < kWitnessCycles; ++cycle) {
        auto* mutex = new TMutex();
        mutex->lock();
        std::atomic<bool> in{false};
        std::thread other([&] {
            in.store(true);
            mutex->lock();                     // contention : winpthreads alloue son Event ici
            mutex->unlock();
        });
        while (!in.load())
            std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        mutex->unlock();
        other.join();
        delete mutex;
    }
    const long after = Handles();
    std::printf("temoin %-28s %d cycles : handles %ld -> %ld (delta %+ld, soit %+.2f par mutex)\n", name,
                kWitnessCycles, before, after, after - before,
                static_cast<double>(after - before) / kWitnessCycles);
    std::fflush(stdout);
    return after - before;
}

} // namespace

int main() {
    std::printf("Auto-test levier 23 mtx-destroy (NativeMutex)\n");
    std::printf("threads=%d iterations=%d cycles=%d temoin=%d\n", kThreads, kIterations, kCycles,
                kWitnessCycles);
    std::fflush(stdout);

    const long handlesStart = Handles();

    // --- Phase 0 : chemin 0, aucun compteur ne doit bouger -----------------------------------
    MtxDestroy::SetLevel(0);
    {
        const std::uint64_t total = PhaseHotContention<NativeMutex>();
        Require(MtxDestroy::Load(MtxDestroy::Global().counters.created) == 0,
                "phase 0 : un mutex natif a ete cree alors que le levier est a 0");
        Require(MtxDestroy::Load(MtxDestroy::Global().counters.destroyed) == 0,
                "phase 0 : un mutex natif a ete detruit alors que le levier est a 0");
        std::printf("phase 0 (levier 0, chemin std) : %llu prises, aucune perdue, compteurs natifs a 0\n",
                    static_cast<unsigned long long>(total));
        std::fflush(stdout);
    }

    // --- Phase 1 : 10 000 creations/contestations/destructions, mutex simple -----------------
    MtxDestroy::SetLevel(1);
    long before1 = Handles();
    PhaseCreateContendDestroy<NativeMutex>("phase 1  NativeMutex");
    long after1 = Handles();
    const std::uint64_t created1 = Counter(MtxDestroy::Global().counters.created);
    const std::uint64_t destroyed1 = Counter(MtxDestroy::Global().counters.destroyed);
    std::printf("          handles avant=%ld apres=%ld (delta %+ld)\n", before1, after1, after1 - before1);
    std::printf("          crees=%llu detruits=%llu en_vie=%lld\n", static_cast<unsigned long long>(created1),
                static_cast<unsigned long long>(destroyed1),
                static_cast<long long>(created1) - static_cast<long long>(destroyed1));
    std::fflush(stdout);
    Require(created1 == static_cast<std::uint64_t>(kCycles), "phase 1 : crees != nombre de mutex crees");
    Require(created1 == destroyed1, "phase 1 : crees != detruits (fuite du cote natif)");
    Require(after1 - before1 <= 2, "phase 1 : le nombre de handles du processus a monte (fuite d'Event)");

    // --- Phase 1b : idem pour le mutex recursif natif ----------------------------------------
    before1 = Handles();
    PhaseCreateContendDestroy<NativeRecursiveMutex>("phase 1b NativeRecursiveMutex");
    after1 = Handles();
    const std::uint64_t created1b = Counter(MtxDestroy::Global().counters.created);
    const std::uint64_t destroyed1b = Counter(MtxDestroy::Global().counters.destroyed);
    std::printf("          handles avant=%ld apres=%ld (delta %+ld)\n", before1, after1, after1 - before1);
    std::printf("          crees=%llu detruits=%llu en_vie=%lld (cumul des deux phases)\n",
                static_cast<unsigned long long>(created1b), static_cast<unsigned long long>(destroyed1b),
                static_cast<long long>(created1b) - static_cast<long long>(destroyed1b));
    std::fflush(stdout);
    Require(created1b == 2 * static_cast<std::uint64_t>(kCycles), "phase 1b : crees inattendu");
    Require(created1b == destroyed1b, "phase 1b : crees != detruits (fuite du cote natif)");
    Require(after1 - before1 <= 2, "phase 1b : le nombre de handles du processus a monte (fuite d'Event)");

    // --- Phase 2 : contention chaude, mutex simple et recursif ------------------------------
    const std::uint64_t hot = PhaseHotContention<NativeMutex>();
    const std::uint64_t hotRecursive = PhaseHotContention<NativeRecursiveMutex>();
    const std::uint64_t created2 = Counter(MtxDestroy::Global().counters.created);
    const std::uint64_t destroyed2 = Counter(MtxDestroy::Global().counters.destroyed);
    std::printf("phase 2 : %d fils x %d prises = %llu (simple) + %llu (recursif), crees=%llu detruits=%llu en_vie=%lld\n",
                kThreads, kIterations, static_cast<unsigned long long>(hot),
                static_cast<unsigned long long>(hotRecursive), static_cast<unsigned long long>(created2),
                static_cast<unsigned long long>(destroyed2),
                static_cast<long long>(created2) - static_cast<long long>(destroyed2));
    Require(created2 == destroyed2, "phase 2 : crees != detruits apres la contention chaude");
    Require(Counter(MtxDestroy::Global().counters.waits) > 0, "phase 2 : aucune attente reelle : le test ne prouve rien");
    Require(Counter(MtxDestroy::Global().counters.wakes) > 0, "phase 2 : aucune attente sortie par un reveil");

    // --- Temoins : ce que le chemin actuel rend, et ne rend pas ------------------------------
    const long plainLeak = WitnessLeak<std::timed_mutex>("std::timed_mutex");
    const long recursiveLeak = WitnessLeak<std::recursive_timed_mutex>("std::recursive_timed_mutex");
    std::printf("total : handles debut=%ld fin=%ld\n", handlesStart, Handles());
    std::fflush(stdout);

    const auto& counters = MtxDestroy::Global().counters;
    std::printf("[mtx] mtx-destroy mode=1 crees=%llu detruits=%llu en_vie=%lld acq=%llu attentes=%llu reveils=%llu "
                "delais=%llu busy=%llu doubles=%llu echecs=%llu\n",
                static_cast<unsigned long long>(Counter(counters.created)),
                static_cast<unsigned long long>(Counter(counters.destroyed)),
                static_cast<long long>(Counter(counters.created)) - static_cast<long long>(Counter(counters.destroyed)),
                static_cast<unsigned long long>(Counter(counters.acquires)),
                static_cast<unsigned long long>(Counter(counters.waits)),
                static_cast<unsigned long long>(Counter(counters.wakes)),
                static_cast<unsigned long long>(Counter(counters.timeouts)),
                static_cast<unsigned long long>(Counter(counters.busy)),
                static_cast<unsigned long long>(Counter(counters.doubles)),
                static_cast<unsigned long long>(Counter(counters.failures)));

    Require(Counter(counters.doubles) == 0, "un mutex a ete detruit deux fois");
    Require(Counter(counters.failures) == 0, "un appel pthread_* a echoue");
    // Le temoin non recursif ne doit pas fuir (mesure), le recursif doit fuir : c'est la fuite
    // que le levier supprime. Si le premier se met a fuir, le toolchain a change : a examiner.
    Require(recursiveLeak > kWitnessCycles / 2, "temoin recursif : plus de fuite ? verifier la mesure");
    std::printf("OK (temoin non recursif %+ld, temoin recursif %+ld)\n", plainLeak, recursiveLeak);
    std::fflush(stdout);
    return 0;
}
