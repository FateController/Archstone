// [journal-0113] The engine's diagnostic lines ("Table: ...", "[tsc ...] SLOW Frame ...") written by a thread of their
// own. The render thread wrote them itself, one disk write a fragment (a SLOW line is ~25), and waited for the disk: up
// to 118 ms of a 187 ms frame. Only these lines: an error, a crash report and every other line stay written at once by
// the thread that prints them, so a process that ends at once loses a few of these diagnostic lines at most.
// [journal2-0114] The other lines the render thread prints while new places come up too: "Shaders: VS ..." (one a
// program, 84 a launch), the clamped ranges on stderr (41 a launch, a frame of 65 ms), the periodic counts. A queue and
// a file for each of the two streams: the order within one is kept.
// ARCHSTONE_JOURNAL=0: as before.
#ifdef _WIN32
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <io.h>
#include <string>
#include <string_view>

extern "C" __attribute__((visibility("hidden"))) bool (*ArchstoneJournalHook)(std::FILE*, const char*, std::size_t);

namespace {

constexpr std::size_t MaxQueued = std::size_t {1} << 20u; // (more waiting: the printing thread writes, as before)

struct Slot {
	DWORD       thread = 0; // (0: free)
	int         stream = 0; // (0: stdout, 1: stderr)
	std::string line;
};

SRWLOCK            g_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_wake = CONDITION_VARIABLE_INIT;
std::string*       g_queue   = nullptr; // (one a stream; never freed: other modules may print while this one goes away)
Slot*              g_slots   = nullptr; // (the lines begun, by thread)
HANDLE             g_out[2]  = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
bool               g_started = false, g_failed = false;
constexpr int      SlotCount = 16;
std::atomic<DWORD> g_owner {0}; // (the thread in Take's locked part)

// Never a wait without end in a print: a crash report printed by the very thread that crashed in here, or after the
// holder was ended, writes its line itself.
bool Lock(DWORD self) {
	for (ULONGLONG since = 0;;) {
		if (TryAcquireSRWLockExclusive(&g_lock)) {
			g_owner.store(self, std::memory_order_relaxed);
			return true;
		}
		if (g_owner.load(std::memory_order_relaxed) == self) return false;
		const ULONGLONG now = GetTickCount64();
		if (since == 0) since = now;
		else if (now - since > 100) return false;
		SwitchToThread();
	}
}

void Unlock() {
	g_owner.store(0, std::memory_order_relaxed);
	ReleaseSRWLockExclusive(&g_lock);
}

void WriteAll(HANDLE out, const std::string& text) noexcept {
	for (std::size_t at = 0; at < text.size();) {
		DWORD done = 0;
		if (!WriteFile(out, text.data() + at, static_cast<DWORD>(text.size() - at), &done, nullptr) || done == 0) return;
		at += done;
	}
}

DWORD WINAPI Writer(void*) {
	std::string taken[2];
	taken[0].reserve(65536);
	for (;;) {
		AcquireSRWLockExclusive(&g_lock);
		while (g_queue[0].empty() && g_queue[1].empty()) SleepConditionVariableSRW(&g_wake, &g_lock, INFINITE, 0);
		taken[0].swap(g_queue[0]);
		taken[1].swap(g_queue[1]);
		ReleaseSRWLockExclusive(&g_lock);
		for (int i = 0; i < 2; i++) {
			WriteAll(g_out[i], taken[i]);
			taken[i].clear();
		}
	}
}

// (Under the lock.)
bool Start() {
	if (g_started) return true;
	if (g_failed) return false;
	g_failed = true;
	(void)stdout; // (the host streams' macro: from here on each of the other lines is one write, none cut in two by ours)
	for (int i = 0; i < 2; i++) {
		const int file = _fileno(__acrt_iob_func(1 + i));
		if (file >= 0) g_out[i] = reinterpret_cast<HANDLE>(_get_osfhandle(file));
		if (g_out[i] == nullptr) g_out[i] = INVALID_HANDLE_VALUE;
	}
	if (g_out[0] == INVALID_HANDLE_VALUE) return false; // (without a stderr: its lines stay the caller's, Take)
	g_queue = new std::string[2];
	g_slots = new Slot[SlotCount];
	g_queue[0].reserve(65536);
	HANDLE thread = CreateThread(nullptr, 256 * 1024, Writer, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
	if (thread == nullptr) return false;
	SetThreadDescription(thread, L"Archstone journal");
	CloseHandle(thread);
	g_failed = false;
	return g_started = true;
}

bool Diagnostic(int stream, std::string_view text) {
	if (stream == 1) return text.starts_with("KytyShim memory: clamped");
	if (text.starts_with("Table: ") || text.starts_with("Table uploads") || text.starts_with("[tsc ")) return true;
	for (const std::string_view start: {"Shaders: VS ", "Shader plans: ", "Shader prefetch: ", "Bindings: a buffer was unregistered",
	                                    "TextureCache: image filled by compute", "Super resolution GPU: ", "Spin gate: ",
	                                    "PC memory (flip ", "Video memory (flip ", "Tiler pipeline: "})
		if (text.starts_with(start)) return true;
	return false;
}

bool Urgent(std::string_view text) {
	return text.starts_with("Fatal") || text.starts_with("Host exception") || text.starts_with("---");
}

// True: the text is taken. False: the caller writes it itself.
bool Take(std::FILE* stream, const char* data, std::size_t size) {
	const int out = stream == __acrt_iob_func(1) ? 0 : stream == __acrt_iob_func(2) ? 1 : -1; // (printf's own: SingleWriteStdio.cpp)
	if (out < 0 || size == 0) return false;
	const std::string_view text(data, size);
	const DWORD            self  = GetCurrentThreadId();
	const bool             begin = Diagnostic(out, text);
	bool                   taken = false, wake = false;
	if (!Lock(self)) return false;
	if (g_started || begin) {
		Slot* mine = nullptr;
		Slot* free = nullptr;
		if (Start() && g_out[out] != INVALID_HANDLE_VALUE) {
			for (int i = 0; i < SlotCount; i++) {
				if (g_slots[i].thread == self && g_slots[i].stream == out) mine = &g_slots[i];
				else if (g_slots[i].thread == 0 && free == nullptr) free = &g_slots[i];
			}
			if (mine != nullptr && Urgent(text)) {
				// (A line begun and never ended: out as it is, the urgent one at once.)
				g_queue[out] += mine->line + "\r\n";
				mine->line.clear();
				mine->thread = 0;
				wake         = true;
			} else if (mine != nullptr || (begin && free != nullptr && g_queue[out].size() < MaxQueued)) {
				if (mine == nullptr) {
					mine         = free;
					mine->thread = self;
					mine->stream = out;
				}
				for (const char c: text) {
					if (c == '\n') mine->line += '\r'; // (as the C runtime's text mode writes it)
					mine->line += c;
				}
				if (text.back() == '\n' || mine->line.size() > 65536) {
					g_queue[out] += mine->line;
					mine->line.clear();
					mine->thread = 0;
					wake         = true;
				}
				taken = true;
			}
		}
	}
	Unlock();
	if (wake) WakeConditionVariable(&g_wake);
	return taken;
}

struct Install {
	Install() {
		const char* value = std::getenv("ARCHSTONE_JOURNAL");
		if (value == nullptr || value[0] != '0') ArchstoneJournalHook = Take;
	}
	// The module goes away (an ordinary end of the process: its other threads are gone, one may have held the lock).
	~Install() {
		ArchstoneJournalHook = nullptr;
		if (!TryAcquireSRWLockExclusive(&g_lock)) return;
		if (g_started) {
			for (int i = 0; i < 2; i++) {
				WriteAll(g_out[i], g_queue[i]);
				g_queue[i].clear();
			}
		}
		ReleaseSRWLockExclusive(&g_lock);
	}
} g_install;

} // namespace
#endif
