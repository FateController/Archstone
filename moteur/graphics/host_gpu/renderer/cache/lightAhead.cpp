// KYTY_LIGHT_AHEAD (src/local/light-ahead.h): the level's baked lighting gets its buffers when the game finishes loading
// it, and keeps them until they are first used. The GPU thread's side, once a flip, from BufferCache::RunGarbageCollector.
// (A unit of its own: nothing the PGO profile covers is in it.)
#include "graphics/host_gpu/renderer/cache/bufferCache.h"

#include "common/assert.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "kernel/memory.h"

#include "light-ahead.h"
#include "live-counters.h"
#include "slow-log.h" // (__rdtsc)
#include "speculation-state.h"
#include "texture-offload.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
extern volatile std::atomic_uint32_t kyty_local_speculate_mode; // KYTY_SPECULATE (graphics/guest_gpu/speculation.cpp)
}

namespace LightAhead {

// The streams' 16 KiB pages, in order of address, those that touch joined.
void Asset::MakeRuns() {
	count = 0;
	for (const auto& stream: file.streams) {
		if (stream.size == 0) continue;
		Run run;
		run.begin = stream.address & ~(PageSize - 1);
		run.end   = (stream.address + stream.size + PageSize - 1) & ~(PageSize - 1);
		size_t at = count++;
		for (; at != 0 && runs[at - 1].begin > run.begin; --at) runs[at] = runs[at - 1];
		runs[at] = run;
	}
	size_t joined = 0;
	for (size_t i = 0; i < count; ++i) {
		if (joined != 0 && runs[i].begin <= runs[joined - 1].end)
			runs[joined - 1].end = std::max(runs[joined - 1].end, runs[i].end);
		else
			runs[joined++] = runs[i];
	}
	count = joined;
}

namespace {

// The object read through the backing view (no fault, whatever the pages' protection): as it was posted, or not (its
// destructor clears each stream's address and size), or not to be read (its memory unmapped, or its mapping cut and not
// yet whole again: memoryAddressSpace.inc maps the rest again after it let its lock go).
enum class Object : uint8_t { Same, Changed, Unreadable };
Object ReadObject(const File& file) {
	std::array<uint8_t, ObjectSize> object {};
	if (!Libs::LibKernel::Memory::TryReadBackingToHost(file.object, object.data(), object.size())) return Object::Unreadable;
	uint64_t vtable = 0;
	std::memcpy(&vtable, object.data(), sizeof(vtable));
	if (vtable != file.vtable) return Object::Changed;
	for (size_t i = 0; i < Streams; ++i) {
		if (file.streams[i].size == 0) continue;
		const uint8_t* const record  = object.data() + Records + i * RecordSize;
		uint64_t             address = 0;
		uint32_t             size    = 0;
		std::memcpy(&address, record + AddressAt, sizeof(address));
		std::memcpy(&size, record + SizeAt, sizeof(size));
		if (address != file.streams[i].address || size != file.streams[i].size) return Object::Changed;
	}
	return Object::Same;
}

// Whether a file's object reads as posted now. The file is dead once it reads otherwise, or can't be read at MaxUnread
// looks (`look`: one of those every TouchFlips flips) in a row.
bool Alive(Asset& asset, bool look) {
	switch (ReadObject(asset.file)) {
		case Object::Same: asset.unread = 0; return true;
		case Object::Changed: asset.dead = true; return false;
		case Object::Unreadable: asset.dead |= look && ++asset.unread >= Table::MaxUnread; return false;
	}
	return false;
}

// Value 2: a run's pages asked to be compared, from `tick` on.
void Ask(Run& run, uint64_t tick, bool plant) {
	auto& check = run.check;
	check.left.assign(run.Size() / Table::CheckPage, 1);
	check.tries = Table::Tries;
	check.asked = check.at = tick;
	check.plant            = plant;
}
// ... whether with a planted fault too, for one made or held that nothing used.
bool Plant(Table& light, const Run& run) {
	return run.Size() >= Table::PlantBytes && light.plants++ % Table::PlantEvery == 0;
}

double MB(uint64_t bytes) {
	return static_cast<double>(bytes) / 1e6;
}
unsigned long long u(uint64_t value) {
	return value;
}

} // namespace

// Value 2: a copy of a run's bytes on the card into host memory, on its way (BufferCache::LightAheadCopy).
struct Copy {
	uint64_t              serial = 0; // its file's
	uint64_t              begin = 0, end = 0; // the part of the run it took
	uint64_t              run    = 0; // the run's first address
	uint64_t              writes = 0; // the GPU writes noted before it (BufferCache::NoteGpuWrite's numbers)
	uint64_t              tick   = 0; // the flip it was taken at
	std::vector<uint64_t> clocks;     // the dirty clock of each 4 MiB region of it
	std::vector<uint8_t>  judge;      // its 4 KiB pages: 1 for one it can judge
	uint64_t              word_at = 0; // the planted fault's address (0: none), and the wrong word
	uint32_t              word    = 0;
	std::unique_ptr<Libs::Graphics::Buffer> bytes, planted, aside; // the copy; the one with the fault; the word put by
	std::atomic<bool>                       done {false}; // the GPU ran it
};

namespace {

// (A scheduler's deferred operation may run inside another upload's callback: it only says the copy is there. The next
// flip compares it.)
struct CopyDone {
	std::shared_ptr<Copy> copy;
	void                  operator()() const { copy->done.store(true, std::memory_order_release); }
};

} // namespace
} // namespace LightAhead

namespace Libs::Graphics {

using LightAhead::Asset;
using LightAhead::Refusal;
using LightAhead::Run;
using LightAhead::Table;

// Once a flip, whatever the switch: two loads while the game has finished no lighting file.
void BufferCache::LightAheadFrame(uint64_t tick) {
	if (m_light_ahead == nullptr && !LightAhead::g_posted.Any()) [[likely]] return;
	LightAheadFlip(tick);
}

void BufferCache::LightAheadFlip(uint64_t tick) {
	if (m_light_ahead == nullptr) m_light_ahead = std::make_shared<Table>();
	auto&         light = *m_light_ahead;
	const int64_t value = m_light_ahead_switch->load(std::memory_order_relaxed);
	const int64_t mode  = value != 0 && ::kyty_local_speculate_mode.load(std::memory_order_relaxed) == 0 ? value == 2 ? 2 : 1 : 0;
	if (LightAhead::g_posted.Any()) LightAheadLearn(light);
	if (mode != light.mode) {
		// (Held runs are kept alive only while it is on: those whose buffer went meanwhile wait again.)
		if (light.mode == 0)
			for (auto& asset: light.assets)
				for (size_t i = 0; i < asset.count; ++i)
					if (auto& run = asset.runs[i]; run.state == Run::State::Held && FindLiveBuffer(run.begin, run.Size()).first == nullptr)
						run.state = Run::State::Waiting;
		if (mode == 2 || light.mode == 2) LightAheadAskAll(light, tick, mode == 2);
		light.mode = mode;
	}
	if (mode == 0) {
		if (tick % Table::TouchFlips == 0) LightAheadForget(light, true);
		return;
	}
	if (light.assets.empty() && light.last_work == 0 && light.last_small == 0) {
		light.copies.clear();
		return;
	}
	const auto start = std::chrono::steady_clock::now();
	uint32_t   held = 0, waiting = 0;
	// (Before this flip's buffers: their write protections, queued, would leave the copies' regions unsettled.)
	if (!light.copies.empty()) [[unlikely]] LightAheadCompareDone(light, tick);
	LightAheadLook(light, tick, held, waiting);
	// The video memory in use: before anything is made, and every MemoryFlips flips while something is held. (No figure
	// from the driver: nothing is made.)
	if ((tick % Table::MemoryFlips == 0 ? held + waiting != 0 : waiting != 0 && !light.short_memory) &&
	    m_graphics.CanReportMemoryUsage()) {
		const uint64_t usage = m_graphics.GetDeviceMemoryUsage();
		if (usage >= m_critical_gc_memory || m_retire_pressure)
			LightAheadPress(light, tick, usage);
		else if (waiting != 0)
			LightAheadMake(light, tick, usage);
	}
	if (mode == 2) LightAheadVerify(light, tick);
	LightAheadForget(light, false);
	LightAheadReport(light, tick);
	light.ns += static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
	if (light.ns >= 1000) {
		LiveCounters::Add(LiveCounters::LightAheadUs, light.ns / 1000);
		light.ns %= 1000;
	}
}

// The files the game finished since: each known by its object's address (a known one is another file now).
void BufferCache::LightAheadLearn(Table& light) {
	thread_local std::vector<LightAhead::File> files;
	if (const uint64_t dropped = LightAhead::g_posted.Take(files); dropped != 0)
		std::printf("Lighting ahead: %llu lighting files not noted (the list full)\n", LightAhead::u(dropped));
	for (const auto& file: files) {
		if (!light.asked) {
			light.asked = true;
			if (const auto object = LightAhead::ReadObject(file); object != LightAhead::Object::Same) {
				std::printf("Lighting ahead: the first lighting file's object at 0x%llx %s\n", LightAhead::u(file.object),
				            object == LightAhead::Object::Changed ? "no longer reads as the game finished it"
				                                                  : "can't be read through the backing view");
				std::fflush(stdout);
			}
		}
		for (auto& known: light.assets) known.dead |= known.file.object == file.object;
		LightAheadForget(light, false);
		auto& asset = light.assets.emplace_back();
		asset.file   = file;
		asset.serial = ++light.serials;
		asset.MakeRuns();
		light.files++;
		LiveCounters::Add(LiveCounters::LightAheadFiles);
	}
	files.clear();
}

// The files let go, forgotten; `look`: their objects read first.
void BufferCache::LightAheadForget(Table& light, bool look) {
	size_t kept = 0;
	for (size_t i = 0; i < light.assets.size(); ++i) {
		auto& asset = light.assets[i];
		if (look) (void)LightAhead::Alive(asset, true);
		if (asset.dead) {
			light.gone++;
			LiveCounters::Add(LiveCounters::LightAheadGone);
			continue;
		}
		if (kept != i) light.assets[kept] = std::move(asset);
		kept++;
	}
	light.assets.resize(kept);
}

// A buffer over any of [begin, end).
bool BufferCache::LightAheadTaken(uint64_t begin, uint64_t end) {
	const auto after = m_buffers.lower_bound(begin);
	if (after != m_buffers.end() && after->first < end) return true;
	if (after == m_buffers.begin()) return false;
	const auto& before = m_slot_buffers[std::prev(after)->second];
	return before.CpuAddress() + before.Size() > begin;
}

// A run a buffer is over already: its first use's, or a neighbour's that the run's own would have to join.
void BufferCache::LightAheadLate(Table& light, Run& run, uint64_t tick) {
	run.state       = Run::State::Late;
	light.last_work = tick;
	light.late++;
	light.late_bytes += run.Size();
	LiveCounters::Add(LiveCounters::LightAheadLate);
	LiveCounters::Add(LiveCounters::LightAheadLateBytes, run.Size());
}

// Every flip: each held run's buffer, found by its address (the compactor moves buffers, a neighbour's lookup joins
// them). Used since the last flip: the hold ends. Before the moves and the retirement, later in RunGarbageCollector: a
// moved buffer's used_tick starts again at 0. Every TouchFlips flips the files' objects too, the holds renewed, the used
// runs' buffers looked for, and the waiting runs a buffer came over found late (a file used meanwhile isn't read again).
void BufferCache::LightAheadLook(Table& light, uint64_t tick, uint32_t& held, uint32_t& waiting) {
	const bool renew = tick % Table::TouchFlips == 0;
	uint32_t   runs  = 0;
	uint64_t   bytes = 0;
	const auto now   = std::chrono::steady_clock::now();
	auto       ready = std::chrono::steady_clock::duration::max();
	for (auto& asset: light.assets) {
		if (renew) (void)LightAhead::Alive(asset, true);
		bool used = false, more = false; // (a run first used now; one still to be)
		for (size_t i = 0; i < asset.count && !asset.dead; ++i) {
			auto& run = asset.runs[i];
			if (run.state == Run::State::Waiting) {
				if (renew && LightAheadTaken(run.begin, run.end))
					LightAheadLate(light, run, tick);
				else
					waiting += tick >= run.not_before ? 1 : 0;
				continue;
			}
			if (run.state == Run::State::Late || run.state == Run::State::Loose || (run.state == Run::State::Used && !renew)) continue;
			const auto* const buffer = FindLiveBuffer(run.begin, run.Size()).first;
			if (run.state == Run::State::Used) {
				if (buffer == nullptr) {
					run.went = true;
				} else if (run.went && !run.again) {
					run.again = true;
					LiveCounters::Add(LiveCounters::LightAheadAgain);
					if (light.again_lines++ < Table::MaxLines) {
						std::printf("Lighting ahead: 0x%llx, %.1f MB, used again after its buffer went\n", LightAhead::u(run.begin),
						            LightAhead::MB(run.Size()));
						std::fflush(stdout);
					}
				}
				continue;
			}
			if (buffer == nullptr) {
				// (Freed with its file, whose object tells, or dropped from under it.)
				const bool alive = LightAhead::Alive(asset, false);
				run.state        = Run::State::Waiting;
				run.not_before   = tick + Table::AgainFlips;
				if (!alive) continue;
				LiveCounters::Add(LiveCounters::LightAheadLost);
				if (light.lost_lines++ < Table::MaxLines) {
					std::printf("Lighting ahead: the buffer made for 0x%llx, %.1f MB, went before its first use\n",
					            LightAhead::u(run.begin), LightAhead::MB(run.Size()));
					std::fflush(stdout);
				}
				continue;
			}
			if (buffer->used_tick != 0) {
				run.state = Run::State::Used;
				if (light.mode == 2) LightAhead::Ask(run, tick, false);
				used = true;
				runs++;
				bytes += run.Size();
				ready = std::min(ready, now - run.made);
				continue;
			}
			held++;
			more = true;
			if (renew) m_lru_cache.Touch(buffer->lru_id, m_gc_tick);
		}
		// (The file's runs with no buffer made ahead, told with the last of those that had one: a neighbour's use of a
		// shared page can come long before the file's own.)
		if (!used || more || asset.told) continue;
		asset.told = true;
		for (size_t i = 0; i < asset.count; ++i)
			if (asset.runs[i].state == Run::State::Late || asset.runs[i].state == Run::State::Waiting) {
				light.unready++;
				light.unready_bytes += asset.runs[i].Size();
				light.last_small = tick;
			}
	}
	if (runs == 0) return;
	LiveCounters::Add(LiveCounters::LightAheadUsed, runs);
	LiveCounters::Add(LiveCounters::LightAheadUsedBytes, bytes);
	if (bytes < Table::ToldBytes) {
		light.small_runs += runs;
		light.small_bytes += bytes;
		light.last_small = tick;
		return;
	}
	std::printf("[tsc %llu] Lighting ahead: %u runs (%.1f MB) first used at flip %llu, ready %.1f s before; %u late (%.1f MB); "
	            "%u runs (%.2f MB) used in smaller lots since the last such line\n",
	            static_cast<unsigned long long>(__rdtsc()), runs, LightAhead::MB(bytes), LightAhead::u(tick),
	            std::chrono::duration<double>(ready).count(), light.unready, LightAhead::MB(light.unready_bytes), light.small_runs,
	            LightAhead::MB(light.small_bytes));
	std::fflush(stdout);
	light.small_runs = light.unready = 0;
	light.small_bytes = light.unready_bytes = light.last_small = 0;
}

// Video memory at the collector's critical level: the held buffers that are still nothing but unused lighting go, as the
// collector's do (its bounds the run's, no use noted, not marked read through pointers or by table draws, no GPU-written
// byte in its pages: UntrackMemory ends the emulator over one); the others lose their hold. Nothing is made until there is
// room again. (A pointer read of a neighbour in a shared 16 KiB page leaves no mark where a buffer is there already, here
// as under the stale-buffer retirement: it then reads zeros once, as for any buffer retired, Buffer::bda_read.)
void BufferCache::LightAheadPress(Table& light, uint64_t tick, uint64_t usage) {
	uint32_t dropped = 0;
	uint64_t bytes   = 0;
	for (auto& asset: light.assets) {
		for (size_t i = 0; i < asset.count; ++i) {
			auto& run = asset.runs[i];
			if (run.state != Run::State::Held) continue;
			const auto [buffer, id] = FindLiveBuffer(run.begin, run.Size());
			if (buffer != nullptr && buffer->CpuAddress() == run.begin && buffer->Size() == run.Size() && buffer->used_tick == 0 &&
			    !buffer->bda_read && !buffer->table_kept && !m_memory_tracker.IsRegionGpuModified(run.begin, run.Size()) &&
			    !m_gpu_modified_ranges.Intersects(run.begin, run.Size()) && !GuestReadbackOver(run.begin, run.Size())) {
				m_memory_tracker.UntrackMemory(run.begin, run.Size());
				TableVerifyRetire(run.begin, run.Size());
				DeleteBuffer(id);
				dropped++;
				bytes += run.Size();
				run.state      = Run::State::Waiting;
				run.not_before = tick + Table::AgainFlips;
			} else {
				run.state = Run::State::Loose;
			}
		}
	}
	LightAheadShort(light, usage);
	if (dropped != 0) {
		std::printf("Lighting ahead: video memory short: %u unused buffers (%.1f MB) let go\n", dropped, LightAhead::MB(bytes));
		std::fflush(stdout);
	}
}

// No room for a run (or pressure): nothing made until there is more.
void BufferCache::LightAheadShort(Table& light, uint64_t usage) {
	if (light.short_memory) return;
	light.short_memory = true;
	LiveCounters::Add(LiveCounters::LightAheadShort);
	if (light.short_lines++ < Table::MaxLines) {
		std::printf("Lighting ahead: no more buffers made ahead for now: %llu MiB of video memory in use, the collector's "
		            "critical level %llu MiB\n",
		            LightAhead::u(usage >> 20u), LightAhead::u(m_critical_gc_memory >> 20u));
		std::fflush(stdout);
	}
}

// The waiting runs in the order they came, under the flip's caps: a buffer made and filled for each as a first use would
// (CreateBuffer, SynchronizeBuffer; nothing joined: no buffer is over it).
void BufferCache::LightAheadMake(Table& light, uint64_t tick, uint64_t usage) {
	// (On the command buffer being recorded, outside a speculation: TableUploadFrame's terms.)
	if (tick < light.not_before || !m_scheduler.Active() || m_scheduler.Current().IsInvalid() || Spec::Current() != nullptr) return;
	uint64_t bytes = 0;
	uint32_t made = 0, looked = 0;
	for (auto& asset: light.assets) {
		bool asked = asset.dead;
		for (size_t i = 0; i < asset.count && !asset.dead; ++i) {
			auto& run = asset.runs[i];
			if (run.state != Run::State::Waiting || tick < run.not_before) continue;
			const uint64_t size = run.Size();
			if (made == Table::MaxMade || looked++ == Table::MaxLooked || (bytes != 0 && bytes + size > Table::MaxBytes)) {
				LightAheadMade(light, made, bytes);
				return;
			}
			if (!std::exchange(asked, true) && !LightAhead::Alive(asset, false)) break;
			if (usage + bytes + size + (light.short_memory ? Table::RoomAgain : Table::Room) > m_critical_gc_memory) {
				LightAheadShort(light, usage);
				LightAheadMade(light, made, bytes);
				return;
			}
			light.short_memory = false;
			if (LightAheadTaken(run.begin, run.end)) {
				LightAheadLate(light, run, tick);
				continue;
			}
			if (const auto refusal = LightAheadCheck(run.begin, size, tick); refusal != Refusal::Count) {
				run.not_before = tick + Table::AgainFlips;
				if (std::exchange(run.refused, true)) continue;
				light.last_work = tick;
				light.refused++;
				light.reasons[static_cast<size_t>(refusal)]++;
				LiveCounters::Add(LiveCounters::LightAheadRefused);
				continue;
			}
			light.last_work   = tick;
			const auto id     = CreateBuffer(run.begin, size);
			auto&      buffer = m_slot_buffers[id];
			if (buffer.IsInSystemMemory()) {
				// (Nothing uploaded into it, so nothing of it is tracked.)
				DeleteBuffer(id);
				light.not_before = tick + Table::SystemFlips;
				std::printf("Lighting ahead: a buffer of %.1f MB got system memory and was let go: nothing made for %llu flips\n",
				            LightAhead::MB(size), LightAhead::u(Table::SystemFlips));
				std::fflush(stdout);
				LightAheadMade(light, made, bytes);
				return;
			}
			// (Not touched: Buffer::used_tick stays 0 until something uses it, which is how its first use is seen. Pages left
			// CPU-dirty are its first use's, as any.)
			(void)SynchronizeBuffer(buffer, run.begin, size, false, false);
			run.state = Run::State::Held;
			run.made  = std::chrono::steady_clock::now();
			if (light.mode == 2) LightAhead::Ask(run, tick, LightAhead::Plant(light, run));
			made++;
			bytes += size;
		}
	}
	LightAheadMade(light, made, bytes);
}

// What a flip made, counted.
void BufferCache::LightAheadMade(Table& light, uint32_t made, uint64_t bytes) {
	if (made == 0) return;
	light.made += made;
	light.made_bytes += bytes;
	light.flips++;
	light.flip_bytes = std::max(light.flip_bytes, bytes);
	LiveCounters::Add(LiveCounters::LightAheadMade, made);
	LiveCounters::Add(LiveCounters::LightAheadMadeBytes, bytes);
}

// Whether a run can have its buffer at this flip (TableUploadCheck's tests for a range several mappings may hold), and
// why not. Refusal::Count: it can.
LightAhead::Refusal BufferCache::LightAheadCheck(uint64_t address, uint64_t size, uint64_t tick) {
	if (!GuestRange {address, size}.Valid() || !IsGpuMapped(address, size) || !LibKernel::Memory::IsFullyMapped(address, size))
		return Refusal::Unmapped;
	// (GPU-written bytes over it: the guest's bytes aren't the range's.)
	if (m_memory_tracker.IsRegionGpuModified(address, size) || m_gpu_modified_ranges.Intersects(address, size))
		return Refusal::GpuWritten;
	if (GuestReadbackOver(address, size)) return Refusal::Readback;
	if (TextureOffload::MustWaitBeforeRead(address, size) || TextureOffload::Overlaps(address, size)) return Refusal::Offload;
	if (m_texture_cache.HasGpuWrittenImageOverlap(address, size)) return Refusal::Image;
	if (m_hot.Claims(address, size, static_cast<uint32_t>(tick))) return Refusal::Hot;
	// (A write through another mapping of the same memory meets no protection here.)
	if (!LibKernel::Memory::IsUniqueGuestBackingRangeAcrossMappings(address, size)) return Refusal::Aliased;
	return Refusal::Count;
}

// Nothing made for QuietFlips flips after something was: one line, and the counts start again. So with the first uses in
// smaller lots that no line told.
void BufferCache::LightAheadReport(Table& light, uint64_t tick) {
	if (light.last_small != 0 && tick >= light.last_small + Table::QuietFlips) {
		std::printf("[tsc %llu] Lighting ahead: %u runs (%.2f MB) used in smaller lots up to flip %llu; %u late (%.1f MB)\n",
		            static_cast<unsigned long long>(__rdtsc()), light.small_runs, LightAhead::MB(light.small_bytes),
		            LightAhead::u(light.last_small), light.unready, LightAhead::MB(light.unready_bytes));
		std::fflush(stdout);
		light.small_runs = light.unready = 0;
		light.small_bytes = light.unready_bytes = light.last_small = 0;
	}
	if (light.last_work == 0 || tick < light.last_work + Table::QuietFlips) return;
	const auto& why     = light.reasons;
	uint32_t    waiting = 0;
	uint64_t    bytes   = 0;
	for (const auto& asset: light.assets)
		for (size_t i = 0; i < asset.count; ++i)
			if (asset.runs[i].state == Run::State::Waiting) {
				waiting++;
				bytes += asset.runs[i].Size();
			}
	std::printf("[tsc %llu] Lighting ahead (light_ahead=%lld): %llu runs (%.1f MB) of %llu files made in %llu flips, at most %.1f MB in one; %llu late "
	            "(%.1f MB), %llu refused (%llu unmapped, %llu GPU-written, %llu under a readback, %llu in the texture offload, %llu "
	            "under a GPU-written image, %llu of the hot constants, %llu mapped twice), %u waiting (%.1f MB); %llu files let go\n",
	            static_cast<unsigned long long>(__rdtsc()), static_cast<long long>(light.mode), LightAhead::u(light.made), LightAhead::MB(light.made_bytes),
	            LightAhead::u(light.files), LightAhead::u(light.flips), LightAhead::MB(light.flip_bytes), LightAhead::u(light.late),
	            LightAhead::MB(light.late_bytes), LightAhead::u(light.refused), LightAhead::u(why[0]), LightAhead::u(why[1]),
	            LightAhead::u(why[2]), LightAhead::u(why[3]), LightAhead::u(why[4]), LightAhead::u(why[5]), LightAhead::u(why[6]),
	            waiting, LightAhead::MB(bytes), LightAhead::u(light.gone));
	std::fflush(stdout);
	light.files = light.made = light.made_bytes = light.flips = light.flip_bytes = light.late = light.late_bytes = 0;
	light.refused = light.gone = light.last_work = 0;
	light.reasons                                = {};
}

// Value 2 arrives (`on`): every run whose buffer is there asked to be compared, some of the held ones with a fault.
// It goes: nothing asked any more.
void BufferCache::LightAheadAskAll(Table& light, uint64_t tick, bool on) {
	light.plants = 0;
	for (auto& asset: light.assets)
		for (size_t i = 0; i < asset.count; ++i) {
			auto& run = asset.runs[i];
			run.check = {};
			if (!on || (run.state != Run::State::Held && run.state != Run::State::Used) ||
			    FindLiveBuffer(run.begin, run.Size()).first == nullptr)
				continue;
			LightAhead::Ask(run, tick, run.state == Run::State::Held && LightAhead::Plant(light, run));
		}
	if (!on) light.copies.clear(); // (each also its deferred operation's until the GPU ran it)
}

// Value 2, each flip: the copies the GPU ran compared ...
void BufferCache::LightAheadCompareDone(Table& light, uint64_t tick) {
	for (size_t i = 0; i < light.copies.size();) {
		if (!light.copies[i]->done.load(std::memory_order_acquire)) {
			++i;
			continue;
		}
		const auto copy = std::move(light.copies[i]);
		light.copies.erase(light.copies.begin() + static_cast<std::ptrdiff_t>(i));
		LightAheadCompare(light, *copy, tick);
	}
}

// ... and, once this flip's buffers are made, those asked for taken, under the flip's cap.
void BufferCache::LightAheadVerify(Table& light, uint64_t tick) {
	bool asked = !light.copies.empty();
	if (m_scheduler.Active() && !m_scheduler.Current().IsInvalid() && Spec::Current() == nullptr) {
		uint64_t bytes = 0;
		for (auto& asset: light.assets) {
			for (size_t i = 0; i < asset.count && !asset.dead; ++i) {
				auto& run = asset.runs[i];
				if (run.check.left.empty() || run.check.flying) continue;
				const auto [buffer, id] = FindLiveBuffer(run.begin, run.Size());
				if (buffer == nullptr) {
					run.check = {};
					continue;
				}
				asked = true;
				if (tick < run.check.at || (bytes != 0 && bytes + run.Size() > Table::CopyBytes)) continue;
				bytes += LightAheadCopy(light, asset, run, id, tick);
			}
		}
	}
	if (asked || light.looks == 0) return;
	std::printf("[tsc %llu] Lighting ahead verify: %llu looks, %.1f MB on the card the same as the game's memory, %llu pages "
	            "different, %.1f MB not judged; %llu faults planted, %llu caught (%llu more not judged); %llu looks "
	            "at a page that differed after GPU work wrote it\n",
	            static_cast<unsigned long long>(__rdtsc()), LightAhead::u(light.looks), LightAhead::MB(light.same_bytes),
	            LightAhead::u(light.different), LightAhead::MB(light.unjudged_bytes), LightAhead::u(light.planted),
	            LightAhead::u(light.caught), LightAhead::u(light.plants_unjudged), LightAhead::u(light.written));
	std::fflush(stdout);
	light.looks = light.same_bytes = light.unjudged_bytes = light.different = light.written = 0;
	light.planted = light.caught = light.plants_unjudged = 0;
}

// A look at a run that judged nothing more, or not all: asked again later, or its rest counted as not judged.
void BufferCache::LightAheadAskAgain(Table& light, Run& run, uint64_t tick) {
	auto&    check = run.check;
	uint64_t left  = 0;
	for (const auto page: check.left) left += page;
	if (left != 0 && --check.tries != 0) {
		check.at = tick + Table::AgainFlips;
		return;
	}
	light.unjudged_bytes += left * Table::CheckPage;
	LiveCounters::Add(LiveCounters::LightAheadUnjudgedBytes, left * Table::CheckPage);
	if (check.plant) light.plants_unjudged++;
	check = {};
}

// Value 2: the pages of a run still to be judged, from the first to the last, copied from its buffer into host memory on
// the command buffer being recorded, with the fault planted before if it is asked for and nothing has used the buffer.
// Returns the bytes copied.
uint64_t BufferCache::LightAheadCopy(Table& light, const Asset& asset, Run& run, BufferId id, uint64_t tick) {
	constexpr uint64_t Page   = Table::CheckPage;
	auto&              buffer = m_slot_buffers[id];
	auto&              check  = run.check;
	size_t             first  = 0, last = check.left.size();
	while (first < last && check.left[first] == 0) ++first;
	while (last > first && check.left[last - 1] == 0) --last;
	auto copy    = std::make_shared<LightAhead::Copy>();
	copy->serial = asset.serial;
	copy->tick   = tick;
	copy->run    = run.begin;
	copy->begin  = run.begin + first * Page;
	copy->end    = run.begin + last * Page;
	// (The clocks before the pages' states: a page dirtied between moves its region's.)
	for (uint64_t at = copy->begin; at < copy->end; at = (at / TRACKER_REGION_SIZE + 1) * TRACKER_REGION_SIZE)
		copy->clocks.push_back(m_memory_tracker.RegionDirtyClock(at, 1));
	std::atomic_thread_fence(std::memory_order_acquire);
	bool gpu = false;
	copy->judge.resize(last - first);
	size_t judged = 0;
	for (size_t i = 0; i < copy->judge.size(); ++i) {
		const uint64_t at      = copy->begin + i * Page;
		const bool     written = m_memory_tracker.IsRegionGpuModified(at, Page) || m_gpu_modified_ranges.Intersects(at, Page);
		gpu |= written;
		copy->judge[i] = check.left[first + i] != 0 && !written && !m_memory_tracker.IsRegionCpuModified(at, Page) ? 1 : 0;
		judged += copy->judge[i];
	}
	if (judged == 0) {
		LightAheadAskAgain(light, run, tick);
		return 0;
	}
	const uint64_t size   = copy->end - copy->begin;
	const uint64_t offset = buffer.Offset(copy->begin);
	auto&          command = m_scheduler.Current();
	if (check.plant && run.state == Run::State::Held && buffer.used_tick == 0 && !buffer.bda_read && !gpu) {
		// (In the middle of the run's largest stream.)
		LightAhead::Stream largest;
		for (const auto& stream: asset.file.streams)
			if (stream.size > largest.size && stream.address >= run.begin && stream.address < run.end) largest = stream;
		const uint64_t at   = (largest.address + largest.size / 2) & ~uint64_t {3};
		uint32_t       word = 0;
		if (largest.size >= 8 && at >= copy->begin && at + 4 <= copy->end && copy->judge[(at - copy->begin) / Page] != 0 &&
		    LibKernel::Memory::TryReadBackingToHost(at, &word, sizeof(word))) {
			copy->word_at = at;
			copy->word    = ~word;
			copy->aside   = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, 0,
			                                         vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst, 16);
			copy->planted = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
			                                         vk::BufferUsageFlagBits::eTransferDst, size);
			copy->aside->CopyFrom(command, buffer, buffer.Offset(at), 0, 4);
			buffer.Fill(buffer.Offset(at), 4, copy->word);
			copy->planted->CopyFrom(command, buffer, offset, 0, size, vk::AccessFlagBits::eMemoryWrite, vk::AccessFlags {},
			                        vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite, vk::AccessFlagBits::eHostRead);
			buffer.CopyFrom(command, *copy->aside, 0, buffer.Offset(at), 4);
			NoteGpuWrite(at, 4);
		}
	}
	copy->bytes = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0, vk::BufferUsageFlagBits::eTransferDst,
	                                       size);
	copy->bytes->CopyFrom(command, buffer, offset, 0, size, vk::AccessFlagBits::eMemoryWrite, vk::AccessFlags {},
	                      vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite, vk::AccessFlagBits::eHostRead);
	copy->writes = m_gpu_writes_base + m_gpu_writes.size();
	check.flying = true;
	m_scheduler.DeferOperation(LightAhead::CopyDone {copy});
	light.copies.push_back(std::move(copy));
	return size * (light.copies.back()->word_at != 0 ? 2 : 1);
}

// Value 2: whether GPU work wrote the 64 KiB around `address` after the first `writes` writes noted, or may have
// (NoteGpuWrite's log, kept only with KYTY_READBACK_QUEUE and a transfer queue; its counters are hashed).
bool BufferCache::LightAheadWrittenSince(uint64_t address, uint64_t writes) const {
	if (!m_gpu_writes_on) return true;
	if (m_gpu_write_last[GpuWriteCounter(address >> GpuWriteGranuleBits)] > writes) return true;
	for (auto it = m_gpu_big_writes.rbegin(); it != m_gpu_big_writes.rend() && *it >= writes; ++it) {
		if (*it < m_gpu_writes_base) break;
		const auto& write = m_gpu_writes[*it - m_gpu_writes_base];
		if (write.begin < address + Table::CheckPage && address < write.end) return true;
	}
	return false;
}

// Value 2, at a flip after the GPU ran the copy: its pages against the game's memory now.
void BufferCache::LightAheadCompare(Table& light, LightAhead::Copy& copy, uint64_t tick) {
	constexpr uint64_t Page = Table::CheckPage;
	Asset*             asset = nullptr;
	Run*               run   = nullptr;
	for (auto& known: light.assets)
		for (size_t i = 0; i < known.count; ++i)
			if (known.serial == copy.serial && known.runs[i].begin == copy.run) {
				asset = &known;
				run   = &known.runs[i];
			}
	if (run == nullptr || run->check.left.empty()) return; // (let go meanwhile)
	auto&      check  = run->check;
	const bool answer = copy.tick >= check.asked; // (else its run was asked again since, at its first use: compared all the same)
	check.flying      = false;
	light.looks++;
	copy.bytes->Invalidate(0, copy.end - copy.begin);
	if (copy.planted) copy.planted->Invalidate(0, copy.end - copy.begin);
	thread_local std::vector<uint8_t> game;
	uint64_t same = 0, different = 0;
	uint64_t wrong_words = 0;           // of the copy with the fault: words that differ
	bool     word_judged = false, word_there = false;
	size_t   region = 0;
	for (uint64_t begin = copy.begin, end = 0; begin < copy.end; begin = end, ++region) {
		end                  = std::min(copy.end, (begin / TRACKER_REGION_SIZE + 1) * TRACKER_REGION_SIZE);
		const uint64_t clock = copy.clocks[region];
		game.resize(end - begin);
		bool settled = clock != 0 && !m_memory_tracker.DeferredProtectionPending(begin) &&
		               m_memory_tracker.RegionDirtyClock(begin, 1) == clock;
		for (uint64_t at = begin; settled && at < end; at += LightAhead::PageSize - at % LightAhead::PageSize)
			settled = LibKernel::Memory::TryReadBackingToHost(
			    at, game.data() + (at - begin), std::min(end - at, LightAhead::PageSize - at % LightAhead::PageSize));
		std::atomic_thread_fence(std::memory_order_acquire);
		if (!settled || m_memory_tracker.RegionDirtyClock(begin, 1) != clock) continue;
		for (uint64_t at = begin; at < end; at += Page) {
			const size_t page = (at - copy.begin) / Page;
			if (copy.judge[page] == 0 || m_memory_tracker.IsRegionCpuModified(at, Page) ||
			    m_memory_tracker.IsRegionGpuModified(at, Page) || m_gpu_modified_ranges.Intersects(at, Page))
				continue;
			const uint8_t* const now  = game.data() + (at - begin);
			const uint8_t* const card = copy.bytes->Mapped().data() + (at - copy.begin);
			if (std::memcmp(now, card, Page) != 0) {
				if (LightAheadWrittenSince(at, copy.writes)) {
					light.written++;
					continue;
				}
				different++;
				if (light.different_lines++ < Table::MaxLines) {
					uint64_t byte = 0;
					while (now[byte] == card[byte]) byte++;
					byte &= ~uint64_t {3};
					uint32_t is = 0, was = 0;
					std::memcpy(&is, now + byte, 4);
					std::memcpy(&was, card + byte, 4);
					bool own = false;
					for (const auto& stream: asset->file.streams)
						own |= at + byte >= stream.address && at + byte < stream.address + stream.size;
					std::printf("Lighting ahead verify: DIFFERENT at 0x%llx: %08x on the card, %08x in the game's memory (%s; the run "
					            "0x%llx, %s)\n",
					            LightAhead::u(at + byte), was, is, own ? "a lighting stream's byte" : "a neighbour's byte",
					            LightAhead::u(run->begin), run->state == Run::State::Held ? "not used yet" : "used");
				}
			} else {
				same += Page;
			}
			if (answer) check.left[(at - run->begin) / Page] = 0;
			if (copy.word_at == 0) continue;
			const uint8_t* const bad = copy.planted->Mapped().data() + (at - copy.begin);
			for (uint64_t byte = 0; byte < Page; byte += 4) {
				uint32_t is = 0, wrong = 0;
				std::memcpy(&is, now + byte, 4);
				std::memcpy(&wrong, bad + byte, 4);
				if (is == wrong) continue;
				wrong_words++;
				word_there |= at + byte == copy.word_at && wrong == copy.word;
			}
			word_judged |= copy.word_at >= at && copy.word_at < at + Page;
		}
	}
	light.same_bytes += same;
	light.different += different;
	LiveCounters::Add(LiveCounters::LightAheadVerifiedBytes, same);
	if (different != 0) LiveCounters::Add(LiveCounters::LightAheadMismatch, different);
	if (copy.word_at != 0 && word_judged) {
		light.planted++;
		LiveCounters::Add(LiveCounters::LightAheadPlanted);
		if (word_there && wrong_words == 1 && different == 0) {
			light.caught++;
			LiveCounters::Add(LiveCounters::LightAheadCaught);
		}
		check.plant = false;
	}
	if (answer) LightAheadAskAgain(light, *run, tick);
}

} // namespace Libs::Graphics
