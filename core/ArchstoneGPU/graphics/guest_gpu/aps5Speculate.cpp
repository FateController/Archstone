#include "graphics/guest_gpu/aps5Speculate.h"
#include "graphics/guest_gpu/aps5SpecWitness.h"
#include "graphics/guest_gpu/aps5SpecRange.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::Aps5Spec {

namespace {

uint32_t Read(const char* name, uint32_t fallback, uint32_t low, uint32_t high) {
	const char* text = std::getenv(name);
	if (text == nullptr || *text == '\0') {
		return fallback;
	}
	char*               end   = nullptr;
	const unsigned long value = std::strtoul(text, &end, 10);
	if (end == text || value < low || value > high) {
		std::fprintf(stderr, "[aps5-spec] %s=%s ignore (attendu %u..%u), %u\n", name, text, low, high, fallback);
		return fallback;
	}
	return static_cast<uint32_t>(value);
}

Config Parse() {
	Config config;
	config.requested   = Read("APS5_SPECULATE", 0, 0, 4);
	config.threads     = Read("APS5_SPECULATE_THREADS", 1, 1, 12);
	config.flush_every = Read("APS5_SPECULATE_FLUSH_EVERY", 0, 0, 1024);
	config.pass_thread = Read("APS5_SPEC_PASS_THREAD", 0, 0, 1) != 0;
	config.window      = Read("APS5_SPECULATE_WINDOW", 256, 1, 4096);
	// [aps5-spec] Etape 6 : le levier devient activable. Mode « ahead » = mesure de la profondeur de
	// traduction et des ecarts d'etat ; aucun reordonnancement, aucune traduction deplacee. Le jour ou
	// une execution anticipee existera, ce sera un troisieme mode et pas un changement de celui-ci.
	config.mode = config.requested != 0 ? Mode::Ahead : Mode::Off;
	return config;
}

const Config& ConfigRef() {
	static const Config config = Parse();
	return config;
}

} // namespace

const Config& Get() {
	return ConfigRef();
}

bool Enabled() {
	return ConfigRef().mode != Mode::Off;
}

const char* ModeName(Mode mode) {
	switch (mode) {
		case Mode::Off: return "off";
		case Mode::Ahead: return "ahead";
	}
	return "?";
}

uint64_t NowNs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	        .count());
}

Counters& CountersRef() {
	static Counters counters;
	return counters;
}

void Init() {
	const Config& config = Get();
	if (config.requested == 0) {
		return;
	}
	// [aps5-spec] Etape 4 : l'anneau de temoins s'auto-teste sur demande (APS5_SPEC_TEST=1).
	// Rien d'autre ne bouge : sans ce levier, aucune ligne de plus n'est executee.
	if (const char* test = std::getenv("APS5_SPEC_TEST"); test != nullptr && *test != '\0' && *test != '0') {
		std::fprintf(stderr, "[aps5-spec] autotest de l'anneau de temoins : %s\n", SelfTest() ? "ok" : "ECHEC");
		std::fprintf(stderr, "[aps5-spec] autotest du journal de plages : %s\n", RangeSelfTest() ? "ok" : "ECHEC");
		std::fflush(stderr);
	}
	std::fprintf(stderr,
	             "[aps5-spec] levier=%u mode demande=%u porte=%s fils=%u flush=%u pass=%u : traduction "
	             "anticipee : mesure seule, aucun reordonnancement\n",
	             config.requested, config.requested, ModeName(config.mode), config.threads, config.flush_every,
	             config.pass_thread ? 1u : 0u);
	std::fflush(stderr);
}

void NoteWindow(uint64_t emitted, uint64_t executed) {
	const Config& config = Get();
	if (config.mode == Mode::Off) {
		return;
	}
	if (emitted <= executed) {
		return;
	}
	const uint64_t depth = emitted - executed;
	Counters&      c     = CountersRef();
	uint64_t       ancien = c.window_max.load(std::memory_order_relaxed);
	while (depth > ancien && !c.window_max.compare_exchange_weak(ancien, depth, std::memory_order_relaxed)) {
	}
	if (depth > config.window) {
		const uint64_t n = c.window_over.fetch_add(1, std::memory_order_relaxed) + 1;
		if (n <= 8) {
			std::fprintf(stderr, "[aps5-spec] profondeur %llu > fenetre %u (depassement %llu)\n",
			             static_cast<unsigned long long>(depth), config.window,
			             static_cast<unsigned long long>(n));
			std::fflush(stderr);
		}
	}
}

void NoteReads(uint64_t ranges, uint64_t bytes) {
	if (Get().mode == Mode::Off) {
		return;
	}
	Counters& c = CountersRef();
	c.read_passes.fetch_add(1, std::memory_order_relaxed);
	c.read_ranges.fetch_add(ranges, std::memory_order_relaxed);
	c.read_bytes.fetch_add(bytes, std::memory_order_relaxed);
	uint64_t ancien = c.read_ranges_max.load(std::memory_order_relaxed);
	while (ranges > ancien && !c.read_ranges_max.compare_exchange_weak(ancien, ranges, std::memory_order_relaxed)) {
	}
}

void NoteCollision() {
	if (Get().mode == Mode::Off) {
		return;
	}
	CountersRef().read_collisions.fetch_add(1, std::memory_order_relaxed);
}

void NoteForget() {
	if (Get().mode == Mode::Off) {
		return;
	}
	CountersRef().read_forgets.fetch_add(1, std::memory_order_relaxed);
}

void Report(uint64_t frame) {
	const Config&   config   = Get();
	const Counters& counters = CountersRef();
	if (config.mode == Mode::Off && counters.Empty()) {
		return;
	}
	std::fprintf(stderr, "[aps5-spec] frame=%llu mode=%s traductions=%llu entiers=%llu partiels=%llu refuses=%llu "
	                     "trous=%llu attentes=%llu annules=%llu etat_identique=%llu etat_diverge=%llu profondeur_max=%llu "
	                     "depassements=%llu lectures_ops=%llu plages=%llu octets=%llu plages_max=%llu\n",
	             static_cast<unsigned long long>(frame), ModeName(config.mode),
	             static_cast<unsigned long long>(counters.translations.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.whole.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.partly.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.refused.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.holes.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.waits_blocked.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.cancelled.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.state_matched.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.state_diverged.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.window_max.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.window_over.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.read_passes.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.read_ranges.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.read_bytes.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.read_ranges_max.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.read_collisions.load(std::memory_order_relaxed)),
	             static_cast<unsigned long long>(counters.read_forgets.load(std::memory_order_relaxed)));
	std::fflush(stderr);
}

} // namespace Libs::Graphics::Aps5Spec
