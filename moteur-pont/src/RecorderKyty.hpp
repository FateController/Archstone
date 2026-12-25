#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_ARCHSTONEBRIDGE_SRC_RECORDERKYTY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_ARCHSTONEBRIDGE_SRC_RECORDERKYTY_HPP

// [rejeu-kyty] Claude 20/12 : adaptateur qui permet a l'enregistreur d'images d'AnyPS5
// (Execution/src/FrameRecorder.cpp) de tourner sur notre moteur Kyty (ArchstoneBridge).
// Inerte sans APS5_FRAME_CAPTURE : Recorder() renvoie nullptr, aucun cout.
//  - DriverDetail::Driver : facade minimale branchee sur les compteurs de rejeu de Replay.cpp.
//  - GuestMemory (CollectWrittenBlocks...) : suivi des ecritures par empreinte de blocs de 64 Kio,
//    car la memoire du jeu est 100 % mappee chez nous (GetWriteWatch impossible, registre l. 93).
// Voir Archstone-Documentation/PLAN-REJEU-KYTY.md.

#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace AgcDriver {
class FrameRecorder;
}

namespace AgcDriver::DriverDetail {

class Driver {
public:
    static Driver& Get();
    std::pair<std::uint64_t, std::uint64_t> SerialProgress();
    bool WaitIdleFor(std::chrono::milliseconds timeout);
    bool WaitIdleUnlessTitleWaitsFor(std::chrono::milliseconds timeout);
    bool WaitSettledFor(std::chrono::milliseconds timeout);
    void ReleaseSettled();
    std::vector<AwaitedWait> AwaitedWaits();
    std::uint64_t RewindTailFlips() const { return 0; }
    std::vector<std::uint32_t> PendingEopFlipTokens();
};

}

namespace KytyShim::Entry {
std::vector<std::uint32_t> PendingEopFlipTokens();
}

namespace KytyShim::Capture {
// nullptr sans APS5_FRAME_CAPTURE.
AgcDriver::FrameRecorder* Recorder();
// [rejeu-kyty 22h30] a appeler a la place de recorder->FrameBoundary() (apprentissage + epoque).
void FrameEnded(AgcDriver::FrameRecorder* recorder);
// [rejeu-kyty 22h55] marque a relire le tampon envoye et les tampons indirects qu'il appelle (3 niveaux).
void TouchCommands(const void* words, std::uint32_t dwords);
}

#endif
