cmake_minimum_required(VERSION 3.25)
project(ArchstoneGPU LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Windows)$")
    message(FATAL_ERROR "arch_gpu is built on Linux and on Windows (Clang for the MinGW target) only")
endif()
if(WIN32 AND NOT MINGW)
    message(FATAL_ERROR "arch_gpu on Windows links against the MinGW libstdc++ of ArchPC: configure Clang with CMAKE_CXX_COMPILER_TARGET=x86_64-w64-windows-gnu")
endif()
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "arch_gpu is ArchGPU code, which builds with Clang only; ${CMAKE_CXX_COMPILER_ID} was given")
endif()

set(ARCHPC_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "Root of the ArchPC tree")
set(ARCH_GCC_INSTALL_DIR "" CACHE PATH "GCC installation whose libstdc++ the rest of ArchPC is built against")
set(ARCH_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(ARCH_SHIM_INCLUDE_DIR "${ARCHPC_SOURCE_DIR}/core/libs/prx/libSceAgcDriver/ArchstoneBridge/include")
set(ARCH_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(ARCH_THIRD_PARTY_DIR "${ARCHPC_SOURCE_DIR}/3rdparty")
set(ARCH_UPSTREAM_TAG "v24")
set(ARCH_UPSTREAM_REVISION "40ddebbe21cd8a75f9da41fb66dad8104c341904")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(BUILD_SHARED_LIBS OFF)
if(ARCH_GCC_INSTALL_DIR AND NOT WIN32)
    add_compile_options("--gcc-install-dir=${ARCH_GCC_INSTALL_DIR}")
    add_link_options("--gcc-install-dir=${ARCH_GCC_INSTALL_DIR}")
endif()

if(WIN32)
    add_compile_options(-femulated-tls -fno-zero-initialized-in-bss)
    add_link_options(-pthread)
endif()

set(SPIRV-Headers_SOURCE_DIR "${ARCH_THIRD_PARTY_DIR}/SPIRV-Headers")
set(SPIRV_SKIP_EXECUTABLES ON)
set(SPIRV_SKIP_TESTS ON)
set(SPIRV_TOOLS_BUILD_STATIC ON)
set(SPIRV_WERROR OFF)
add_subdirectory("${ARCH_THIRD_PARTY_DIR}/SPIRV-Tools" "${CMAKE_BINARY_DIR}/3rdparty/SPIRV-Tools" EXCLUDE_FROM_ALL)
include("${ARCHPC_SOURCE_DIR}/core/shader/recompiler/PatchSpirvTools.cmake")
set(BUILD_EXTERNAL OFF)
set(GLSLANG_TESTS OFF)
set(GLSLANG_ENABLE_INSTALL OFF)
set(ENABLE_GLSLANG_BINARIES ON)
set(ENABLE_SPIRV ON)
set(ENABLE_SPVREMAPPER OFF)
set(ENABLE_OPT ON)
set(ALLOW_EXTERNAL_SPIRV_TOOLS OFF)
add_subdirectory("${ARCH_THIRD_PARTY_DIR}/glslang" "${CMAKE_BINARY_DIR}/3rdparty/glslang" EXCLUDE_FROM_ALL)

set(ARCH_FLAGS "-fno-rtti -fno-exceptions -fcolor-diagnostics -finput-charset=UTF-8 -fexec-charset=UTF-8 -g -fno-strict-aliasing -fno-omit-frame-pointer -Wall -fmessage-length=0 -march=x86-64-v3 -ffp-contract=off")
if(WIN32)
    set(ARCH_SHARED_LIBRARY_FLAGS "-mno-red-zone")
else()
    set(ARCH_SHARED_LIBRARY_FLAGS "-mtls-dialect=gnu2 -ftls-model=initial-exec -fvisibility=hidden")
endif()
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${ARCH_FLAGS} ${ARCH_SHARED_LIBRARY_FLAGS}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${ARCH_FLAGS} ${ARCH_SHARED_LIBRARY_FLAGS}")

set(FMT_DOC OFF)
set(FMT_INSTALL OFF)
set(FMT_MODULE OFF)
set(FMT_TEST OFF)
add_subdirectory("${ARCH_THIRD_PARTY_DIR}/fmt" "${CMAKE_BINARY_DIR}/3rdparty/fmt" EXCLUDE_FROM_ALL)

set(XXHASH_BUILD_XXHSUM OFF)
add_subdirectory("${ARCH_THIRD_PARTY_DIR}/xxHash/build/cmake" "${CMAKE_BINARY_DIR}/3rdparty/xxHash" EXCLUDE_FROM_ALL)

set(XBYAK_BUILD_TESTS OFF)
add_subdirectory("${ARCH_THIRD_PARTY_DIR}/xbyak" "${CMAKE_BINARY_DIR}/3rdparty/xbyak" EXCLUDE_FROM_ALL)
target_compile_definitions(xbyak INTERFACE XBYAK_NO_EXCEPTION)

add_library(arch_magic_enum INTERFACE)
target_include_directories(arch_magic_enum SYSTEM INTERFACE "${ARCH_THIRD_PARTY_DIR}/magic_enum/include/magic_enum")

set(TRACY_STATIC ON)
set(TRACY_ENABLE ON)
set(TRACY_NO_CRASH_HANDLER ON)
set(TRACY_ON_DEMAND ON)
set(TRACY_DELAYED_INIT ON)
set(TRACY_MANUAL_LIFETIME ON)
add_subdirectory("${ARCH_THIRD_PARTY_DIR}/tracy" "${CMAKE_BINARY_DIR}/3rdparty/tracy" EXCLUDE_FROM_ALL)
target_compile_options(TracyClient PRIVATE -fvisibility=default)

set(ZSTD_BUILD_PROGRAMS OFF)
set(ZSTD_BUILD_TESTS OFF)
set(ZSTD_BUILD_CONTRIB OFF)
set(ZSTD_BUILD_SHARED OFF)
set(ZSTD_BUILD_STATIC ON)
set(ZSTD_LEGACY_SUPPORT OFF)
set(ZSTD_MULTITHREAD_SUPPORT OFF)
add_subdirectory("${ARCH_THIRD_PARTY_DIR}/zstd/build/cmake" "${CMAKE_BINARY_DIR}/3rdparty/zstd" EXCLUDE_FROM_ALL)
set(ARCH_ZARCHIVE_DIR "${ARCH_THIRD_PARTY_DIR}/ZArchive")
add_library(zarchive STATIC EXCLUDE_FROM_ALL
    "${ARCH_ZARCHIVE_DIR}/src/zarchivereader.cpp"
    "${ARCH_ZARCHIVE_DIR}/src/zarchivewriter.cpp"
    "${ARCH_ZARCHIVE_DIR}/src/sha_256.c"
)
target_include_directories(zarchive SYSTEM PUBLIC "${ARCH_ZARCHIVE_DIR}/include")
target_link_libraries(zarchive PRIVATE libzstd_static)
target_compile_options(zarchive PRIVATE -w)

set(ARCH_VERSION "0.3.0")
set(ARCH_BUILD_REPOSITORY "")
set(ARCH_RELEASE_TAG "")
set(ARCH_OFFICIAL_BUILD OFF)
set(ARCH_FORK_BUILD OFF)
if(WIN32)
    set(ARCH_PLATFORM ARCH_PLATFORM_WINDOWS)
else()
    set(ARCH_PLATFORM ARCH_PLATFORM_LINUX)
endif()
set(ARCH_COMPILER CLANG)
set(ARCH_COMPILER_ID clang)
set(ARCH_LINKER_ID ld)
if(CMAKE_BUILD_TYPE MATCHES Debug)
    set(ARCH_BUILD ARCH_BUILD_DEBUG)
else()
    set(ARCH_BUILD ARCH_BUILD_RELEASE)
endif()
set(ARCH_STRICT_PIPELINE_MANIFEST_DEFAULT OFF)
configure_file("${ARCH_DIR}/cmake/cmake_config.h.in" "${ARCH_GENERATED_DIR}/cmake_config.h")
set(ARCH_GIT_VERSION "${ARCH_UPSTREAM_TAG}")
string(SUBSTRING "${ARCH_UPSTREAM_REVISION}" 0 7 ARCH_UPSTREAM_SHORT)
set(ARCH_GIT_HASH "${ARCH_UPSTREAM_SHORT}")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
        WORKING_DIRECTORY "${ARCHPC_SOURCE_DIR}"
        OUTPUT_VARIABLE ARCH_HEAD OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET RESULT_VARIABLE ARCH_HEAD_RC)
    if(ARCH_HEAD_RC EQUAL 0 AND ARCH_HEAD MATCHES "^[0-9a-f]+$")
        set(ARCH_GIT_HASH "${ARCH_HEAD}")

    endif()
endif()
set(ARCH_GIT_REVISION "${ARCH_UPSTREAM_REVISION}")
configure_file("${ARCH_DIR}/cmake/archGitVersion.h.in" "${ARCH_GENERATED_DIR}/archGitVersion.h")

file(GLOB_RECURSE ARCH_SHADER_STORE_SOURCES CONFIGURE_DEPENDS
    "${ARCH_DIR}/graphics/shader/*.cpp" "${ARCH_DIR}/graphics/shader/*.h" "${ARCH_DIR}/graphics/shader/*.inc"
    "${ARCH_DIR}/graphics/host_gpu/renderer/pipeline/*.cpp" "${ARCH_DIR}/graphics/host_gpu/renderer/pipeline/*.h")
list(SORT ARCH_SHADER_STORE_SOURCES)
string(JOIN "\n" archShaderStoreList ${ARCH_SHADER_STORE_SOURCES})
file(CONFIGURE OUTPUT "${ARCH_GENERATED_DIR}/archShaderStoreSources.txt" CONTENT "${archShaderStoreList}\n")
add_custom_command(
    OUTPUT "${ARCH_GENERATED_DIR}/archShaderStoreStamp.stamp"
    BYPRODUCTS "${ARCH_GENERATED_DIR}/archShaderStoreStamp.h"
    COMMAND ${CMAKE_COMMAND} "-DLIST_FILE=${ARCH_GENERATED_DIR}/archShaderStoreSources.txt" "-DROOT=${ARCH_DIR}"
            "-DOUTPUT=${ARCH_GENERATED_DIR}/archShaderStoreStamp.h" -P "${ARCH_DIR}/cmake/shader_store_stamp.cmake"
    COMMAND ${CMAKE_COMMAND} -E touch "${ARCH_GENERATED_DIR}/archShaderStoreStamp.stamp"
    DEPENDS ${ARCH_SHADER_STORE_SOURCES} "${ARCH_GENERATED_DIR}/archShaderStoreSources.txt"
            "${ARCH_DIR}/cmake/shader_store_stamp.cmake"
    VERBATIM
)
add_custom_target(arch_shader_store_stamp DEPENDS "${ARCH_GENERATED_DIR}/archShaderStoreStamp.stamp")

set(ARCH_SHADER_DIR "${ARCH_DIR}/graphics/host_gpu/shaders")
file(GLOB ARCH_SHADER_INCLUDES CONFIGURE_DEPENDS "${ARCH_SHADER_DIR}/*.inc")
set(ARCH_SHADER_HEADERS "")
function(arch_embed_shader directory name source)
    set(spv "${ARCH_GENERATED_DIR}/${directory}/${name}.spv")
    set(header "${ARCH_GENERATED_DIR}/${directory}/${name}_spv.h")
    string(TOUPPER "${name}_SPV" symbol)
    add_custom_command(
        OUTPUT "${header}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${ARCH_GENERATED_DIR}/${directory}"
        COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.3 -Os ${ARGN}
                "-I${ARCH_SHADER_DIR}" -o "${spv}" "${ARCH_SHADER_DIR}/${source}"
        COMMAND ${CMAKE_COMMAND} -DINPUT=${spv} -DOUTPUT=${header} -DSYMBOL=${symbol}
                -P "${ARCH_DIR}/cmake/embed_spirv.cmake"
        DEPENDS "${ARCH_SHADER_DIR}/${source}" ${ARCH_SHADER_INCLUDES} glslang-standalone
        VERBATIM
    )
    set(ARCH_SHADER_HEADERS ${ARCH_SHADER_HEADERS} "${header}" PARENT_SCOPE)
endfunction()
foreach(name IN ITEMS standard256 standard4 standard4_3d standard64 standard64_3d prt prt_3d render_target depth
        promote_d16 demote_d16 color_transform color_clear)
    arch_embed_shader(gpu_tiler_shaders gpu_tiler_${name} gpu_tiler_${name}.comp)
endforeach()
arch_embed_shader(gpu_tiler_shaders fault_buffer_process fault_buffer_process.comp -DCACHING_PAGEBITS=14)
arch_embed_shader(gpu_tiler_shaders indirect_thread_dispatch indirect_thread_dispatch.comp)
arch_embed_shader(gpu_tiler_shaders buffer_scatter buffer_scatter.comp)
arch_embed_shader(gpu_tiler_shaders occlusion_counters occlusion_counters.comp)
foreach(name IN ITEMS rt_tlas_walk rt_blas_walk hle_tlas hle_blas_refit)
    arch_embed_shader(gpu_tiler_shaders ${name} ${name}.comp -DCACHING_PAGEBITS=14)
endforeach()
arch_embed_shader(gpu_blit_shaders gpu_blit_fs_triangle gpu_blit_fs_triangle.vert)
arch_embed_shader(gpu_blit_shaders gpu_blit_color_to_ms_depth gpu_blit_color_to_ms_depth.frag)
arch_embed_shader(gpu_blit_shaders gpu_blit_color_to_depth gpu_blit_color_to_depth.frag)
arch_embed_shader(gpu_blit_shaders gpu_blit_depth_to_color gpu_blit_depth_to_color.comp)
arch_embed_shader(gpu_blit_shaders gpu_video_out_overlay gpu_video_out_overlay.frag)
arch_embed_shader(gpu_blit_shaders gpu_imgui_hdr gpu_video_out_overlay.frag -DIMGUI_HDR=1)
arch_embed_shader(gpu_blit_shaders gpu_pssr_linear gpu_pssr_linear.comp)
arch_embed_shader(gpu_blit_shaders gpu_mesh_indirect gpu_mesh_indirect.task --target-env spirv1.5)
arch_embed_shader(gpu_blit_shaders gpu_fsr_easu gpu_fsr_easu.frag -I${ARCHPC_SOURCE_DIR}/3rdparty/FidelityFX-FSR/ffx-fsr)
arch_embed_shader(gpu_blit_shaders gpu_fsr_rcas gpu_fsr_rcas.frag -I${ARCHPC_SOURCE_DIR}/3rdparty/FidelityFX-FSR/ffx-fsr)
arch_embed_shader(gpu_blit_shaders gpu_cmaa2 gpu_cmaa2.frag)
add_custom_target(arch_gpu_shaders DEPENDS ${ARCH_SHADER_HEADERS})

file(GLOB_RECURSE ARCH_GPU_SOURCES CONFIGURE_DEPENDS "${ARCH_DIR}/graphics/*.cpp" "${ARCH_DIR}/common/*.cpp")
include("${ARCH_DIR}/ArchstoneGpuSources.cmake")
foreach(excluded IN LISTS ARCH_GPU_EXCLUDED)
    list(REMOVE_ITEM ARCH_GPU_SOURCES "${ARCH_DIR}/${excluded}")
endforeach()
file(GLOB_RECURSE ARCH_COMMON_SOURCES CONFIGURE_DEPENDS "${ARCH_DIR}/common/*.cpp")
list(APPEND ARCH_GPU_EXCEPTIONS graphics/presentation/window/swapchain.cpp)
if(WIN32)
    list(APPEND ARCH_GPU_EXCEPTIONS graphics/host_gpu/renderer/pipeline/pipelineHelpers.cpp)
endif()
list(TRANSFORM ARCH_GPU_EXCEPTIONS PREPEND "${ARCH_DIR}/")
set_source_files_properties(${ARCH_COMMON_SOURCES} ${ARCH_GPU_EXCEPTIONS} PROPERTIES COMPILE_OPTIONS -fexceptions)

set(ARCH_STB_IMAGE_SOURCE "${ARCH_GENERATED_DIR}/stb_image.c")
file(CONFIGURE OUTPUT "${ARCH_STB_IMAGE_SOURCE}" CONTENT "#define STB_IMAGE_IMPLEMENTATION\n#include <stb_image.h>\n")
list(APPEND ARCH_GPU_SOURCES "${ARCH_STB_IMAGE_SOURCE}")

set(ARCH_SHIM_SOURCE_DIR "${ARCHPC_SOURCE_DIR}/core/libs/prx/libSceAgcDriver/ArchstoneBridge/src")
set(ARCH_SHIM_MEMORY_SOURCES "${ARCH_SHIM_SOURCE_DIR}/MemoryBacking.cpp" "${ARCH_SHIM_SOURCE_DIR}/MemoryGpu.cpp")
set_source_files_properties(${ARCH_SHIM_MEMORY_SOURCES} PROPERTIES INCLUDE_DIRECTORIES "${ARCHPC_SOURCE_DIR}/core/libs")
set_source_files_properties("${ARCH_SHIM_SOURCE_DIR}/MemoryBacking.cpp" PROPERTIES COMPILE_OPTIONS -fexceptions)
list(APPEND ARCH_GPU_SOURCES ${ARCH_SHIM_MEMORY_SOURCES})

add_library(arch_gpu STATIC ${ARCH_GPU_SOURCES})
# [tls-direct] thread_local lu directement par le fil (gs), comme libkernel et ArchstoneBridge.
# L'emulation passait par pthread_getspecific et ses verrous a chaque lecture : ~30 % du travail de Resolve.
option(ARCH_TLS_DIRECT "Acces direct aux variables thread_local (Windows)" ON)
if(WIN32 AND ARCH_TLS_DIRECT)
    target_compile_options(arch_gpu PRIVATE -fno-emulated-tls)
endif()
set(APS5_STREAMLINE_SDK "" CACHE PATH "Optional Streamline SDK root (include and bin/x64)")
if(WIN32 AND APS5_STREAMLINE_SDK)
    if(NOT EXISTS "${APS5_STREAMLINE_SDK}/include/sl.h" OR
       NOT EXISTS "${APS5_STREAMLINE_SDK}/bin/x64/sl.interposer.dll")
        message(FATAL_ERROR "Incomplete APS5_STREAMLINE_SDK")
    endif()
    set_property(SOURCE graphics/presentation/window/vulkanWindow.cpp APPEND PROPERTY
        INCLUDE_DIRECTORIES "${APS5_STREAMLINE_SDK}/include")
    set_property(SOURCE graphics/presentation/window/vulkanWindow.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS "APS5_SL_DIR=L\"${APS5_STREAMLINE_SDK}/bin/x64\"")
endif()
add_dependencies(arch_gpu arch_gpu_shaders arch_shader_store_stamp)
target_include_directories(arch_gpu
    PUBLIC
        "${ARCH_DIR}"
        "${ARCH_SHIM_INCLUDE_DIR}"
        "${ARCH_GENERATED_DIR}"
        "${ARCHPC_SOURCE_DIR}/core/libs"
)
target_include_directories(arch_gpu SYSTEM
    PUBLIC
        "${ARCH_THIRD_PARTY_DIR}/Vulkan-Headers/include"
        "${ARCH_THIRD_PARTY_DIR}/VulkanMemoryAllocator/include"
        "${ARCH_THIRD_PARTY_DIR}/SPIRV-Headers/include"
    PRIVATE
        "${ARCH_THIRD_PARTY_DIR}/stb"
        "${ARCH_THIRD_PARTY_DIR}/zstd/lib"
        "${ARCH_THIRD_PARTY_DIR}/ffx-api"
        "${ARCHPC_SOURCE_DIR}/core/libs/prx/libSceAgcDriver/ArchstoneBridge/compat"
)
target_link_libraries(arch_gpu
    PUBLIC fmt::fmt xxhash xbyak::xbyak arch_magic_enum TracyClient
    PRIVATE zarchive libzstd_static SPIRV-Tools-opt SPIRV-Tools-static)
target_compile_features(arch_gpu PUBLIC cxx_std_20)
# [gen-images] FidelityFX SDK 1.1.4 (MIT) : generation d'images FSR 3 ; shaders deja compiles (gen_shaderblobs.py)
set(ARCH_FFX_DIR "${ARCH_THIRD_PARTY_DIR}/fidelityfx")
set(ARCH_FFX_SOURCES
    "${ARCH_FFX_DIR}/src/backends/vk/ffx_vk.cpp" "${ARCH_FFX_DIR}/src/backends/vk/arch_swapchain_stub.cpp"
    "${ARCH_FFX_DIR}/src/backends/shared/ffx_shader_blobs.cpp" "${ARCH_FFX_DIR}/src/components/frameinterpolation/ffx_frameinterpolation.cpp"
    "${ARCH_FFX_DIR}/src/components/opticalflow/ffx_opticalflow.cpp" "${ARCH_FFX_DIR}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp"
    "${ARCH_FFX_DIR}/src/shared/ffx_assert.cpp" "${ARCH_FFX_DIR}/src/shared/ffx_breadcrumbs_list.cpp" "${ARCH_FFX_DIR}/src/shared/ffx_message.cpp"
    "${ARCH_FFX_DIR}/src/shared/ffx_object_management.cpp" "${ARCH_FFX_DIR}/ffx_shaderblobs_vk.cpp")
target_sources(arch_gpu PRIVATE ${ARCH_FFX_SOURCES})
target_include_directories(arch_gpu PRIVATE "${ARCH_FFX_DIR}/include")
set_source_files_properties(${ARCH_FFX_SOURCES} PROPERTIES
    INCLUDE_DIRECTORIES "${ARCH_FFX_DIR}/src;${ARCH_FFX_DIR}/src/backends/shared;${ARCH_FFX_DIR}/src/components;${ARCH_FFX_DIR}/src/shared"
    COMPILE_DEFINITIONS "FFX_FI;FFX_OF;FFX_FSR3UPSCALER"
    COMPILE_OPTIONS "-include;${ARCH_FFX_DIR}/src/ffx_linux_compat.h;-w;-fexceptions")
target_compile_definitions(arch_gpu PUBLIC ARCHPC_ARCH=1)

set(ARCH_PGO_PROFILE "" CACHE FILEPATH "LLVM instrumentation profile to optimize arch_gpu with (-fprofile-use): text (.proftext) or indexed (.profdata); empty for none")
option(ARCH_PGO_GENERATE "Instrument arch_gpu to write an LLVM profile (-fprofile-generate; LLVM_PROFILE_FILE names the file, ARCH_PGO_DUMP_SECONDS writes it periodically), Linux only" OFF)
set(ARCH_PGO_TARGETS arch_gpu fmt xxhash TracyClient zarchive libzstd_static)
set(archPgoCompileOptions "")
set(archPgoPrelinkOptions "")
set(archPgoNaming "SHELL:-mllvm -static-func-full-module-prefix=false")
if(ARCH_PGO_GENERATE AND NOT ARCH_PGO_PROFILE STREQUAL "")
    message(FATAL_ERROR "ARCH_PGO_GENERATE writes a profile and ARCH_PGO_PROFILE reads one: set only one of them")
endif()
if(ARCH_PGO_GENERATE)
    if(WIN32 AND NOT ARCH_PGO_WIN)
        message(FATAL_ERROR "ARCH_PGO_GENERATE is Linux only: train the profile on Linux, Windows builds read it through ARCH_PGO_PROFILE")
    endif()
    set(archPgoCompileOptions -fprofile-generate ${archPgoNaming})
    set(archPgoPrelinkOptions -fprofile-generate)
    target_sources(arch_gpu PRIVATE "${ARCH_DIR}/pgo/profileDump.cpp")
elseif(NOT ARCH_PGO_PROFILE STREQUAL "")
    include("${ARCH_DIR}/cmake/ArchstonePgo.cmake")
    arch_pgo_prepare("${ARCH_PGO_PROFILE}" archPgoIndexed)
    if(NOT archPgoIndexed STREQUAL "")
        set(archPgoCompileOptions "-fprofile-use=${archPgoIndexed}" ${archPgoNaming})
        if(MINGW)
            list(APPEND archPgoCompileOptions "SHELL:-mllvm -profile-guided-section-prefix=false")
        endif()
    endif()
endif()
foreach(target IN LISTS ARCH_PGO_TARGETS)
    if(archPgoCompileOptions STREQUAL "")
        break()
    endif()
    target_compile_options(${target} PRIVATE ${archPgoCompileOptions})
endforeach()

option(ARCH_THIN_LTO "Optimize arch_gpu across translation units with ThinLTO, as the Linux release of ArchGPU, and pre-link it with lld into one native object" ON)
set(ARCH_THIN_LTO_JOBS "0" CACHE STRING "Parallel ThinLTO back-end jobs of the lld pre-link, 0 for lld's default")
set(ARCH_BUNDLE_TARGETS arch_gpu fmt xxhash TracyClient zarchive libzstd_static SPIRV-Tools-opt SPIRV-Tools-static)
if(ARCH_THIN_LTO AND WIN32)
    message(FATAL_ERROR "ARCH_THIN_LTO pre-links arch_gpu with lld -r, which lld cannot do for Windows (COFF) objects: configure ArchPC with -DARCHPC_ARCH_THIN_LTO=OFF")
endif()
if(ARCH_THIN_LTO)
    string(REGEX MATCH "^[0-9]+" archClangMajor "${CMAKE_CXX_COMPILER_VERSION}")
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -fuse-ld=lld -Wl,--version RESULT_VARIABLE archLldResult OUTPUT_VARIABLE archLldVersion ERROR_VARIABLE archLldError OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(archLldMajor "")
    if(archLldResult EQUAL 0 AND archLldVersion MATCHES "LLD ([0-9]+)")
        set(archLldMajor "${CMAKE_MATCH_1}")
    endif()
    if(archLldMajor STREQUAL "")
        message(FATAL_ERROR "ARCH_THIN_LTO pre-links arch_gpu with lld, as ArchGPU links its Linux release, but ${CMAKE_CXX_COMPILER} -fuse-ld=lld finds no lld (${archLldError}): install lld-${archClangMajor}, or configure ArchPC with -DARCHPC_ARCH_THIN_LTO=OFF")
    endif()
    if(NOT archLldMajor STREQUAL archClangMajor)
        message(FATAL_ERROR "ARCH_THIN_LTO: ${CMAKE_CXX_COMPILER} -fuse-ld=lld finds LLD ${archLldMajor}, which cannot read the bitcode of clang ${archClangMajor}: install lld-${archClangMajor}, or configure ArchPC with -DARCHPC_ARCH_THIN_LTO=OFF")
    endif()
    set_target_properties(arch_gpu fmt xxhash TracyClient zarchive libzstd_static PROPERTIES INTERPROCEDURAL_OPTIMIZATION ON)
    set_target_properties(arch_gpu PROPERTIES OUTPUT_NAME arch_gpu_bitcode)
    string(TOUPPER "${CMAKE_BUILD_TYPE}" archConfig)
    separate_arguments(archPrelinkFlags UNIX_COMMAND "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${archConfig}}")
    list(APPEND archPrelinkFlags ${archPgoPrelinkOptions})
    string(SHA256 archPrelinkKey "${CMAKE_CXX_COMPILER};${CMAKE_CXX_COMPILER_VERSION};${archPrelinkFlags}")
    string(SUBSTRING "${archPrelinkKey}" 0 16 archPrelinkKey)
    set(archPrelinkOptions -flto=thin -fuse-ld=lld -nostdlib -r
        "-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/thinlto-cache/${archPrelinkKey}"
        "-Wl,--thinlto-cache-policy=prune_after=72h:cache_size_bytes=8g")
    if(NOT ARCH_THIN_LTO_JOBS STREQUAL "0")
        list(APPEND archPrelinkOptions "-Wl,--thinlto-jobs=${ARCH_THIN_LTO_JOBS}")
    endif()
    set(archPrelinkObject "${CMAKE_BINARY_DIR}/arch_gpu_prelinked.o")
    set(archPrelinkArchive "${CMAKE_BINARY_DIR}/${CMAKE_STATIC_LIBRARY_PREFIX}arch_gpu${CMAKE_STATIC_LIBRARY_SUFFIX}")
    add_custom_command(
        OUTPUT "${archPrelinkArchive}"
        COMMAND "${CMAKE_CXX_COMPILER}" ${archPrelinkFlags} ${archPrelinkOptions} -o "${archPrelinkObject}"
                -Wl,--whole-archive "$<TARGET_FILE:arch_gpu>" "$<TARGET_FILE:fmt>" "$<TARGET_FILE:xxhash>" "$<TARGET_FILE:TracyClient>" -Wl,--no-whole-archive
                "$<TARGET_FILE:zarchive>" "$<TARGET_FILE:libzstd_static>" "$<TARGET_FILE:SPIRV-Tools-opt>" "$<TARGET_FILE:SPIRV-Tools-static>"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${archPrelinkArchive}"
        COMMAND "${CMAKE_AR}" qcD "${archPrelinkArchive}" "${archPrelinkObject}"
        COMMAND "${CMAKE_RANLIB}" -D "${archPrelinkArchive}"
        DEPENDS ${ARCH_BUNDLE_TARGETS}
        BYPRODUCTS "${archPrelinkObject}"
        COMMENT "Pre-linking arch_gpu with ThinLTO into one native object"
        VERBATIM
    )
    add_custom_target(arch_gpu_prelinked DEPENDS "${archPrelinkArchive}")
    add_custom_target(arch_gpu_bundle ALL DEPENDS arch_gpu_prelinked)
else()
    add_custom_target(arch_gpu_bundle ALL DEPENDS ${ARCH_BUNDLE_TARGETS})
endif()
