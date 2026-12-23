#include "common/debug.h"

namespace Common {

std::string Debug::GetCompiler() {
#if ARCH_COMPILER == ARCH_COMPILER_CLANG
	return "clang";
#elif ARCH_COMPILER == ARCH_COMPILER_GCC
	return "gcc";
#else
	return "????";
#endif
}

std::string Debug::GetLinker() {
#if ARCH_LINKER == ARCH_LINKER_LD
	return "ld";
#elif ARCH_LINKER == ARCH_LINKER_LLD
	return "lld";
#elif ARCH_LINKER == ARCH_LINKER_LLD_LINK
	return "lld_link";
#else
	return "??";
#endif
}

std::string Debug::GetBitness() {
	return "64";
}

} // namespace Common
