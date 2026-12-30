# [greffe2] Claude 23/12 : moteur KytyPS5-DSW v20261221 tel quel, compile seul avec notre compilateur. Rien n'est lie au jeu.
cmake_minimum_required(VERSION 3.25)
project(Greffe2 LANGUAGES C CXX)
set(ANYPS5_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "Repository root containing 3rdparty/")
set(KYTY_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(TP "${ANYPS5_SOURCE_DIR}/3rdparty")
set(TP2 "${CMAKE_CURRENT_SOURCE_DIR}/../tp")
set(VK_ENTETES "${TP2}/Vulkan-Headers/include")
set(VK_REGISTRE "${TP2}/Vulkan-Headers/registry/vk.xml")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(DRAPEAUX "-fno-rtti -fcolor-diagnostics -finput-charset=UTF-8 -fexec-charset=UTF-8 -g -fno-strict-aliasing -Wall -Wno-unused -Wno-deprecated-declarations -march=x86-64-v3 -ffp-contract=off -mno-red-zone -fno-emulated-tls")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${DRAPEAUX}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${DRAPEAUX}")
add_link_options(-pthread -static)
set(BUILD_SHARED_LIBS OFF)
option(KYTY_ENABLE_SPIRV_TOOLS "Enable optional SPIRV-Tools debug validation (off for GPL-2.0 release builds)" OFF)
set(SPIRV-Headers_SOURCE_DIR "${TP}/SPIRV-Headers")
set(SPIRV_SKIP_EXECUTABLES ON)
set(SPIRV_SKIP_TESTS ON)
set(SPIRV_TOOLS_BUILD_STATIC ON)
set(SPIRV_WERROR OFF)
add_subdirectory("${TP}/SPIRV-Tools" "${CMAKE_BINARY_DIR}/tp/SPIRV-Tools" EXCLUDE_FROM_ALL)
set(BUILD_EXTERNAL OFF)
set(GLSLANG_TESTS OFF)
set(GLSLANG_ENABLE_INSTALL OFF)
set(ENABLE_GLSLANG_BINARIES ON)
set(ENABLE_SPVREMAPPER OFF)
set(ENABLE_OPT ON)
set(ALLOW_EXTERNAL_SPIRV_TOOLS OFF)
add_subdirectory("${TP}/glslang" "${CMAKE_BINARY_DIR}/tp/glslang" EXCLUDE_FROM_ALL)
set(FMT_TEST OFF)
set(FMT_DOC OFF)
set(FMT_INSTALL OFF)
add_subdirectory("${TP}/fmt" "${CMAKE_BINARY_DIR}/tp/fmt" EXCLUDE_FROM_ALL)
set(XXHASH_BUILD_XXHSUM OFF)
add_subdirectory("${TP}/xxHash/build/cmake" "${CMAKE_BINARY_DIR}/tp/xxHash" EXCLUDE_FROM_ALL)
add_subdirectory("${TP}/xbyak" "${CMAKE_BINARY_DIR}/tp/xbyak" EXCLUDE_FROM_ALL)
target_compile_definitions(xbyak INTERFACE XBYAK_NO_EXCEPTION)
set(ZSTD_BUILD_PROGRAMS OFF)
set(ZSTD_BUILD_TESTS OFF)
set(ZSTD_BUILD_SHARED OFF)
set(ZSTD_BUILD_STATIC ON)
add_subdirectory("${TP}/zstd/build/cmake" "${CMAKE_BINARY_DIR}/tp/zstd" EXCLUDE_FROM_ALL)
set(KYTY_GLSLANG_VALIDATOR "$<TARGET_FILE:glslang-standalone>")
set(KYTY_VERSION "0.3.0")
set(KYTY_PLATFORM KYTY_PLATFORM_WINDOWS)
set(KYTY_ENDIAN KYTY_ENDIAN_LITTLE)
set(KYTY_COMPILER CLANG)
set(KYTY_COMPILER_ID clang)
set(KYTY_LINKER LLD)
set(KYTY_LINKER_ID lld)
set(KYTY_BUILD KYTY_BUILD_RELEASE)
set(KYTY_GIT_VERSION "v20261221")
set(KYTY_GIT_HASH "342b776")
set(KYTY_GIT_REVISION "342b776c619771e1db5b3a21e6186b3709e94668")
configure_file("${KYTY_SOURCE_DIR}/cmake/cmake_config.h.in" "${PROJECT_BINARY_DIR}/cmake_config.h")
configure_file("${KYTY_SOURCE_DIR}/cmake/kytyGitVersion.h.in" "${PROJECT_BINARY_DIR}/kytyGitVersion.h")
file(COPY "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake" DESTINATION "${PROJECT_BINARY_DIR}")
file(GLOB_RECURSE kyty_emulator_src "${KYTY_SOURCE_DIR}/graphics/*.cpp" "${KYTY_SOURCE_DIR}/common/*.cpp")
set(gpu_tiler_shader_dir "${KYTY_SOURCE_DIR}/graphics/host_gpu/shaders")
set(gpu_tiler_generated_dir "${PROJECT_BINARY_DIR}/gpu_tiler_shaders")
file(GLOB gpu_tiler_shader_includes CONFIGURE_DEPENDS "${gpu_tiler_shader_dir}/gpu_tiler_*.inc")
# A SPIR-V module of gpu_tiler_<source>.comp compiled with the defines that follow, embedded as GPU_TILER_<NAME>_SPV.
function(kyty_gpu_tiler_shader name source)
	set(shader_source "${gpu_tiler_shader_dir}/gpu_tiler_${source}.comp")
	set(shader_spv "${gpu_tiler_generated_dir}/gpu_tiler_${name}.spv")
	set(shader_header "${gpu_tiler_generated_dir}/gpu_tiler_${name}_spv.h")
	string(TOUPPER "GPU_TILER_${name}_SPV" shader_symbol)
	add_custom_command(
		OUTPUT "${shader_header}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
		COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.3 -Os ${ARGN}
		        "-I${gpu_tiler_shader_dir}" -o "${shader_spv}" "${shader_source}"
		COMMAND ${CMAKE_COMMAND} -DINPUT=${shader_spv} -DOUTPUT=${shader_header}
		        -DSYMBOL=${shader_symbol} -P "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
		DEPENDS "${shader_source}" ${gpu_tiler_shader_includes}
		VERBATIM
	)
	set(gpu_tiler_shader_headers ${gpu_tiler_shader_headers} "${shader_header}" PARENT_SCOPE)
endfunction()
# The tile/detile modules: one per direction, block family (TileBlockFamily's order) and element size, listed in
# gpu_tiler_variants.h in TileManager's pipeline slot order. Constants, not specialization constants (issue #43).
set(gpu_tiler_families standard256 standard4 standard4_3d standard64 standard64_3d prt prt_3d render_target depth)
set(gpu_tiler_variant_includes "")
set(gpu_tiler_variant_entries "")
foreach(tile 0 1)
	foreach(family IN LISTS gpu_tiler_families)
		foreach(element 1 2 4 8 16)
			set(variant "${family}_e${element}_t${tile}")
			kyty_gpu_tiler_shader(${variant} ${family} -DTILER_ELEMENT_BYTES=${element}u -DTILER_TILE=${tile}u)
			string(TOUPPER "GPU_TILER_${variant}_SPV" variant_symbol)
			string(APPEND gpu_tiler_variant_includes "#include \"gpu_tiler_shaders/gpu_tiler_${variant}_spv.h\"\n")
			string(APPEND gpu_tiler_variant_entries "\t{${variant_symbol}, std::size(${variant_symbol})},\n")
		endforeach()
	endforeach()
endforeach()
file(MAKE_DIRECTORY "${gpu_tiler_generated_dir}")
file(CONFIGURE OUTPUT "${gpu_tiler_generated_dir}/gpu_tiler_variants.h" @ONLY CONTENT
"#pragma once
// Generated by CMakeLists.txt: the tiler's modules in TileManager's pipeline slot order.
#include <cstddef>
#include <cstdint>
#include <iterator>
${gpu_tiler_variant_includes}
struct GpuTilerModule {
	const uint32_t* code;
	size_t          words;
};
inline constexpr GpuTilerModule GPU_TILER_VARIANTS[] = {
${gpu_tiler_variant_entries}};
")
kyty_gpu_tiler_shader(promote_d16_to_d24 promote_d16 -DTILER_D32=0u)
kyty_gpu_tiler_shader(promote_d16_to_d32 promote_d16 -DTILER_D32=1u)
kyty_gpu_tiler_shader(demote_d24_to_d16 demote_d16 -DTILER_D32=0u)
kyty_gpu_tiler_shader(demote_d32_to_d16 demote_d16 -DTILER_D32=1u)
kyty_gpu_tiler_shader(swap_bgra16 swap_bgra16)

set(fault_buffer_shader_source "${gpu_tiler_shader_dir}/fault_buffer_process.comp")
set(fault_buffer_shader_spv "${gpu_tiler_generated_dir}/fault_buffer_process.spv")
set(fault_buffer_shader_header "${gpu_tiler_generated_dir}/fault_buffer_process_spv.h")
add_custom_command(
	OUTPUT "${fault_buffer_shader_header}"
	COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
	COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.3 -Os
	        -DCACHING_PAGEBITS=14 -DMAX_PAGE_FAULTS=1024 -DFAULT_WORDS_PER_INVOCATION=16u
	        -o "${fault_buffer_shader_spv}" "${fault_buffer_shader_source}"
	COMMAND ${CMAKE_COMMAND} -DINPUT=${fault_buffer_shader_spv} -DOUTPUT=${fault_buffer_shader_header}
	        -DSYMBOL=FAULT_BUFFER_PROCESS_SPV -P "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
	DEPENDS "${fault_buffer_shader_source}"
	VERBATIM
)
list(APPEND kyty_emulator_src "${fault_buffer_shader_header}")
list(APPEND kyty_emulator_src ${gpu_tiler_shader_headers})

# Packed LOD report shader used by the buffer cache's report path.
set(lod_stats_pack_source "${KYTY_SOURCE_DIR}/local/lod-stats-pack.comp")
set(lod_stats_pack_spv "${gpu_tiler_generated_dir}/lod_stats_pack.spv")
set(lod_stats_pack_header "${gpu_tiler_generated_dir}/lod_stats_pack_spv.h")
add_custom_command(
	OUTPUT "${lod_stats_pack_header}"
	COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
	COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.3 -Os
	        -o "${lod_stats_pack_spv}" "${lod_stats_pack_source}"
	COMMAND ${CMAKE_COMMAND} -DINPUT=${lod_stats_pack_spv} -DOUTPUT=${lod_stats_pack_header}
	        -DSYMBOL=LOD_STATS_PACK_SPV -P "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
	DEPENDS "${lod_stats_pack_source}" "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
	VERBATIM
)
list(APPEND kyty_emulator_src "${lod_stats_pack_header}")

# The game's exposure on the upscaled image of its super resolution path (renderSuperResolution.cpp).
set(sr_exposure_source "${KYTY_SOURCE_DIR}/local/sr-exposure.comp")
set(sr_exposure_spv "${gpu_tiler_generated_dir}/sr_exposure.spv")
set(sr_exposure_header "${gpu_tiler_generated_dir}/sr_exposure_spv.h")
add_custom_command(
	OUTPUT "${sr_exposure_header}"
	COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
	COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.3 -Os
	        -o "${sr_exposure_spv}" "${sr_exposure_source}"
	COMMAND ${CMAKE_COMMAND} -DINPUT=${sr_exposure_spv} -DOUTPUT=${sr_exposure_header}
	        -DSYMBOL=SR_EXPOSURE_SPV -P "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
	DEPENDS "${sr_exposure_source}" "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
	VERBATIM
)
list(APPEND kyty_emulator_src "${sr_exposure_header}")
# ... and with DLSS's sharpening (KYTY_DLSS_SHARPNESS, sr-sharpen.comp).
set(sr_sharpen_source "${KYTY_SOURCE_DIR}/local/sr-sharpen.comp")
set(sr_sharpen_spv "${gpu_tiler_generated_dir}/sr_sharpen.spv")
set(sr_sharpen_header "${gpu_tiler_generated_dir}/sr_sharpen_spv.h")
add_custom_command(
	OUTPUT "${sr_sharpen_header}"
	COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
	COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.3 -Os
	        -o "${sr_sharpen_spv}" "${sr_sharpen_source}"
	COMMAND ${CMAKE_COMMAND} -DINPUT=${sr_sharpen_spv} -DOUTPUT=${sr_sharpen_header}
	        -DSYMBOL=SR_SHARPEN_SPV -P "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
	DEPENDS "${sr_sharpen_source}" "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
	VERBATIM
)
list(APPEND kyty_emulator_src "${sr_sharpen_header}")

set(gpu_blit_generated_dir "${PROJECT_BINARY_DIR}/gpu_blit_shaders")
set(gpu_blit_shader_sources
	"${gpu_tiler_shader_dir}/gpu_blit_fs_triangle.vert"
	"${gpu_tiler_shader_dir}/gpu_blit_color_to_ms_depth.frag"
	"${gpu_tiler_shader_dir}/gpu_imgui_hdr.frag"
	"${gpu_tiler_shader_dir}/fsr_hud_mask.frag"
	"${gpu_tiler_shader_dir}/present_dither.frag"
	"${gpu_tiler_shader_dir}/present_hdr_tonemap.frag"
)
foreach(shader_source IN LISTS gpu_blit_shader_sources)
	get_filename_component(shader_name "${shader_source}" NAME_WE)
	set(shader_spv "${gpu_blit_generated_dir}/${shader_name}.spv")
	set(shader_header "${gpu_blit_generated_dir}/${shader_name}_spv.h")
	string(TOUPPER "${shader_name}_SPV" shader_symbol)
	add_custom_command(
		OUTPUT "${shader_header}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_blit_generated_dir}"
		COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.3 -Os
		        "-I${gpu_tiler_shader_dir}" -o "${shader_spv}" "${shader_source}"
		COMMAND ${CMAKE_COMMAND} -DINPUT=${shader_spv} -DOUTPUT=${shader_header}
		        -DSYMBOL=${shader_symbol} -P "${KYTY_SOURCE_DIR}/cmake/embed_spirv.cmake"
		DEPENDS "${shader_source}"
		VERBATIM
	)
	list(APPEND gpu_blit_shader_headers "${shader_header}")
endforeach()
list(APPEND kyty_emulator_src ${gpu_blit_shader_headers})
foreach(f local-platform plan-heap frame-gen frame-gen-hudless screenshot anti-lag fsr-native perf-overlay resource-plan-serial jit-arena weave vulkan-recording)
	list(APPEND kyty_emulator_src "${KYTY_SOURCE_DIR}/local/${f}.cpp")
endforeach()
list(REMOVE_DUPLICATES kyty_emulator_src)
# [greffe2] fenetre, demandes d'image, entrees et panneaux : fournis par le pont
list(FILTER kyty_emulator_src EXCLUDE REGEX "presentation/(videoOut|systemOverlay|window/(window|hostInput|startupProgress))\\.cpp$|common/(archive|logging/log)\\.cpp$")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(enregistrement "${PROJECT_BINARY_DIR}/local-vulkan-recording.inc")
add_custom_command(OUTPUT "${enregistrement}"
	COMMAND "${Python3_EXECUTABLE}" "${KYTY_SOURCE_DIR}/local/generate-vulkan-recording.py" "${VK_REGISTRE}" "${VK_ENTETES}/vulkan/vulkan.hpp" "${enregistrement}"
	DEPENDS "${KYTY_SOURCE_DIR}/local/generate-vulkan-recording.py" VERBATIM)
add_library(moteur STATIC ${kyty_emulator_src} "${enregistrement}")
add_dependencies(moteur glslang-standalone)
# [greffe2] FSR 3 d'AMD (FidelityFX SDK 1.1.4, MIT), tel que KytyPS5-DSW le construit
set(FFX "${TP2}/fidelityfx")
file(GLOB_RECURSE ffx_glsl CONFIGURE_DEPENDS "${FFX}/src/backends/vk/shaders/*.glsl" "${FFX}/include/FidelityFX/gpu/*.h")
set(ffx_blobs "${CMAKE_BINARY_DIR}/ffx_shaderblobs_vk.cpp")
add_custom_command(OUTPUT "${ffx_blobs}" COMMAND "${Python3_EXECUTABLE}" -I "${FFX}/gen_shaderblobs.py" "$<TARGET_FILE:glslang-standalone>" "${FFX}" "${ffx_blobs}" DEPENDS "${FFX}/gen_shaderblobs.py" ${ffx_glsl} glslang-standalone VERBATIM)
add_library(ffx STATIC "${FFX}/src/backends/vk/ffx_vk.cpp" "${FFX}/src/backends/vk/arch_swapchain_stub.cpp" "${FFX}/src/backends/shared/ffx_shader_blobs.cpp"
	"${FFX}/src/components/frameinterpolation/ffx_frameinterpolation.cpp" "${FFX}/src/components/opticalflow/ffx_opticalflow.cpp" "${FFX}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp"
	"${FFX}/src/shared/ffx_assert.cpp" "${FFX}/src/shared/ffx_breadcrumbs_list.cpp" "${FFX}/src/shared/ffx_message.cpp" "${FFX}/src/shared/ffx_object_management.cpp" "${ffx_blobs}")
target_include_directories(ffx PRIVATE "${FFX}/include" "${FFX}/src" "${FFX}/src/backends/shared" "${FFX}/src/components" "${FFX}/src/shared")
target_include_directories(ffx SYSTEM PRIVATE "${VK_ENTETES}")
target_compile_definitions(ffx PRIVATE FFX_FI FFX_OF FFX_FSR3UPSCALER NOMINMAX)
target_compile_options(ffx PRIVATE "SHELL:-include \"${KYTY_SOURCE_DIR}/contrat/FfxMingw.hpp\"" "SHELL:-include \"${FFX}/src/ffx_linux_compat.h\"" -w)
add_dependencies(moteur ffx)
# [greffe2] PGO (Windows natif ou Linux) + ThinLTO + verrous de Windows
set(ARCHSTONE_PGO_MODE "USE" CACHE STRING "PGO mode: USE, GEN, OFF")
set(ARCHSTONE_PGO_FILE "${CMAKE_CURRENT_SOURCE_DIR}/../pgo/arch-linux.profdata" CACHE FILEPATH "PGO profdata")
set(ARCHSTONE_PGO_REMAP "${CMAKE_CURRENT_SOURCE_DIR}/../pgo/remap.txt" CACHE FILEPATH "PGO symbol remapping file")
option(ARCHSTONE_THINLTO "Enable ThinLTO on moteur" OFF)
target_compile_options(moteur PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include;${KYTY_SOURCE_DIR}/contrat/VerrousWindows.hpp>)
if(ARCHSTONE_PGO_MODE STREQUAL "GEN")
	target_compile_options(moteur PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fprofile-instr-generate>)
	target_compile_definitions(moteur PRIVATE ARCHSTONE_PGO_GEN=1)
elseif(ARCHSTONE_PGO_MODE STREQUAL "USE" AND EXISTS "${ARCHSTONE_PGO_FILE}")
	target_compile_options(moteur PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fprofile-instr-use=${ARCHSTONE_PGO_FILE};-Wno-profile-instr-unprofiled;-Wno-profile-instr-out-of-date;-Wno-profile-instr-missing;-Wno-backend-plugin>)
	if(ARCHSTONE_PGO_FILE MATCHES "(kyty|arch)-linux\\.profdata$" AND EXISTS "${ARCHSTONE_PGO_REMAP}")
		target_compile_options(moteur PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fprofile-remapping-file=${ARCHSTONE_PGO_REMAP}>)
	endif()
	target_compile_options(moteur PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-mllvm -profile-guided-section-prefix=false>")
endif()
if(ARCHSTONE_THINLTO)
	target_compile_options(moteur PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-flto=thin>)
endif()
target_compile_definitions(moteur PRIVATE NOMINMAX KYTY_LOCAL_VULKAN_RECORDING=1 KYTY_LOCAL_NATIVE_RESOURCES=1 KYTY_FRAMEGEN_NGX=1 TRACY_ENABLE TRACY_ON_DEMAND TRACY_DELAYED_INIT TRACY_MANUAL_LIFETIME TRACY_NO_CRASH_HANDLER)
target_include_directories(moteur PRIVATE "${KYTY_SOURCE_DIR}" "${KYTY_SOURCE_DIR}/local" "${KYTY_SOURCE_DIR}/contrat" "${PROJECT_BINARY_DIR}")
if(KYTY_ENABLE_SPIRV_TOOLS)
	target_compile_definitions(moteur PRIVATE KYTY_ENABLE_SPIRV_TOOLS=1)
	target_include_directories(moteur SYSTEM PRIVATE "${TP}/SPIRV-Tools/include")
endif()
target_include_directories(moteur SYSTEM PRIVATE "${VK_ENTETES}" "${TP2}/VulkanMemoryAllocator/include" "${TP2}/SPIRV-Headers/include"
	"${TP}/magic_enum/include/magic_enum" "${TP}/magic_enum/include" "${TP}/SDL2/include" "${TP2}/stb" "${TP2}/imgui" "${TP2}/imgui/backends" "${TP}/zstd/lib" "${TP}/ZArchive/include" "${TP2}/cpuinfo/include" "${TP2}/renderdoc" "${TP2}/fidelityfx/include" "${TP}/tracy/public")
target_link_libraries(moteur PRIVATE fmt::fmt xxhash xbyak::xbyak libzstd_static)

# Launcher helper. Only the two offline operations used by Shaders.ps1.
add_executable(archshaders EXCLUDE_FROM_ALL ../tools/packaging/archshaders.cpp
    local/static-seeds.cpp local/shader-hints.cpp)
target_include_directories(archshaders PRIVATE
    $<TARGET_PROPERTY:moteur,INCLUDE_DIRECTORIES>
    "${TP}/icu/vendor/json/upstream/single_include")
target_compile_definitions(archshaders PRIVATE ARCHSTONE_DIRECTORY_ONLY
    $<TARGET_PROPERTY:moteur,COMPILE_DEFINITIONS>)
target_compile_options(archshaders PRIVATE -include "${KYTY_SOURCE_DIR}/contrat/VerrousWindows.hpp")
target_link_libraries(archshaders PRIVATE xxhash libzstd_static fmt::fmt xbyak::xbyak)
target_link_options(archshaders PRIVATE -static -municode)
