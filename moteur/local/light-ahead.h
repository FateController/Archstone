#ifndef EMULATOR_SRC_LOCAL_LIGHT_AHEAD_H_
#define EMULATOR_SRC_LOCAL_LIGHT_AHEAD_H_
// KYTY_LIGHT_AHEAD (live light_ahead; 0 without the weave and under KYTY_SPECULATE): a level's baked lighting gets its
// buffers on the graphics card when the game finishes loading it, and keeps them until they are first used.
//
// Why. Demon's Souls loads a level's baked light probes with the level, in files of five streams each (.cgpd), and reads
// a file once: when the area it lights is switched on, compute passes copy its streams into the game's own tables on the
// card. Coming into one hall (m02_01) that is 21 files in one frame: 142 MB of buffers made, filled and write-protected
// there, half of what that frame uploads, all of it in the game's memory unchanged since the level loaded.
//
// The rule:
// - Learned: the game stores each finished file's object at one of two places in its code. A hook there (Loader::
//   DemonsSoulsLightAhead) posts the object's address and its five streams' addresses and sizes (Posted). The object's
//   streams are whole by then: the game fills each by a plain copy before the store. The game's thread waits for nothing.
// - A run: a file's streams rounded out to 16 KiB, those that touch joined.
// - Made: once a flip, where KYTY_TABLE_UPLOAD makes its buffers (BufferCache::RunGarbageCollector), on the command
//   buffer being recorded and outside a speculation: the waiting runs in the order they came, at most 4 MiB and 16 runs
//   a flip, a larger one alone. By the two functions a first use calls (BufferCache::CreateBuffer, SynchronizeBuffer), so
//   a buffer made early is one as any other: registered, its pages watched before they are copied, a later write of the
//   game's uploaded by the next use.
// - Never made: over a buffer already there (the run is late, for good: its first use does, or did, what it did before),
//   over bytes GPU work wrote or a readback, a texture the offload holds or a GPU-written image over it, pages of the hot
//   constants', memory mapped twice (those are asked again 32 flips later), and nothing while video memory is short (below).
// - Held: a buffer no binding used for 15 to 30 s is retired. A held run's is put at the fresh end of the LRU list every
//   16 flips, until its first use (Buffer::used_tick, seen at the next flip). From then on the retirement's rule is all
//   there is.
// - Let go: the object itself tells. The game's destructor clears each stream's address and size, so an object that no
//   longer reads as it was posted is a file let go: its runs are forgotten, their buffers retired as any. (One that can't
//   be read is left as it is, up to 8 looks: a part of a mapping unmapped has the rest mapped again a moment later.)
// - Video memory: made only while what is in use and the run stay 256 MiB under the collector's critical level (512 MiB
//   once it was short). At that level the held buffers that are still nothing but unused lighting go at once, the others
//   only lose their hold.
// At 0 nothing is made or held; the files stay known, so that a `set` can turn it on.
//
// Value 2, the verify value: as at 1, and the card's own bytes read back and compared with the game's memory.
// - When: after a run is made; after its first use is seen; and as the value arrives, every run whose buffer is there.
// - How: the buffer copied into host memory on the command buffer being recorded (BufferCache::LightAheadCopy, at most
//   32 MiB a flip, a larger run alone); at the flip after the GPU ran the copy, its 4 KiB pages compared with the game's
//   (LightAheadCompare).
// - A page is judged only while both hold the same bytes by rule: not GPU-written (pages or exact ranges) and not
//   CPU-dirty at the copy or at the compare, its 4 MiB region's dirty clock unmoved since the copy and no write
//   protection queued there at the compare (until it lands, the game's writes are in the upload and not in the clock).
//   The game's bytes are read before the last look at those. A page that differs and that GPU work wrote since the copy
//   (or may have, where the log of its writes is off) isn't judged either, a neighbour's in a shared 16 KiB page; those
//   are counted apart. What isn't judged is asked twice more, 32 flips apart, then counted.
// - The planted fault: on every 4th run of 1 MiB or more made, before any use, and on every 4th such run held when the
//   value arrives: the buffer's own word copied aside on the GPU, a wrong one put in its place, a copy of the buffer read
//   back, the word put back, then the copy above. The first copy must differ from the game's memory in exactly that word, the second
//   nowhere: light_ahead_caught must read as light_ahead_planted. All in one command buffer, before any use of the buffer.
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace LightAhead {

inline constexpr size_t   Streams   = 5;
inline constexpr size_t   MaxPosted = 4096;
inline constexpr uint64_t PageSize  = 0x4000; // (BufferCache::CACHING_PAGESIZE)

// The object (Demon's Souls 01.007.000: 0x130 bytes, its vtable first): five records of 0x28 bytes from + 0x68, each a
// buffer descriptor (its base address in the low 48 bits), the memory's address at + 0x10, flags at + 0x18 (0x400: the
// memory isn't the object's own) and the size in bytes at + 0x20.
inline constexpr uint64_t ObjectSize = 0x130, Records = 0x68, RecordSize = 0x28;
inline constexpr uint64_t AddressAt = 0x10, FlagsAt = 0x18, SizeAt = 0x20;
inline constexpr uint32_t NotOwned = 0x400;

struct Stream {
	uint64_t address = 0, size = 0;
};
// A finished file as the game's thread that made it saw it (a stream with no memory of its own: zeros).
struct File {
	uint64_t                    object = 0, vtable = 0;
	std::array<Stream, Streams> streams {};
};

// The files the game's threads finished, for the GPU thread: appended under a mutex the GPU thread holds only to swap
// the list out, and which neither holds while it waits for anything else.
class Posted {
public:
	void Post(const File& file) {
		const std::lock_guard lock(m_mutex);
		if (m_files.size() >= MaxPosted) {
			m_dropped++;
			return;
		}
		m_files.push_back(file);
		m_any.store(true, std::memory_order_release);
	}
	[[nodiscard]] bool Any() const { return m_any.load(std::memory_order_relaxed); }
	// The files posted since, in order; returns how many were dropped with the list full.
	uint64_t Take(std::vector<File>& out) {
		out.clear();
		const std::lock_guard lock(m_mutex);
		out.swap(m_files);
		m_any.store(false, std::memory_order_relaxed);
		return std::exchange(m_dropped, 0);
	}

private:
	verrous::mutex        m_mutex;
	std::vector<File> m_files;
	uint64_t          m_dropped = 0;
	std::atomic<bool> m_any {false};
};
inline Posted g_posted;

// Value 2: what of a run is still to be compared.
struct Check {
	std::vector<uint8_t> left;           // its 4 KiB pages: 1 for one to judge (empty: nothing asked)
	uint32_t             tries  = 0;     // the looks left
	uint64_t             asked  = 0;     // the flip it was asked at: a copy taken before answers nothing
	uint64_t             at     = 0;     // not before this flip
	bool                 plant  = false; // with a planted fault
	bool                 flying = false; // a copy is on its way
};
struct Copy; // one copy on its way (lightAhead.cpp)

// A run of a file's 16 KiB pages (above).
struct Run {
	enum class State : uint8_t {
		Waiting, // no buffer made yet
		Held,    // made, unused as far as the last flip saw
		Used,    // used since it was made
		Late,    // a buffer was over it first
		Loose,   // made, and its hold ended under memory pressure
	};
	uint64_t                              begin = 0, end = 0;
	State                                 state   = State::Waiting;
	bool                                  refused = false; // counted as refused once
	bool                                  went    = false; // used, and its buffer gone since
	bool                                  again   = false; // ... and made again since (counted once)
	uint64_t                              not_before = 0;  // waiting: not asked before this flip
	std::chrono::steady_clock::time_point made {};
	Check                                 check; // (value 2)
	[[nodiscard]] uint64_t                Size() const { return end - begin; }
};

// A file known to the GPU thread, and its runs.
struct Asset {
	File                     file;
	uint64_t                 serial = 0; // (no two files', value 2)
	std::array<Run, Streams> runs;
	size_t                   count     = 0;
	uint32_t                 unread    = 0;     // looks in a row at which its object couldn't be read
	bool                     dead      = false; // (let go: erased at the pass's end)
	bool                     told      = false; // its runs not ready in time are in a first use's line
	void                     MakeRuns();
};

// Why a run was refused at a flip (the report's).
enum class Refusal : uint8_t { Unmapped, GpuWritten, Readback, Offload, Image, Hot, Aliased, Count };

// The GPU thread's table (BufferCache::LightAheadFrame).
struct Table {
	static constexpr uint64_t MaxBytes    = uint64_t {4} << 20u;   // a flip's, a larger run alone
	static constexpr uint32_t MaxMade     = 16;                    // ... its runs
	static constexpr uint32_t MaxLooked   = 64;                    // ... the runs it checks
	static constexpr uint64_t AgainFlips  = 32;                    // a refused run is asked again
	static constexpr uint64_t SystemFlips = 1800;                  // nothing made after a buffer got system memory
	static constexpr uint32_t MaxUnread   = 8;                     // looks at an object that can't be read
	static constexpr uint64_t TouchFlips  = 16;                    // the holds renewed, the files' objects looked at
	static constexpr uint64_t MemoryFlips = 30;                    // the video memory in use read
	static constexpr uint64_t QuietFlips  = 120;                   // nothing made for so long: the report's line
	static constexpr uint64_t Room        = uint64_t {256} << 20u; // under the critical level
	static constexpr uint64_t RoomAgain   = uint64_t {512} << 20u; // ... after it was short
	static constexpr uint64_t ToldBytes   = 1000000;               // a flip's first uses with a line
	static constexpr uint32_t MaxLines    = 16;                    // of each rare kind
	static constexpr uint64_t CopyBytes   = uint64_t {32} << 20u;  // value 2: a flip's copies, a larger run alone
	static constexpr uint32_t Tries       = 3;                     // ... a run's looks
	static constexpr uint64_t PlantEvery  = 4;                     // ... the runs given a planted fault: one in so many
	static constexpr uint64_t PlantBytes  = uint64_t {1} << 20u;   // ... of those of at least this size
	static constexpr uint64_t CheckPage   = 4096;                  // (TRACKER_PAGE_SIZE)

	std::vector<Asset> assets;
	int64_t            mode  = 0; // as the last flip read it
	uint64_t           serials = 0; // the files' numbers given so far
	bool               short_memory = false;
	bool               asked = false; // the first file's object was read back (one line if it couldn't be)
	uint64_t           not_before = 0; // nothing made before this flip (a buffer got system memory)

	// Since the last report's line.
	uint64_t files = 0, made = 0, made_bytes = 0, flips = 0, flip_bytes = 0, late = 0, late_bytes = 0, refused = 0, gone = 0;
	std::array<uint64_t, static_cast<size_t>(Refusal::Count)> reasons {};
	uint64_t last_work = 0; // the flip of the last run made, refused or found late (0: reported)
	uint64_t ns        = 0; // the GPU thread's time not yet in light_ahead_us
	uint32_t small_runs  = 0; // first uses in flips of less than ToldBytes since the last first use's line
	uint64_t small_bytes = 0;
	uint32_t unready       = 0; // runs without a buffer made ahead when their file's last made run was first used, since then
	uint64_t unready_bytes = 0;
	uint64_t last_small    = 0; // the flip of the last of either (0: told)
	uint32_t lost_lines = 0, again_lines = 0, short_lines = 0;

	// Value 2: the copies on their way, the runs of PlantBytes or more made since it came (one in PlantEvery gets a fault),
	// and the counts since its last line.
	std::vector<std::shared_ptr<Copy>> copies;
	uint64_t                           plants = 0;
	uint64_t looks = 0, same_bytes = 0, unjudged_bytes = 0, different = 0, written = 0, planted = 0, caught = 0, plants_unjudged = 0;
	uint32_t different_lines = 0;
};

} // namespace LightAhead

#endif // EMULATOR_SRC_LOCAL_LIGHT_AHEAD_H_
