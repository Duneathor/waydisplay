if(NOT DEFINED WAYDISPLAY_SOURCE_DIR)
    message(FATAL_ERROR "WAYDISPLAY_SOURCE_DIR is required")
endif()

file(READ "${WAYDISPLAY_SOURCE_DIR}/src/client/client_net.cpp" client_source)
file(READ "${WAYDISPLAY_SOURCE_DIR}/src/server/wd_server_net.c" server_source)
file(READ "${WAYDISPLAY_SOURCE_DIR}/src/client/selection_sync.cpp" sync_source)

foreach(server_fragment IN ITEMS
        "selection_tcp_fd < 0 || (client_video_tcp && video_tcp_fd < 0)"
        "wd_server_rotate_selection_tcp_sender(server)"
        "replacement selection"
        "display session remains active while waiting for replacement")
    string(FIND "${server_source}" "${server_fragment}" fragment_pos)
    if(fragment_pos EQUAL -1)
        message(FATAL_ERROR "server selection recovery contract missing: ${server_fragment}")
    endif()
endforeach()

foreach(client_fragment IN ITEMS
        "reconnect_selection_transport"
        "recovering without reconnecting the display session"
        "selection TCP async sender failed; recovering the selection channel"
        "resynchronize_selection_transport"
        "client_selection_recovery_plan(replay_clipboard, replay_primary)"
        "pending_clipboard_text_valid = false"
        "pending_primary_text_valid = false")
    string(FIND "${client_source}" "${client_fragment}" fragment_pos)
    if(fragment_pos EQUAL -1)
        message(FATAL_ERROR "client selection recovery contract missing: ${client_fragment}")
    endif()
endforeach()

string(FIND "${client_source}" "session_exit_reason = \"selection-channel-failed\"" fatal_selection_pos)
if(NOT fatal_selection_pos EQUAL -1)
    message(FATAL_ERROR "selection channel failure must not terminate the display session")
endif()

foreach(sync_fragment IN ITEMS
        "plan.request_clipboard = !replay_clipboard"
        "plan.request_primary   = !replay_primary")
    string(FIND "${sync_source}" "${sync_fragment}" fragment_pos)
    if(fragment_pos EQUAL -1)
        message(FATAL_ERROR "selection recovery resync policy missing: ${sync_fragment}")
    endif()
endforeach()

message(STATUS "WayDisplay selection channel recovery contract verified")
