#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_KYTYSHIM_SRC_MEMORYSHIM_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_KYTYSHIM_SRC_MEMORYSHIM_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace Libs::LibKernel::Memory::Shim {

using RangeHook = void (*)(uint64_t vaddr, uint64_t size);

[[noreturn]] void Fail(const char* format, ...);
[[nodiscard]] bool ViewEnabled();
[[nodiscard]] bool IsBacked(uint64_t vaddr, uint64_t size);
[[nodiscard]] bool InGuestSpace(uint64_t vaddr, uint64_t size);
[[nodiscard]] bool OverlapsPrivate(uint64_t vaddr, uint64_t size);
bool TryWriteBackedRuns(uint64_t vaddr, const void* data, uint64_t size);
bool TryWriteBackedQwords(uint64_t vaddr, const uint64_t* values, uint32_t count, uint64_t stride);
using ProtectionHook = void (*)(uint64_t vaddr, uint64_t size, int protection);   // [fresh-0110]
void SetGpuRangeHooks(RangeHook map, RangeHook unmap, ProtectionHook protect = nullptr);
[[nodiscard]] bool ProtectionSuit() noexcept;   // pendant map : vue neuve, sa protection arrive juste apres
[[nodiscard]] uint64_t ProbeCalls();
void EnableView();
#ifndef _WIN32
void HoldHostWrite(std::uintptr_t address, std::size_t bytes);
bool ReleaseHostWrite(std::uintptr_t address, std::size_t bytes);
#endif
[[nodiscard]] uint64_t DirectMappedBytes();
// [greffe2]
[[nodiscard]] bool Unique(uint64_t vaddr, uint64_t size);          // aucune page du fond montree a deux adresses
[[nodiscard]] int  ProtectionAt(uint64_t vaddr);                   // celle du jeu ; -1 inconnue
void ForEachMapped(uint64_t vaddr, uint64_t size, const std::function<void(uint64_t start, uint64_t bytes, bool prive)>& run);
[[nodiscard]] uint64_t BackingRunEnd(uint64_t vaddr);              // fin du fond d'un seul tenant (0 : aucun)
[[nodiscard]] uint64_t MappedRunEnd(uint64_t vaddr);
bool TryWriteUniqueNoWait(uint64_t vaddr, uint64_t size, bool dry, const std::function<void(uint8_t* fond)>& ecrire);   // n'attend jamais
void Granules2M(std::vector<uint32_t>* out);
void ViewBounds(uint64_t* base, uint64_t* size);
void ForEachSeenBefore(const std::function<void(uint64_t fond, uint64_t bytes)>& run);   // [fresh-0110] montre avant le moteur, adresses dans la vue

}

#endif
