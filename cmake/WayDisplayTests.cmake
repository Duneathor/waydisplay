# -----------------------------------------------------------------------------
# Tests
# -----------------------------------------------------------------------------

if(WAYDISPLAY_BUILD_TESTS)
    include(CTest)
    enable_testing()
    if(WAYDISPLAY_ENABLE_LOCK_TRACING)
        add_executable(waydisplay_test_lock_trace tests/performance/test_lock_trace.c)
        target_link_libraries(waydisplay_test_lock_trace PRIVATE waydisplay_common Threads::Threads)
        waydisplay_apply_common_warnings(waydisplay_test_lock_trace)
        waydisplay_trace_locks(waydisplay_test_lock_trace)
        add_test(NAME waydisplay.lock_trace COMMAND waydisplay_test_lock_trace)
        set_tests_properties(waydisplay.lock_trace PROPERTIES TIMEOUT 10 LABELS "unit;performance"
            PASS_REGULAR_EXPRESSION "name=network kind=wait n=1 try_busy=1 .*p99_ns=[0-9]+ .*site=0x[1-9a-f]")
    endif()
    if(WAYDISPLAY_INSTRUMENT_IO_URING)
        add_executable(waydisplay_test_uring_perf tests/performance/test_uring_perf.c)
        target_link_libraries(waydisplay_test_uring_perf PRIVATE waydisplay_common)
        waydisplay_apply_common_warnings(waydisplay_test_uring_perf)
        add_test(NAME waydisplay.performance_uring_counters COMMAND waydisplay_test_uring_perf)
        set_tests_properties(waydisplay.performance_uring_counters PROPERTIES LABELS "unit;performance" TIMEOUT 10)
    endif()

    if(TARGET waydisplay_perf_secure_udp)
        add_test(NAME waydisplay.performance_secure_udp COMMAND waydisplay_perf_secure_udp --benchmark-uring-smoke)
        set_tests_properties(waydisplay.performance_secure_udp PROPERTIES
            LABELS "integration;security;network;io_uring;performance" SKIP_RETURN_CODE 77 TIMEOUT 30)
    endif()

    if(TARGET waydisplay_perf_transport)
        foreach(mode udp tcp-server tcp-client)
            add_test(NAME waydisplay.performance_transport_${mode}
                COMMAND waydisplay_perf_transport --mode ${mode} --warmup 0 --duration 1 --repeats 1 --batch 8)
            set_tests_properties(waydisplay.performance_transport_${mode} PROPERTIES
                LABELS "network;io_uring;performance" SKIP_RETURN_CODE 77 TIMEOUT 20)
        endforeach()
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(NAME waydisplay.performance_transport_results
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/performance/test_transport_runner.py)
            set_tests_properties(waydisplay.performance_transport_results PROPERTIES LABELS "unit;performance" TIMEOUT 10)
        endif()
    endif()

    if(TARGET waydisplay_perf)
        add_test(NAME waydisplay.performance_framework COMMAND waydisplay_perf --self-test)
        set_tests_properties(waydisplay.performance_framework PROPERTIES
            LABELS "unit;performance" TIMEOUT 10)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(NAME waydisplay.performance_runner
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/performance/test_runner.py
                    $<TARGET_FILE:waydisplay_perf>)
            set_tests_properties(waydisplay.performance_runner PROPERTIES
                LABELS "unit;performance" TIMEOUT 20)
            add_test(NAME waydisplay.performance_live_runner
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/performance/test_live_runner.py)
            set_tests_properties(waydisplay.performance_live_runner PROPERTIES LABELS "unit;performance" TIMEOUT 20)
        endif()
    endif()

    # Wire ABI is available in all builds, without OpenSSL headers or linkage.
    add_executable(waydisplay_test_security_wire tests/security/test_wire.cpp)
    target_include_directories(waydisplay_test_security_wire PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    waydisplay_apply_common_warnings(waydisplay_test_security_wire)
    add_test(NAME waydisplay.security_wire COMMAND waydisplay_test_security_wire)
    set_tests_properties(waydisplay.security_wire PROPERTIES LABELS "unit;security;protocol" TIMEOUT 10)

    if(TARGET waydisplay_security)
        add_test(NAME waydisplay.security_provisioning
            COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/security/test_provisioning.sh $<TARGET_FILE:waydisplay_security_tool>)
        set_tests_properties(waydisplay.security_provisioning PROPERTIES LABELS "unit;security;provisioning" TIMEOUT 60)
        add_executable(waydisplay_test_security_backend tests/security/test_backend.c)
        target_link_libraries(waydisplay_test_security_backend PRIVATE waydisplay_security OpenSSL::Crypto)
        waydisplay_apply_common_warnings(waydisplay_test_security_backend)
        add_test(NAME waydisplay.security_backend COMMAND waydisplay_test_security_backend)
        set_tests_properties(waydisplay.security_backend PROPERTIES LABELS "unit;security;crypto" TIMEOUT 15)
        add_executable(waydisplay_test_security_runtime tests/security/test_runtime.c src/server/wd_net_listener.c)
        target_include_directories(waydisplay_test_security_runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_runtime PRIVATE waydisplay_security waydisplay_common OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
        waydisplay_apply_common_warnings(waydisplay_test_security_runtime)
        add_test(NAME waydisplay.security_runtime COMMAND waydisplay_test_security_runtime)

        add_executable(waydisplay_test_security_identity tests/security/test_identity.c)
        target_include_directories(waydisplay_test_security_identity PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_identity PRIVATE waydisplay_security OpenSSL::SSL OpenSSL::Crypto)
        waydisplay_apply_common_warnings(waydisplay_test_security_identity)
        add_test(NAME waydisplay.security_identity COMMAND waydisplay_test_security_identity)
        set_tests_properties(waydisplay.security_identity PROPERTIES LABELS "unit;security;crypto;tls" TIMEOUT 30)
        add_executable(waydisplay_test_security_tls tests/security/test_tls.c)
        target_include_directories(waydisplay_test_security_tls PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_tls PRIVATE waydisplay_security OpenSSL::SSL OpenSSL::Crypto)
        waydisplay_apply_common_warnings(waydisplay_test_security_tls)
        add_test(NAME waydisplay.security_tls COMMAND waydisplay_test_security_tls)
        set_tests_properties(waydisplay.security_tls PROPERTIES LABELS "unit;security;crypto;tls" TIMEOUT 30)
        add_test(NAME waydisplay.security_tls_record_ceiling COMMAND waydisplay_test_security_tls --record-ceiling)
        set_tests_properties(waydisplay.security_tls_record_ceiling PROPERTIES LABELS "security;crypto;tls;slow" TIMEOUT 120)
        add_executable(waydisplay_test_security_auth tests/security/test_auth.c)
        target_include_directories(waydisplay_test_security_auth PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_auth PRIVATE waydisplay_security OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
        waydisplay_apply_common_warnings(waydisplay_test_security_auth)
        add_test(NAME waydisplay.security_auth COMMAND waydisplay_test_security_auth)
        set_tests_properties(waydisplay.security_auth PROPERTIES LABELS "unit;security;crypto;tls" TIMEOUT 60)
        add_executable(waydisplay_test_security_binding tests/security/test_binding.c)
        target_include_directories(waydisplay_test_security_binding PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_binding PRIVATE waydisplay_security OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
        waydisplay_apply_common_warnings(waydisplay_test_security_binding)
        add_test(NAME waydisplay.security_binding COMMAND waydisplay_test_security_binding)
        set_tests_properties(waydisplay.security_binding PROPERTIES LABELS "unit;security;crypto;tls" TIMEOUT 60)
        add_executable(waydisplay_test_security_control tests/security/test_control.c)
        target_include_directories(waydisplay_test_security_control PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_control PRIVATE waydisplay_security waydisplay_common OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
        waydisplay_apply_common_warnings(waydisplay_test_security_control)
        add_test(NAME waydisplay.security_control COMMAND waydisplay_test_security_control)
        set_tests_properties(waydisplay.security_control PROPERTIES LABELS "unit;security;crypto;tls;network" TIMEOUT 60)
        # Genuine TLS, UDP loopback, replay and session-registry impairment test.
        # A separate invocation keeps its authentication rate budget isolated.
        add_test(NAME waydisplay.security_loss COMMAND waydisplay_test_security_control --loss)
        set_tests_properties(waydisplay.security_loss PROPERTIES
            LABELS "integration;security;crypto;tls;udp;network;rekey;reconnect"
            TIMEOUT 60)
        add_test(NAME waydisplay.security_transport_benchmark_smoke
            COMMAND waydisplay_test_security_control --benchmark-smoke)
        set_tests_properties(waydisplay.security_transport_benchmark_smoke PROPERTIES
            LABELS "integration;security;crypto;network;benchmark" TIMEOUT 60)
        add_test(NAME waydisplay.security_media_benchmark_smoke
            COMMAND waydisplay_test_security_control --benchmark-media-smoke)
        set_tests_properties(waydisplay.security_media_benchmark_smoke PROPERTIES
            LABELS "integration;security;network;performance" TIMEOUT 20)
        add_executable(waydisplay_test_security_replay tests/security/test_replay.c)
        target_include_directories(waydisplay_test_security_replay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_replay PRIVATE waydisplay_security)
        waydisplay_apply_common_warnings(waydisplay_test_security_replay)
        add_test(NAME waydisplay.security_replay COMMAND waydisplay_test_security_replay)
        set_tests_properties(waydisplay.security_replay PROPERTIES LABELS "unit;security;udp" TIMEOUT 60)
        add_executable(waydisplay_test_security_udp tests/security/test_udp.c)
        target_include_directories(waydisplay_test_security_udp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_udp PRIVATE waydisplay_security OpenSSL::Crypto)
        waydisplay_apply_common_warnings(waydisplay_test_security_udp)
        add_test(NAME waydisplay.security_udp COMMAND waydisplay_test_security_udp)
        set_tests_properties(waydisplay.security_udp PROPERTIES LABELS "unit;security;crypto;udp" TIMEOUT 60)
        add_executable(waydisplay_test_security_lite tests/security/test_lite.c)
        target_include_directories(waydisplay_test_security_lite PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_test_security_lite PRIVATE waydisplay_security waydisplay_common)
        waydisplay_apply_common_warnings(waydisplay_test_security_lite)
        add_test(NAME waydisplay.security_lite COMMAND waydisplay_test_security_lite)
        set_tests_properties(waydisplay.security_lite PROPERTIES LABELS "unit;security;network" TIMEOUT 30)
        add_executable(waydisplay_test_security_credentials
            tests/security/test_credentials.c)
        target_include_directories(waydisplay_test_security_credentials PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/security ${CMAKE_CURRENT_SOURCE_DIR}/tools/security)
        target_link_libraries(waydisplay_test_security_credentials PRIVATE waydisplay_security OpenSSL::Crypto)
        waydisplay_apply_common_warnings(waydisplay_test_security_credentials)
        add_test(NAME waydisplay.security_credentials COMMAND waydisplay_test_security_credentials)
        set_tests_properties(waydisplay.security_credentials PROPERTIES LABELS "unit;security;crypto" TIMEOUT 60)
        add_test(NAME waydisplay.security_aead_benchmark_smoke COMMAND waydisplay_bench_aead --self-test)
        set_tests_properties(waydisplay.security_aead_benchmark_smoke PROPERTIES LABELS "unit;security;crypto" TIMEOUT 30)
    endif()

    add_test(
        NAME waydisplay.media_regression_coverage_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_media_regression_coverage.cmake
    )
    set_tests_properties(waydisplay.media_regression_coverage_contract PROPERTIES
        LABELS "unit;cmake;video;fuzz;coverage"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.zero_copy_architecture_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_zero_copy_architecture_contract.cmake
    )
    set_tests_properties(waydisplay.zero_copy_architecture_contract PROPERTIES
        LABELS "unit;cmake;video;render;performance;ownership"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.resize_transaction_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_resize_transaction_contract.cmake
    )
    set_tests_properties(waydisplay.resize_transaction_contract PROPERTIES
        LABELS "unit;cmake;resize;server;threading"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.control_reader_ownership_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_control_reader_ownership_contract.cmake
    )
    set_tests_properties(waydisplay.control_reader_ownership_contract PROPERTIES
        LABELS "unit;cmake;network;server;ownership"
        TIMEOUT 10
    )

    if(NOT WAYDISPLAY_BUILD_FUZZERS)
        add_test(
            NAME waydisplay.cmake_build_profiles
            COMMAND ${CMAKE_COMMAND}
                -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
                -DWAYDISPLAY_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/build-profile-contract
                -DWAYDISPLAY_C_COMPILER=${CMAKE_C_COMPILER}
                -DWAYDISPLAY_CXX_COMPILER=${CMAKE_CXX_COMPILER}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_build_profiles.cmake
        )
        set_tests_properties(waydisplay.cmake_build_profiles PROPERTIES
            TIMEOUT 120
            LABELS "unit;cmake;build"
        )
    endif()

    add_test(
        NAME waydisplay.log_naming_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_log_naming_contract.cmake
    )
    set_tests_properties(waydisplay.log_naming_contract PROPERTIES
        LABELS "unit;cmake;logging;documentation"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.video_cadence_naming_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_video_cadence_contract.cmake
    )
    set_tests_properties(waydisplay.video_cadence_naming_contract PROPERTIES
        LABELS "unit;cmake;video;telemetry"
        TIMEOUT 10
    )

    # The locally packaged runtime, CMake resolver, and full-runtime CI must
    # agree on one versioned wlroots ABI. This runs even in dependency-light
    # builds, where the compositor target is intentionally disabled.
    add_test(
        NAME waydisplay.wlroots_version_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_wlroots_version_contract.cmake
    )
    set_tests_properties(waydisplay.wlroots_version_contract PROPERTIES
        LABELS "unit;cmake;wlroots;build"
        TIMEOUT 10
    )

    function(waydisplay_add_test)
        cmake_parse_arguments(WAYDISPLAY_TEST
            ""
            "NAME;TARGET;SKIP_RETURN_CODE;TIMEOUT;RESOURCE_LOCK"
            "SOURCES;LIBRARIES;INCLUDE_DIRECTORIES;COMPILE_DEFINITIONS;LABELS;CASES"
            ${ARGN}
        )

        if(WAYDISPLAY_TEST_UNPARSED_ARGUMENTS)
            message(FATAL_ERROR
                "waydisplay_add_test received unknown arguments: "
                "${WAYDISPLAY_TEST_UNPARSED_ARGUMENTS}")
        endif()
        if(NOT WAYDISPLAY_TEST_NAME)
            message(FATAL_ERROR "waydisplay_add_test requires NAME")
        endif()
        if(NOT WAYDISPLAY_TEST_TARGET)
            message(FATAL_ERROR "waydisplay_add_test requires TARGET")
        endif()
        if(NOT WAYDISPLAY_TEST_SOURCES)
            message(FATAL_ERROR
                "waydisplay_add_test(${WAYDISPLAY_TEST_NAME}) requires SOURCES")
        endif()
        if(TARGET ${WAYDISPLAY_TEST_TARGET})
            message(FATAL_ERROR
                "waydisplay_add_test target already exists: ${WAYDISPLAY_TEST_TARGET}")
        endif()

        add_executable(${WAYDISPLAY_TEST_TARGET} ${WAYDISPLAY_TEST_SOURCES})
        waydisplay_apply_common_warnings(${WAYDISPLAY_TEST_TARGET})

        if(WAYDISPLAY_TEST_INCLUDE_DIRECTORIES)
            target_include_directories(${WAYDISPLAY_TEST_TARGET} PRIVATE
                ${WAYDISPLAY_TEST_INCLUDE_DIRECTORIES})
        endif()
        if(WAYDISPLAY_TEST_LIBRARIES)
            target_link_libraries(${WAYDISPLAY_TEST_TARGET} PRIVATE
                ${WAYDISPLAY_TEST_LIBRARIES})
        endif()
        if(WAYDISPLAY_TEST_COMPILE_DEFINITIONS)
            target_compile_definitions(${WAYDISPLAY_TEST_TARGET} PRIVATE
                ${WAYDISPLAY_TEST_COMPILE_DEFINITIONS})
        endif()

        if(WAYDISPLAY_TEST_CASES)
            set(_test_names)
            foreach(_case IN LISTS WAYDISPLAY_TEST_CASES)
                set(_test_name "${WAYDISPLAY_TEST_NAME}.${_case}")
                add_test(NAME ${_test_name} COMMAND ${WAYDISPLAY_TEST_TARGET} ${_case})
                list(APPEND _test_names ${_test_name})
            endforeach()
        else()
            add_test(NAME ${WAYDISPLAY_TEST_NAME} COMMAND ${WAYDISPLAY_TEST_TARGET})
            set(_test_names ${WAYDISPLAY_TEST_NAME})
        endif()
        if(DEFINED WAYDISPLAY_TEST_TIMEOUT AND
           NOT WAYDISPLAY_TEST_TIMEOUT STREQUAL "")
            set_tests_properties(${_test_names} PROPERTIES
                TIMEOUT ${WAYDISPLAY_TEST_TIMEOUT})
        else()
            set_tests_properties(${_test_names} PROPERTIES
                TIMEOUT 10)
        endif()
        if(DEFINED WAYDISPLAY_TEST_RESOURCE_LOCK AND
           NOT WAYDISPLAY_TEST_RESOURCE_LOCK STREQUAL "")
            set_tests_properties(${_test_names} PROPERTIES
                RESOURCE_LOCK ${WAYDISPLAY_TEST_RESOURCE_LOCK})
        endif()
        if(DEFINED WAYDISPLAY_TEST_SKIP_RETURN_CODE AND
           NOT WAYDISPLAY_TEST_SKIP_RETURN_CODE STREQUAL "")
            set_tests_properties(${_test_names} PROPERTIES
                SKIP_RETURN_CODE ${WAYDISPLAY_TEST_SKIP_RETURN_CODE})
        endif()
        set(_waydisplay_test_labels ${WAYDISPLAY_TEST_LABELS})
        set(_waydisplay_has_tier FALSE)
        foreach(_waydisplay_tier IN ITEMS unit integration stress fuzz hardware)
            if(_waydisplay_tier IN_LIST _waydisplay_test_labels)
                set(_waydisplay_has_tier TRUE)
            endif()
        endforeach()
        if(NOT _waydisplay_has_tier)
            list(PREPEND _waydisplay_test_labels unit)
        endif()
        set_tests_properties(${_test_names} PROPERTIES
            LABELS "${_waydisplay_test_labels}")
        set_property(GLOBAL APPEND PROPERTY WAYDISPLAY_TEST_TARGETS
            ${WAYDISPLAY_TEST_TARGET})
    endfunction()


    waydisplay_add_test(
        NAME waydisplay.vaapi_drm_prime_diagnostic_policy
        TARGET waydisplay_test_vaapi_drm_prime_diagnostic_policy
        SOURCES tests/vaapi/test_vaapi_drm_prime_diagnostic_policy.cpp
        LABELS "unit;video;vaapi;drm-prime"
    )

    waydisplay_add_test(
        NAME waydisplay.video_gpu_capture_policy
        TARGET waydisplay_test_video_gpu_capture_policy
        SOURCES tests/video/test_video_gpu_capture_policy.c
        LIBRARIES waydisplay_common
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;server;video;vaapi;ownership"
    )

    waydisplay_add_test(
        NAME waydisplay.video_gpu_capture_runtime_policy
        TARGET waydisplay_test_video_gpu_capture_runtime_policy
        SOURCES tests/video/test_video_gpu_capture_runtime_policy.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;server;video;vaapi;recovery"
    )

    waydisplay_add_test(
        NAME waydisplay.video_output_policy
        TARGET waydisplay_test_video_output_policy
        SOURCES tests/video/test_video_output_policy.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;client;video;render"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_present_queue
        TARGET waydisplay_test_tile_present_queue
        SOURCES tests/render/test_tile_present_queue.cpp src/client/tile_present_queue.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;client;tiles;render;ownership"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_recovery_image
        TARGET waydisplay_test_tile_recovery_image
        SOURCES tests/tiles/test_tile_recovery_image.cpp
        LIBRARIES waydisplay_client_runtime
        LABELS "tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_upload_epoch
        TARGET waydisplay_test_tile_upload_epoch
        SOURCES tests/render/test_tile_upload_epoch.cpp src/client/stream_ownership.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;regression;client;tiles;render;ownership"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_bootstrap_present_component
        TARGET waydisplay_test_tile_bootstrap_present_component
        SOURCES
            tests/render/test_tile_bootstrap_present_component.cpp
            src/client/tile_present_queue.cpp
            src/client/stream_ownership.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "component;regression;client;sdl;tiles;render;ownership"
    )

    waydisplay_add_test(
        NAME waydisplay.remote_tile_present_policy
        TARGET waydisplay_test_remote_tile_present_policy
        SOURCES tests/render/test_remote_tile_present_policy.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;client;sdl;tiles;render"
    )

    waydisplay_add_test(
        NAME waydisplay.sdl_direct_tile_regression
        TARGET waydisplay_test_sdl_direct_tile_regression
        SOURCES tests/render/test_sdl_direct_tile_regression.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "regression;client;sdl;tiles;render"
    )

    waydisplay_add_test(
        NAME waydisplay.direct_tile_render_component
        TARGET waydisplay_test_direct_tile_render_component
        SOURCES tests/render/test_direct_tile_render_component.cpp src/client/tile_present_queue.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "component;client;sdl;tiles;render"
    )

    waydisplay_add_test(
        NAME waydisplay.client_video_frame_storage
        TARGET waydisplay_test_client_video_frame_storage
        SOURCES tests/video/test_client_video_frame_storage.cpp
        LIBRARIES waydisplay_common
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;client;video;ownership"
    )

    waydisplay_add_test(
        NAME waydisplay.video_encoder_frame_api
        TARGET waydisplay_test_video_encoder_frame_api
        SOURCES tests/video/test_video_encoder_frame_api.c
        LIBRARIES waydisplay_video_encoder
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;video;encoder;ownership"
    )

    waydisplay_add_test(
        NAME waydisplay.frame_storage
        TARGET waydisplay_test_frame_storage
        SOURCES tests/common/test_frame_storage.c
        LIBRARIES waydisplay_common
        LABELS "unit;video;ownership;common"
    )
    waydisplay_add_test(
        NAME waydisplay.tcp_buffer_ownership
        TARGET waydisplay_test_tcp_buffer_ownership
        SOURCES tests/network/test_tcp_buffer_ownership.cpp
        LIBRARIES waydisplay_common
        LABELS "unit;network;lifecycle;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.tcp_transport
        TARGET waydisplay_test_tcp_transport
        SOURCES tests/network/test_tcp_transport.c
        LIBRARIES waydisplay_common
        LABELS "unit;network;transport;ownership"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.tcp_connect
        TARGET waydisplay_test_tcp_connect
        SOURCES tests/network/test_tcp_connect.c
        LIBRARIES waydisplay_common
        LABELS "unit;network;transport;admission"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.connection_admission
        TARGET waydisplay_test_connection_admission
        SOURCES tests/network/test_connection_admission.c
        LIBRARIES waydisplay_server_support waydisplay_server_runtime
        LABELS "unit;network;admission;lifecycle"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.buffer_ownership
        TARGET waydisplay_test_buffer_ownership
        SOURCES tests/common/test_buffer_ownership.cpp
        LIBRARIES waydisplay_common Threads::Threads
        LABELS "unit;network;performance;threading;common"
    )

    waydisplay_add_test(
        NAME waydisplay.client_receive_stats_batch
        TARGET waydisplay_test_client_receive_stats_batch
        SOURCES tests/network/test_client_receive_stats_batch.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;client;network;telemetry;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.hevc_annexb_repair
        TARGET waydisplay_test_hevc_annexb_repair
        SOURCES tests/video/test_hevc_annexb_repair.c src/server/wd_hevc_annexb.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;video;encoder;hevc"
    )

    # Disabled STAT/DEBUG logs must reference their arguments for warnings
    # without executing their side effects. Test both C11 and C++20 users.
    waydisplay_add_test(
        NAME waydisplay.log_compiled_out
        TARGET waydisplay_test_log_compiled_out
        SOURCES tests/common/test_log_compiled_out.c tests/common/test_log_compiled_out.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;logging;build;common"
    )

    waydisplay_add_test(
        NAME waydisplay.log_runtime
        TARGET waydisplay_test_log_runtime
        SOURCES tests/common/test_log_runtime.c src/common/wd_log.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;logging;cli;common"
    )

    waydisplay_add_test(
        NAME waydisplay.xwayland_log
        TARGET waydisplay_test_xwayland_log
        SOURCES tests/compositor/test_xwayland_log.c src/server/wd_xwayland_log.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;xwayland;logging;compositor"
    )

    waydisplay_add_test(
        NAME waydisplay.xwayland_geometry
        TARGET waydisplay_test_xwayland_geometry
        SOURCES tests/compositor/test_xwayland_geometry.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;xwayland;geometry;compositor"
    )

    waydisplay_add_test(
        NAME waydisplay.xwayland_lifecycle
        TARGET waydisplay_test_xwayland_lifecycle
        SOURCES tests/compositor/test_xwayland_lifecycle.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;xwayland;lifecycle;compositor"
    )

    add_test(
        NAME waydisplay.xwayland_runtime_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_xwayland_runtime_contract.cmake
    )
    set_tests_properties(waydisplay.xwayland_runtime_contract PROPERTIES
        TIMEOUT 10
        LABELS "unit;cmake;xwayland;lifecycle;geometry"
    )

    waydisplay_add_test(
        NAME waydisplay.compositor_capture
        TARGET waydisplay_test_compositor_capture
        SOURCES tests/compositor/test_compositor_capture.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;compositor;capture;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.video_encode_pacing
        TARGET waydisplay_test_video_encode_pacing
        SOURCES tests/video/test_video_encode_pacing.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;video;av1;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.av1_tile_policy
        TARGET waydisplay_test_av1_tile_policy
        SOURCES tests/tiles/test_av1_tiles.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;video;av1;performance;tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.video_shadow_policy
        TARGET waydisplay_test_video_shadow_policy
        SOURCES tests/video/test_video_shadow_policy.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;video;tiles;recovery;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.video_capture_admission
        TARGET waydisplay_test_video_capture_admission
        SOURCES tests/video/test_video_capture_admission.c src/server/wd_frame_pacing.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;video;pacing;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.video_snapshot_admission
        TARGET waydisplay_test_video_snapshot_admission
        SOURCES tests/video/test_video_snapshot_admission.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;video;pacing;telemetry"
    )

    waydisplay_add_test(
        NAME waydisplay.video_observation
        TARGET waydisplay_test_video_observation
        SOURCES tests/video/test_video_observation.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;video;telemetry"
    )

    waydisplay_add_test(
        NAME waydisplay.video_vaapi_quality_policy
        TARGET waydisplay_test_video_vaapi_quality_policy
        SOURCES tests/vaapi/test_video_vaapi_quality_policy.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;video;quality;vaapi"
    )

    waydisplay_add_test(
        NAME waydisplay.keyboard_state
        TARGET waydisplay_test_keyboard_state
        SOURCES tests/input/test_keyboard_state.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;input;server"
    )

    if(TARGET PkgConfig::SDL3)
        waydisplay_add_test(
            NAME waydisplay.sdl_input
            TARGET waydisplay_test_sdl_input
            SOURCES tests/input/test_sdl_input.cpp src/client/sdl_input.cpp
            INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            LIBRARIES PkgConfig::SDL3
            LABELS "unit;input;client;sdl"
        )

        waydisplay_add_test(
            NAME waydisplay.sdl_direct_tile_upload_runtime
            TARGET waydisplay_test_sdl_direct_tile_upload_runtime
            SOURCES
                tests/render/test_sdl_direct_tile_upload_runtime.cpp
                src/client/sdl_direct_tile_upload.cpp
            INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client ${CMAKE_CURRENT_SOURCE_DIR}/include
            LIBRARIES waydisplay_client_runtime PkgConfig::SDL3
            SKIP_RETURN_CODE 77
            LABELS "component;client;sdl;tiles;render"
        )
    endif()

    waydisplay_add_test(
        NAME waydisplay.async_tcp_policy
        TARGET waydisplay_test_async_tcp_policy
        SOURCES tests/network/test_async_tcp_policy.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;network;threading"
    )

    waydisplay_add_test(
        NAME waydisplay.c_branch_hints
        TARGET waydisplay_test_c_branch_hints
        SOURCES tests/common/test_c_branch_hints.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;build;common"
    )

    waydisplay_add_test(
        NAME waydisplay.cpp20_branch_hints
        TARGET waydisplay_test_cpp20_branch_hints
        SOURCES tests/common/test_cpp20_branch_hints.cpp
        LABELS "unit;build;cpp20;common"
    )

    waydisplay_add_test(
        NAME waydisplay.client_config
        TARGET waydisplay_test_client_config
        SOURCES tests/client/test_client_config.cpp
        LIBRARIES waydisplay_client_config
        LABELS "client"
    )

    waydisplay_add_test(
        NAME waydisplay.client_cli
        TARGET waydisplay_test_client_cli
        SOURCES tests/client/test_client_cli.cpp
        LIBRARIES waydisplay_client_config
        LABELS "cli;client"
    )

    waydisplay_add_test(
        NAME waydisplay.client_config_matrix
        TARGET waydisplay_test_client_config_matrix
        SOURCES tests/client/test_client_config_matrix.cpp
        LIBRARIES waydisplay_client_config
        LABELS "client"
    )

    waydisplay_add_test(
        NAME waydisplay.protocol_descriptor_matrix
        TARGET waydisplay_test_protocol_descriptor_matrix
        SOURCES tests/network/test_protocol_descriptor_matrix.cpp
        LIBRARIES waydisplay_common
        LABELS "unit;protocol;network"
    )

    waydisplay_add_test(
        NAME waydisplay.video_adaptive_cadence
        TARGET waydisplay_test_video_adaptive_cadence
        SOURCES tests/video/test_video_adaptive_cadence.cpp
        LIBRARIES waydisplay_server_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;video;lifecycle"
    )

    # Dependency-light control-policy regression suite; registered with CTest
    # and buildable independently as waydisplay_test_video_control_unit.
    waydisplay_add_test(
        NAME waydisplay.video_session_modes
        TARGET waydisplay_test_video_session_modes
        SOURCES tests/video/test_video_session_modes.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "unit;lifecycle;client;server;video"
    )

    waydisplay_add_test(
        NAME waydisplay.video_control_unit
        TARGET waydisplay_test_video_control_unit
        SOURCES
            tests/video/test_video_control_unit.cpp
            src/server/wd_video_transition.c
            src/client/video_decode_queue_policy.c
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;video;control;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.video_inplace_recovery
        TARGET waydisplay_test_video_inplace_recovery
        SOURCES tests/video/test_video_inplace_recovery.cpp
        LIBRARIES waydisplay_server_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;video;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.planned_resize_resume
        TARGET waydisplay_test_planned_resize_resume
        SOURCES tests/session/test_planned_resize_resume.cpp
        LIBRARIES waydisplay_server_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;video;lifecycle;session"
    )

    waydisplay_add_test(
        NAME waydisplay.resize_video_continuity
        TARGET waydisplay_test_resize_video_continuity
        SOURCES tests/session/test_resize_video_continuity.cpp
        LIBRARIES waydisplay_client_runtime waydisplay_server_runtime
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "component;client;server;video;lifecycle;session"
    )

    waydisplay_add_test(
        NAME waydisplay.video_feedback_protocol
        TARGET waydisplay_test_video_feedback_protocol
        SOURCES tests/video/test_video_feedback_protocol.cpp
        LIBRARIES waydisplay_common
        LABELS "unit;protocol;video;network"
    )

    waydisplay_add_test(
        NAME waydisplay.video_scrub_recovery
        TARGET waydisplay_test_video_scrub_recovery
        SOURCES tests/video/test_video_scrub_recovery.cpp
        LIBRARIES waydisplay_client_runtime waydisplay_server_runtime
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "component;client;server;video;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.video_decode_overflow_recovery
        TARGET waydisplay_test_video_decode_overflow_recovery
        SOURCES tests/video/test_video_decode_overflow_recovery.cpp
        LIBRARIES waydisplay_client_runtime
        LABELS "video"
    )

    waydisplay_add_test(
        NAME waydisplay.video_keyframe_recovery
        TARGET waydisplay_test_video_keyframe_recovery
        SOURCES tests/video/test_video_keyframe_recovery.cpp
        LIBRARIES waydisplay_client_runtime
        COMPILE_DEFINITIONS
            WAYDISPLAY_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        LABELS "unit;client;video;codec;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_protocol
        TARGET waydisplay_test_tile_protocol
        SOURCES tests/tiles/test_tile_protocol.cpp
        LIBRARIES waydisplay_common
        LABELS "tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.selection_protocol
        TARGET waydisplay_test_selection_protocol
        SOURCES tests/clipboard/test_selection_protocol.cpp
        LIBRARIES waydisplay_common
        LABELS "clipboard;protocol"
    )

    waydisplay_add_test(
        NAME waydisplay.selection_sync
        TARGET waydisplay_test_selection_sync
        SOURCES tests/clipboard/test_selection_sync.cpp
        LIBRARIES waydisplay_client_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "clipboard;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.two_client_clipboard_topology
        TARGET waydisplay_test_two_client_clipboard_topology
        SOURCES
            tests/clipboard/test_two_client_clipboard_topology.cpp
            src/client/selection_sync.cpp
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "clipboard;lifecycle;multi-client;regression"
    )

    waydisplay_add_test(
        NAME waydisplay.selection_capture
        TARGET waydisplay_test_selection_capture
        SOURCES tests/clipboard/test_selection_capture.cpp
        LIBRARIES waydisplay_server_support
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "clipboard;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.selection_delivery
        TARGET waydisplay_test_selection_delivery
        SOURCES tests/clipboard/test_selection_delivery.cpp
        LIBRARIES waydisplay_server_support
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "clipboard;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.clipboard_sync_lifecycle
        TARGET waydisplay_test_clipboard_sync_lifecycle
        SOURCES tests/clipboard/test_clipboard_sync_lifecycle.cpp
        LIBRARIES waydisplay_common waydisplay_client_runtime waydisplay_server_support
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "clipboard;lifecycle;protocol"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_codec
        TARGET waydisplay_test_tile_codec
        SOURCES tests/tiles/test_tile_codec.cpp
        LIBRARIES waydisplay_common
        LABELS "tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.windows_tiles
        TARGET waydisplay_test_windows_tiles
        SOURCES tests/tiles/test_windows_tiles.cpp
        LIBRARIES waydisplay_client_config waydisplay_common
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/windows ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "client;tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_reassembly
        TARGET waydisplay_test_tile_reassembly
        SOURCES tests/tiles/test_tile_reassembly.cpp
        LIBRARIES waydisplay_client_tile_reassembly
        LABELS "tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.wan_300ms_loss_reorder
        TARGET waydisplay_test_wan_recovery
        SOURCES tests/tiles/test_wan_recovery.cpp
        LIBRARIES waydisplay_client_runtime
        LABELS "tiles;network;repair;regression"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_repair
        TARGET waydisplay_test_tile_repair
        SOURCES tests/tiles/test_tile_repair.cpp
        LIBRARIES waydisplay_client_runtime
        LABELS "tiles;client;network;repair"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_reassembly_edges
        TARGET waydisplay_test_tile_reassembly_edges
        SOURCES tests/tiles/test_tile_reassembly_edges.cpp
        LIBRARIES waydisplay_client_tile_reassembly
        LABELS "tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.readback_regions
        TARGET waydisplay_test_readback_regions
        SOURCES tests/compositor/test_readback_regions.c
        LIBRARIES waydisplay_server_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "scene;video;compositor"
    )

    waydisplay_add_test(
        NAME waydisplay.readback_pixels
        TARGET waydisplay_test_readback_pixels
        SOURCES tests/compositor/test_readback_pixels.c
        LIBRARIES waydisplay_server_runtime
        LABELS "unit;scene;server;render;compositor"
    )

    waydisplay_add_test(
        NAME waydisplay.bandwidth_plan
        TARGET waydisplay_test_bandwidth_plan
        SOURCES tests/network/test_bandwidth_plan.cpp
        LIBRARIES waydisplay_server_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;network;server;video"
    )

    waydisplay_add_test(
        NAME waydisplay.server_tile_policy
        TARGET waydisplay_test_server_tile_policy
        SOURCES tests/tiles/test_server_tile_policy.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.pixel_buffer
        TARGET waydisplay_test_pixel_buffer
        SOURCES tests/common/test_pixel_buffer.c
        LIBRARIES waydisplay_server_runtime
        LABELS "unit;server;memory;common"
    )

    waydisplay_add_test(
        NAME waydisplay.tile_work_snapshot
        TARGET waydisplay_test_tile_work_snapshot
        SOURCES tests/tiles/test_tile_work_snapshot.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "unit;server;tiles;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.client_session
        TARGET waydisplay_test_client_session
        SOURCES tests/session/test_client_session.c
        LIBRARIES waydisplay_client_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "client;lifecycle;session"
    )

    waydisplay_add_test(
        NAME waydisplay.net_run_state
        TARGET waydisplay_test_net_run_state
        SOURCES tests/network/test_net_run_state.c
        LIBRARIES Threads::Threads
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "network"
    )

    waydisplay_add_test(
        NAME waydisplay.eventfd_wakeup
        TARGET waydisplay_test_eventfd_wakeup
        SOURCES tests/common/test_eventfd_wakeup.c
        LIBRARIES waydisplay_common Threads::Threads
        LABELS "lifecycle;network;threading;common"
    )

    add_test(
        NAME waydisplay.config_tunable_contracts
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_config_tunable_contracts.cmake
    )
    set_tests_properties(waydisplay.config_tunable_contracts PROPERTIES
        TIMEOUT 10
        LABELS "unit;cmake;config"
    )

    add_test(
        NAME waydisplay.threaded_runtime_contracts
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_threaded_runtime_contracts.cmake
    )
    set_tests_properties(waydisplay.threaded_runtime_contracts PROPERTIES
        TIMEOUT 10
        LABELS "unit;cmake;lifecycle;threading"
    )

    waydisplay_add_test(
        NAME waydisplay.control_handshake_runtime
        TARGET waydisplay_test_control_handshake_runtime
        SOURCES tests/network/test_control_handshake_runtime.cpp
        LIBRARIES waydisplay_common waydisplay_server_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "component;network;protocol;server"
    )


    add_test(
        NAME waydisplay.control_handshake_wiring_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_control_handshake_wiring.cmake
    )
    set_tests_properties(waydisplay.control_handshake_wiring_contract PROPERTIES
        TIMEOUT 10
        LABELS "unit;cmake;network;protocol;server"
    )

    waydisplay_add_test(
        NAME waydisplay.net_listener
        TARGET waydisplay_test_net_listener
        SOURCES tests/network/test_net_listener.c
        LIBRARIES waydisplay_server_support
        LABELS "network"
    )

    waydisplay_add_test(
        NAME waydisplay.process_spawn
        TARGET waydisplay_test_process_spawn
        SOURCES tests/server/test_process_spawn.c
        LIBRARIES waydisplay_server_support
        LABELS "server"
    )

    waydisplay_add_test(
        NAME waydisplay.server_cli
        TARGET waydisplay_test_server_cli
        SOURCES tests/server/test_server_cli.c
        LIBRARIES waydisplay_server_support
        LABELS "server"
    )

    waydisplay_add_test(
        NAME waydisplay.dirty_region_scheduler
        TARGET waydisplay_test_dirty_region_scheduler
        SOURCES tests/server/test_dirty_region_scheduler.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "server"
    )

    waydisplay_add_test(
        NAME waydisplay.encode_dispatch
        TARGET waydisplay_test_encode_dispatch
        SOURCES tests/server/test_encode_dispatch.c
        LIBRARIES waydisplay_server_runtime Threads::Threads
        LABELS "unit;server;tiles;threading;performance"
    )
    set_tests_properties(waydisplay.encode_dispatch PROPERTIES TIMEOUT 30)

    waydisplay_add_test(
        NAME waydisplay.encode_completion_queue
        TARGET waydisplay_test_encode_completion_queue
        SOURCES tests/server/test_encode_completion_queue.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "unit;server;tiles;threading;performance"
    )

    waydisplay_add_test(
        NAME waydisplay.frame_pacing
        TARGET waydisplay_test_frame_pacing
        SOURCES tests/server/test_frame_pacing.c
        LIBRARIES waydisplay_server_runtime waydisplay_common
        LABELS "server"
    )

    waydisplay_add_test(
        NAME waydisplay.recovery_policy_edges
        TARGET waydisplay_test_recovery_policy_edges
        SOURCES tests/tiles/test_recovery_policy_edges.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "tiles"
    )

    add_test(
        NAME waydisplay.tile_owned_transport_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_tile_owned_transport_contract.cmake
    )
    set_tests_properties(waydisplay.tile_owned_transport_contract PROPERTIES
        LABELS "unit;cmake;tiles;network;performance;ownership"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.video_owned_transport_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_video_owned_transport_contract.cmake
    )
    set_tests_properties(waydisplay.video_owned_transport_contract PROPERTIES
        LABELS "unit;cmake;video;performance;ownership"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.io_uring_5_14_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_io_uring_5_14_contract.cmake
    )
    set_tests_properties(waydisplay.io_uring_5_14_contract PROPERTIES
        LABELS "unit;cmake;io_uring"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.socket_pin
        TARGET waydisplay_test_socket_pin
        SOURCES tests/network/test_socket_pin.c
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;network;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.session_boundary_concurrency
        TARGET waydisplay_test_session_boundary_concurrency
        SOURCES tests/session/test_session_boundary_concurrency.cpp
        LIBRARIES waydisplay_client_runtime waydisplay_server_runtime Threads::Threads
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "integration;lifecycle;network;threading;client;server;session"
        TIMEOUT 30
    )

    waydisplay_add_test(
        NAME waydisplay.async_udp_accounting
        TARGET waydisplay_test_async_udp_accounting
        SOURCES tests/network/test_async_udp_accounting.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "network"
    )

    waydisplay_add_test(
        NAME waydisplay.secure_tcp_queues
        TARGET waydisplay_test_secure_tcp_queues
        SOURCES tests/network/test_secure_tcp_queues.cpp src/server/wd_async_tcp.c src/client/client_async_tcp.cpp
        LIBRARIES waydisplay_common PkgConfig::LIBURING Threads::Threads
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;security;network;ownership;input"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.async_tcp_owned_payload
        TARGET waydisplay_test_async_tcp_owned_payload
        SOURCES
            tests/network/test_async_tcp_owned_payload.c
            src/server/wd_async_tcp.c
        LIBRARIES
            waydisplay_common
            PkgConfig::LIBURING
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        SKIP_RETURN_CODE 77
        LABELS "unit;network;io_uring;ownership"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.async_udp_owned_payload
        TARGET waydisplay_test_async_udp_owned_payload
        SOURCES
            tests/network/test_async_udp_owned_payload.c
            src/server/wd_async_udp.c
            src/server/wd_async_udp_accounting.c
        LIBRARIES
            waydisplay_common
            PkgConfig::LIBURING
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        SKIP_RETURN_CODE 77
        LABELS "unit;network;io_uring;ownership"
        TIMEOUT 10
    )
    target_link_options(waydisplay_test_async_udp_owned_payload PRIVATE -Wl,--wrap=io_uring_queue_init -Wl,--wrap=sendmsg -Wl,--wrap=sendmmsg)

    waydisplay_add_test(
        NAME waydisplay.async_sender_shutdown
        TARGET waydisplay_test_async_sender_shutdown
        SOURCES
            tests/network/test_async_sender_shutdown.c
            src/server/wd_async_tcp.c
            src/server/wd_async_udp.c
            src/server/wd_async_udp_accounting.c
        LIBRARIES
            waydisplay_common
            PkgConfig::LIBURING
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        COMPILE_DEFINITIONS
            WD_ASYNC_TCP_DRAIN_LIMIT=0
            WD_ASYNC_UDP_DRAIN_LIMIT=0
        SKIP_RETURN_CODE 77
        LABELS "network;lifecycle;io_uring"
    )


    waydisplay_add_test(
        NAME waydisplay.udp_receive
        TARGET waydisplay_test_udp_receive
        SOURCES tests/network/test_udp_receive.cpp src/client/client_async_udp.cpp
        LIBRARIES waydisplay_common
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "integration;network;io_uring;client"
    )

    waydisplay_add_test(
        NAME waydisplay.udp_receive_fallback
        TARGET waydisplay_test_udp_receive_fallback
        SOURCES tests/network/test_udp_receive_fallback.cpp src/client/client_async_udp.cpp
        LIBRARIES waydisplay_common
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "network;io_uring;client"
    )
    # Keep the linker-only wrapper visible during GCC link-time optimization.
    add_test(NAME waydisplay.tcp_video_zc_loopback COMMAND waydisplay_test_async_tcp_owned_payload)
    set_tests_properties(waydisplay.tcp_video_zc_loopback PROPERTIES
        ENVIRONMENT "WAYDISPLAY_TEST_TCP_LOOPBACK=1;WAYDISPLAY_VIDEO_SEND_ZC=1"
        LABELS "unit;network;io_uring;ownership" SKIP_RETURN_CODE 77 TIMEOUT 15)
    foreach(_rx batch multi defer)
        add_test(NAME waydisplay.udp_receive_${_rx} COMMAND waydisplay_test_udp_receive)
        set_tests_properties(waydisplay.udp_receive_${_rx} PROPERTIES ENVIRONMENT "WAYDISPLAY_UDP_RX=${_rx}" TIMEOUT 15)
    endforeach()
    target_link_options(waydisplay_test_udp_receive_fallback PRIVATE
        -Wl,--wrap=io_uring_queue_init -Wl,--undefined=__wrap_io_uring_queue_init)

    waydisplay_add_test(
        NAME waydisplay.client_async_sender_shutdown
        TARGET waydisplay_test_client_async_sender_shutdown
        SOURCES
            tests/network/test_client_async_sender_shutdown.cpp
            src/client/client_async_tcp.cpp
        LIBRARIES
            waydisplay_common
            PkgConfig::LIBURING
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        COMPILE_DEFINITIONS
            WD_CLIENT_ASYNC_TCP_DRAIN_LIMIT=0
        SKIP_RETURN_CODE 77
        LABELS "network;lifecycle;io_uring;client"
    )

    waydisplay_add_test(
        NAME waydisplay.client_async_sender_shutdown_default
        TARGET waydisplay_test_client_async_sender_shutdown_default
        SOURCES
            tests/network/test_client_async_sender_shutdown.cpp
            src/client/client_async_tcp.cpp
        LIBRARIES
            waydisplay_common
            PkgConfig::LIBURING
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        SKIP_RETURN_CODE 77
        LABELS "network;lifecycle;io_uring;client;default-drain"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.audio_ring
        TARGET waydisplay_test_audio_ring
        SOURCES tests/audio/test_audio_ring.cpp
        LIBRARIES waydisplay_server_runtime Threads::Threads
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "unit;audio;threading"
    )

    waydisplay_add_test(
        NAME waydisplay.audio_transport
        TARGET waydisplay_test_audio_transport
        SOURCES tests/audio/test_audio_transport.cpp
        LIBRARIES waydisplay_server_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "audio"
    )

    waydisplay_add_test(
        NAME waydisplay.audio_transition_stress
        TARGET waydisplay_test_audio_transition_stress
        SOURCES tests/audio/test_audio_transition_stress.cpp
        TIMEOUT 60
        LIBRARIES
            waydisplay_server_runtime
            waydisplay_client_runtime
            waydisplay_common
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "audio"
    )

    waydisplay_add_test(
        NAME waydisplay.audio_startup_state
        TARGET waydisplay_test_audio_startup_state
        SOURCES tests/audio/test_audio_startup_state.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;audio;video;client"
    )

    waydisplay_add_test(
        NAME waydisplay.audio_startup_integration
        TARGET waydisplay_test_audio_startup_integration
        SOURCES tests/audio/test_audio_startup_integration.cpp
        LIBRARIES waydisplay_client_runtime waydisplay_server_runtime
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "component;audio;video;client;server;lifecycle"
    )


    if(TARGET PkgConfig::SDL3 AND WAYDISPLAY_HAVE_OPUS_AUDIO)
        waydisplay_add_test(
            NAME waydisplay.audio_playback_runtime
            TARGET waydisplay_test_audio_playback_runtime
            SOURCES tests/audio/test_audio_playback_runtime.cpp src/client/audio_playback.cpp
            LIBRARIES waydisplay_client_runtime waydisplay_common PkgConfig::SDL3 PkgConfig::OPUS_AUDIO
            INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client ${CMAKE_CURRENT_SOURCE_DIR}/include
            COMPILE_DEFINITIONS WAYDISPLAY_HAVE_OPUS_AUDIO=1
            SKIP_RETURN_CODE 77
            LABELS "component;audio;client;sdl;opus;lifecycle"
            TIMEOUT 10
        )
    endif()

    waydisplay_add_test(
        NAME waydisplay.audio_playback_clock
        TARGET waydisplay_test_audio_playback_clock
        SOURCES tests/audio/test_audio_playback_clock.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;audio;client"
    )

    waydisplay_add_test(
        NAME waydisplay.audio_video_sync
        TARGET waydisplay_test_audio_video_sync
        SOURCES tests/audio/test_audio_video_sync.cpp
        LIBRARIES waydisplay_client_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "audio"
    )

    waydisplay_add_test(
        NAME waydisplay.audio_routing
        TARGET waydisplay_test_audio_routing
        SOURCES
            tests/audio/test_audio_routing.cpp
            src/server/wd_audio_routing.c
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "audio"
    )

    waydisplay_add_test(
        NAME waydisplay.scene_policy
        TARGET waydisplay_test_scene_policy
        SOURCES tests/compositor/test_scene_policy.cpp
        LIBRARIES waydisplay_server_runtime
        LABELS "compositor"
    )

    if(TARGET waydisplay_server_wlroots)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(
                NAME waydisplay.xdg_configure_guards
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/compositor/test_xdg_configure_guard.py
            )
            set_tests_properties(waydisplay.xdg_configure_guards PROPERTIES LABELS "wayland;wlroots;xdg;regression;compositor")
        endif()
        if(WAYDISPLAY_HAVE_PIPEWIRE_AUDIO_CAPTURE)
            pkg_check_modules(TEST_DBUS QUIET IMPORTED_TARGET dbus-1)
            find_program(DBUS_RUN_SESSION dbus-run-session)
            if(TARGET PkgConfig::TEST_DBUS AND DBUS_RUN_SESSION)
                add_executable(waydisplay_test_audio_dbus_shutdown
                    tests/audio/test_audio_dbus_shutdown.c src/server/wd_audio_capture.c)
                waydisplay_apply_common_warnings(waydisplay_test_audio_dbus_shutdown)
                target_include_directories(waydisplay_test_audio_dbus_shutdown PRIVATE src/server)
                target_compile_definitions(waydisplay_test_audio_dbus_shutdown PRIVATE WAYDISPLAY_HAVE_PIPEWIRE_AUDIO_CAPTURE=1)
                target_link_libraries(waydisplay_test_audio_dbus_shutdown PRIVATE waydisplay_common
                    PkgConfig::PIPEWIRE_AUDIO PkgConfig::TEST_DBUS Threads::Threads ${CMAKE_DL_LIBS})
                add_test(NAME waydisplay.audio_dbus_shutdown
                    COMMAND "${DBUS_RUN_SESSION}" -- $<TARGET_FILE:waydisplay_test_audio_dbus_shutdown>)
                set_tests_properties(waydisplay.audio_dbus_shutdown PROPERTIES
                    ENVIRONMENT "PIPEWIRE_RUNTIME_DIR=${CMAKE_CURRENT_BINARY_DIR}/missing-waydisplay-runtime;PIPEWIRE_REMOTE=waydisplay-missing"
                    LABELS "audio;lifecycle;regression" TIMEOUT 15)
                set_property(GLOBAL APPEND PROPERTY WAYDISPLAY_TEST_TARGETS waydisplay_test_audio_dbus_shutdown)
            endif()
        endif()
        if(WAYDISPLAY_HAVE_PIPEWIRE_AUDIO_CAPTURE AND WAYDISPLAY_HAVE_OPUS_AUDIO AND NOT WAYDISPLAY_LOG_LEVEL STREQUAL "OFF")
            add_test(
                NAME waydisplay.server_startup_shutdown
                COMMAND ${CMAKE_COMMAND} "-DSERVER=$<TARGET_FILE:waydisplay_server_wlroots>"
                        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_server_startup_shutdown.cmake
            )
            set_tests_properties(waydisplay.server_startup_shutdown PROPERTIES
                LABELS "audio;wlroots;lifecycle;regression"
                TIMEOUT 20
            )
        endif()
        waydisplay_add_test(
            NAME waydisplay.wlroots_scene_graph
            TARGET waydisplay_test_wlroots_scene_graph
            SOURCES
                tests/compositor/test_wlroots_scene_graph.c
                src/server/wd_scene_graph.c
            LIBRARIES waydisplay_wlroots_dependencies
            LABELS "wayland;wlroots;scene;compositor"
            TIMEOUT 30
        )

        waydisplay_add_test(
            NAME waydisplay.retained_capture
            TARGET waydisplay_test_retained_capture
            SOURCES tests/compositor/test_retained_capture.c src/server/wd_gpu_capture.c
            LIBRARIES waydisplay_wlroots_dependencies waydisplay_server_runtime
            LABELS "wayland;wlroots;readback;lifecycle;compositor"
            TIMEOUT 10
        )

        waydisplay_add_test(
            NAME waydisplay.wlroots_scene_lifecycle
            TARGET waydisplay_test_wlroots_scene_lifecycle
            SOURCES tests/compositor/test_wlroots_scene_lifecycle.c
            LIBRARIES waydisplay_wlroots_dependencies
            LABELS "wayland;wlroots;scene;lifecycle;compositor"
            TIMEOUT 30
        )
    endif()

    set(_waydisplay_expect_wlroots_tests FALSE)
    if(TARGET waydisplay_server_wlroots)
        set(_waydisplay_expect_wlroots_tests TRUE)
    endif()
    add_test(
        NAME waydisplay.wlroots_scene_test_gating
        COMMAND ${CMAKE_COMMAND}
            "-DWAYDISPLAY_CTEST_COMMAND=${CMAKE_CTEST_COMMAND}"
            "-DWAYDISPLAY_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DWAYDISPLAY_TEST_CONFIG=$<CONFIG>"
            -DWAYDISPLAY_EXPECT_WLROOTS_TESTS=${_waydisplay_expect_wlroots_tests}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_wlroots_scene_test_gating.cmake
    )
    set_tests_properties(waydisplay.wlroots_scene_test_gating PROPERTIES
        LABELS "unit;wayland;wlroots;cmake"
        TIMEOUT 10
    )

    waydisplay_add_test(
        NAME waydisplay.transition_integrity
        TARGET waydisplay_test_transition_integrity
        SOURCES tests/session/test_transition_integrity.cpp
        LIBRARIES
            waydisplay_server_runtime
            waydisplay_client_runtime
        LABELS "session"
    )

    waydisplay_add_test(
        NAME waydisplay.client_runtime_linkage
        TARGET waydisplay_test_client_runtime_linkage
        SOURCES tests/client/test_client_runtime_linkage.cpp
        LIBRARIES waydisplay_client_runtime
        LABELS "client;linkage;lifecycle"
    )

    waydisplay_add_test(
        NAME waydisplay.video_decoder_conversion
        TARGET waydisplay_test_video_decoder_conversion
        SOURCES tests/video/test_video_decoder_conversion.cpp
        LIBRARIES waydisplay_common
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        LABELS "unit;client;video;codec"
    )

    waydisplay_add_test(
        NAME waydisplay.video_plane_copy
        TARGET waydisplay_test_video_plane_copy
        SOURCES tests/video/test_video_plane_copy.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;client;video;codec"
    )

    waydisplay_add_test(
        NAME waydisplay.video_presentation_geometry
        TARGET waydisplay_test_video_presentation_geometry
        SOURCES tests/video/test_video_presentation_geometry.cpp
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;client;video;render"
    )

    waydisplay_add_test(
        NAME waydisplay.render_planning
        TARGET waydisplay_test_render_planning
        SOURCES tests/render/test_render_planning.cpp
        LIBRARIES waydisplay_client_runtime
        LABELS "render"
    )

    waydisplay_add_test(
        NAME waydisplay.loopback_runtime
        TARGET waydisplay_test_loopback_runtime
        SOURCES tests/session/test_loopback_runtime.cpp
        TIMEOUT 60
        LIBRARIES waydisplay_client_tile_reassembly
        LABELS "session"
    )

    waydisplay_add_test(
        NAME waydisplay.protocol_fuzz
        TARGET waydisplay_test_protocol_fuzz
        SOURCES tests/tiles/test_protocol_fuzz.cpp
        TIMEOUT 60
        LIBRARIES waydisplay_client_tile_reassembly
        LABELS "tiles"
    )

    waydisplay_add_test(
        NAME waydisplay.mixed_mode_soak
        TARGET waydisplay_test_mixed_mode_soak
        SOURCES tests/session/test_mixed_mode_soak.cpp
        LIBRARIES waydisplay_client_runtime waydisplay_server_runtime
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "component;soak;lifecycle;client;server;video;session"
        TIMEOUT 30
    )

    waydisplay_add_test(
        NAME waydisplay.stream_lifecycle_scenarios
        TARGET waydisplay_test_stream_lifecycle_scenarios
        SOURCES tests/session/test_stream_lifecycle_scenarios.cpp
        LIBRARIES waydisplay_client_runtime waydisplay_server_runtime
        INCLUDE_DIRECTORIES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/client
            ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        LABELS "component;lifecycle;client;server;video;session"
    )

    waydisplay_add_test(
        NAME waydisplay.reconnect_render_lifecycle
        TARGET waydisplay_test_reconnect_render_lifecycle
        SOURCES tests/session/test_reconnect_render_lifecycle.cpp
        TIMEOUT 60
        LIBRARIES
            waydisplay_client_runtime
            waydisplay_server_runtime
        LABELS "session"
    )

    waydisplay_add_test(
        NAME waydisplay.video_packet_validation
        TARGET waydisplay_test_video_packet_validation
        SOURCES tests/video/test_video_packet_validation.cpp
        LIBRARIES waydisplay_client_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "unit;client;video;protocol"
    )

    waydisplay_add_test(
        NAME waydisplay.video_present_queue
        TARGET waydisplay_test_video_present_queue
        SOURCES tests/video/test_video_present_queue.cpp
        LIBRARIES waydisplay_client_runtime
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "video"
    )

    waydisplay_add_test(
        NAME waydisplay.render_decisions
        TARGET waydisplay_test_render_decisions
        SOURCES tests/render/test_render_decisions.cpp
        LIBRARIES
            waydisplay_client_runtime
            Threads::Threads
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/client
        LABELS "render"
    )

    waydisplay_add_test(
        NAME waydisplay.transition_stress
        TARGET waydisplay_test_transition_stress
        SOURCES tests/session/test_transition_stress.cpp
        TIMEOUT 60
        LIBRARIES
            waydisplay_client_config
            waydisplay_client_runtime
            waydisplay_server_runtime
        LABELS "session"
    )

    if(WAYDISPLAY_HAVE_H265_SERVER_ENCODER OR WAYDISPLAY_HAVE_H264_SERVER_ENCODER OR WAYDISPLAY_HAVE_AV1_SERVER_ENCODER)
        # GNU ld rewrites calls after LTO. Keep each test wrapper reachable
        # even when the compiler sees no direct calls to __wrap_<symbol>.
        function(waydisplay_wrap_encoder_test target)
            foreach(symbol IN LISTS ARGN)
                target_link_options(${target} PRIVATE
                    "LINKER:--wrap=${symbol}" "LINKER:--undefined=__wrap_${symbol}")
            endforeach()
        endfunction()

        if(TARGET PkgConfig::NVENC_PRIME AND WAYDISPLAY_HAVE_H264_SERVER_ENCODER)
            waydisplay_add_test(
                NAME waydisplay.nvenc_recovery
                TARGET waydisplay_test_nvenc_recovery
                SOURCES tests/video/test_nvenc_recovery.c
                LIBRARIES waydisplay_video_encoder
                COMPILE_DEFINITIONS WAYDISPLAY_TEST_VAAPI_VPP=$<BOOL:${WAYDISPLAY_HAVE_VAAPI_SERVER_VPP}>
                LABELS "video;encoder;nvenc;regression"
                SKIP_RETURN_CODE 77
                TIMEOUT 30
            )
            waydisplay_wrap_encoder_test(waydisplay_test_nvenc_recovery
                dlopen av_hwdevice_ctx_create avcodec_open2 avcodec_send_frame avcodec_receive_packet
                wd_nvenc_prime_create wd_nvenc_prime_frames wd_nvenc_prime_convert wd_nvenc_prime_destroy)
        endif()
        if(TARGET PkgConfig::NVENC_PRIME)
            waydisplay_add_test(
                NAME waydisplay.nvenc_prime_color
                TARGET waydisplay_test_nvenc_prime
                SOURCES tests/video/test_nvenc_prime.c
                LIBRARIES waydisplay_video_encoder PkgConfig::NVENC_PRIME
                SKIP_RETURN_CODE 77
                RESOURCE_LOCK nvenc
                LABELS "hardware;nvenc;video;drm-prime"
                TIMEOUT 30
            )
        endif()
        waydisplay_add_test(
            NAME waydisplay.video_encoder_fallback
            TARGET waydisplay_test_video_encoder_fallback
            SOURCES tests/video/test_video_encoder_fallback.c
            LIBRARIES waydisplay_video_encoder
            LABELS "video;codec;encoder;regression"
            TIMEOUT 30
        )
        waydisplay_wrap_encoder_test(waydisplay_test_video_encoder_fallback dlopen av_hwdevice_ctx_create)
        waydisplay_add_test(
            NAME waydisplay.video_encoder
            CASES h264 hevc av1
            TARGET waydisplay_test_video_encoder
            SOURCES tests/video/test_video_encoder.cpp
            LIBRARIES waydisplay_video_encoder
            COMPILE_DEFINITIONS
                WAYDISPLAY_TEST_HAVE_H265_ENCODER=$<BOOL:${WAYDISPLAY_HAVE_H265_SERVER_ENCODER}>
                WAYDISPLAY_TEST_HAVE_H264_ENCODER=$<BOOL:${WAYDISPLAY_HAVE_H264_SERVER_ENCODER}>
                WAYDISPLAY_TEST_HAVE_AV1_ENCODER=$<BOOL:${WAYDISPLAY_HAVE_AV1_SERVER_ENCODER}>
            SKIP_RETURN_CODE 77
            LABELS "video;codec;encoder"
            TIMEOUT 30
        )
    endif()

    if(WAYDISPLAY_HAVE_H265_CLIENT_DECODER OR WAYDISPLAY_HAVE_H264_CLIENT_DECODER OR WAYDISPLAY_HAVE_AV1_CLIENT_DECODER)
        waydisplay_add_test(
            NAME waydisplay.windows_video
            TARGET waydisplay_test_windows_video
            SOURCES tests/video/test_windows_video.cpp
            LIBRARIES waydisplay_client_runtime PkgConfig::FFMPEG_VIDEO_DECODER Threads::Threads
            INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/src/windows
            COMPILE_DEFINITIONS WAYDISPLAY_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
            SKIP_RETURN_CODE 77
            LABELS "video;codec;decoder;windows"
            TIMEOUT 30
        )
        waydisplay_add_test(
            NAME waydisplay.video_decoder
            TARGET waydisplay_test_video_decoder
            SOURCES tests/video/test_video_decoder.cpp
            LIBRARIES waydisplay_video_decoder
            COMPILE_DEFINITIONS
                WAYDISPLAY_TEST_HAVE_H265_DECODER=$<BOOL:${WAYDISPLAY_HAVE_H265_CLIENT_DECODER}>
                WAYDISPLAY_TEST_HAVE_H264_DECODER=$<BOOL:${WAYDISPLAY_HAVE_H264_CLIENT_DECODER}>
                WAYDISPLAY_TEST_HAVE_AV1_DECODER=$<BOOL:${WAYDISPLAY_HAVE_AV1_CLIENT_DECODER}>
                WAYDISPLAY_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
            SKIP_RETURN_CODE 77
            LABELS "video;codec;decoder"
            TIMEOUT 30
        )
        add_test(NAME waydisplay.video_decoder_discovery COMMAND waydisplay_test_video_decoder --discover)
        set_tests_properties(waydisplay.video_decoder_discovery PROPERTIES LABELS "hardware;video;codec" TIMEOUT 30)
    endif()

    if(WAYDISPLAY_HAVE_H265_SERVER_ENCODER OR WAYDISPLAY_HAVE_H264_SERVER_ENCODER OR WAYDISPLAY_HAVE_AV1_SERVER_ENCODER)
        waydisplay_add_test(
            NAME waydisplay.video_encoder_vaapi
            TARGET waydisplay_test_video_encoder_vaapi
            SOURCES tests/vaapi/test_video_encoder_vaapi.cpp
            LIBRARIES waydisplay_video_encoder
            SKIP_RETURN_CODE 77
            LABELS "video;codec;encoder;hardware;vaapi"
            TIMEOUT 30
            RESOURCE_LOCK waydisplay_gpu
        )
    endif()

    if(WAYDISPLAY_HAVE_VAAPI_SERVER_VPP AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        pkg_check_modules(WAYDISPLAY_TEST_GBM QUIET IMPORTED_TARGET gbm)
        pkg_check_modules(WAYDISPLAY_TEST_VA_DRM QUIET IMPORTED_TARGET libva-drm)
        if(WAYDISPLAY_TEST_GBM_FOUND)
            if(WAYDISPLAY_TEST_VA_DRM_FOUND)
                waydisplay_add_test(
                    NAME waydisplay.vaapi_drm_prime_import
                    TARGET waydisplay_test_vaapi_drm_prime_import
                    SOURCES tests/vaapi/test_vaapi_drm_prime_import.cpp
                    LIBRARIES
                        PkgConfig::WAYDISPLAY_TEST_GBM
                        PkgConfig::WAYDISPLAY_TEST_VA_DRM
                        PkgConfig::LIBDRM_VIDEO_ENCODER
                    SKIP_RETURN_CODE 77
                    LABELS "diagnostic;video;hardware;vaapi;drm-prime"
                    TIMEOUT 30
                    RESOURCE_LOCK waydisplay_gpu
                )

                waydisplay_add_test(
                    NAME waydisplay.vaapi_drm_prime_vpp
                    TARGET waydisplay_test_vaapi_drm_prime_vpp
                    SOURCES tests/vaapi/test_vaapi_drm_prime_vpp.cpp
                    LIBRARIES
                        PkgConfig::WAYDISPLAY_TEST_GBM
                        PkgConfig::WAYDISPLAY_TEST_VA_DRM
                        PkgConfig::LIBDRM_VIDEO_ENCODER
                    SKIP_RETURN_CODE 77
                    LABELS "diagnostic;video;hardware;vaapi;drm-prime;vpp"
                    TIMEOUT 30
                    RESOURCE_LOCK waydisplay_gpu
                )
            endif()

            waydisplay_add_test(
                NAME waydisplay.video_encoder_drm_prime_same_device_vaapi
                TARGET waydisplay_test_video_encoder_drm_prime_same_device_vaapi
                SOURCES tests/vaapi/test_video_encoder_drm_prime_same_device_vaapi.cpp
                LIBRARIES
                    waydisplay_video_encoder
                    PkgConfig::WAYDISPLAY_TEST_GBM
                SKIP_RETURN_CODE 77
                LABELS "diagnostic;integration;video;codec;encoder;hardware;vaapi;drm-prime"
                TIMEOUT 30
                RESOURCE_LOCK waydisplay_gpu
            )

            waydisplay_add_test(
                NAME waydisplay.video_encoder_drm_prime_vaapi
                TARGET waydisplay_test_video_encoder_drm_prime_vaapi
                SOURCES tests/vaapi/test_video_encoder_drm_prime_vaapi.cpp
                LIBRARIES
                    waydisplay_video_encoder
                    PkgConfig::WAYDISPLAY_TEST_GBM
                SKIP_RETURN_CODE 77
                LABELS "integration;video;codec;encoder;hardware;vaapi;drm-prime"
                TIMEOUT 30
                RESOURCE_LOCK waydisplay_gpu
            )
        endif()
    endif()

    if(WAYDISPLAY_HAVE_H265_SERVER_ENCODER AND WAYDISPLAY_HAVE_H265_CLIENT_DECODER)
        waydisplay_add_test(
            NAME waydisplay.video_hevc_vaapi_roundtrip
            TARGET waydisplay_test_video_hevc_vaapi_roundtrip
            SOURCES tests/vaapi/test_video_hevc_vaapi_roundtrip.cpp
            LIBRARIES
                waydisplay_video_encoder
                waydisplay_video_decoder
            INCLUDE_DIRECTORIES
                ${CMAKE_CURRENT_SOURCE_DIR}/src/client
                ${CMAKE_CURRENT_SOURCE_DIR}/src/server
            SKIP_RETURN_CODE 77
            LABELS "integration;video;codec;encoder;hevc;roundtrip;hardware;vaapi"
            TIMEOUT 30
            RESOURCE_LOCK waydisplay_gpu
        )
    endif()

    if(WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER AND
       (WAYDISPLAY_HAVE_H265_CLIENT_DECODER OR WAYDISPLAY_HAVE_H264_CLIENT_DECODER OR WAYDISPLAY_HAVE_AV1_CLIENT_DECODER))
        waydisplay_add_test(
            NAME waydisplay.video_decoder_vaapi
            TARGET waydisplay_test_video_decoder_vaapi
            SOURCES tests/vaapi/test_video_decoder_vaapi.cpp
            LIBRARIES waydisplay_video_decoder
            COMPILE_DEFINITIONS
                WAYDISPLAY_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
            SKIP_RETURN_CODE 77
            LABELS "video;codec;decoder;hardware;vaapi"
            TIMEOUT 30
            RESOURCE_LOCK waydisplay_gpu
        )
    endif()

    if((WAYDISPLAY_HAVE_H265_SERVER_ENCODER OR WAYDISPLAY_HAVE_H264_SERVER_ENCODER OR WAYDISPLAY_HAVE_AV1_SERVER_ENCODER) AND
       (WAYDISPLAY_HAVE_H265_CLIENT_DECODER OR WAYDISPLAY_HAVE_H264_CLIENT_DECODER OR WAYDISPLAY_HAVE_AV1_CLIENT_DECODER))
        waydisplay_add_test(
            NAME waydisplay.video_resize_roundtrip
            TARGET waydisplay_test_video_resize_roundtrip
            SOURCES tests/video/test_video_resize_roundtrip.cpp
            LIBRARIES
                waydisplay_video_encoder
                waydisplay_video_decoder
                waydisplay_client_runtime
            SKIP_RETURN_CODE 77
            LABELS "integration;video;codec;roundtrip;resize"
            TIMEOUT 60
        )

        get_target_property(_waydisplay_video_resize_links
            waydisplay_test_video_resize_roundtrip LINK_LIBRARIES)
        if(NOT "waydisplay_client_runtime" IN_LIST _waydisplay_video_resize_links)
            message(FATAL_ERROR
                "waydisplay_test_video_resize_roundtrip must link "
                "waydisplay_client_runtime for video packet validation")
        endif()

        waydisplay_add_test(
            NAME waydisplay.video_nvenc_roundtrip
            CASES h264 hevc av1
            TARGET waydisplay_test_video_nvenc_roundtrip
            SOURCES tests/video/test_video_codec_roundtrip.cpp
            LIBRARIES waydisplay_video_encoder waydisplay_video_decoder waydisplay_client_runtime
            COMPILE_DEFINITIONS WAYDISPLAY_TEST_NVENC=1
            SKIP_RETURN_CODE 77
            RESOURCE_LOCK nvenc
            LABELS "hardware;video;nvenc;roundtrip"
            TIMEOUT 45
        )

        waydisplay_add_test(
            NAME waydisplay.video_codec_roundtrip
            CASES h264 hevc av1
            TARGET waydisplay_test_video_codec_roundtrip
            SOURCES tests/video/test_video_codec_roundtrip.cpp
            LIBRARIES
                waydisplay_video_encoder
                waydisplay_video_decoder
                waydisplay_client_runtime
            SKIP_RETURN_CODE 77
            LABELS "video;codec;roundtrip"
            TIMEOUT 30
        )
    endif()

    foreach(_waydisplay_codec_test IN ITEMS
            video_encoder
            video_decoder
            video_encoder_vaapi
            video_decoder_vaapi
            video_resize_roundtrip
            video_codec_roundtrip)
        if(TARGET waydisplay_test_${_waydisplay_codec_test})
            set(_waydisplay_expect_${_waydisplay_codec_test} TRUE)
        else()
            set(_waydisplay_expect_${_waydisplay_codec_test} FALSE)
        endif()
    endforeach()
    add_test(
        NAME waydisplay.codec_test_gating
        COMMAND ${CMAKE_COMMAND}
            "-DWAYDISPLAY_CTEST_COMMAND=${CMAKE_CTEST_COMMAND}"
            "-DWAYDISPLAY_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DWAYDISPLAY_TEST_CONFIG=$<CONFIG>"
            -DWAYDISPLAY_EXPECT_VIDEO_ENCODER=${_waydisplay_expect_video_encoder}
            -DWAYDISPLAY_EXPECT_VIDEO_DECODER=${_waydisplay_expect_video_decoder}
            -DWAYDISPLAY_EXPECT_VIDEO_ENCODER_VAAPI=${_waydisplay_expect_video_encoder_vaapi}
            -DWAYDISPLAY_EXPECT_VIDEO_DECODER_VAAPI=${_waydisplay_expect_video_decoder_vaapi}
            -DWAYDISPLAY_EXPECT_VIDEO_RESIZE_ROUNDTRIP=${_waydisplay_expect_video_resize_roundtrip}
            -DWAYDISPLAY_EXPECT_VIDEO_CODEC_ROUNDTRIP=${_waydisplay_expect_video_codec_roundtrip}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_codec_test_gating.cmake
    )
    set_tests_properties(waydisplay.codec_test_gating PROPERTIES
        LABELS "unit;video;codec;cmake"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.runtime_target_gating
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_CLIENT_TARGET_EXISTS=$<BOOL:$<TARGET_EXISTS:waydisplay_client_sdl>>
            -DWAYDISPLAY_SERVER_TARGET_EXISTS=$<BOOL:$<TARGET_EXISTS:waydisplay_server_wlroots>>
            -DWAYDISPLAY_REQUIRE_RUNTIME_TARGETS=${WAYDISPLAY_REQUIRE_RUNTIME_TARGETS}
            -DWAYDISPLAY_BUILD_CLIENT_SDL=${WAYDISPLAY_BUILD_CLIENT_SDL}
            -DWAYDISPLAY_BUILD_WLROOTS_SERVER=${WAYDISPLAY_BUILD_WLROOTS_SERVER}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_runtime_target_gating.cmake
    )
    set_tests_properties(waydisplay.runtime_target_gating PROPERTIES
        LABELS "unit;cmake;client;server"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.async_tcp_cqe_fallback_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_async_tcp_cqe_fallback_contract.cmake
    )
    set_tests_properties(waydisplay.async_tcp_cqe_fallback_contract PROPERTIES
        LABELS "unit;network;threading;cmake"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.async_tcp_submit_fallback_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_async_tcp_submit_fallback_contract.cmake
    )
    set_tests_properties(waydisplay.async_tcp_submit_fallback_contract PROPERTIES
        LABELS "unit;network;threading;cmake"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.client_async_tcp_coalescing_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_client_async_tcp_coalescing_contract.cmake
    )
    set_tests_properties(waydisplay.client_async_tcp_coalescing_contract PROPERTIES
        LABELS "unit;network;input;threading;cmake"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.server_async_udp_fallback_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_server_async_udp_fallback_contract.cmake
    )
    set_tests_properties(waydisplay.server_async_udp_fallback_contract PROPERTIES
        LABELS "unit;network;threading;cmake"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.negotiation_deadline_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_negotiation_deadline_contract.cmake
    )
    set_tests_properties(waydisplay.negotiation_deadline_contract PROPERTIES
        LABELS "unit;network;protocol;lifecycle;cmake"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.video_session_mode_transition_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_video_session_mode_transition_contract.cmake
    )
    set_tests_properties(waydisplay.video_session_mode_transition_contract PROPERTIES
        LABELS "unit;lifecycle;client;server;video;cmake"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.selection_channel_recovery_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_selection_channel_recovery_contract.cmake
    )
    set_tests_properties(waydisplay.selection_channel_recovery_contract PROPERTIES
        LABELS "unit;cmake;clipboard;lifecycle;network"
        TIMEOUT 10
    )

    add_test(
        NAME waydisplay.resize_config_queue_contract
        COMMAND ${CMAKE_COMMAND}
            -DWAYDISPLAY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/check_resize_config_queue_contract.cmake
    )
    set_tests_properties(waydisplay.resize_config_queue_contract PROPERTIES
        LABELS "unit;network;resize;cmake"
        TIMEOUT 10
    )

    get_property(WAYDISPLAY_TEST_EXECUTABLES GLOBAL PROPERTY
        WAYDISPLAY_TEST_TARGETS)
    list(REMOVE_DUPLICATES WAYDISPLAY_TEST_EXECUTABLES)

    if(NOT WAYDISPLAY_TEST_EXECUTABLES)
        message(FATAL_ERROR
            "WAYDISPLAY_BUILD_TESTS is enabled but no tests were registered")
    endif()

    set(_waydisplay_run_tests_all)
    if(WAYDISPLAY_RUN_TESTS_ON_BUILD)
        set(_waydisplay_run_tests_all ALL)
    endif()

    set(_waydisplay_ctest_arguments
        --output-on-failure
        --no-tests=error
    )
    if(CMAKE_CONFIGURATION_TYPES)
        list(APPEND _waydisplay_ctest_arguments
            --build-config $<CONFIG>
        )
    endif()

    add_custom_target(run_tests ${_waydisplay_run_tests_all}
        COMMAND ${CMAKE_CTEST_COMMAND} ${_waydisplay_ctest_arguments}
        DEPENDS ${WAYDISPLAY_TEST_EXECUTABLES}
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "Running WayDisplay CTest suite"
        USES_TERMINAL
    )
endif()
