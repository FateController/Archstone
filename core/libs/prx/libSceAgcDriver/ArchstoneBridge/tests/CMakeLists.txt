add_test_executable(arch_shim_events_tests
        ${CMAKE_CURRENT_SOURCE_DIR}/Events.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/Events.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/Log.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../../Eq/src/Event.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../../Eq/src/Query.cpp
)
target_include_directories(arch_shim_events_tests PRIVATE ${LIBS_INCLUDE_DIR})
target_link_libraries(arch_shim_events_tests PRIVATE Arch::gpu libkernel libc)
add_test(NAME arch_shim_events COMMAND arch_shim_events_tests)
set_tests_properties(arch_shim_events PROPERTIES TIMEOUT 20)

add_test_executable(arch_shim_cache_topology_tests ${CMAKE_CURRENT_SOURCE_DIR}/CacheTopology.cpp)
configure_host_test_executable(arch_shim_cache_topology_tests)
target_include_directories(arch_shim_cache_topology_tests PRIVATE ${CMAKE_SOURCE_DIR}/core/ArchstoneGPU)
add_test(NAME arch_shim_cache_topology COMMAND arch_shim_cache_topology_tests)
set_tests_properties(arch_shim_cache_topology PROPERTIES TIMEOUT 20)

add_test_executable(arch_shim_presentation_upscale_tests ${CMAKE_CURRENT_SOURCE_DIR}/PresentationUpscale.cpp)
configure_host_test_executable(arch_shim_presentation_upscale_tests)
target_include_directories(arch_shim_presentation_upscale_tests PRIVATE ${CMAKE_SOURCE_DIR}/core/libs)
add_test(NAME arch_shim_presentation_upscale COMMAND arch_shim_presentation_upscale_tests)
set_tests_properties(arch_shim_presentation_upscale PROPERTIES TIMEOUT 20)

add_test_executable(arch_shim_fallback_tests ${CMAKE_CURRENT_SOURCE_DIR}/Fallback.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/Log.cpp)
target_include_directories(arch_shim_fallback_tests PRIVATE ${LIBS_INCLUDE_DIR})
target_link_libraries(arch_shim_fallback_tests PRIVATE Arch::gpu libkernel libc)
if(NOT WIN32)
    add_test(NAME arch_shim_fallback COMMAND arch_shim_fallback_tests)
    set_tests_properties(arch_shim_fallback PROPERTIES TIMEOUT 20 PASS_REGULAR_EXPRESSION "arch_shim_fallback: ok"
            FAIL_REGULAR_EXPRESSION "terminate called")
endif()
add_test(NAME arch_shim_fallback_off COMMAND arch_shim_fallback_tests stop)
set_tests_properties(arch_shim_fallback_off PROPERTIES TIMEOUT 20 ENVIRONMENT "ARCH_FALLBACKS=0"
        PASS_REGULAR_EXPRESSION "shader decode reached the code boundary before S_ENDPGM"
        FAIL_REGULAR_EXPRESSION "did not stop")

# SA-EVFIX : auto-test hote du mini-decodeur x64 (EvDecode.hpp). Il rejoue les prologues reels
# releves en vol et imprime le decodage instruction par instruction ; non lie au PRX.
add_test_executable(arch_shim_ev_decode_tests ${CMAKE_CURRENT_SOURCE_DIR}/EvDecode.cpp)
configure_host_test_executable(arch_shim_ev_decode_tests)
add_test(NAME arch_shim_ev_decode COMMAND arch_shim_ev_decode_tests)
set_tests_properties(arch_shim_ev_decode PROPERTIES TIMEOUT 20)
