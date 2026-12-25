#pragma once
// [greffe2] Verrous de Windows (SRWLOCK, CONDITION_VARIABLE), comme la version Windows de KytyPS5-DSW.
// Ceux de notre compilateur passent par winpthread : semaphore et evenement noyau a chaque attente disputee.
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>

struct _RTL_SRWLOCK;
struct _RTL_CONDITION_VARIABLE;
extern "C" {
__declspec(dllimport) void __stdcall AcquireSRWLockExclusive(_RTL_SRWLOCK*);
__declspec(dllimport) void __stdcall ReleaseSRWLockExclusive(_RTL_SRWLOCK*);
__declspec(dllimport) unsigned char __stdcall TryAcquireSRWLockExclusive(_RTL_SRWLOCK*);
__declspec(dllimport) void __stdcall AcquireSRWLockShared(_RTL_SRWLOCK*);
__declspec(dllimport) void __stdcall ReleaseSRWLockShared(_RTL_SRWLOCK*);
__declspec(dllimport) unsigned char __stdcall TryAcquireSRWLockShared(_RTL_SRWLOCK*);
__declspec(dllimport) int __stdcall SleepConditionVariableSRW(_RTL_CONDITION_VARIABLE*, _RTL_SRWLOCK*, unsigned long, unsigned long);
__declspec(dllimport) void __stdcall WakeConditionVariable(_RTL_CONDITION_VARIABLE*);
__declspec(dllimport) void __stdcall WakeAllConditionVariable(_RTL_CONDITION_VARIABLE*);
}

namespace verrous {

class mutex {
public:
	constexpr mutex() noexcept = default;
	mutex(const mutex&) = delete;
	mutex& operator=(const mutex&) = delete;
	void lock() noexcept { ::AcquireSRWLockExclusive(Srw()); }
	bool try_lock() noexcept { return ::TryAcquireSRWLockExclusive(Srw()) != 0; }
	void unlock() noexcept { ::ReleaseSRWLockExclusive(Srw()); }
	_RTL_SRWLOCK* Srw() noexcept { return reinterpret_cast<_RTL_SRWLOCK*>(&m_srw); }

private:
	void* m_srw = nullptr;
};

class shared_mutex {
public:
	constexpr shared_mutex() noexcept = default;
	shared_mutex(const shared_mutex&) = delete;
	shared_mutex& operator=(const shared_mutex&) = delete;
	void lock() noexcept { ::AcquireSRWLockExclusive(Srw()); }
	bool try_lock() noexcept { return ::TryAcquireSRWLockExclusive(Srw()) != 0; }
	void unlock() noexcept { ::ReleaseSRWLockExclusive(Srw()); }
	void lock_shared() noexcept { ::AcquireSRWLockShared(Srw()); }
	bool try_lock_shared() noexcept { return ::TryAcquireSRWLockShared(Srw()) != 0; }
	void unlock_shared() noexcept { ::ReleaseSRWLockShared(Srw()); }

private:
	_RTL_SRWLOCK* Srw() noexcept { return reinterpret_cast<_RTL_SRWLOCK*>(&m_srw); }
	void* m_srw = nullptr;
};

class condition_variable {
public:
	constexpr condition_variable() noexcept = default;
	condition_variable(const condition_variable&) = delete;
	condition_variable& operator=(const condition_variable&) = delete;
	void notify_one() noexcept { ::WakeConditionVariable(Cv()); }
	void notify_all() noexcept { ::WakeAllConditionVariable(Cv()); }
	void wait(std::unique_lock<mutex>& lock) noexcept { Dort(lock, 0xffffffffu); }
	template <class P>
	void wait(std::unique_lock<mutex>& lock, P pred) { while (!pred()) wait(lock); }
	template <class C, class D>
	std::cv_status wait_until(std::unique_lock<mutex>& lock, const std::chrono::time_point<C, D>& fin) {
		const auto maintenant = C::now();
		if (maintenant >= fin) return std::cv_status::timeout;
		const auto ms = std::chrono::ceil<std::chrono::milliseconds>(fin - maintenant).count();
		Dort(lock, ms > 86400000 ? 86400000u : static_cast<unsigned long>(ms));
		return C::now() >= fin ? std::cv_status::timeout : std::cv_status::no_timeout;
	}
	template <class C, class D, class P>
	bool wait_until(std::unique_lock<mutex>& lock, const std::chrono::time_point<C, D>& fin, P pred) {
		while (!pred()) if (wait_until(lock, fin) == std::cv_status::timeout) return pred();
		return true;
	}
	template <class R, class Per>
	std::cv_status wait_for(std::unique_lock<mutex>& lock, const std::chrono::duration<R, Per>& d) { return wait_until(lock, Fin(d)); }
	template <class R, class Per, class P>
	bool wait_for(std::unique_lock<mutex>& lock, const std::chrono::duration<R, Per>& d, P pred) { return wait_until(lock, Fin(d), std::move(pred)); }

private:
	template <class R, class Per>
	static std::chrono::steady_clock::time_point Fin(const std::chrono::duration<R, Per>& d) {
		if (d > std::chrono::hours(24 * 365)) return std::chrono::steady_clock::now() + std::chrono::hours(24 * 365);
		return std::chrono::steady_clock::now() + std::chrono::ceil<std::chrono::steady_clock::duration>(d);
	}
	void Dort(std::unique_lock<mutex>& lock, unsigned long ms) noexcept { (void)::SleepConditionVariableSRW(Cv(), lock.mutex()->Srw(), ms, 0); }
	_RTL_CONDITION_VARIABLE* Cv() noexcept { return reinterpret_cast<_RTL_CONDITION_VARIABLE*>(&m_cv); }
	void* m_cv = nullptr;
};

}   // namespace verrous
