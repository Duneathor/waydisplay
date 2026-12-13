# A missing PipeWire remote tears down the stream before server creation
# returns. Missing XDG_RUNTIME_DIR then fails Wayland socket creation, before
# the server can listen or launch an application.
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=XDG_RUNTIME_DIR
            "PIPEWIRE_RUNTIME_DIR=${CMAKE_CURRENT_BINARY_DIR}/missing-waydisplay-runtime"
            PIPEWIRE_REMOTE=waydisplay-missing
            "${SERVER}" --listen-ipv4 127.0.0.1 --compositor-renderer pixman -v
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output
    TIMEOUT 15
)
# Sanitizers can return the same exit code as the expected startup failure.
if(NOT result STREQUAL "1" OR NOT output MATCHES "failed to recreate PipeWire private audio sink"
   OR NOT output MATCHES "XDG_RUNTIME_DIR|Cannot find Xwayland binary" OR NOT output MATCHES "WayDisplay: server initialization failed"
   OR output MATCHES "server ready:|server stopped|AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer|runtime error:")
    message(FATAL_ERROR "Unexpected server startup teardown (exit ${result})\n${output}")
endif()
