# Native OpenSSL backend. A disabled build must not discover or link OpenSSL.
# The runtime targets link this library only in security-enabled builds.
if(WAYDISPLAY_ENABLE_SECURITY)
    find_package(OpenSSL 3.5 REQUIRED COMPONENTS SSL Crypto)
    find_package(Threads REQUIRED)
    add_library(waydisplay_security STATIC
        src/security/wd_security_memory.c
        src/security/wd_security_backend.c
        src/security/wd_security_runtime.c
        src/server/wd_secure_admission.c
        src/client/wd_secure_connect.c
        src/security/wd_security_storage.c
        src/security/wd_security_identity.c
        src/security/wd_security_credentials.c
        src/security/wd_security_lite.c
        src/security/wd_security_tls.c
        src/security/wd_security_auth_pool.c
        src/security/wd_security_auth.c
        src/security/wd_security_kdf.c
        src/security/wd_security_binding.c
        src/security/wd_security_session.c
        src/security/wd_security_control.c
        src/security/wd_secure_control_dispatch.c
        src/security/wd_security_socket.c
        src/security/wd_security_auxiliary.c
        src/security/wd_security_udp.c
        src/security/wd_security_rekey.c
        src/security/wd_security_replay.c
        src/security/wd_security_path.c
        src/security/wd_security_probe.c
    )
    target_include_directories(waydisplay_security PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(waydisplay_security PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads PkgConfig::ZSTD)
    waydisplay_apply_common_warnings(waydisplay_security)

    add_executable(waydisplay_security_tool
        tools/security/waydisplay_security.c
        tools/security/wd_password_input.c
    )
    set_target_properties(waydisplay_security_tool PROPERTIES OUTPUT_NAME waydisplay-security)
    target_include_directories(waydisplay_security_tool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
    target_link_libraries(waydisplay_security_tool PRIVATE waydisplay_security OpenSSL::SSL OpenSSL::Crypto)
    waydisplay_apply_common_warnings(waydisplay_security_tool)

    add_executable(waydisplay_bench_aead EXCLUDE_FROM_ALL tools/security/benchmark_aead.cpp)
    target_include_directories(waydisplay_bench_aead PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
    target_link_libraries(waydisplay_bench_aead PRIVATE waydisplay_security OpenSSL::Crypto Threads::Threads)
    target_compile_definitions(waydisplay_bench_aead PRIVATE WD_SECURITY_BENCH_BUILD_TYPE="$<CONFIG>")
    waydisplay_apply_common_warnings(waydisplay_bench_aead)
    if(WAYDISPLAY_BUILD_TESTS)
        # Build the smoke-test executable with the normal test targets.
        set_target_properties(waydisplay_bench_aead PROPERTIES EXCLUDE_FROM_ALL FALSE)
    endif()
endif()

# Compile the implementation again with coverage and sanitizer instrumentation;
# linking the ordinary static library would instrument only the harness.
if(WAYDISPLAY_ENABLE_SECURITY AND WAYDISPLAY_BUILD_FUZZERS)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "Security fuzzers require Clang/libFuzzer for C")
    endif()
    get_target_property(_security_sources waydisplay_security SOURCES)
    add_library(waydisplay_security_fuzz STATIC ${_security_sources})
    target_include_directories(waydisplay_security_fuzz PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(waydisplay_security_fuzz PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads PkgConfig::ZSTD)
    target_compile_options(waydisplay_security_fuzz PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all)
    target_compile_options(waydisplay_security_fuzz PRIVATE -Wall -Wextra -Wpedantic)
    if(WAYDISPLAY_WARNINGS_AS_ERRORS)
        target_compile_options(waydisplay_security_fuzz PRIVATE -Werror)
    endif()
    foreach(_case IN ITEMS replay udp)
        add_executable(waydisplay_fuzz_security_${_case} tests/security/fuzz_${_case}.c)
        target_include_directories(waydisplay_fuzz_security_${_case} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/security)
        target_link_libraries(waydisplay_fuzz_security_${_case} PRIVATE waydisplay_security_fuzz)
        target_compile_options(waydisplay_fuzz_security_${_case} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
        target_link_options(waydisplay_fuzz_security_${_case} PRIVATE -fsanitize=fuzzer,address,undefined)
        target_compile_options(waydisplay_fuzz_security_${_case} PRIVATE -Wall -Wextra -Wpedantic)
        if(WAYDISPLAY_WARNINGS_AS_ERRORS)
            target_compile_options(waydisplay_fuzz_security_${_case} PRIVATE -Werror)
        endif()
    endforeach()
endif()
