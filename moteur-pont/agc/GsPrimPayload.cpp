#include "prx/libSceAgc/Shader/include/GsPrimPayload.hpp"
#include <cstdint>
#include <stdexcept>
#include <string>
#include <prx/libc/include/General.hpp>

#include "SceShaders.hpp"
#include "prx/libSceAgc/Shader/include/ShaderConstants.hpp"
#include <cstring>
namespace {   // [greffe2] acces direct, comme ArchGPU : l'ancienne version interrogeait Windows a chaque appel (3 % de chaque fil du jeu, partie6)
inline bool Lire(void* vers, const void* depuis, std::size_t n) { std::memcpy(vers, depuis, n); return true; }
inline bool Ecrire(void* vers, const void* depuis, std::size_t n) { std::memcpy(vers, depuis, n); return true; }
}

namespace {

constexpr std::uint32_t IDX0_EXPORT_FORMAT_MASK = 0xFu;
constexpr std::uint32_t SPI_SHADER_2COMP = 2u;
constexpr std::uint32_t TwoComponentPayloadBytes = 8u;

}

extern "C" {

int APS5_VABI sceAgcGetGsPrimPayload(std::uint32_t* payload, const Shader* gs) {
    if (payload == nullptr || gs == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": payload or gs is null");
    }
    Shader shader{};
    if (!Lire(&shader, gs, sizeof(shader))) {
        throw std::runtime_error(std::string(__func__) + ": gs is not readable");
    }
    if (shader.num_cx_registers != 0 && shader.cx_registers == nullptr) {
        throw std::runtime_error(std::string(__func__) + ": gs->cx_registers is null but num_cx_registers != 0");
    }

    std::uint32_t bytes = 0;
    for (std::uint32_t i = 0; i < shader.num_cx_registers; ++i) {
        ShaderRegister reg{};
        if (!Lire(&reg, shader.cx_registers + i, sizeof(reg))) {
            throw std::runtime_error(std::string(__func__) + ": gs->cx_registers is not readable");
        }
        if (reg.offset == ShaderRegs::SPI_SHADER_IDX_FORMAT && (reg.value & IDX0_EXPORT_FORMAT_MASK) == SPI_SHADER_2COMP) {
            bytes = TwoComponentPayloadBytes;
            break;
        }
    }
    if (!Ecrire(payload, &bytes, sizeof(bytes))) {
        throw std::runtime_error(std::string(__func__) + ": payload is not writable");
    }
    return 0;
}

}
