option(WAYDISPLAY_ENABLE_SANITIZERS "Instrument WayDisplay with ASan and UBSan" OFF)
option(WAYDISPLAY_REGRESSION_TELEMETRY "Emit frequent interval logs for short regression runs" OFF)
if(WAYDISPLAY_REGRESSION_TELEMETRY)
    add_compile_definitions(WD_REGRESSION_TELEMETRY=1)
endif()
option(WAYDISPLAY_ENABLE_LOCK_TRACING "Report per-thread lock and frame timings at exit" OFF)
option(WAYDISPLAY_ENABLE_MODERN_URING "Build optional multishot UDP and SEND_ZC paths with liburing 2.6+" ON)
option(WAYDISPLAY_INSTRUMENT_IO_URING "Instrument production io_uring owners" OFF)
option(WAYDISPLAY_BUILD_PERFORMANCE "Build opt-in performance harness" OFF)
option(WAYDISPLAY_BUILD_CLIENT_SDL "Build the SDL WayDisplay client" ON)
option(WAYDISPLAY_BUILD_WLROOTS_SERVER "Build the wlroots headless compositor server" ON)
option(WAYDISPLAY_BUILD_TESTS "Build WayDisplay unit tests" ON)
option(WAYDISPLAY_REQUIRE_RUNTIME_TARGETS "Fail tests when requested SDL/wlroots runtime targets are unavailable" OFF)
option(WAYDISPLAY_RUN_TESTS_ON_BUILD "Run CTest as part of the default build" ON)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(_waydisplay_default_log_level DEBUG)
else()
    set(_waydisplay_default_log_level INFO)
endif()
if(DEFINED WAYDISPLAY_LOG_LEVEL)
    string(TOUPPER "${WAYDISPLAY_LOG_LEVEL}" _waydisplay_log_level)
else()
    set(_waydisplay_log_level "${_waydisplay_default_log_level}")
endif()
set(_waydisplay_log_levels OFF ERROR WARN INFO STATS DEBUG)
list(FIND _waydisplay_log_levels "${_waydisplay_log_level}"
    _waydisplay_log_level_index)
if(_waydisplay_log_level_index EQUAL -1)
    message(FATAL_ERROR
        "Unsupported WAYDISPLAY_LOG_LEVEL='${WAYDISPLAY_LOG_LEVEL}'. "
        "Supported levels: OFF, ERROR, WARN, INFO, STATS, DEBUG.")
endif()
set(WAYDISPLAY_LOG_LEVEL "${_waydisplay_log_level}" CACHE STRING
    "Highest WayDisplay log level compiled into the binaries" FORCE)
set_property(CACHE WAYDISPLAY_LOG_LEVEL PROPERTY STRINGS
    ${_waydisplay_log_levels})

math(EXPR WAYDISPLAY_LOG_LEVEL_VALUE
    "${_waydisplay_log_level_index} - 1")

set(WAYDISPLAY_SERVER_THP_MIN_MIB "4" CACHE STRING "Minimum server pixel buffer size for transparent huge page advice in MiB (0 disables)")
if(NOT WAYDISPLAY_SERVER_THP_MIN_MIB MATCHES "^(0|[1-9][0-9]*)$" OR WAYDISPLAY_SERVER_THP_MIN_MIB GREATER 4095)
    message(FATAL_ERROR "WAYDISPLAY_SERVER_THP_MIN_MIB must be an integer from 0 to 4095")
endif()
option(WAYDISPLAY_SERVER_PREFAULT "Request writable pages for server framebuffers at startup and resize" OFF)

option(WAYDISPLAY_ENABLE_XWAYLAND "Enable Xwayland support in the wlroots server" ON)
option(WAYDISPLAY_ENABLE_H265_SERVER_ENCODER "Enable H.265 server encoder backends when available" ON)
option(WAYDISPLAY_ENABLE_H265_CLIENT_DECODER "Enable H.265 client decoder backends when available" ON)
option(WAYDISPLAY_ENABLE_H264_SERVER_ENCODER "Enable H.264 server encoder backends when available" ON)
option(WAYDISPLAY_ENABLE_H264_CLIENT_DECODER "Enable H.264 client decoder backends when available" ON)
option(WAYDISPLAY_ENABLE_AV1_SERVER_ENCODER "Enable AV1 server encoder backends when available" ON)
option(WAYDISPLAY_ENABLE_AV1_CLIENT_DECODER "Enable AV1 client decoder backends when available" ON)
option(WAYDISPLAY_ENABLE_VAAPI_CLIENT_DECODER "Enable optional VAAPI client hardware decode when available" ON)
option(WAYDISPLAY_ENABLE_SECURITY "Build authenticated transport with the optional OpenSSL backend" OFF)
option(WAYDISPLAY_ENABLE_AUDIO "Enable audio capture and playback when dependencies are available" ON)
option(WAYDISPLAY_REQUIRE_CODEC_TESTS "Fail configuration unless requested codec tests can be built" OFF)
option(WAYDISPLAY_REQUIRE_WLROOTS_TESTS "Fail configuration unless wlroots tests can be built" OFF)

add_compile_definitions(
    WD_URING_PERF_ENABLED=$<BOOL:${WAYDISPLAY_INSTRUMENT_IO_URING}>
    WAYDISPLAY_LOG_LEVEL=${WAYDISPLAY_LOG_LEVEL_VALUE}
    WD_SECURITY_BACKEND_BUILT=$<BOOL:${WAYDISPLAY_ENABLE_SECURITY}>
)
