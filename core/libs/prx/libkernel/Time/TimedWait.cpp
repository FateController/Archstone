#include "prx/libkernel/Time/include/TimedWait.hpp"
#include "prx/libkernel/Pthread/include/WindowsThreadLocal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

// Definis dans File/src/Open.cpp : volume reellement lu sur le disque.
// Ce fichier est compile dans plusieurs modules (libSceVideoOut, Fios2, Usbd, Rudp,
// AvPlayer, kernel_sys). Sans la garde, chaque module se retrouve avec un import
// vers un symbole que libkernel n'exporte pas, et refuse de se charger
// (GetLastError 127, "procedure could not be found").
#if defined(APS5_LIBKERNEL_MODULE)
extern std::atomic<std::uint64_t> g_aps5FsReadBytes;
extern std::atomic<std::uint64_t> g_aps5FsReadCalls;
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <pthread.h>
#include <system_error>
#include <time.h>
#endif

namespace TimedWait {

namespace {

constexpr std::uint64_t SHORT_SLEEP_NANOS = 50000ULL;
constexpr std::uint64_t SHORT_SLEEP_SPIN_RUN_NANOS = 1000000ULL;
constexpr unsigned SHORT_SLEEP_PAUSES_PER_CLOCK_READ = 8;
constexpr std::uint64_t LEAD_NANOS = 20000ULL;

std::mutex& ChangeSleepersMutex() {
    static std::mutex mutex;
    return mutex;
}

std::atomic<std::uint64_t>& ChangeSleeperCount() {
    static std::atomic<std::uint64_t> count{0};
    return count;
}

#ifdef _WIN32
std::vector<HANDLE>& ChangeSleepers() {
    static std::vector<HANDLE> sleepers;
    return sleepers;
}
#else
std::condition_variable& ChangeCondition() {
    static std::condition_variable condition;
    return condition;
}
#endif

struct ThreadWaitState {
    std::atomic<int> own{0};
    std::atomic<int>* bound = &own;
    int timerDepth = 0;
};

struct DeferredDrain {
    void (*run)(void*);
    void* argument;
};

std::mutex drainBoxesLock;
std::unordered_map<unsigned long, std::vector<DeferredDrain>> drainBoxes;
ThreadWaitState& WaitState() {
#ifdef _WIN32
    return WindowsThreadLocal<ThreadWaitState>::Get();
#else
    static thread_local ThreadWaitState state;
    return state;
#endif
}

#ifdef _WIN32

using NtTestAlertFunction = LONG(NTAPI*)();

// DrainApcs coute 2 appels noyau, 2 barrieres seq_cst, un mutex GLOBAL (drainBoxesLock) et un
// lookup dans une unordered_map -- et il est appele apres CHAQUE wait/wake, meme quand il n'y a
// strictement rien a livrer. En regime etabli c'est du travail jete, et le mutex global serialise
// les 12 threads : c'est la cause mesuree de la montee du cout par dispatch (180 -> 330 us) quand
// la charge augmente. Compteur monotone (peut sur-estimer, jamais sous-estimer) : si un drain est
// en attente quelque part, on paie le chemin complet comme avant.
// APS5_DRAIN_FASTOUT=0 desactive le contournement (retour au comportement inconditionnel).
// APS5_DRAIN_FASTOUT : DESACTIVE PAR DEFAUT (mesure du 21/11 : 0 appel a DeliverDeferred sur
// 1 000 625 signals, donc le levier etait inerte ; il ne servait a rien et ne doit pas rester
// actif sans preuve). Mettre APS5_DRAIN_FASTOUT=1 pour l'activer.
bool DrainFastOutEnabled() {
    static const bool enabled = [] {
        const char* text = std::getenv("APS5_DRAIN_FASTOUT");
        return text != nullptr && text[0] != '0';
    }();
    return enabled;
}

std::atomic<std::uint64_t>& PendingDeliveries() {
    static std::atomic<std::uint64_t> pending{0};
    return pending;
}

// Compteurs de decision : le contournement sert-il vraiment, ou le chemin complet est-il pris
// a chaque appel ? Sans ce chiffre, un resultat "pas de gain" ne distingue pas "inutile" de
// "jamais execute". Rapport tous les 65536 appels (relaxed, cout negligeable).
std::atomic<std::uint64_t>& FastOutHits() {
    static std::atomic<std::uint64_t> hits{0};
    return hits;
}

std::atomic<std::uint64_t>& FullPathHits() {
    static std::atomic<std::uint64_t> hits{0};
    return hits;
}

// DrainApcs est appele apres CHAQUE attente et CHAQUE reveil. Il coute deux appels noyau plus
// ReapDeliveryDrain, qui prenait le mutex global meme quand aucune boite n'attendait. Mesure du
// 21/11 : 0 livraison differee sur 698 623 signals, donc le cas vide est le seul qui se produit.
// Le test atomique evite le mutex dans ce cas ; la semantique ne change pas quand il y a du travail.
std::atomic<std::uint64_t>& DrainCalls() {
    static std::atomic<std::uint64_t> calls{0};
    return calls;
}

std::atomic<std::uint64_t>& DrainEmptyHits() {
    static std::atomic<std::uint64_t> hits{0};
    return hits;
}

void DrainApcs() {
    static const auto testAlert = reinterpret_cast<NtTestAlertFunction>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtTestAlert")));
    auto* state = WaitState().bound;
    state->fetch_add(1, std::memory_order_seq_cst);
    if (testAlert) testAlert();
    else SleepEx(0, TRUE);
    state->fetch_sub(1, std::memory_order_seq_cst);
    if (testAlert) testAlert();
    else SleepEx(0, TRUE);
    const auto calls = DrainCalls().fetch_add(1, std::memory_order_relaxed) + 1;
    if (PendingDeliveries().load(std::memory_order_acquire) == 0) {
        DrainEmptyHits().fetch_add(1, std::memory_order_relaxed);
    } else {
        ReapDeliveryDrain();
    }
    if ((calls & 0xFFFFu) == 0) {
#if defined(APS5_LIBKERNEL_MODULE)
        const auto fs_bytes = g_aps5FsReadBytes.load(std::memory_order_relaxed);
        const auto fs_calls = g_aps5FsReadCalls.load(std::memory_order_relaxed);
#else
        // Hors libkernel ces compteurs n'existent pas : la ligne reste lisible,
        // elle affiche zero au lieu de creer un import impossible.
        const std::uint64_t fs_bytes = 0;
        const std::uint64_t fs_calls = 0;
#endif
        std::fprintf(stderr, "[drain-api] appels=%llu sans-boite=%llu (%.1f %%) disque-octets=%llu disque-appels=%llu\n",
                     static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(DrainEmptyHits().load(std::memory_order_relaxed)),
                     100.0 * static_cast<double>(DrainEmptyHits().load(std::memory_order_relaxed)) / static_cast<double>(calls),
                     static_cast<unsigned long long>(fs_bytes),
                     static_cast<unsigned long long>(fs_calls));
        std::fflush(stderr);
    }
}

std::uint64_t& LastWakeNanos() {
    thread_local std::uint64_t woke = 0;
    return woke;
}

DWORD AlertableWait(DWORD count, const HANDLE* handles, DWORD milliseconds) {
    WaitState().bound->fetch_add(1, std::memory_order_seq_cst);
    DWORD result;
    do {
        result = WaitForMultipleObjectsEx(count, handles, FALSE, milliseconds, TRUE);
    } while (result == WAIT_IO_COMPLETION);
    LastWakeNanos() = NowNanos();
    WaitState().bound->fetch_sub(1, std::memory_order_seq_cst);
    DrainApcs();
    return result;
}

void AlertableSleep(DWORD milliseconds) {
    WaitState().bound->fetch_add(1, std::memory_order_seq_cst);
    SleepEx(milliseconds, TRUE);
    WaitState().bound->fetch_sub(1, std::memory_order_seq_cst);
    DrainApcs();
}

HANDLE ThreadTimer(unsigned kind);

HANDLE CreateHighResolutionTimer() {
    return CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
}

constexpr std::uint64_t CALIBRATION_WAIT_NANOS = 1000000ULL;
constexpr std::size_t CALIBRATION_WAITS = 9;
constexpr std::uint64_t MAX_TIMER_LATE_NANOS = 1000000ULL;
constexpr std::uint64_t LATE_LEAD_SHARE = 8;
constexpr std::uint64_t LATE_AVERAGE_WEIGHT = 16;

std::uint64_t CalibratedTimerLateNanos() {
    const HANDLE timer = CreateHighResolutionTimer();
    if (!timer) return 0;
    std::array<std::uint64_t, CALIBRATION_WAITS> samples{};
    for (auto& sample : samples) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(CALIBRATION_WAIT_NANOS / 100ULL);
        const std::uint64_t start = NowNanos();
        if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) || WaitForSingleObject(timer, 100) != WAIT_OBJECT_0) {
            CloseHandle(timer);
            return 0;
        }
        const std::uint64_t elapsed = NowNanos() - start;
        sample = elapsed > CALIBRATION_WAIT_NANOS ? elapsed - CALIBRATION_WAIT_NANOS : 0;
    }
    CloseHandle(timer);
    std::sort(samples.begin(), samples.end());
    return std::min(samples[CALIBRATION_WAITS / 2], MAX_TIMER_LATE_NANOS);
}

std::atomic<std::uint64_t>& TimerLateAverage() {
    static std::atomic<std::uint64_t> average{CalibratedTimerLateNanos()};
    return average;
}

void RecordTimerLate(std::uint64_t dueNanos) {
    const std::uint64_t woke = LastWakeNanos();
    const std::uint64_t sample = std::min(woke > dueNanos ? woke - dueNanos : 0, MAX_TIMER_LATE_NANOS);
    auto& average = TimerLateAverage();
    const std::uint64_t previous = average.load(std::memory_order_relaxed);
    average.store((previous * (LATE_AVERAGE_WEIGHT - 1) + sample) / LATE_AVERAGE_WEIGHT, std::memory_order_relaxed);
}

std::uint64_t LeadNanos(std::uint64_t remainingNanos) {
    return LEAD_NANOS + std::min(TimerLateAverage().load(std::memory_order_relaxed), remainingNanos / LATE_LEAD_SHARE);
}

bool TimerWait(HANDLE timer, std::uint64_t nanos) {
    struct Nesting {
        int& depth;
        HANDLE own;
        explicit Nesting(int& depth) : depth(depth), own(depth != 0 ? CreateHighResolutionTimer() : nullptr) { ++depth; }
        ~Nesting() {
            --depth;
            if (own) CloseHandle(own);
        }
    } nesting(WaitState().timerDepth);
    if (nesting.depth > 1) timer = nesting.own;
    if (!timer) return false;
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<LONGLONG>(nanos / 100ULL);
    if (due.QuadPart == 0) due.QuadPart = -1;
    if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) return false;
    return AlertableWait(1, &timer, INFINITE) == WAIT_OBJECT_0;
}

DWORD WholeMilliseconds(std::uint64_t nanos) {
    const std::uint64_t millis = nanos / 1000000ULL;
    return millis == 0 ? 1u : static_cast<DWORD>(millis > 0xFFFFFFFEULL ? 0xFFFFFFFEULL : millis);
}

void SleepNanosCoarse(std::uint64_t nanos) {
    const HANDLE timer = ThreadTimer(0);
    if (TimerWait(timer, nanos)) return;
    AlertableSleep(static_cast<DWORD>((nanos + 999999ULL) / 1000000ULL));
}

#endif

}  // namespace

#ifdef _WIN32

struct Waiter {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE timer = CreateHighResolutionTimer();
    HANDLE sleepTimers[2]{};
    Waiter* previous = nullptr;
    Waiter* next = nullptr;
    Waiter* nested = nullptr;
    const void* key = nullptr;
    HANDLE wake = nullptr;
    std::uint64_t shortSleepRunStartNanos = 0;
    std::uint64_t shortSleepEndNanos = 0;
    unsigned lockPauses = 0;
    bool queued = false;
    bool busy = false;

    ~Waiter() {
        delete nested;
        if (event) CloseHandle(event);
        if (wake) CloseHandle(wake);
        if (timer) CloseHandle(timer);
        for (const auto sleepTimer : sleepTimers) if (sleepTimer) CloseHandle(sleepTimer);
    }
};

std::atomic<void (*)()>& DrainPostHook() {
    static std::atomic<void (*)()> hook{nullptr};
    return hook;
}

void SetDeliveryDrainPostHook(void (*hook)()) {
    DrainPostHook().store(hook, std::memory_order_release);
}

void QueueForDeliveryDrain(unsigned long thread, const std::atomic<bool>* targetFinished, void (*run)(void*), void* argument) {
    if (const auto hook = DrainPostHook().load(std::memory_order_acquire)) hook();
    bool queued = false;
    {
        const std::lock_guard lock(drainBoxesLock);
        if (targetFinished == nullptr || !targetFinished->load(std::memory_order_acquire)) {
            drainBoxes[thread].push_back({run, argument});
            queued = true;
        }
    }
    if (!queued) run(argument);
    else PendingDeliveries().fetch_add(1, std::memory_order_release);
}

void ReapDeliveryDrain() {
    std::vector<DeferredDrain> deferred;
    {
        const std::lock_guard lock(drainBoxesLock);
        const auto box = drainBoxes.find(GetCurrentThreadId());
        if (box != drainBoxes.end()) {
            deferred = std::move(box->second);
            drainBoxes.erase(box);
        }
    }
    for (const auto& entry : deferred) entry.run(entry.argument);
    if (!deferred.empty()) PendingDeliveries().fetch_sub(deferred.size(), std::memory_order_release);
}

std::size_t DeliveryDrainPending() {
    const std::lock_guard lock(drainBoxesLock);
    std::size_t pending = 0;
    for (const auto& box : drainBoxes) pending += box.second.size();
    return pending;
}

namespace {

Waiter* ThisThreadWaiter() {
    return &WindowsThreadLocal<Waiter>::Get();
}

HANDLE ThreadTimer(unsigned kind) {
    auto& timer = ThisThreadWaiter()->sleepTimers[kind];
    if (!timer) timer = CreateHighResolutionTimer();
    return timer;
}

// [pause-0110] The game's own locks (1,039 places) turn 10,000 times, then ask for a pause of 1 us, and turn again. The pause below was
// spun, and a run of them only slept for real after 1 ms without a gap: the 10,000 turns between two are a gap, so it never did, and a
// waiter never left its core. On the console every job worker has one; here the lock's owner, once its core was taken, waited for
// Windows to take one back (a frame of 26 to 55 ms every 3 to 4 s, 8 to 24 threads ready without a core at that moment, Fate's PC).
// Now such a pause gives the core up, and from the third in a row sleeps. ARCHSTONE_PAUSE_COURTE=0: as before.
constexpr std::uint64_t LOCK_PAUSE_NANOS = 2000ULL;
constexpr std::uint64_t LOCK_PAUSE_GAP_NANOS = 1000000ULL;

bool LockPauseYields() {
    static const char mode = [] { const char* v = std::getenv("ARCHSTONE_PAUSE_COURTE"); return v == nullptr ? '1' : v[0]; }();
    if (mode != 'a') [[likely]] return mode != '0';
    FILETIME t;   // (tests: 'a' takes turns, 20 s of the wall clock each, the new pause on the even ones)
    GetSystemTimeAsFileTime(&t);
    return (((static_cast<std::uint64_t>(t.dwHighDateTime) << 32u | t.dwLowDateTime) - 116444736000000000ULL) / 200000000ULL) % 2 == 0;
}

void SleepShort(std::uint64_t nanos) {
    Waiter* waiter = ThisThreadWaiter();
    std::uint64_t now = NowNanos();
    if (nanos <= LOCK_PAUSE_NANOS && LockPauseYields()) {
        waiter->lockPauses = now - waiter->shortSleepEndNanos < LOCK_PAUSE_GAP_NANOS ? waiter->lockPauses + 1 : 1;
        if (waiter->lockPauses <= 2) SwitchToThread();
        else if (!TimerWait(ThreadTimer(0), nanos)) AlertableSleep(1);
        DrainApcs();
        waiter->shortSleepEndNanos = NowNanos();
        return;
    }
    const std::uint64_t deadlineNanos = now + nanos;
    if (now - waiter->shortSleepEndNanos >= nanos) waiter->shortSleepRunStartNanos = now;
    if (now - waiter->shortSleepRunStartNanos >= SHORT_SLEEP_SPIN_RUN_NANOS) {
        if (!TimerWait(ThreadTimer(0), nanos)) AlertableSleep(1);
        now = NowNanos();
    }
    {
        DeliveryDeferral deferral;
        while (now < deadlineNanos) {
            for (unsigned pause = 0; pause < SHORT_SLEEP_PAUSES_PER_CLOCK_READ; ++pause) YieldProcessor();
            now = NowNanos();
        }
    }
    DrainApcs();
    waiter->shortSleepEndNanos = NowNanos();
}

Waiter* AcquireWaiter() {
    Waiter* waiter = ThisThreadWaiter();
    while (waiter->busy) {
        if (!waiter->nested) waiter->nested = new Waiter();
        waiter = waiter->nested;
    }
    waiter->busy = true;
    return waiter;
}

bool EventSet(HANDLE event, DWORD milliseconds) {
    return AlertableWait(1, &event, milliseconds) == WAIT_OBJECT_0;
}

bool WaitEventUntil(Waiter* waiter, std::uint64_t deadlineNanos) {
    const std::uint64_t start = NowNanos();
    const std::uint64_t lead = LeadNanos(deadlineNanos > start ? deadlineNanos - start : 0);
    for (;;) {
        const std::uint64_t now = NowNanos();
        if (now >= deadlineNanos) return EventSet(waiter->event, 0);
        const std::uint64_t remaining = deadlineNanos - now;
        if (remaining > lead) {
            const std::uint64_t bulk = remaining - lead;
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(bulk / 100ULL);
            if (waiter->timer && SetWaitableTimer(waiter->timer, &due, 0, nullptr, nullptr, FALSE)) {
                HANDLE handles[2] = {waiter->event, waiter->timer};
                const DWORD result = AlertableWait(2, handles, INFINITE);
                if (result == WAIT_OBJECT_0) return true;
                if (result == WAIT_OBJECT_0 + 1) RecordTimerLate(deadlineNanos - lead);
                continue;
            }
            if (EventSet(waiter->event, WholeMilliseconds(bulk))) return true;
            continue;
        }
        if (EventSet(waiter->event, 0)) return true;
        YieldProcessor();
    }
}

}  // namespace

Waiter* Condition::enqueue() {
    Waiter* waiter = AcquireWaiter();
    std::lock_guard lock(queueLock);
    waiter->queued = true;
    waiter->next = nullptr;
    waiter->previous = tail;
    if (tail) tail->next = waiter;
    else head = waiter;
    tail = waiter;
    return waiter;
}

void Condition::unlink(Waiter* waiter) {
    if (waiter->previous) waiter->previous->next = waiter->next;
    else head = waiter->next;
    if (waiter->next) waiter->next->previous = waiter->previous;
    else tail = waiter->previous;
    waiter->previous = nullptr;
    waiter->next = nullptr;
    waiter->queued = false;
}

void Condition::waitSignal(Waiter* waiter) {
    AlertableWait(1, &waiter->event, INFINITE);
    waiter->busy = false;
}

bool Condition::waitSignalUntil(Waiter* waiter, std::uint64_t deadlineNanos) {
    bool signaled = WaitEventUntil(waiter, deadlineNanos);
    if (!signaled) {
        std::lock_guard lock(queueLock);
        if (waiter->queued) {
            unlink(waiter);
        } else {
            WaitForSingleObject(waiter->event, 0);
            signaled = true;
        }
    }
    waiter->busy = false;
    return signaled;
}

void Condition::NotifyOne() {
    if (Coarse()) {
        if (coarseWaiters.load(std::memory_order_seq_cst) != 0) coarse.notify_one();
        return;
    }
    std::lock_guard lock(queueLock);
    Waiter* waiter = head;
    if (!waiter) return;
    unlink(waiter);
    SetEvent(waiter->event);
}

void Condition::NotifyAll() {
    if (Coarse()) {
        if (coarseWaiters.load(std::memory_order_seq_cst) != 0) coarse.notify_all();
        return;
    }
    std::lock_guard lock(queueLock);
    while (Waiter* waiter = head) {
        unlink(waiter);
        SetEvent(waiter->event);
    }
}

DeliveryDeferral::DeliveryDeferral() {
    WaitState().bound->fetch_add(1, std::memory_order_seq_cst);
}

DeliveryDeferral::~DeliveryDeferral() {
    WaitState().bound->fetch_sub(1, std::memory_order_seq_cst);
}

void DeliverDeferred() {
    // Rien en attente : ne pas payer 2 appels noyau + le mutex global + le hash.
    const auto pending = PendingDeliveries().load(std::memory_order_acquire);
    if (pending == 0) FastOutHits().fetch_add(1, std::memory_order_relaxed);
    else              FullPathHits().fetch_add(1, std::memory_order_relaxed);
    const auto total = FastOutHits().load(std::memory_order_relaxed) + FullPathHits().load(std::memory_order_relaxed);
    if ((total & 0xFFFFu) == 0) {
        std::fprintf(stderr, "[drain] fast-out=%llu complet=%llu (sur %llu appels de DeliverDeferred)\n",
                     static_cast<unsigned long long>(FastOutHits().load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(FullPathHits().load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(total));
    }
    if (DrainFastOutEnabled() && pending == 0) return;
    DrainApcs();
}

namespace {

struct alignas(64) ParkBucket {
    std::mutex lock;
    Waiter* head = nullptr;
    Waiter* tail = nullptr;
    std::atomic<int> parked{0};
};

ParkBucket parkBuckets[256];

ParkBucket& ParkBucketFor(const void* key) {
    return parkBuckets[(reinterpret_cast<std::uintptr_t>(key) * 0x9E3779B97F4A7C15ULL) >> 56];
}

void UnlinkParked(ParkBucket& bucket, Waiter* waiter) {
    if (waiter->previous) waiter->previous->next = waiter->next;
    else bucket.head = waiter->next;
    if (waiter->next) waiter->next->previous = waiter->previous;
    else bucket.tail = waiter->previous;
    waiter->previous = nullptr;
    waiter->next = nullptr;
    waiter->queued = false;
}

bool LeavePark(ParkBucket& bucket, Waiter* waiter) {
    bool signaled;
    {
        DeliveryDeferral deferral;
        std::lock_guard lock(bucket.lock);
        signaled = !waiter->queued;
        if (!signaled) UnlinkParked(bucket, waiter);
    }
    if (signaled) WaitForSingleObject(waiter->event, 0);
    return signaled;
}

void ReleaseParked(ParkBucket& bucket, Waiter* waiter) {
    bucket.parked.fetch_sub(1, std::memory_order_seq_cst);
    waiter->busy = false;
    DrainApcs();
}

}  // namespace

void SpinPause() {
    YieldProcessor();
}

Waiter* BeginPark(const void* key) {
    auto& bucket = ParkBucketFor(key);
    Waiter* waiter;
    {
        DeliveryDeferral deferral;
        waiter = AcquireWaiter();
        waiter->key = key;
        bucket.parked.fetch_add(1, std::memory_order_seq_cst);
        std::lock_guard lock(bucket.lock);
        waiter->queued = true;
        waiter->next = nullptr;
        waiter->previous = bucket.tail;
        if (bucket.tail) bucket.tail->next = waiter;
        else bucket.head = waiter;
        bucket.tail = waiter;
    }
    DrainApcs();
    return waiter;
}

bool FinishPark(const void* key, Waiter* waiter, const std::uint64_t* deadlineNanos) {
    auto& bucket = ParkBucketFor(key);
    bool signaled = deadlineNanos ? WaitEventUntil(waiter, *deadlineNanos) : AlertableWait(1, &waiter->event, INFINITE) == WAIT_OBJECT_0;
    if (!signaled) signaled = LeavePark(bucket, waiter);
    ReleaseParked(bucket, waiter);
    if (!signaled && !deadlineNanos) throw std::runtime_error("TimedWait: an untimed parked wait ended without a wake");
    return signaled;
}

void CancelPark(const void* key, Waiter* waiter) {
    auto& bucket = ParkBucketFor(key);
    LeavePark(bucket, waiter);
    ReleaseParked(bucket, waiter);
}

void Unpark(const void* key) {
    auto& bucket = ParkBucketFor(key);
    if (bucket.parked.load(std::memory_order_seq_cst) == 0) return;
    {
        DeliveryDeferral deferral;
        std::lock_guard lock(bucket.lock);
        for (Waiter* waiter = bucket.head; waiter; waiter = waiter->next) {
            if (waiter->key != key) continue;
            UnlinkParked(bucket, waiter);
            SetEvent(waiter->event);
            break;
        }
    }
    DrainApcs();
}

#else

void Condition::NotifyOne() {
    if (coarseWaiters.load(std::memory_order_seq_cst) != 0) coarse.notify_one();
}

void Condition::NotifyAll() {
    if (coarseWaiters.load(std::memory_order_seq_cst) != 0) coarse.notify_all();
}

namespace {

constinit thread_local std::atomic<int> deferralDepth{0};
constinit thread_local std::atomic<int> deferredSignal{0};

class DeliveryAllowance {
public:
    DeliveryAllowance() : depth(deferralDepth.exchange(0)) { DeliverDeferred(); }
    ~DeliveryAllowance() { deferralDepth.store(depth); }
    DeliveryAllowance(const DeliveryAllowance&) = delete;
    DeliveryAllowance& operator=(const DeliveryAllowance&) = delete;

private:
    int depth;
};

}

void HoldDelivery() {
    deferralDepth.fetch_add(1);
}

void ReleaseDelivery() {
    deferralDepth.fetch_sub(1);
}

DeliveryDeferral::DeliveryDeferral() {
    HoldDelivery();
}

DeliveryDeferral::~DeliveryDeferral() {
    ReleaseDelivery();
}

void DeliverDeferred() {
    if (deferralDepth.load() != 0) return;
    const int signum = deferredSignal.exchange(0);
    if (signum != 0) pthread_kill(pthread_self(), signum);
}

bool DeferDelivery(int signum) {
    if (deferralDepth.load() == 0) return false;
    deferredSignal.store(signum);
    return true;
}

#ifdef __APPLE__
SingleWaiterCondition::SingleWaiterCondition() : semaphore(dispatch_semaphore_create(0)) {
    if (semaphore == nullptr) throw std::runtime_error("TimedWait: cannot create a wait semaphore");
}

SingleWaiterCondition::~SingleWaiterCondition() {
    dispatch_release(semaphore);
}

void SingleWaiterCondition::NotifyOne() {
    dispatch_semaphore_signal(semaphore);
}

bool SingleWaiterCondition::waitSignal(const std::uint64_t* deadlineNanos) {
    DeliveryAllowance allowance;
    if (deadlineNanos == nullptr) return dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER) == 0;
    const std::uint64_t now = NowNanos();
    const std::uint64_t remaining = *deadlineNanos > now ? *deadlineNanos - now : 0;
    const dispatch_time_t deadline = remaining >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ? DISPATCH_TIME_FOREVER : dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(remaining));
    return dispatch_semaphore_wait(semaphore, deadline) == 0;
}
#else
SingleWaiterCondition::SingleWaiterCondition() {
    if (sem_init(&semaphore, 0, 0) != 0) throw std::system_error(errno, std::generic_category(), "TimedWait: cannot create a wait semaphore");
}

SingleWaiterCondition::~SingleWaiterCondition() {
    sem_destroy(&semaphore);
}

void SingleWaiterCondition::NotifyOne() {
    sem_post(&semaphore);
}

bool SingleWaiterCondition::waitSignal(const std::uint64_t* deadlineNanos) {
    DeliveryAllowance allowance;
    timespec deadline{};
    if (deadlineNanos != nullptr) deadline = {static_cast<time_t>(*deadlineNanos / 1000000000ULL), static_cast<long>(*deadlineNanos % 1000000000ULL)};
    for (;;) {
        const int result = deadlineNanos == nullptr ? sem_wait(&semaphore) : sem_clockwait(&semaphore, CLOCK_MONOTONIC, &deadline);
        if (result == 0) return true;
        if (errno == ETIMEDOUT) return false;
        if (errno != EINTR) throw std::system_error(errno, std::generic_category(), "TimedWait: cannot wait for a wait semaphore");
    }
}
#endif

#endif

void BindThreadWaitState(std::atomic<int>* state) {
    auto& local = WaitState();
    local.bound = state != nullptr ? state : &local.own;
}

bool Coarse() {
#ifdef _WIN32
    static const bool coarse = std::getenv("APS5_COARSE_TIMED_WAITS") != nullptr;
    return coarse;
#else
    return true;
#endif
}

std::uint64_t TimerLateNanos() {
#ifdef _WIN32
    return TimerLateAverage().load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

std::uint64_t NowNanos() {
#ifdef _WIN32
    static const std::uint64_t frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<std::uint64_t>(f.QuadPart);
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    const std::uint64_t ticks = static_cast<std::uint64_t>(counter.QuadPart);
    return (ticks / frequency) * 1000000000ULL + (ticks % frequency) * 1000000000ULL / frequency;
#else
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
}

std::uint64_t DeadlineNanos(std::uint64_t microseconds) {
    const std::uint64_t now = NowNanos();
    if (microseconds > (std::numeric_limits<std::uint64_t>::max() - now) / 1000ULL) return std::numeric_limits<std::uint64_t>::max();
    return now + microseconds * 1000ULL;
}

std::uint64_t RemainingMicros(std::uint64_t deadlineNanos) {
    const std::uint64_t now = NowNanos();
    return deadlineNanos > now ? (deadlineNanos - now) / 1000ULL : 0;
}

void SleepUntil(std::uint64_t deadlineNanos) {
#ifdef _WIN32
    std::uint64_t now = NowNanos();
    const std::uint64_t lead = LeadNanos(deadlineNanos > now ? deadlineNanos - now : 0);
    if (deadlineNanos > now + lead) {
        const HANDLE timer = ThreadTimer(1);
        if (TimerWait(timer, deadlineNanos - now - lead)) RecordTimerLate(deadlineNanos - lead);
        else AlertableSleep(WholeMilliseconds(deadlineNanos - now - lead));
        now = NowNanos();
    }
    {
        DeliveryDeferral deferral;
        while (now < deadlineNanos) {
            YieldProcessor();
            now = NowNanos();
        }
    }
    DrainApcs();
#else
    const std::uint64_t now = NowNanos();
    if (deadlineNanos > now) SleepNanos(deadlineNanos - now);
#endif
}

bool SleepNanosUnlessChanged(std::uint64_t nanos, const std::atomic<std::uint64_t>& counter, std::uint64_t observed) {
    const std::uint64_t deadlineNanos = NowNanos() + nanos;
#ifdef _WIN32
    if (Coarse() || nanos < SHORT_SLEEP_NANOS) {
        SleepNanos(nanos);
        return false;
    }
    Waiter* waiter = ThisThreadWaiter();
    if (!waiter->wake) waiter->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!waiter->wake) throw std::runtime_error("TimedWait: CreateEventW failed for a wakeable sleep");
    {
        std::lock_guard lock(ChangeSleepersMutex());
        ChangeSleepers().push_back(waiter->wake);
    }
    ChangeSleeperCount().fetch_add(1, std::memory_order_seq_cst);
    struct Unregister {
        HANDLE wake;
        ~Unregister() {
            ChangeSleeperCount().fetch_sub(1, std::memory_order_seq_cst);
            std::lock_guard lock(ChangeSleepersMutex());
            auto& sleepers = ChangeSleepers();
            sleepers.erase(std::find(sleepers.begin(), sleepers.end(), wake));
        }
    } unregister{waiter->wake};
    ResetEvent(waiter->wake);
    std::uint64_t now = NowNanos();
    if (counter.load(std::memory_order_seq_cst) != observed) return true;
    const std::uint64_t lead = LeadNanos(deadlineNanos > now ? deadlineNanos - now : 0);
    if (deadlineNanos > now + lead) {
        const HANDLE handles[2] = {ThreadTimer(1), waiter->wake};
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>((deadlineNanos - now - lead) / 100ULL);
        if (due.QuadPart == 0) due.QuadPart = -1;
        if (handles[0] && SetWaitableTimer(handles[0], &due, 0, nullptr, nullptr, FALSE)) {
            const DWORD result = AlertableWait(2, handles, INFINITE);
            if (result == WAIT_OBJECT_0) RecordTimerLate(deadlineNanos - lead);
            else if (result == WAIT_OBJECT_0 + 1) CancelWaitableTimer(handles[0]);
        } else {
            AlertableWait(1, &handles[1], WholeMilliseconds(deadlineNanos - now - lead));
        }
        if (counter.load(std::memory_order_seq_cst) != observed) return true;
        now = NowNanos();
    }
    bool changed = false;
    {
        DeliveryDeferral deferral;
        while (now < deadlineNanos) {
            if (counter.load(std::memory_order_seq_cst) != observed) {
                changed = true;
                break;
            }
            YieldProcessor();
            now = NowNanos();
        }
    }
    DrainApcs();
    return changed;
#else
    std::unique_lock lock(ChangeSleepersMutex());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(nanos);
    ChangeSleeperCount().fetch_add(1, std::memory_order_seq_cst);
    const bool changed = ChangeCondition().wait_until(lock, deadline, [&] { return counter.load(std::memory_order_seq_cst) != observed; });
    ChangeSleeperCount().fetch_sub(1, std::memory_order_seq_cst);
    return changed;
#endif
}

void WakeChangeSleepers() {
    if (ChangeSleeperCount().load(std::memory_order_seq_cst) == 0) return;
    std::lock_guard lock(ChangeSleepersMutex());
#ifdef _WIN32
    for (const HANDLE sleeper : ChangeSleepers()) SetEvent(sleeper);
#else
    ChangeCondition().notify_all();
#endif
}

void SleepNanos(std::uint64_t nanos) {
    if (nanos == 0) return;
#ifdef _WIN32
    if (nanos < SHORT_SLEEP_NANOS) {
        SleepShort(nanos);
        return;
    }
    if (Coarse()) {
        SleepNanosCoarse(nanos);
        return;
    }
    SleepUntil(NowNanos() + nanos);
#else
    struct SleepRegistration {
        std::atomic<int>* state = WaitState().bound;
        SleepRegistration() { state->fetch_add(1, std::memory_order_seq_cst); }
        ~SleepRegistration() { state->fetch_sub(1, std::memory_order_seq_cst); }
    } registration;
    struct timespec req{};
    req.tv_sec = static_cast<time_t>(nanos / 1000000000ULL);
    req.tv_nsec = static_cast<long>(nanos % 1000000000ULL);
    const int savedErrno = errno;
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {}
    errno = savedErrno;
#endif
}

}  // namespace TimedWait
