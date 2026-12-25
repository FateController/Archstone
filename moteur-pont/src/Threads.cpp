#include "common/assert.h"
#include "kernel/pthread.h"

#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <cstdint>
#include <memory>

namespace Libs::LibKernel {

uint64_t KYTY_SYSV_ABI KernelReadTsc() {
    return sceKernelReadTsc();
}

uint64_t KYTY_SYSV_ABI KernelGetTscFrequency() {
    return sceKernelGetTscFrequency();
}

uint64_t KYTY_SYSV_ABI KernelGetProcessTime() {
    return sceKernelGetProcessTime();
}

uint64_t KYTY_SYSV_ABI KernelGetProcessTimeCounter() {
    return sceKernelGetProcessTimeCounter();
}

uint64_t KYTY_SYSV_ABI KernelGetProcessTimeCounterFrequency() { return sceKernelGetProcessTimeCounterFrequency(); }
Pthread PthreadSelfOrNull() { return nullptr; }   // [greffe2] sert seulement a nommer un fil dans leurs rapports
}
