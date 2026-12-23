// Auto-test hote du levier 22 mtx-win (MutexPark.hpp), executable SANS le PRX.
//
// Il n'appelle rien de libkernel : il prend un std::timed_mutex ordinaire, le protege par la
// meme boucle que Mutex.cpp utilise pour les mutex invites, et verifie trois choses :
//   1) 4 fils x 200 000 prises/relachements du meme mutex : aucun blocage, aucune corruption
//      (somme partagee exacte), et au moins une attente effective (sinon le test ne prouve rien) ;
//   2) le chemin avec delai expire bien a l'echeance demandee ;
//   3) le chemin avec delai est reveille par le deverrouillage, avant l'echeance.
//
// Sous Windows, la boucle passe par WaitOnAddress/WakeByAddressAll (les memes fonctions que
// dans le PRX, resolues de la meme facon). Ailleurs elle passe par atomic::wait/notify_all,
// qui a la meme semantique : ce fichier se compile et s'execute sur l'hote de developpement.

#include "prx/libkernel/Pthread/include/MutexPark.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kThreads = 4;
constexpr int kIterations = 200000;

void Require(bool value, const char* message) {
    if (!value) {
        std::fprintf(stderr, "ECHEC : %s\n", message);
        std::fflush(stderr);
        std::abort();
    }
}

std::uint64_t Now() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

struct Shared {
    std::timed_mutex mutex;
    std::atomic<std::uint32_t> park {0};
    std::atomic<std::uint64_t> counter {0};
    MutexPark::Counters counters;
};

// Prend le meme mutex par la meme boucle. Rend true si pris.
bool Take(Shared& shared, const std::uint64_t* deadlineNanos, MutexPark::Counters* counters) {
    return MutexPark::Acquire(shared.park, [&shared] { return shared.mutex.try_lock(); }, deadlineNanos, &Now,
                              counters);
}

// Relache et reveille, exactement comme scePthreadMutexUnlock sous levier 22.
void Release(Shared& shared, MutexPark::Counters* counters) {
    shared.mutex.unlock();
    MutexPark::WakeAfterUnlock(shared.park, counters);
}

// Fil qui tient le mutex pendant holdMs, puis le relache (et reveille).
void Holder(Shared& shared, MutexPark::Counters& counters, int holdMs, std::atomic<bool>& held,
            std::atomic<bool>& done) {
    Require(Take(shared, nullptr, &counters), "le fil gardien n'a pas pris le mutex");
    held.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
    Release(shared, &counters);
    done.store(true, std::memory_order_release);
}

void Worker(Shared& shared, MutexPark::Counters& counters) {
    for (int i = 0; i < kIterations; ++i) {
        Require(Take(shared, nullptr, &counters), "une acquisition sans delai a rendu false");
        shared.counter.fetch_add(1, std::memory_order_relaxed);
        Release(shared, &counters);
    }
}

void TestContention() {
    Shared shared;
    const std::uint64_t start = Now();
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) threads.emplace_back(Worker, std::ref(shared), std::ref(shared.counters));
    for (auto& thread : threads) thread.join();
    const std::uint64_t elapsed = Now() - start;

    const std::uint64_t expected = static_cast<std::uint64_t>(kThreads) * kIterations;
    const std::uint64_t got = shared.counter.load(std::memory_order_relaxed);
    const std::uint64_t waits = shared.counters.waits.load(std::memory_order_relaxed);
    const std::uint64_t rounds = shared.counters.rounds.load(std::memory_order_relaxed);
    const std::uint64_t wakes = shared.counters.wakes.load(std::memory_order_relaxed);
    const std::uint64_t acquired = shared.counters.acquires.load(std::memory_order_relaxed);
    const std::uint64_t waitNanos = shared.counters.waitNanos.load(std::memory_order_relaxed);

    std::printf("[mtx-test] contention : %d fils x %d = %llu prises, compteur=%llu, ecart=%lld\n", kThreads,
                kIterations, static_cast<unsigned long long>(expected), static_cast<unsigned long long>(got),
                static_cast<long long>(static_cast<std::int64_t>(got) - static_cast<std::int64_t>(expected)));
    std::printf("[mtx-test] boucle : acq=%llu tours=%llu attentes=%llu reveils=%llu attente_moy=%.2f us duree=%.1f ms\n",
                static_cast<unsigned long long>(acquired), static_cast<unsigned long long>(rounds),
                static_cast<unsigned long long>(waits), static_cast<unsigned long long>(wakes),
                waits != 0 ? static_cast<double>(waitNanos) / static_cast<double>(waits) / 1000.0 : 0.0,
                static_cast<double>(elapsed) / 1000000.0);
    std::fflush(stdout);

    Require(got == expected, "la somme partagee est fausse (corruption ou acquisition manquante)");
    Require(acquired == expected, "le nombre d'acquisitions comptees ne correspond pas aux prises");
    Require(waits != 0, "aucune attente effective : le test n'a pas exerce le parking");
    Require(wakes != 0, "aucun reveil : le deverrouilleur n'a jamais trouve d'attende annonce");
}

void TestDeadline() {
    // 1) Le delai expire : le gardien tient 600 ms, l'attende demande 40 ms. Sous Windows le
    //    retour a lieu vers 40 ms ; sur un hote sans wait_for borne, la tranche endormie peut
    //    depasser (coalescence des minuteries), d'ou la borne large : ce qui compte ici est
    //    que le retour ait lieu AVANT le deverrouillage du gardien, donc a cause du delai.
    {
        Shared shared;
        std::atomic<bool> held {false};
        std::atomic<bool> done {false};
        std::thread holder(Holder, std::ref(shared), std::ref(shared.counters), 600, std::ref(held), std::ref(done));
        while (!held.load(std::memory_order_acquire)) std::this_thread::yield();

        const std::uint64_t deadline = Now() + 40ull * 1000000ull;
        const std::uint64_t start = Now();
        const bool taken = Take(shared, &deadline, &shared.counters);
        const std::uint64_t elapsed = Now() - start;
        holder.join();

        std::printf("[mtx-test] delai qui expire : rendu=%d apres %.2f ms (attendu 0, >= 40 ms, < 600 ms)\n",
                    taken ? 1 : 0, static_cast<double>(elapsed) / 1000000.0);
        std::fflush(stdout);
        Require(!taken, "le delai n'a pas expire");
        Require(elapsed >= 38ull * 1000000ull, "le delai a rendu la main avant l'echeance");
        Require(elapsed < 600ull * 1000000ull, "le retour a eu lieu apres le deverrouillage : le delai n'a rien gouverne");
    }

    // 2) Le delai est reveille : le gardien tient 30 ms, l'attende demande 5 s.
    {
        Shared shared;
        std::atomic<bool> held {false};
        std::atomic<bool> done {false};
        std::thread holder(Holder, std::ref(shared), std::ref(shared.counters), 30, std::ref(held), std::ref(done));
        while (!held.load(std::memory_order_acquire)) std::this_thread::yield();

        const std::uint64_t deadline = Now() + 5000ull * 1000000ull;
        const std::uint64_t start = Now();
        const bool taken = Take(shared, &deadline, &shared.counters);
        const std::uint64_t elapsed = Now() - start;
        holder.join();
        if (taken) Release(shared, &shared.counters);

        std::printf("[mtx-test] delai reveille  : rendu=%d apres %.2f ms (attendu 1, ~30 ms)\n", taken ? 1 : 0,
                    static_cast<double>(elapsed) / 1000000.0);
        std::fflush(stdout);
        Require(taken, "le deverrouillage n'a pas reveille l'attende sous delai");
        Require(elapsed >= 25ull * 1000000ull && elapsed < 4000ull * 1000000ull,
                "le reveil n'a pas eu lieu au bon moment");
    }
}

}  // namespace

int main() {
    std::printf("[mtx-test] MutexPark : %s\n",
#if defined(_WIN32)
                "Win32 WaitOnAddress/WakeByAddressAll"
#else
                "hote non Windows : atomic::wait/notify_all (meme semantique)"
#endif
    );
    std::fflush(stdout);
    TestDeadline();
    TestContention();
    std::printf("[mtx-test] OK\n");
    return 0;
}
