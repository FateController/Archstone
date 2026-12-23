#pragma once
#include <chrono>
#include <cstdint>
namespace LiveSizeBoundary {
struct Ticket {
    int handle = -1;
    uint64_t generation = 0, completed = 0;
    int64_t argument = 0;
};
inline thread_local Ticket blank;
inline void Submit(int handle, bool accepted, uint64_t generation, uint64_t completed, int64_t argument) {
    blank = accepted ? Ticket{handle, generation, completed, argument} : Ticket{};
}
inline bool Drained(int handle, int pending, uint64_t generation, uint64_t completed,
                    bool lastBlank, int64_t argument, int anticipated, int reserved) {
    if (handle < 0 || handle != blank.handle) return false;
    if (generation != blank.generation) { blank = {}; return false; }
    if (pending || anticipated || reserved || completed <= blank.completed) return false;
    const bool matched = lastBlank && blank.argument == argument;
    blank = {};
    if (!matched) return false;
    return true;
}
// [vidage] (Claude 21/12) avec le flip anticipe, le jeu croit une image finie alors qu'elle est encore en route.
// Sa presentation vide partait donc trop tot et Finish annulait toujours le changement de taille (anticipes=1).
// On attend la vraie fin de ces images AVANT de prendre le ticket et d'envoyer la presentation vide.
template <class Cond, class Lock, class Token, class EnRoute, class Arret>
bool Vider(Cond& cond, Lock& lock, Token token, std::chrono::milliseconds delai, EnRoute enRoute, Arret arret) {
    if (!enRoute()) return true;
    cond.wait_for(lock, token, delai, [&] { return !enRoute() || arret(); });
    return !enRoute();
}
enum class Result { Waiting, Ready, Cancelled };
inline Result Finish(int handle, int pending, uint64_t generation, uint64_t completed,
                     bool lastBlank, int64_t argument, int anticipated, int reserved) {
    if (handle < 0 || handle != blank.handle || pending) return Result::Waiting;
    // KillFlip returns as soon as the pending count reaches zero. There is no
    // second poll at this boundary, even if another reservation is outstanding.
    const bool ready = Drained(handle,0,generation,completed,lastBlank,argument,anticipated,reserved);
    blank = {};
    return ready ? Result::Ready : Result::Cancelled;
}
}
