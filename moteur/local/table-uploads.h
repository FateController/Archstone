#ifndef EMULATOR_SRC_LOCAL_TABLE_UPLOADS_H_
#define EMULATOR_SRC_LOCAL_TABLE_UPLOADS_H_
// ARCH_TABLE_UPLOAD (live table_upload, 1 with the weave; 0 under ARCH_SPECULATE): the small ranges the guest wrote
// that table draws copy into their rings frame after frame, uploaded once into their buffers at a flip, so that later
// reads take them from the buffers for as long as the guest leaves them alone. The GPU thread's table: the notes of the
// GPU thread's copies and of each worker's at its parcel's open (BufferCache::TableNoteCopy), the uploads at the buffer
// collector's tick (BufferCache::TableUploadFrame).
//
// Why. A table draw reads a range of 16 KiB or less that the guest wrote and no GPU work did from a copy in the table
// ring or in its worker's slab (table-xpr.inc), made again in each observation epoch, which steps before every packet
// that is not state, a draw or a dispatch. Only an upload makes such a range clean, and for small ranges only the BDA
// syncs upload: before a draw that reads through pointers, the CPU-dirty pages of the registered buffers within its
// windows, 4 GiB above its pointers (BdaReadPlan.h). A constant the game wrote once and keeps where no window reaches is
// copied about twice a frame for as long as it is kept. At the Inner Ward that was 8.7 MB a frame of copies of unchanged
// bytes; after a wait at the game's title, which leaves the level's constants in the title's memory above every window,
// 16.6 MB, and about 0.3 ms a frame standing (v3 S355).
//
// The rule:
// - Noted: each new copy of a range into a ring (not a shared one), once a frame (the collector's tick), in a table of
//   4,096 sets of 4 slots by the range's hash: a new range takes the way of its set noted longest ago. (One slot a hash,
//   two ranges noted every frame on one slot replaced each other at every note and neither ever came due.) A range
//   replacing one noted in the frame before or this one is counted (table_upload_evicted).
// - Due: a range noted in two frames running, queued once. Checked at the next flip; one refused is asked again 8
//   frames later at the soonest.
// - At a flip, with a command buffer recording and no speculation, each due range checked again: CPU-dirty, no page
//   GPU-written (pages or exact ranges), mapped for the GPU and fully mapped, no guest readback, texture offload or
//   GPU-written image over it, none of its pages the hot constants' (HotConstants::Claims: hot, so left dirty on
//   purpose, or counting toward it after a lapse or on a rising streak) and none leased (below). Then its CPU-dirty pages are uploaded into the live buffer that holds it,
//   as BufferCache::EnsureBufferContents uploads: clean and write-protected, so table draws on the GPU thread and in the
//   workers take the range from the buffer until the guest writes it again.
// - A range no buffer holds gets one first, as a lookup would make it (BufferCache::CreateBuffer), over a run of the
//   flip's due ranges: by address, each within 64 KiB of the run, in one backing mapping, the run at most 2 MiB, over
//   pages no buffer holds and the GPU maps (nothing joined). A range over a buffer's edge stays on the ring.
// - Capped a flip: 16 buffers made, 4 MiB of ranges, 1,024 ranges looked at. The rest wait for the next flip, first.
// - Video memory short (from a reading at the critical level until one under the collector's trigger level): no buffer
//   is made, the ranges no buffer holds are refused (they stay on the ring). Under pressure the retirement keeps none
//   of the rule's buffers (below), so one made again would take back the memory it freed, every 10 s.
// - Streak, per 4 KiB tracker page (each is protected and faulted alone): an upload of a page found CPU-dirty within 4
//   frames of its previous upload adds one (the guest wrote it again; any upload of a page uploaded before is counted,
//   table_upload_again); a longer gap starts again at one. At 3 the page is leased for 128 frames: its ranges stay on
//   the ring (a page written every few frames would cost a fault and an upload each time). At the lease's end the page
//   is probing: nothing is stamped until an upload lands. Its next upload, whenever it lands, counts again and gives a
//   streak of 2, so one more within 4 frames leases it again; a probe refused, held by another page's lease or
//   deferred earns nothing (a stamp at the check would count an upload that may not come, and re-lease with no new
//   write).
// - Probed, not kept: a buffer the rule uploaded into, once the upload left the range clean (Buffer::table_kept), may
//   be read by table draws only through held entries, which note no use in the LRU. Found stale by the stale-buffer
//   retirement, it is probed instead of retired: its range's registration epochs are stamped (BufferCache::
//   StampRegistration), so each held entry over it is resolved afresh at its next use, a lookup that touches it.
//   Probed and unused at its next pass (no touch since the probe), it is retired as any, and its ranges' reads copy
//   into the ring again. Under video memory pressure none is kept for this. At most 16 probes a flip, the rest left
//   untouched for the next flips' (each is probed within ceil(n / 16) flips); joins, splits and moves carry the flag, a
//   new buffer starts unprobed.
// - Forgotten at a free and an unmap, whether or not a buffer is registered over the range (BufferCache::
//   TableUploadForget): its pages, and the due and deferred ranges over it (a range queued just before the game freed
//   its block would get a buffer over the freed block at the flip). A page idle for 1,024 frames is let go, its lease
//   ended first if it expired (a lease otherwise ends only when a due range over it is checked). At 0 the table is
//   emptied; the buffers it kept are retired as any other from then.
// - The 30 s report: one line while anything was done since the last.
//
// Value 2, the verify value (DESIGN.md 2): the rule as at 1 (notes, checks, buffers made, uploads, leases, probes), the
// table draws as at 0, and what they would have read from the rule's buffers compared with today's copies
// (TableUploadVerify below).
#include "live-counters.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace Libs::Graphics {

class TableUploads final {
public:
	static constexpr uint64_t PageBits    = 12; // (TRACKER_PAGE_SIZE)
	static constexpr uint32_t SetBits     = 12; // (4,096 sets of Ways slots: 16,384, 512 KiB)
	static constexpr uint32_t Ways        = 4;
	static constexpr uint32_t AgainTicks  = 8;
	static constexpr uint32_t StreakGap   = 4;
	static constexpr uint32_t LeaseStreak = 3;
	static constexpr uint32_t LeaseFrames = 128;
	static constexpr uint32_t IdleFrames  = 1024;
	static constexpr size_t   MaxDue      = 8192;
	static constexpr uint64_t JoinGap     = uint64_t {64} << 10u;
	static constexpr uint64_t MaxRun      = uint64_t {2} << 20u;
	static constexpr uint32_t MaxMade     = 16;
	static constexpr uint64_t MaxBytes    = uint64_t {4} << 20u;
	static constexpr size_t   MaxLooked   = 1024;

	struct Range {
		uint64_t address = 0, size = 0;
	};
	struct ByAddress {
		bool operator()(const Range& a, const Range& b) const { return a.address < b.address; }
	};
	// What was done since the last report (BufferCache::TableUploadFrame counts its own).
	struct Counts {
		uint64_t uploaded = 0, bytes = 0, pages = 0, made = 0, made_bytes = 0, again = 0, leased = 0, lapsed = 0;
		uint64_t refused = 0, held = 0, clean = 0, deferred = 0, dropped = 0, kept = 0, probed = 0, waits = 0, unused = 0;
		uint64_t hot = 0, short_memory = 0;
		uint64_t verified = 0, mismatched = 0, verify_dropped = 0, verify_unkept = 0; // (value 2: TableUploadVerify)
		uint64_t verify_taken = 0, verified_workers = 0, mismatched_workers = 0, verify_idle = 0, verify_retired = 0;
		uint64_t forgotten = 0, evicted = 0;
		uint64_t in_order = 0, spliced = 0, again_near = 0, again_mid = 0, again_far = 0, max_us = 0;
	};
	Counts report;

	// A new ring copy of [address, address + size) in the frame of collector tick `tick`.
	void Note(uint64_t address, uint64_t size, uint32_t tick) {
		LiveCounters::Add(LiveCounters::TableUploadNoted);
		if (!m_slots) m_slots = std::make_unique<Slot[]>((size_t {1} << SetBits) * Ways);
		Slot* const found = Find(address, size);
		if (found == nullptr) {
			// (An empty way first, else the way noted longest ago. By `seen` alone a way filled at tick 0, its seen 0 as an
			// empty way's, was taken before the empty ones and counted as a live eviction.)
			Slot* const set    = SetOf(address, size);
			Slot*       oldest = set;
			for (uint32_t way = 1; way < Ways && oldest->size != 0; ++way)
				if (set[way].size == 0 || set[way].seen < oldest->seen) oldest = &set[way];
			if (oldest->size != 0 && oldest->seen + 1 >= tick) {
				report.evicted++;
				LiveCounters::Add(LiveCounters::TableUploadEvicted);
			}
			*oldest = {.address = address, .size = size, .seen = tick};
			return;
		}
		auto& slot = *found;
		if (slot.seen == tick) return;
		const bool running = slot.seen + 1 == tick;
		slot.seen          = tick;
		if (!running || slot.queued || tick < slot.again) return;
		if (m_due.size() + m_deferred.size() >= MaxDue) { // (the caps' deferred wait in the same queue)
			report.dropped++;
			return;
		}
		slot.queued = true;
		m_due.push_back({address, size});
		LiveCounters::Add(LiveCounters::TableUploadDue);
	}

	[[nodiscard]] bool AnyDue() const { return !m_due.empty() || !m_deferred.empty(); }
	// The due ranges, those the caps deferred first, then in the order they came due.
	void TakeDue(std::vector<Range>& out) {
		out.clear();
		out.insert(out.end(), m_deferred.begin(), m_deferred.end());
		out.insert(out.end(), m_due.begin(), m_due.end());
		m_deferred.clear();
		m_due.clear();
	}
	// A due range left for the next flip by the caps.
	void Defer(const Range& range) {
		m_deferred.push_back(range);
		report.deferred++;
		LiveCounters::Add(LiveCounters::TableUploadDeferred);
	}
	// A due range done at `tick`: uploaded or found clean (`refused` false), or refused (asked again AgainTicks later).
	void Done(const Range& range, uint32_t tick, bool refused) {
		if (!m_slots) return;
		Slot* const slot = Find(range.address, range.size);
		if (slot == nullptr) return; // (its slot taken since)
		slot->queued = false;
		slot->again  = refused ? tick + AgainTicks : 0;
	}

	// Whether a tracker page of [address, address + size) is leased at `tick` (a lease ended: probing, NoteUpload).
	[[nodiscard]] bool Leased(uint64_t address, uint64_t size, uint32_t tick) {
		bool leased = false;
		for (uint64_t page = address >> PageBits, last = (address + size - 1) >> PageBits; page <= last; ++page) {
			const auto it = m_pages.find(page);
			if (it == m_pages.end() || !it->second.leased) continue;
			auto& p = it->second;
			if (tick >= p.lease_end) {
				p.leased  = false;
				p.probing = true;
				m_leased--;
				report.lapsed++;
				continue;
			}
			leased = true;
		}
		return leased;
	}

	// Tracker page `page` (its number, address >> 12), CPU-dirty, uploaded at `tick`: its streak, once a frame. A
	// probing page's upload (its lease ended) gives a streak of 2, whatever the gap since its last.
	void NoteUpload(uint64_t page, uint32_t tick) {
		auto [it, made] = m_pages.try_emplace(page);
		auto& p         = it->second;
		if (!made && p.last == tick) return;
		if (!made) {
			report.again++;
			LiveCounters::Add(LiveCounters::TableUploadAgain);
			// (By its gap; a probing page's is its lease's, counted apart: again less the three.)
			if (!p.probing) {
				const uint32_t gap = tick - p.last;
				if (gap <= StreakGap) {
					report.again_near++;
					LiveCounters::Add(LiveCounters::TableUploadAgainNear);
				} else if (gap <= 32) {
					report.again_mid++;
					LiveCounters::Add(LiveCounters::TableUploadAgainMid);
				} else {
					report.again_far++;
					LiveCounters::Add(LiveCounters::TableUploadAgainFar);
				}
			}
		}
		p.streak  = p.probing ? uint8_t {2}
		            : !made && tick - p.last <= StreakGap ? static_cast<uint8_t>(std::min<uint32_t>(p.streak + 1u, 255u))
		                                                  : uint8_t {1};
		p.probing = false;
		p.last    = tick;
		if (p.streak >= LeaseStreak && !p.leased) {
			p.leased    = true;
			p.lease_end = tick + LeaseFrames;
			m_leased++;
			report.leased++;
			LiveCounters::Add(LiveCounters::TableUploadLeased);
		}
	}

	// A free or an unmap of [vaddr, vaddr + size): its pages forgotten, and the due and deferred ranges over it dropped
	// (their slots free to queue them again).
	void Forget(uint64_t vaddr, uint64_t size) {
		if (size == 0 || UINT64_MAX - vaddr < size) return;
		if (!m_pages.empty()) {
			const auto first = m_pages.lower_bound(vaddr >> PageBits);
			const auto last  = m_pages.lower_bound(((vaddr + size - 1) >> PageBits) + 1);
			for (auto it = first; it != last; ++it)
				if (it->second.leased) m_leased--;
			m_pages.erase(first, last);
		}
		DropOver(m_due, vaddr, vaddr + size);
		DropOver(m_deferred, vaddr, vaddr + size);
	}

	// At each flip: pages idle for IdleFrames let go (every 256 flips). (No lambda here or in BufferCache's table upload
	// functions: clang-cl numbers a unit's lambdas in the order it mangles them, so a new one renumbers others, and the
	// PGO profile keeps a function's counts by its name.)
	void Frame(uint32_t tick) {
		if (tick % 256 != 0) return;
		for (auto it = m_pages.begin(); it != m_pages.end();) {
			auto& p = it->second;
			if (p.leased && tick >= p.lease_end) { // (its end, as Leased's: probing; a page no due range meets again)
				p.leased  = false;
				p.probing = true;
				m_leased--;
				report.lapsed++;
			}
			if (!p.leased && tick - p.last > IdleFrames)
				it = m_pages.erase(it);
			else
				++it;
		}
	}

	// Value 0: emptied.
	void Clear() {
		m_slots.reset();
		m_due.clear();
		m_deferred.clear();
		m_pages.clear();
		m_leased = 0;
	}

	// The 30 s report: one line when anything was done since the last.
	void Print(int64_t mode) {
		const auto now = std::chrono::steady_clock::now();
		if (m_report_next == std::chrono::steady_clock::time_point {}) m_report_next = now + std::chrono::seconds(30);
		if (now < m_report_next) return;
		m_report_next = now + std::chrono::seconds(30);
		const auto& r = report;
		if (r.uploaded + r.made + r.again + r.lapsed + r.refused + r.held + r.clean + r.deferred + r.dropped + r.kept + r.unused == 0)
			return;
		std::printf("Table uploads (table_upload=%lld): since the last report %llu ranges uploaded (%llu KiB of ranges, %llu "
		            "pages of 4 KiB), %llu buffers made (%llu KiB), %llu pages uploaded again (%llu within 4 frames, %llu "
		            "within 32, %llu later, the rest probes), %llu leased, %llu leases ended, %llu refused (%llu for the hot "
		            "constants, %llu with video memory short), %llu held by leases, %llu clean already, %llu deferred by the "
		            "caps, %llu not queued (full), "
		            "%llu buffers kept from retirement (%llu probed, %llu left for the next flips' probes), %llu retired "
		            "after a probe found no use; %llu uploads "
		            "in order (%llu after spliced work); at most %llu us in a flip; %zu pages known, %u leased, %zu due; verify "
		            "(table_upload=2): %llu compared (%llu on workers' draws), %llu mismatched (%llu on workers' draws), %llu "
		            "copies taken, %llu to take again (uploaded "
		            "or GPU-written since their copy), %llu dropped (%llu idle for 1024 flips, %llu with their buffer retired), "
		            "%llu past the bounds; %llu due "
		            "ranges dropped at a free or an unmap; %llu notes replaced a range noted the frame before\n",
		            static_cast<long long>(mode), u(r.uploaded), u(r.bytes >> 10u), u(r.pages), u(r.made), u(r.made_bytes >> 10u),
		            u(r.again), u(r.again_near), u(r.again_mid), u(r.again_far), u(r.leased), u(r.lapsed), u(r.refused),
		            u(r.hot), u(r.short_memory), u(r.held), u(r.clean), u(r.deferred), u(r.dropped), u(r.kept), u(r.probed), u(r.waits), u(r.unused),
		            u(r.in_order), u(r.spliced), u(r.max_us), m_pages.size(), m_leased, m_due.size() + m_deferred.size(),
		            u(r.verified), u(r.verified_workers), u(r.mismatched), u(r.mismatched_workers), u(r.verify_taken),
		            u(r.verify_dropped), u(r.verify_idle + r.verify_retired), u(r.verify_idle), u(r.verify_retired),
		            u(r.verify_unkept), u(r.forgotten),
		            u(r.evicted));
		std::fflush(stdout);
		report = {};
	}

private:
	[[nodiscard]] static unsigned long long u(uint64_t value) { return value; }
	struct Slot {
		uint64_t address = 0, size = 0;
		uint32_t seen   = 0; // the tick it was last noted
		uint32_t again  = 0; // refused: not queued before this tick
		bool     queued = false;
	};
	struct Page {
		uint32_t last      = 0; // the tick of its last upload
		uint32_t lease_end = 0;
		uint8_t  streak    = 0;
		bool     leased    = false;
		bool     probing   = false; // its lease ended, no upload since (NoteUpload)
	};
	// The ranges of `ranges` over [from, to) dropped, their slots free to queue them again (Forget).
	void DropOver(std::vector<Range>& ranges, uint64_t from, uint64_t to) {
		size_t kept = 0;
		for (size_t i = 0; i < ranges.size(); ++i) {
			const Range range = ranges[i];
			if (range.address < to && range.address + range.size > from) {
				Done(range, 0, false);
				report.forgotten++;
				LiveCounters::Add(LiveCounters::TableUploadForgotten);
				continue;
			}
			ranges[kept++] = range;
		}
		ranges.resize(kept);
	}
	// The range's set (Ways slots), and its slot there (null: none).
	[[nodiscard]] Slot* SetOf(uint64_t address, uint64_t size) const {
		return &m_slots[(((address ^ (size << 40u)) * 0x9e3779b97f4a7c15ull) >> (64u - SetBits)) * Ways];
	}
	[[nodiscard]] Slot* Find(uint64_t address, uint64_t size) const {
		Slot* const set = SetOf(address, size);
		for (uint32_t way = 0; way < Ways; ++way)
			if (set[way].address == address && set[way].size == size) return &set[way];
		return nullptr;
	}

	std::unique_ptr<Slot[]>       m_slots; // the ranges noted, by their hash: sets of Ways slots
	std::vector<Range>            m_due;
	std::vector<Range>            m_deferred;
	std::map<uint64_t, Page>      m_pages; // the tracker pages uploaded, by number
	uint32_t                      m_leased = 0;
	std::chrono::steady_clock::time_point m_report_next {};
};

// ARCH_TABLE_UPLOAD=2, the verify value. What the rule changes is where table draws read a small range the guest wrote:
// from the buffer its flip's upload made clean, not from a fresh copy in the ring. So at 2:
// - Each range the rule uploads has its tracker pages marked first (the marks: bits by page, which the GPU thread sets
//   before the upload makes the pages clean and every thread reads), and once uploaded its registration epochs stamped
//   (every held entry over it proved afresh) and a shadow made for it (BufferCache::TableVerifyKeep).
// - A shadow is a model of the buffer's bytes over its range. They change only where something writes the buffer: an
//   upload of the range's pages (only uploads make CPU-dirty pages clean: MemoryTracker::ForEachUploadRange and its
//   twin, whose range callback each upload passes under the region's lock), GPU work writing them (BufferCache::
//   ObtainBuffer's written lookup, the only place pages become GPU-written), or an image's bytes copied in
//   (SynchronizeBufferFromImage). Each of those moves a change count of every marked page it covers (Changed). Joins,
//   splits and moves copy a buffer's bytes as they are.
// - At a flip a shadow takes its copy when it has none or its pages' counts moved since (BufferCache::TableVerifyTake):
//   once the range is clean, no write protection is queued in its regions (with ARCH_ASYNC_REPROTECT the upload's own
//   copy is taken when its protection lands, memoryTracker.h), no GPU work or GPU-written image is over it: the guest's
//   bytes, which are then the buffer's, with the regions' dirty clock (MemoryTracker::RegionDirtyClock: it moves when
//   one of their pages becomes CPU-dirty) read before and after them. Never for any other reason: a write the tracker
//   missed after the copy stays a difference until an upload over it.
// - A table draw asks whether its small range is CPU-written through BufferCache::TableRangeCpuDirty: one over a marked
//   page counts as written, so it takes today's ring or slab copy, as at 0. The marks are never cleared at 2: a page
//   the rule once uploaded is drawn as today's for the session, even once written and uploaded by others since.
// - That draw, on the GPU thread or a weave worker, first compares each shadow over its range whose copy is taken and
//   whose counts are unchanged: nothing wrote the buffer there since, so it holds the shadow's bytes, and today's copy
//   (the guest's bytes now) must hold them too. The range's regions' dirty clock is read before its clean test and after
//   the guest's bytes (a page made CPU-dirty between: not compared); the counts after the clean test (an upload moved
//   them under the region lock whose sequence that test read under). Counted by kind (the GPU thread's draws, the
//   workers'): compared, mismatched (table_upload_mismatch, a verify counter that must read 0, the first MaxLines of
//   each kind printed); and shadows found changed (copied again at the next flip). The buffer is touched as the lookup
//   at 1 would: the GPU thread's at once, a worker's at its parcel's turn. A write the tracker missed between an upload
//   and the copy (about one flip) is not seen: the copy is taken as the buffer's.
// - Threads: the GPU thread alone makes, copies and drops shadows, holding `lock` alone to write them (never while it
//   asks anything that may wait); any thread compares holding it shared, after its tracker queries and guest read.
// - Bounded: MaxShadows shadows, MaxBytes of them; a range past them is marked but not compared (counted). Dropped when
//   neither compared nor copied for IdleFrames flips, and where the stale-buffer retirement or the collector retires a
//   buffer (counted); forgotten at a free or an unmap; emptied when the value leaves or enters 2.
// Covered: a guest write the tracker missed after the shadow's copy (a protection lost, an aliased page, a write that
// does not fault), for as long as nothing writes the buffer there. Not covered: the upload's own copy into the buffer
// and its barriers (SynchronizeBuffer, every buffer upload's path; the bytes on the GPU are not read back), reads
// through pointers (BDA windows), ranges over 16 KiB or over a GPU-written image, and a range set to 2 live from 1 (its
// earlier uploads are not marked).
class TableUploadVerify final {
public:
	static constexpr size_t   MaxShadows = 4096;
	static constexpr uint64_t MaxBytes   = uint64_t {16} << 20u;
	static constexpr uint32_t MarkBits   = 20; // (2^20 marks, 128 KiB, and as many change counts, 4 MiB; a collision
	                                           // only draws one more range as today's, or copies a shadow again)
	static constexpr uint32_t MaxLines   = 8;
	static constexpr uint32_t IdleFrames = 1024;
	using Key = std::pair<uint64_t, uint64_t>; // (address, size)
	struct Shadow {
		uint64_t                      changes = 0;     // (its pages' change counts summed at its copy: Changes)
		bool                          taken   = false; // (its copy made, BufferCache::TableVerifyTake; false: none yet)
		mutable std::atomic<uint32_t> used {0};        // (the flip of its last comparison, copy or upload: IdleFrames)
		std::vector<uint8_t>          bytes;
	};

	~TableUploadVerify() { delete m_tables.load(std::memory_order_relaxed); }

	// A range the rule is about to upload (the GPU thread): its tracker pages marked. (A locked add on x86: the upload's
	// stores that make the pages clean come after it, and a thread that sees them clean sees the mark.)
	void Mark(uint64_t address, uint64_t size) {
		auto* tables = m_tables.load(std::memory_order_relaxed);
		if (tables == nullptr) {
			tables = new Tables();
			m_tables.store(tables, std::memory_order_release);
		}
		for (uint64_t page = address >> TableUploads::PageBits, last = (address + size - 1) >> TableUploads::PageBits; page <= last;
		     ++page) {
			const auto bit = BitOf(page);
			tables->marks[bit >> 6u].fetch_or(uint64_t {1} << (bit & 63u), std::memory_order_seq_cst);
		}
	}
	// Whether a tracker page of [address, address + size) is marked (any thread).
	[[nodiscard]] bool Marked(uint64_t address, uint64_t size) const {
		const auto* tables = m_tables.load(std::memory_order_acquire);
		if (tables == nullptr) return false;
		for (uint64_t page = address >> TableUploads::PageBits, last = (address + size - 1) >> TableUploads::PageBits; page <= last;
		     ++page) {
			const auto bit = BitOf(page);
			if ((tables->marks[bit >> 6u].load(std::memory_order_acquire) & (uint64_t {1} << (bit & 63u))) != 0) return true;
		}
		return false;
	}
	// The bytes buffers hold over [address, address + size) are written (an upload of its pages, a GPU write, an image's
	// bytes copied in): the change count of each marked page moved. While 2 never ran: one load. An upload calls it in
	// its range callback, under the region's lock, so a thread that finds the pages clean (a query read under that
	// lock's sequence, TrackingSpinLock::ReadShared) sees the count moved.
	void Changed(uint64_t address, uint64_t size) noexcept {
		auto* tables = m_tables.load(std::memory_order_acquire);
		if (tables == nullptr || size == 0) [[likely]] return;
		for (uint64_t page = address >> TableUploads::PageBits, last = (address + size - 1) >> TableUploads::PageBits; page <= last;
		     ++page) {
			const auto bit = BitOf(page);
			if ((tables->marks[bit >> 6u].load(std::memory_order_relaxed) & (uint64_t {1} << (bit & 63u))) != 0)
				tables->changes[bit].fetch_add(1, std::memory_order_acq_rel);
		}
	}
	// The change counts of [address, address + size)'s pages, summed (any thread): the sum moves when any count does.
	[[nodiscard]] uint64_t Changes(uint64_t address, uint64_t size) const noexcept {
		const auto* tables = m_tables.load(std::memory_order_acquire);
		if (tables == nullptr) return 0;
		uint64_t sum = 0;
		for (uint64_t page = address >> TableUploads::PageBits, last = (address + size - 1) >> TableUploads::PageBits; page <= last;
		     ++page)
			sum += tables->changes[BitOf(page)].load(std::memory_order_acquire);
		return sum;
	}
	// A range the rule just uploaded: its shadow made, or made to take its copy again (false: past the bounds).
	bool Pend(uint64_t address, uint64_t size) {
		const std::unique_lock guard(lock);
		const Key key {address, size};
		if (const auto it = shadows.find(key); it != shadows.end()) {
			it->second.taken = false;
			it->second.used.store(tick.load(std::memory_order_relaxed), std::memory_order_relaxed);
			return true;
		}
		if (shadows.size() >= MaxShadows || m_bytes + size > MaxBytes) return false;
		auto& shadow = shadows[key];
		shadow.bytes.resize(size);
		shadow.used.store(tick.load(std::memory_order_relaxed), std::memory_order_relaxed);
		m_bytes += size;
		return true;
	}
	// The first shadow that may lie over [address, address + size) (each at most 16 KiB: one starting 16 KiB before).
	[[nodiscard]] std::map<Key, Shadow>::iterator From(uint64_t address) {
		return shadows.lower_bound({address > (uint64_t {16} << 10u) ? address - (uint64_t {16} << 10u) : 0, 0});
	}
	// (Its caller holds `lock` alone.)
	std::map<Key, Shadow>::iterator Drop(std::map<Key, Shadow>::iterator it) {
		m_bytes -= it->first.second;
		return shadows.erase(it);
	}
	// A free or an unmap of [vaddr, vaddr + size), or a buffer retired there: the shadows over it dropped (how many).
	size_t Forget(uint64_t vaddr, uint64_t size) {
		if (shadows.empty() || size == 0 || UINT64_MAX - vaddr < size) return 0;
		const std::unique_lock guard(lock);
		size_t dropped = 0;
		for (auto it = From(vaddr); it != shadows.end() && it->first.first < vaddr + size;) {
			if (it->first.first + it->first.second <= vaddr) {
				++it;
				continue;
			}
			it = Drop(it);
			dropped++;
		}
		return dropped;
	}
	// Value 2 left or entered: shadows and marks emptied (the change counts need not be: a shadow keeps their sum).
	void Clear() {
		const std::unique_lock guard(lock);
		shadows.clear();
		m_bytes = 0;
		for (auto& kind: lines) kind.store(0, std::memory_order_relaxed);
		if (auto* tables = m_tables.load(std::memory_order_relaxed))
			for (auto& word: tables->marks) word.store(0, std::memory_order_relaxed);
	}

	std::map<Key, Shadow> shadows; // (the GPU thread changes them, under `lock`)
	verrous::shared_mutex     lock;
	// Counted by the comparing threads, by kind (0 the GPU thread's draws, 1 the workers'); the report's at the flip.
	std::atomic<uint64_t> compared[2] {}, mismatched[2] {};
	std::atomic<uint32_t> lines[2] {};
	std::atomic<uint32_t> tick {0}; // (the collector's, at the last flip: TableVerifyTake)

private:
	static constexpr size_t Words = (size_t {1} << MarkBits) / 64;
	struct Tables {
		std::atomic<uint64_t> marks[Words] {};
		std::atomic<uint32_t> changes[size_t {1} << MarkBits] {};
	};
	[[nodiscard]] static uint64_t BitOf(uint64_t page) { return (page * 0x9e3779b97f4a7c15ull) >> (64u - MarkBits); }
	std::atomic<Tables*> m_tables {nullptr};
	uint64_t             m_bytes = 0;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_LOCAL_TABLE_UPLOADS_H_
