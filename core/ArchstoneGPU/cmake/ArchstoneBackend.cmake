include(ExternalProject)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT MINGW)
    message(FATAL_ERROR "ARCHPC_GPU_BACKEND=arch is built on Linux and on Windows with MinGW-w64 GCC only")
endif()
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "ARCHPC_GPU_BACKEND=arch links Clang-built ArchGPU code against GCC's libstdc++; build ArchPC with GCC")
endif()
find_program(ARCHPC_ARCH_C_COMPILER NAMES clang REQUIRED)
find_program(ARCHPC_ARCH_CXX_COMPILER NAMES clang++ REQUIRED)
execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-libgcc-file-name OUTPUT_VARIABLE archpcArchLibgcc OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
get_filename_component(ARCHPC_ARCH_GCC_INSTALL_DIR "${archpcArchLibgcc}" DIRECTORY)
cmake_host_system_information(RESULT archpcArchCores QUERY NUMBER_OF_LOGICAL_CORES)
math(EXPR archpcArchJobs "(${archpcArchCores} + 1) / 2")
set(ARCHPC_ARCH_JOBS "${archpcArchJobs}" CACHE STRING "Parallel jobs of the arch_gpu sub-build")
if(WIN32)
    set(archpcArchThinLtoDefault OFF)
else()
    set(archpcArchThinLtoDefault ON)
endif()
option(ARCHPC_ARCH_THIN_LTO "Build arch_gpu with ThinLTO and pre-link it with lld into one native object, as the Linux release of ArchGPU (Linux only)" ${archpcArchThinLtoDefault})
set(archpcArchPgoDefault "")
if(EXISTS "${PROJECT_SOURCE_DIR}/core/ArchstoneGPU/pgo/arch_gpu.proftext")
    set(archpcArchPgoDefault "core/ArchstoneGPU/pgo/arch_gpu.proftext")
endif()
set(ARCHPC_ARCH_PGO "${archpcArchPgoDefault}" CACHE STRING "LLVM profile that optimizes arch_gpu (-fprofile-use), text (.proftext) or indexed (.profdata), relative to the source tree or absolute; empty for none (docs/dev/ARCH_PGO.md)")
option(ARCHPC_ARCH_PGO_GENERATE "Instrument arch_gpu to record a new profile, without reading ARCHPC_ARCH_PGO; Linux only (docs/dev/ARCH_PGO.md)" OFF)
set(archpcArchPgo "${ARCHPC_ARCH_PGO}")
if(NOT archpcArchPgo STREQUAL "" AND NOT IS_ABSOLUTE "${archpcArchPgo}")
    get_filename_component(archpcArchPgo "${archpcArchPgo}" ABSOLUTE BASE_DIR "${PROJECT_SOURCE_DIR}")
endif()
set(archpcArchPgoRuntime "")
if(ARCHPC_ARCH_PGO_GENERATE)
    set(archpcArchPgo "")
    if(WIN32)
        message(FATAL_ERROR "ARCHPC_ARCH_PGO_GENERATE is Linux only")
    endif()
    execute_process(COMMAND "${ARCHPC_ARCH_CXX_COMPILER}" --rtlib=compiler-rt -print-libgcc-file-name OUTPUT_VARIABLE archpcArchBuiltins OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    string(REPLACE "libclang_rt.builtins" "libclang_rt.profile" archpcArchPgoRuntime "${archpcArchBuiltins}")
    if(NOT EXISTS "${archpcArchPgoRuntime}")
        message(FATAL_ERROR "ARCHPC_ARCH_PGO_GENERATE links the LLVM profile runtime ${archpcArchPgoRuntime}, which is missing: install libclang-rt-<major>-dev")
    endif()
endif()
set(archpcArchPlatformArgs "")
if(WIN32)
    if(ARCHPC_ARCH_THIN_LTO)
        message(FATAL_ERROR "ARCHPC_ARCH_THIN_LTO pre-links arch_gpu with lld -r, which lld cannot do for Windows objects: configure with -DARCHPC_ARCH_THIN_LTO=OFF")
    endif()
    get_filename_component(archpcArchGccBin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(archpcArchSysroot "${archpcArchGccBin}" DIRECTORY)
    set(ARCHPC_ARCH_SYSROOT "${archpcArchSysroot}" CACHE PATH "MinGW-w64 installation whose headers and libstdc++ Clang compiles arch_gpu against")
    set(archpcArchPlatformArgs
        -DCMAKE_C_COMPILER_TARGET=x86_64-w64-windows-gnu
        -DCMAKE_CXX_COMPILER_TARGET=x86_64-w64-windows-gnu
        -DCMAKE_SYSROOT=${ARCHPC_ARCH_SYSROOT}
        -DCMAKE_CXX_FLAGS=-stdlib=libstdc++
        -DCMAKE_C_FLAGS=-stdlib=libstdc++
        -DCMAKE_EXE_LINKER_FLAGS=--rtlib=libgcc
    )
endif()

set(ARCHPC_ARCH_BINARY_DIR "${CMAKE_BINARY_DIR}/core/ArchstoneGPU")
if(EXISTS "${CMAKE_BINARY_DIR}/core/arch/CMakeCache.txt")
    set(ARCHPC_ARCH_BINARY_DIR "${CMAKE_BINARY_DIR}/core/arch")
endif()
if(ARCHPC_ARCH_THIN_LTO)
    set(ARCHPC_ARCH_ARCHIVES "${ARCHPC_ARCH_BINARY_DIR}/libarch_gpu.a")
else()
    set(ARCHPC_ARCH_ARCHIVES
        "${ARCHPC_ARCH_BINARY_DIR}/libarch_gpu.a"
        "${ARCHPC_ARCH_BINARY_DIR}/libzarchive.a"
        "${ARCHPC_ARCH_BINARY_DIR}/3rdparty/fmt/libfmt.a"
        "${ARCHPC_ARCH_BINARY_DIR}/3rdparty/xxHash/libxxhash.a"
        "${ARCHPC_ARCH_BINARY_DIR}/3rdparty/tracy/libTracyClient.a"
        "${ARCHPC_ARCH_BINARY_DIR}/3rdparty/zstd/lib/libzstd.a"
        "${ARCHPC_ARCH_BINARY_DIR}/3rdparty/SPIRV-Tools/source/opt/libSPIRV-Tools-opt.a"
        "${ARCHPC_ARCH_BINARY_DIR}/3rdparty/SPIRV-Tools/source/libSPIRV-Tools.a"
    )
endif()
ExternalProject_Add(arch_gpu
    SOURCE_DIR "${PROJECT_SOURCE_DIR}/core/ArchstoneGPU"
    BINARY_DIR "${ARCHPC_ARCH_BINARY_DIR}"
    CMAKE_GENERATOR "${CMAKE_GENERATOR}"
    CMAKE_ARGS
        -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
        -DCMAKE_C_COMPILER=${ARCHPC_ARCH_C_COMPILER}
        -DCMAKE_CXX_COMPILER=${ARCHPC_ARCH_CXX_COMPILER}
        -DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}
        -DCMAKE_CXX_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}
        -DARCHPC_SOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DARCH_GCC_INSTALL_DIR=${ARCHPC_ARCH_GCC_INSTALL_DIR}
        "-DAPS5_STREAMLINE_SDK:PATH=${APS5_STREAMLINE_SDK}"
        -DARCH_THIN_LTO=${ARCHPC_ARCH_THIN_LTO}
        -DARCH_THIN_LTO_JOBS=${ARCHPC_ARCH_JOBS}
        -DARCH_PGO_PROFILE=${archpcArchPgo}
        -DARCH_PGO_GENERATE=${ARCHPC_ARCH_PGO_GENERATE}
        ${archpcArchPlatformArgs}
    BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --target arch_gpu_bundle --parallel ${ARCHPC_ARCH_JOBS}
    INSTALL_COMMAND ""
    BUILD_ALWAYS ON
    BUILD_BYPRODUCTS ${ARCHPC_ARCH_ARCHIVES}
    EXCLUDE_FROM_ALL ON
)

add_library(archpc_arch_gpu INTERFACE)
add_library(Arch::gpu ALIAS archpc_arch_gpu)
add_dependencies(archpc_arch_gpu arch_gpu)
target_include_directories(archpc_arch_gpu
    INTERFACE
        "${PROJECT_SOURCE_DIR}/core/ArchstoneGPU"
        "${PROJECT_SOURCE_DIR}/core/libs/prx/libSceAgcDriver/ArchstoneBridge/include"
        "${ARCHPC_ARCH_BINARY_DIR}/generated"
)
target_include_directories(archpc_arch_gpu SYSTEM
    INTERFACE
        "${PROJECT_SOURCE_DIR}/3rdparty/Vulkan-Headers/include"
        "${PROJECT_SOURCE_DIR}/3rdparty/VulkanMemoryAllocator/include"
        "${PROJECT_SOURCE_DIR}/3rdparty/SPIRV-Headers/include"
        "${PROJECT_SOURCE_DIR}/3rdparty/fmt/include"
        "${PROJECT_SOURCE_DIR}/3rdparty/xxHash"
        "${PROJECT_SOURCE_DIR}/3rdparty/xbyak"
        "${PROJECT_SOURCE_DIR}/3rdparty/magic_enum/include/magic_enum"
        "${PROJECT_SOURCE_DIR}/3rdparty/tracy/public"
)
target_compile_definitions(archpc_arch_gpu
    INTERFACE
        ARCHPC_ARCH=1
        XBYAK_NO_EXCEPTION
        TRACY_ENABLE
        TRACY_ON_DEMAND
        TRACY_NO_CRASH_HANDLER
        TRACY_DELAYED_INIT
        TRACY_MANUAL_LIFETIME
)
if(WIN32)
    target_link_libraries(archpc_arch_gpu INTERFACE ${ARCHPC_ARCH_ARCHIVES} $<TARGET_LINKER_FILE:libkernel> $<TARGET_LINKER_FILE:libc> pthread psapi dbghelp ws2_32 synchronization secur32)
else()
    target_link_libraries(archpc_arch_gpu INTERFACE ${ARCHPC_ARCH_ARCHIVES} ${CMAKE_DL_LIBS} pthread)
endif()
if(ARCHPC_ARCH_THIN_LTO)
    target_link_options(archpc_arch_gpu INTERFACE "$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:LINKER:--gc-sections>")
endif()
if(ARCHPC_ARCH_PGO_GENERATE)
    target_link_libraries(archpc_arch_gpu INTERFACE "${archpcArchPgoRuntime}")
    target_link_options(archpc_arch_gpu INTERFACE "LINKER:-u,__llvm_profile_runtime" "LINKER:-u,arch_pgo_dump_anchor")
endif()
