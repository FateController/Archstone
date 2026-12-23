#ifndef ARCH_COMMON_HOSTSYNC_H_
#define ARCH_COMMON_HOSTSYNC_H_

// [K1] Primitive de synchronisation HOTE, choisies a l'execution par levier.
//
// Constat mesure (liaison\PLOMBERIE.md, prof3.etl) : sous Windows, libstdc++ n'a pas de futex.
// std::atomic::wait/notify passe donc par son pool interne de mutex+condition_variable, et
// std::mutex / std::condition_variable passent par libwinpthread (verrou a semaphore = objet
// noyau). Resultat : 9,78 ms/img dans le couple verrou/deverrou de libwinpthread, 1,04 ms/img
// de condvar, et 22,5 ms/img de temps noyau.
//
// Ce fichier fournit deux primitives natives Windows, sans objet noyau et sans allocation :
//   - WaitOnAddress / WakeByAddressSingle|All  (attente sur une valeur d'atomics)
//   - SRWLOCK / CONDITION_VARIABLE             (SleepConditionVariableSRW pour les delais)
//
// Les leviers sont lus une seule fois (au premier usage), donc un bras = une configuration :
//   40 wait-native (0 = std::atomic::wait, 1 = WaitOnAddress)          defaut 0
//   41 spin-us     (budget de spin des files, en us)                   defaut 2000
//   42 lock-srw    (0 = std::mutex/condition_variable, 1 = SRWLOCK)    defaut 0
//   43 wait-dump   (0 = WaitReporterDump coupe, 1 = comme avant)       defaut 1
//
// Si le module hote ne lie pas Tune.cpp (exe Arch autonome), la reference est faible : les
// leviers valent alors leurs defauts et le comportement est strictement celui d'avant.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stop_token>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h definit MemoryBarrier() en macro : elle casse vk::MemoryBarrier des qu'un en-tete
// Vulkan est analyse apres nous (constaté sur commandRecorder.h). On la retire.
#ifdef MemoryBarrier
#undef MemoryBarrier
#endif
#endif

namespace Aps5Sync {

// Crochet de levier : Tune.cpp (PRX) enregistre Aps5TuneGet au chargement du module. Dans l'exe
// Arch autonome, personne ne l'enregistre : les leviers gardent leurs defauts et le chemin
// d'origine est intact. Aucun symbole faible, donc aucun risque a l'edition de liens.
using LeverFn = int (*)(int slot);

inline LeverFn& LeverHook() {
	static LeverFn hook = nullptr;
	return hook;
}

constexpr int kSlotWaitNative = 40;
constexpr int kSlotSpinUs     = 41;
constexpr int kSlotLockSrw    = 42;
constexpr int kSlotWaitDump   = 43;

inline int Lever(int slot, int fallback) {
	const LeverFn hook = LeverHook();
	return hook != nullptr ? hook(slot) : fallback;
}

// ---------------------------------------------------------------------------
// File d'attente : WaitOnAddress directement sur l'atomique de signal.
//
// WaitOnAddress compare *la valeur a l'adresse* a la valeur attendue : si le producteur a
// incremente le compteur entre la lecture et l'appel, la comparaison echoue et l'appel rend
// immediatement. C'est exactement la semantique de std::atomic::wait(valeur lue), donc le
// reveil perdu est couvert par construction (aucun delai a ajouter).
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Les trois modes sont figes au PREMIER usage (un bras = un run). Ce premier usage peut avoir
// lieu avant l'enregistrement du crochet (constructeurs statiques) : dans ce cas le mode reste
// sur son defaut et le levier ne mord jamais. Une seule ligne de journal le dit sans ambiguite.
// ---------------------------------------------------------------------------
namespace Detail {
inline int LatchWaitNative() {
	static const int value = Lever(kSlotWaitNative, 0);
	return value;
}
inline int LatchSrw() {
	static const int value = Lever(kSlotLockSrw, 0);
	return value;
}
inline int LatchSpinUs() {
	static const int value = Lever(kSlotSpinUs, 2000);
	return value;
}
inline void LogOnce(const char* site) {
	static std::once_flag flag;
	std::call_once(flag, [site] {
		std::fprintf(stderr, "[k1] wait-native=%d lock-srw=%d spin-us=%d hook=%s premier=%s\n",
		             LatchWaitNative(), LatchSrw(), LatchSpinUs(),
		             LeverHook() == nullptr ? "non" : "oui", site);
		std::fflush(stderr);
	});
}
} // namespace Detail

inline bool NativeWait() {
	Detail::LogOnce("file");
	return Detail::LatchWaitNative() > 0;
}

inline uint32_t SpinBudgetUs() {
	Detail::LogOnce("spin");
	const int micros = Detail::LatchSpinUs();
	return micros >= 0 ? static_cast<uint32_t>(micros) : 2000u;
}

template <typename T>
inline void WaitOnValue(const std::atomic<T>& value, T expected) {
#if defined(_WIN32)
	WaitOnAddress(const_cast<std::atomic<T>*>(&value), &expected, sizeof(T), INFINITE);
#endif
}

template <typename T>
inline void WakeOne(const std::atomic<T>& value) {
#if defined(_WIN32)
	WakeByAddressSingle(const_cast<std::atomic<T>*>(&value));
#endif
}

template <typename T>
inline void WakeAll(const std::atomic<T>& value) {
#if defined(_WIN32)
	WakeByAddressAll(const_cast<std::atomic<T>*>(&value));
#endif
}

// ---------------------------------------------------------------------------
// Verrou + variable de condition, même interface que std::mutex / std::condition_variable
// (assez pour std::unique_lock et std::lock_guard par deduction), deux implementations
// selectionnees une fois pour toutes.
// ---------------------------------------------------------------------------
inline bool SrwEnabled() {
	Detail::LogOnce("verrou");
	return Detail::LatchSrw() > 0;
}

class CondVar;

class Mutex {
public:
	Mutex() = default;
	Mutex(const Mutex&)            = delete;
	Mutex& operator=(const Mutex&) = delete;

	void lock() {
		if (SrwEnabled()) {
			AcquireSRWLockExclusive(&m_srw);
		} else {
			m_std.lock();
		}
	}

	void unlock() {
		if (SrwEnabled()) {
			ReleaseSRWLockExclusive(&m_srw);
		} else {
			m_std.unlock();
		}
	}

	bool try_lock() {
		return SrwEnabled() ? (TryAcquireSRWLockExclusive(&m_srw) != 0) : m_std.try_lock();
	}

private:
	friend class CondVar;
#if defined(_WIN32)
	SRWLOCK& Native() { return m_srw; }
	SRWLOCK  m_srw = SRWLOCK_INIT;
#endif
	std::mutex m_std;
};

class CondVar {
public:
	CondVar()                        = default;
	CondVar(const CondVar&)          = delete;
	CondVar& operator=(const CondVar&) = delete;

	void notify_one() {
#if defined(_WIN32)
		if (SrwEnabled()) {
			WakeConditionVariable(&m_cv);
			return;
		}
#endif
		m_std.notify_one();
	}

	void notify_all() {
#if defined(_WIN32)
		if (SrwEnabled()) {
			WakeAllConditionVariable(&m_cv);
			return;
		}
#endif
		m_std.notify_all();
	}

	template <typename Lock>
	void wait(Lock& lock) {
#if defined(_WIN32)
		if (SrwEnabled()) {
			SleepConditionVariableSRW(&m_cv, &lock.mutex()->Native(), INFINITE, 0);
			return;
		}
#endif
		m_std.wait(lock);
	}

	template <typename Lock, typename Pred>
	void wait(Lock& lock, Pred pred) {
		while (!pred()) {
			wait(lock);
		}
	}

	template <typename Lock, typename Pred>
	bool wait(Lock& lock, std::stop_token stop, Pred pred) {
		while (!pred()) {
			if (stop.stop_requested()) {
				return pred();
			}
#if defined(_WIN32)
			if (SrwEnabled()) {
				// Pas d'enregistrement de stop_token sur un CONDITION_VARIABLE natif :
				// on reveille periodiquement pour re-tester le jeton (20 ms, cout nul).
				SleepConditionVariableSRW(&m_cv, &lock.mutex()->Native(), 20, 0);
				continue;
			}
#endif
			return m_std.wait(lock, stop, pred);
		}
		return true;
	}

	template <typename Lock, typename Rep, typename Period, typename Pred>
	bool wait_for(Lock& lock, std::chrono::duration<Rep, Period> delay, Pred pred) {
#if defined(_WIN32)
		if (SrwEnabled()) {
			const auto deadline = std::chrono::steady_clock::now() + delay;
			while (!pred()) {
				const auto now = std::chrono::steady_clock::now();
				if (now >= deadline) {
					return pred();
				}
				auto        left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
				const DWORD ms   = left.count() < 1 ? 1u : static_cast<DWORD>(left.count());
				SleepConditionVariableSRW(&m_cv, &lock.mutex()->Native(), ms, 0);
			}
			return true;
		}
#endif
		return m_std.wait_for(lock, delay, pred);
	}

private:
#if defined(_WIN32)
	CONDITION_VARIABLE m_cv = CONDITION_VARIABLE_INIT;
#endif
	std::condition_variable_any m_std;
};

} // namespace Aps5Sync

#endif // ARCH_COMMON_HOSTSYNC_H_
