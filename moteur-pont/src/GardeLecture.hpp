#pragma once
// Adapted from KytyPS5-DSW 65433d2, kernel/memory.cpp and memoryAddressSpace.inc (GPL-2.0).
// Called under the page manager's region lock or the mapping hook. Never call back
// into the renderer, a region lock, HookMutex or the offload mutex while locked.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include "contrat/VerrousWindows.hpp"
namespace ArchReadGuard {
using U = uint64_t;
constexpr U Page = 4096, MiB = 1ull << 20, Age = 8000;
constexpr size_t Limit = 8192;
// [chaud-0110] A VirtualLock costs ~0.6 ms, refused or not (partie12: 2 fps, every refusal retried under the table's lock).
// So at most Burst at once, then one each LockEvery ms, and none for Backoff ms after a refusal: the page takes a guard.
// [attente-0110] In the game it takes 7 to 31 ms, and all 52 waits of the upload thread over 10 ms were for one, made under this
// lock (partie15). VirtualLock and VirtualUnlock are now called by one thread of their own (work), never under `mu`: a page is hot
// once locked, and unlocked once no strict trap is left on it, as before.
constexpr U Burst = 16, LockEvery = 5, Backoff = 5000;   // [attente-0110] (4 and 25 while they were made under the lock)
constexpr bool enabled(U physical, const char* setting) {
	if (physical && setting && *setting == '2') return true;   // [garde-0110] forced, to try it on a PC with more memory
	return physical && (!setting || *setting != '0');   // [garde-0114] every PC, not only 20 GiB or less: 32 GiB fill up too (its cost there: not settled, one run a place on 28/12)
}
enum class State { Open, Blocked, Unknown };
struct Stats {
	U guards{}, traps{}, locked{}, aliases{}, lockFailures{}, full{}, failed{}, released{}, unlockFailures{};
};
template<class Host> class Table {
	struct Entry { U backing, time; bool replacing=false; };
	std::map<U, Entry> hot;
	std::map<U, unsigned> pins;   // locked backing pages: how many hot entries each holds (0: to be unlocked by work)
	struct Wanted { U page, backing, time; };
	std::deque<Wanted> wanted;    // hot reads whose page is not locked yet
	std::deque<U> unpin;          // pins that fell to 0
	verrous::mutex calls;         // held around VirtualLock / VirtualUnlock; taken before `mu`, never while holding it
	verrous::mutex mu;   // [attente-0110] as every other lock here: the compiler's own takes a kernel object for each contended wait
	Host host;
	bool pressure = true, stopping = false;
	U lastSweep = 0, next = 0, tokens = Burst, tokenAt = 0, retryAt = 0;
	const U minimum;
	const bool useHot;
	Stats stats{};
	bool release(U b) {
		auto pin = pins.find(b);
		if (pin == pins.end() || pin->second == 0) return false;
		if (--pin->second == 0) unpin.push_back(b);
		return true;
	}
	// No unlock until the last strict trap on this alias is gone. An unmap
	// notification invalidates the old identity, never write into its replacement.
	bool evict(U p, U b) {
		if (hot.at(p).replacing) return false;
		if (host.backing(p) == b) {
			auto state = host.state(p);
			if (state == State::Unknown) { ++stats.failed; return false; }
			if (state == State::Blocked) {
				if (!host.readable(p) || !host.guard(p,Page)) { ++stats.failed; return false; }
				++stats.guards;
			}
		}
		return release(b);
	}
	template<class Match> void remove(Match match, size_t budget) {
		for (auto i = hot.begin(); i != hot.end() && budget;) {
			const auto [p,e] = *i;
			if (!match(p,e)) { ++i; continue; }
			--budget;
			if (evict(p,e.backing)) i = hot.erase(i); else ++i;
		}
	}
public:
	explicit Table(Host h, bool allowHot, U minMiB): host(h),minimum(minMiB),useHot(allowHot) {}
	Stats report() { std::lock_guard lock(mu); return stats; }
	size_t size() { std::lock_guard lock(mu); return hot.size(); }
	void start(U available) {
		std::lock_guard lock(mu);
		stopping = false;
		pressure = !available || available < minimum;
	}
	// Reading the alias is not itself a read fault in the guest view.
	// Called by the thread that faulted: a hint, dropped rather than waited for.
	void note(U address, U now) {
		if (!useHot) return;
		const U p = address & ~(Page-1);
		std::unique_lock lock(mu, std::try_to_lock);
		if (!lock.owns_lock()) return;
		if (stopping || pressure || !host.readable(p)) return;
		const U b = host.backing(p);
		if (!b || host.excluded(p,b)) return;
		auto old = hot.find(p);
		if (old != hot.end()) {
			if (old->second.replacing) return;
			if (old->second.backing == b) { old->second.time = now; return; }
			if (!release(old->second.backing)) return;
			hot.erase(old);
		}
		if (hot.size() >= Limit) { ++stats.full; return; }
		if (auto pin = pins.find(b); pin != pins.end()) {   // (locked already, for another view of it or not unlocked yet)
			hot.emplace(p,Entry{b,now});
			++pin->second;
			++stats.aliases;
			return;
		}
		if (now < retryAt || wanted.size() >= 64) return;
		for (const auto& w: wanted) if (w.page == p) return;
		wanted.push_back({p,b,now});
	}
	// The system calls, by one thread: true when one was made (there may be more).
	bool work(U now) {
		if (!useHot) return false;
		std::lock_guard call(calls);
		U b = 0;
		{
			std::lock_guard lock(mu);
			while (!unpin.empty() && b == 0) {
				const auto pin = pins.find(unpin.front());
				if (pin != pins.end() && pin->second == 0) { b = pin->first; pins.erase(pin); }   // (else: hot again)
				unpin.pop_front();
			}
		}
		if (b != 0) {
			const bool ok = host.unlock(b);
			std::lock_guard lock(mu);
			++(ok ? stats.released : stats.unlockFailures);
			return true;
		}
		Wanted w{};
		{
			std::lock_guard lock(mu);
			if (stopping || pressure) { wanted.clear(); return false; }
			if (wanted.empty() || now < retryAt) return false;
			if (const U due = (now-tokenAt)/LockEvery; due) { tokens = std::min<U>(Burst,tokens+due); tokenAt = now; }
			if (!tokens) return false;
			w = wanted.front();
			wanted.pop_front();
			if (hot.contains(w.page) || pins.contains(w.backing) || host.backing(w.page) != w.backing) return true;
			--tokens;
		}
		const bool ok = host.pin(w.backing);
		{
			std::lock_guard lock(mu);
			if (!ok) { ++stats.lockFailures; retryAt = now+Backoff; wanted.clear(); return true; }
			++stats.locked;
			// The page may have changed hands meanwhile: then the lock is given back.
			const bool good = !stopping && !pressure && hot.size() < Limit && !hot.contains(w.page) &&
			                  host.backing(w.page) == w.backing && host.readable(w.page) && !host.excluded(w.page,w.backing);
			pins.emplace(w.backing, good ? 1u : 0u);
			if (good) hot.emplace(w.page,Entry{w.backing,w.time});
			else unpin.push_back(w.backing);
		}
		return true;
	}
	// Only the temporary GPU trap may be substituted. Keep genuine guest
	// prohibitions and private pages (notably stack guards) strictly separate.
	bool protect(U p, U bytes, unsigned requested, unsigned none, unsigned guarded, unsigned* previous) {
		if (!bytes || (p|bytes) % Page || p+bytes < p) return false;
		std::lock_guard lock(mu);
		if (requested != none) return host.set(p,bytes,requested,previous);
		const U end = p+bytes;
		auto i = hot.lower_bound(p);
		U first = p;
		unsigned right = 0, scratch = 0;
		auto apply = [&](U stop) {
			if (!host.set(first,stop-first,right,first==p ? previous : &scratch)) return false;
			if (right==guarded) stats.guards += (stop-first)/Page;
			first = stop;
			return true;
		};
		for (U at=p; at<end;) {
			// Mapping and guest rights have 16 KiB granularity, locks 4 KiB.
			U until = at + std::min(end-at, U{16384}-(at & 16383));
			const U b = host.backing(at);
			unsigned desired = b && host.readable(at) ? guarded : none;
			if (i != hot.end() && i->first == at) {
				if (desired == guarded && !pressure && !stopping &&
				    !i->second.replacing && i->second.backing == b && !host.excluded(at,b)) {
					desired = none; ++stats.traps;
				}
				until = at+Page; ++i;
			} else if (i != hot.end()) until = std::min(until,i->first);
			if (at != first && desired != right && !apply(at)) return false;
			right = desired;
			at = until;
		}
		return apply(end);
	}
	bool rearm(U p) {
		std::lock_guard lock(mu);
		return host.backing(p) && host.readable(p) && host.rearm(p);
	}
	void tick(U now, U available) {
		if (!useHot) return;
		std::lock_guard lock(mu);
		if (!available || available < minimum) pressure = true;
		else if (!minimum || available >= minimum+512) pressure = false;
		if (!pressure && now-lastSweep < 500) return;
		lastSweep = now;
		// Rotate across failures so a bad mapping cannot starve later pages.
		auto i = hot.lower_bound(next);
		size_t visits = hot.size(), budget = pressure ? 256 : 32;   // [chaud-0110] each release may change a protection under this lock
		while (visits-- && budget) {
			if (i == hot.end()) i=hot.begin();
			const auto [p,e] = *i;
			next = p+Page;
			if (!pressure && (now < e.time || now-e.time < Age)) { ++i; continue; }
			--budget;
			if (evict(p,e.backing)) i=hot.erase(i); else ++i;
		}
	}
	void drop(U b,U bytes) {
		{
			std::lock_guard lock(mu);
			if (!bytes || b+bytes<b) return;
			remove([&](U,const Entry& e){return e.backing<b+bytes && e.backing+Page>b;},Limit);
			if (unpin.empty()) return;
		}
		drain();   // (the caller may discard the backing: unlocked before it goes on)
	}
	// [rendre-0112] [b, b+bytes) taken out of the working set by `out`, but for the pages held locked here: only `work` unlocks those,
	// and no page can be locked meanwhile (`calls`).
	template<class Out> void trim(U b,U bytes,Out out) {
		std::lock_guard call(calls);
		const U end=b+bytes;
		for (U at=b;at<end;) {
			U stop=end,next=end;
			{
				std::lock_guard lock(mu);
				if (const auto pin=pins.lower_bound(at); pin!=pins.end() && pin->first<end) { stop=pin->first; next=stop+Page; }
			}
			if (stop>at) out(at,stop-at);
			at=next;
		}
	}
	// Every lock given up is really given back.
	void drain() {
		for (size_t i=0;i<2*Limit;++i) {
			{ std::lock_guard lock(mu); if (unpin.empty()) return; }
			(void)work(0);
		}
	}
	template<class Store> void remap(U p,U bytes,Store store,bool replacing=false) {
		std::lock_guard lock(mu);
		// Only called at replacement/removal, with ownership of the view.
		store();
		auto i=hot.lower_bound(p);
		while (i!=hot.end() && i->first<p+bytes) {
			// Replacing precedes the OS unmap. Keep the pin until confirmation.
			i->second.replacing=replacing;
			if (replacing) { ++i; continue; }
			if (release(i->second.backing)) i=hot.erase(i); else ++i;
		}
	}
	void stop() {
		{
			std::lock_guard lock(mu);
			stopping=true;
			wanted.clear();
			remove([](U,const Entry&){return true;},Limit);
		}
		drain();
	}
	size_t locked() { std::lock_guard lock(mu); return pins.size(); }
};
} // namespace ArchReadGuard
