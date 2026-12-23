if(BUILD_TESTING)
    set_tests_properties(agc_driver_queued_raw_shader PROPERTIES ENVIRONMENT "ARCHPC_NO_SHADER_CACHE=1;APS5_PIPELINED_DRAWS=8" TIMEOUT 30)
endif()
