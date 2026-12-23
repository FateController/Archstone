#pragma once
// Memoire circulaire par fil des derniers changements d'etape, videe dans le journal
// APRES une pause. Desactivee par defaut (ARCHSTONE_PAUSE_RING=1 pour l'activer).
// Chemin chaud : un test de booleen statique quand coupee ; quand activee, ecriture dans
// un tampon thread_local de taille fixe, sans allocation ni verrou (un seul ecrivain).
// Seul le fil proprietaire lit son tampon (Flush) : aucune lecture concurrente.
// Flush() doit etre appele hors de tout verrou (il ecrit dans le journal).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace ArchDiagnostics {
namespace PauseRing {

struct Event {
    uint64_t ns;        // horloge steady, nanosecondes
    uint64_t frame;     // numero d'image
    uint32_t command;   // commande / identifiant d'etape fin
    uint32_t seq;       // numero d'evenement du fil (detection de perte)
    const char* stage;  // litteral statique uniquement
};

constexpr uint32_t kCapacity = 128;  // puissance de deux
static_assert((kCapacity & (kCapacity - 1)) == 0, "kCapacity doit etre une puissance de deux");

inline bool Enabled() {
    static const bool on = [] {
        const char* v = std::getenv("ARCHSTONE_PAUSE_RING");
        return v && v[0] == '1' && v[1] == 0;
    }();
    return on;
}
// Seuil de pause en millisecondes (defaut 8), lu une fois.
inline uint64_t ThresholdMs() {
    static const uint64_t ms = [] {
        const char* v = std::getenv("ARCHSTONE_PAUSE_RING_MS");
        const long n = v ? std::atol(v) : 0;
        return static_cast<uint64_t>(n > 0 ? n : 50);
    }();
    return ms;
}
inline uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Destination des lignes (remplacable par le test). Defaut : stderr.
using Sink = void (*)(const char* line, void* user);
struct SinkState { Sink fn = nullptr; void* user = nullptr; };
inline SinkState& SinkRef() { static SinkState s; return s; }
inline void SetSink(Sink fn, void* user) { SinkRef() = {fn, user}; }
inline void Emit(const char* line) {
    const SinkState& s = SinkRef();
    if (s.fn) s.fn(line, s.user); else std::fputs(line, stderr);
}

struct Ring {
    Event ev[kCapacity];
    uint32_t head = 0;      // nombre total d'evenements ecrits (un seul ecrivain)
    uint32_t flushed = 0;   // valeur de head au dernier Flush
    uint64_t lostTotal = 0; // evenements ecrases avant d'etre vides
    uint32_t tid = 0;
};
inline Ring& ThisRing() {
    thread_local Ring r;
    thread_local bool init = false;
    if (!init) {
        static std::atomic<uint32_t> nextTid{0};
        r.tid = nextTid.fetch_add(1, std::memory_order_relaxed);
        init = true;
    }
    return r;
}

// Numero d'image courant, avance a chaque presentation (swapchain.cpp).
inline std::atomic<uint64_t>& FrameNo() { static std::atomic<uint64_t> n{0}; return n; }
inline uint64_t Frame() { return FrameNo().load(std::memory_order_relaxed); }

// Chemin chaud : a appeler a chaque changement d'etape.
inline void Mark(const char* stage, uint64_t frame, uint32_t command = 0) noexcept {
    if (!Enabled()) return;
    Ring& r = ThisRing();
    Event& e = r.ev[r.head & (kCapacity - 1)];
    e = {NowNs(), frame, command, r.head, stage};
    ++r.head;
}

// Vide les evenements du fil courant depuis le dernier Flush, avec le compteur de pertes.
// A appeler HORS verrou, apres la pause. Retourne le nombre d'evenements perdus.
inline uint32_t Flush(const char* reason, uint64_t pauseUs = 0) {
    if (!Enabled()) return 0;
    Ring& r = ThisRing();
    const uint32_t total = r.head - r.flushed;
    const uint32_t kept = total < kCapacity ? total : kCapacity;
    const uint32_t lost = total - kept;
    r.lostTotal += lost;
    char line[256];
    std::snprintf(line, sizeof line,
        "[pause-ring] thread=%u reason=%s pause_us=%llu events=%u lost=%u lost_total=%llu\n",
        r.tid, reason ? reason : "?", static_cast<unsigned long long>(pauseUs),
        kept, lost, static_cast<unsigned long long>(r.lostTotal));
    Emit(line);
    for (uint32_t i = r.head - kept; i != r.head; ++i) {
        const Event& e = r.ev[i & (kCapacity - 1)];
        std::snprintf(line, sizeof line,
            "[pause-ring]   t=%u us=%llu frame=%llu cmd=%u stage=%s\n",
            r.tid, static_cast<unsigned long long>(e.ns / 1000),
            static_cast<unsigned long long>(e.frame), e.command, e.stage ? e.stage : "?");
        Emit(line);
    }
    r.flushed = r.head;
    return lost;
}

// Mesure une attente : au destructeur, si elle depasse le seuil, vide l'anneau.
// Placer la portee HORS des verrous (ou la fermer avant de prendre le journal).
class Watch {
    const char* name;
    uint64_t t0;
public:
    explicit Watch(const char* n) noexcept : name(n), t0(Enabled() ? NowNs() : 0) {}
    Watch(const Watch&) = delete;
    Watch& operator=(const Watch&) = delete;
    ~Watch() {
        if (!t0) return;
        const uint64_t us = (NowNs() - t0) / 1000;
        if (us >= ThresholdMs() * 1000) Flush(name, us);
    }
};
}  // namespace PauseRing
}  // namespace ArchDiagnostics
