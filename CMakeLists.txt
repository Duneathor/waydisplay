cmake_minimum_required(VERSION 3.20)

include(cmake/WayDisplayVersion.cmake)
project(WayDisplay
    VERSION "${WAYDISPLAY_VERSION}"
    DESCRIPTION "Low-latency remote Wayland display transport"
    LANGUAGES C CXX
)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "WayDisplay supports Linux only")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(WAYDISPLAY_BUILD_FUZZERS "Build coverage-guided libFuzzer targets" OFF)
if(WAYDISPLAY_BUILD_FUZZERS)
    # libFuzzer needs Clang for the parsers as well as the harnesses. Keep
    # these builds separate from the GCC LTO and PGO profiles.
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "WAYDISPLAY_BUILD_FUZZERS requires clang and clang++ with libFuzzer")
    endif()
    if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Debug CACHE STRING "Fuzzer build type" FORCE)
    endif()
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all)
    add_link_options(-fsanitize=address,undefined)
else()
    include(cmake/WayDisplayBuildProfiles.cmake)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(WayDisplayOptions)
if(WAYDISPLAY_ENABLE_SANITIZERS)
    if(CMAKE_CONFIGURATION_TYPES OR NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        message(FATAL_ERROR "WAYDISPLAY_ENABLE_SANITIZERS requires a single-config Debug build")
    endif()
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
endif()
include(WayDisplayWarnings)
include(WayDisplaySecurity)
include(WayDisplayDependencies)
option(WAYDISPLAY_STATS_OVERLAY "Linux SDL live statistics overlay" ON)
add_compile_definitions(WAYDISPLAY_STATS_OVERLAY=$<BOOL:${WAYDISPLAY_STATS_OVERLAY}>)
include(WayDisplayTargets)
if(WAYDISPLAY_BUILD_PERFORMANCE)
    if(TARGET PkgConfig::SDL3)
        add_executable(waydisplay_perf_live_workload tools/performance/live_workload.c)
        target_link_libraries(waydisplay_perf_live_workload PRIVATE PkgConfig::SDL3)
        pkg_check_modules(PERF_WAYLAND QUIET IMPORTED_TARGET wayland-client)
        if(TARGET PkgConfig::PERF_WAYLAND)
            target_sources(waydisplay_perf_live_workload PRIVATE tools/performance/live_shm.c)
            target_link_libraries(waydisplay_perf_live_workload PRIVATE PkgConfig::PERF_WAYLAND)
            target_compile_definitions(waydisplay_perf_live_workload PRIVATE WD_PERF_SHM=1)
        endif()
        waydisplay_apply_common_warnings(waydisplay_perf_live_workload)
    endif()
    add_executable(waydisplay_perf tools/performance/benchmark.cpp src/common/wd_time.c)
    target_include_directories(waydisplay_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    waydisplay_apply_common_warnings(waydisplay_perf)
    add_executable(waydisplay_perf_memory tools/performance/memory.c src/server/wd_pixel_buffer.c src/common/wd_time.c)
    target_include_directories(waydisplay_perf_memory PRIVATE include src/server)
    target_compile_definitions(waydisplay_perf_memory PRIVATE WAYDISPLAY_SERVER_PREFAULT=$<BOOL:${WAYDISPLAY_SERVER_PREFAULT}>
        WAYDISPLAY_SERVER_THP_MIN_MIB=${WAYDISPLAY_SERVER_THP_MIN_MIB})
    waydisplay_apply_common_warnings(waydisplay_perf_memory)
    add_executable(waydisplay_perf_generation tools/performance/generation_bench.c)
    target_link_libraries(waydisplay_perf_generation PRIVATE waydisplay_common)
    add_executable(waydisplay_perf_transport tools/performance/transport.cpp
        src/server/wd_async_udp.c src/server/wd_async_udp_accounting.c src/server/wd_async_tcp.c
        src/client/client_async_udp.cpp src/client/client_async_tcp.cpp)
    target_include_directories(waydisplay_perf_transport PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src/server
        ${CMAKE_CURRENT_SOURCE_DIR}/src/client)
    target_link_libraries(waydisplay_perf_transport PRIVATE waydisplay_common PkgConfig::LIBURING Threads::Threads)
    waydisplay_apply_common_warnings(waydisplay_perf_transport)
    if(WAYDISPLAY_ENABLE_SECURITY)
        add_executable(waydisplay_perf_secure_udp tests/security/test_control.c tools/performance/secure_udp.cpp
            src/server/wd_async_udp.c src/server/wd_async_udp_accounting.c src/client/client_async_udp.cpp)
        target_include_directories(waydisplay_perf_secure_udp PRIVATE
            src/security src/server src/client tools/performance)
        target_compile_definitions(waydisplay_perf_secure_udp PRIVATE WD_PERF_SECURE_UDP=1)
        target_link_libraries(waydisplay_perf_secure_udp PRIVATE waydisplay_security waydisplay_common Threads::Threads)
        waydisplay_apply_common_warnings(waydisplay_perf_secure_udp)
    endif()
endif()
include(WayDisplayTests)
include(WayDisplayInstall)
include(WayDisplaySummary)

# Coverage-guided fuzz targets are intentionally opt-in because libFuzzer is
# compiler-specific and these binaries are not normal CTest cases.
if(WAYDISPLAY_BUILD_FUZZERS)
    add_executable(waydisplay_fuzz_tile_protocol tests/tiles/fuzz_tile_protocol.cpp)
    target_link_libraries(waydisplay_fuzz_tile_protocol PRIVATE waydisplay_common)
    target_link_options(waydisplay_fuzz_tile_protocol PRIVATE -fsanitize=fuzzer)

    add_executable(waydisplay_fuzz_tile_reassembly tests/tiles/fuzz_tile_reassembly.cpp)
    target_link_libraries(waydisplay_fuzz_tile_reassembly PRIVATE waydisplay_client_tile_reassembly)
    target_include_directories(waydisplay_fuzz_tile_reassembly PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/client)
    target_link_options(waydisplay_fuzz_tile_reassembly PRIVATE -fsanitize=fuzzer)
endif()
