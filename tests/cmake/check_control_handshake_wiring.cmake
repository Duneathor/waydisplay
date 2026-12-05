if(NOT DEFINED WAYDISPLAY_SOURCE_DIR)
    message(FATAL_ERROR "WAYDISPLAY_SOURCE_DIR is required")
endif()

file(READ "${WAYDISPLAY_SOURCE_DIR}/src/server/wd_server_net.c" server)
file(READ "${WAYDISPLAY_SOURCE_DIR}/src/server/wd_connection_admission.c" admission)
string(FIND "${server}" "static bool wd_accept_client_hello" begin)
string(SUBSTRING "${server}" ${begin} -1 tail)
string(FIND "${tail}" "struct wd_aux_admission" end)
string(SUBSTRING "${tail}" 0 ${end} body)
foreach(required
        "wd_admission_pollfds(&pool"
        "wd_admission_timeout_ms(&pool"
        "wd_admission_service(&pool"
        "sizeof(initial->hello), wd_admit_client_hello"
        "wd_admission_clear(&pool)")
    string(FIND "${body}" "${required}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "initial hello path lost admission contract: ${required}")
    endif()
endforeach()
foreach(forbidden "wd_recv_all(" "wd_wait_server_negotiation_message(" "accept4(")
    string(FIND "${body}" "${forbidden}" found)
    if(NOT found EQUAL -1)
        message(FATAL_ERROR "initial hello path regressed to serial admission: ${forbidden}")
    endif()
endforeach()
foreach(required "SOCK_CLOEXEC | SOCK_NONBLOCK" "wd_tcp_reader_receive(&entry->reader" "now_ns >= entry->deadline_ns" "wd_tcp_reader_destroy(&entry->reader)")
    string(FIND "${admission}" "${required}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "admission lost bounded-reader contract: ${required}")
    endif()
endforeach()
