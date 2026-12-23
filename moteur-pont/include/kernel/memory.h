// [greffe2] leur en-tete, plus les fonctions que notre pont ajoute a la memoire
#pragma once
#include_next <kernel/memory.h>

namespace Libs::LibKernel::Memory {
[[nodiscard]] const void* FindBackingPointer(uint64_t vaddr, uint64_t size);
bool TryReadSparseBacking(uint64_t vaddr, void* data, uint64_t size);
bool CopySparseMemory(uint64_t vaddr, void* data, uint64_t size);
bool IsBackingReadable(uint64_t vaddr, uint64_t size);
bool TryGetSparseBackingPieces(uint64_t vaddr, uint64_t size, std::vector<std::pair<const uint8_t*, uint64_t>>& pieces);
[[nodiscard]] uint64_t BackingEpoch() noexcept;
[[nodiscard]] bool BackingChangesSince(uint64_t epoch, std::vector<std::pair<uint64_t, uint64_t>>& changes);
bool IsGuestExecutable(uint64_t vaddr);
}
namespace Libs::LibKernel::Memory { void NoteEmulatorWrite(uint64_t vaddr, uint64_t size); }

namespace Libs::LibKernel::Memory { uint64_t CompteUnique(int quoi); }
