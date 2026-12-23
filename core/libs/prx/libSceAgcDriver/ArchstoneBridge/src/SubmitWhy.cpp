// SubmitWhy.cpp - levier APS5_SUBMIT_WHY (liaison\submit-why.txt, basculable en direct par tune.txt).
//
// Repond a : POURQUOI le moteur soumet-il ~110 command buffers par image ?
// Chaque Submit() est etiquete par la raison qui l'a declenche. Deux familles :
//   - le paquet PM4 en cours (release_mem, eop label, wait_reg_mem, write_data, dma, indirect...)
//   - le mecanisme interne (Wait force le flush, Flush explicite, Finish, BeginNext, present)
// A la fin de chaque image, une ligne donne l'histogramme des raisons.
//
// Inerte a 0 : Aps5WhySet ecrit une variable thread_local, Aps5WhyNote/Framme ne font rien.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr int kReasons = 16;

const char* const kNames[kReasons] = {
    "aucun",        "release_mem", "event_write", "wait_reg_mem", "write_data",  "dma_copy",
    "dispatch_ind", "acquire_mem", "draw_ind",    "readback_cpu", "wait_flush",  "flush_exp",
    "finish",       "begin_next",  "dcb_end",     "autre"};

std::atomic<uint64_t> g_count[kReasons];
std::atomic<uint64_t> g_images {0};

thread_local int      tls_reason = 0;
thread_local int      tls_packet = 0;

} // namespace

extern "C" {

extern "C" int Aps5TuneGet(int slot);   // Tune.cpp, slot 3 = submit-why (basculable en direct)

int Aps5SubmitWhyOn() {
	return Aps5TuneGet(3) != 0 ? 1 : 0;
}

void Aps5SubmitWhyStart() {
	std::fprintf(stderr, "[submit-why] pret (levier tune submit-why, defaut 0)\n");
	std::fflush(stderr);
}

void Aps5SubmitWhySet(int reason) {
	if (Aps5SubmitWhyOn() == 0) { return; }
	tls_packet = reason;
}

void Aps5SubmitWhyNote(int mechanism) {
	if (Aps5SubmitWhyOn() == 0) { return; }
	// la raison retenue : le mecanisme s'il est explicite, sinon le dernier paquet vu
	// un flush explicite (11) herite de l etiquette posee par l appelant (paquet PM4 ou readback)
	int reason = (mechanism == 11 && tls_packet != 0) ? tls_packet : (mechanism != 0 ? mechanism : tls_packet);
	if (reason < 0 || reason >= kReasons) { reason = kReasons - 1; }
	g_count[reason].fetch_add(1, std::memory_order_relaxed);
	g_images.fetch_add(0, std::memory_order_relaxed);
}

void Aps5SubmitWhyFrame() {
	if (Aps5SubmitWhyOn() == 0) { return; }
	const uint64_t frame = g_images.fetch_add(1, std::memory_order_relaxed) + 1;
	if (frame % 60 != 0) { return; }
	uint64_t total = 0;
	uint64_t c[kReasons];
	for (int i = 0; i < kReasons; i++) {
		c[i] = g_count[i].exchange(0, std::memory_order_relaxed);
		total += c[i];
	}
	char line[512] = {};
	int  used      = std::snprintf(line, sizeof(line), "[submit-why] image=%llu soumissions=%llu img=%.1f :",
	                               static_cast<unsigned long long>(frame),
	                               static_cast<unsigned long long>(total),
	                               static_cast<double>(total) / 60.0);
	for (int i = 1; i < kReasons && used > 0 && used < static_cast<int>(sizeof(line)) - 40; i++) {
		if (c[i] == 0) { continue; }
		used += std::snprintf(line + used, sizeof(line) - used, " %s=%llu", kNames[i],
		                      static_cast<unsigned long long>(c[i]));
	}
	std::fprintf(stderr, "%s\n", line);
	std::fflush(stderr);
}

} // extern "C"
