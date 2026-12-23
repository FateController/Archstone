#ifndef ARCH_COMMON_ABI_H_
#define ARCH_COMMON_ABI_H_

#include "common/common.h"

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define ARCH_MS_ABI __attribute__((ms_abi))

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define ARCH_SYSV_ABI __attribute__((sysv_abi))

#endif /* ARCH_COMMON_ABI_H_ */
