if(NOT DEFINED WAYDISPLAY_SOURCE_DIR)
    message(FATAL_ERROR "WAYDISPLAY_SOURCE_DIR is required")
endif()

file(READ "${WAYDISPLAY_SOURCE_DIR}/src/server/wd_server_net.c" server_source)
file(READ "${WAYDISPLAY_SOURCE_DIR}/src/server/wd_connection_admission.c" admission_source)
file(READ "${WAYDISPLAY_SOURCE_DIR}/src/client/client_net.cpp" client_source)
file(READ "${WAYDISPLAY_SOURCE_DIR}/src/client/client_transport.cpp" client_transport_source)
file(READ "${WAYDISPLAY_SOURCE_DIR}/src/common/wd_tcp_connect.c" connect_source)

function(require_present text pattern description)
    string(FIND "${text}" "${pattern}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "${description}: missing '${pattern}'")
    endif()
endfunction()

function(require_absent text pattern description)
    string(FIND "${text}" "${pattern}" position)
    if(NOT position EQUAL -1)
        message(FATAL_ERROR "${description}: found forbidden '${pattern}'")
    endif()
endfunction()

function(extract_between text start_marker end_marker out_var)
    string(FIND "${text}" "${start_marker}" start_pos)
    if(start_pos EQUAL -1)
        message(FATAL_ERROR "missing start marker '${start_marker}'")
    endif()
    string(SUBSTRING "${text}" ${start_pos} -1 tail)
    string(FIND "${tail}" "${end_marker}" relative_end)
    if(relative_end EQUAL -1 OR relative_end EQUAL 0)
        message(FATAL_ERROR "could not isolate block from '${start_marker}' to '${end_marker}'")
    endif()
    string(SUBSTRING "${tail}" 0 ${relative_end} block)
    set(${out_var} "${block}" PARENT_SCOPE)
endfunction()

extract_between("${server_source}"
                "static bool wd_accept_client_hello"
                "struct wd_aux_admission"
                server_hello_block)
require_present("${server_hello_block}" "wd_admission_service"
                "initial client hello must use the pending connection pool")
require_absent("${server_hello_block}" "wd_recv_all"
               "initial client hello must not use blocking exact-size reads")
require_present("${admission_source}" "now_ns >= entry->deadline_ns"
                "pending admission must enforce an absolute deadline")
require_present("${admission_source}" "wd_tcp_reader_receive(&entry->reader"
                "admission must use the bounded incremental reader")
require_absent("${admission_source}" "wd_tcp_reader_wait_for_message"
               "admission must never wait for an individual connection")

extract_between("${server_source}"
                "static uint16_t run_udp_mtu_probe"
                "static int wd_tcp_reader_poll_timeout_ms"
                server_negotiation_block)
require_present("${server_negotiation_block}" "wd_receive_client_negotiation_message"
                "server probe replies must use bounded negotiation reads")
require_present("${server_negotiation_block}" "wd_server_negotiation_active"
                "server probe loops must honor shutdown and the absolute negotiation deadline")
require_absent("${server_negotiation_block}" "wd_recv_tcp_message"
               "pre-session server negotiation must not use blocking message reads")

extract_between("${server_source}"
                "static bool wd_accept_required_aux_channels"
                "static int wd_tcp_reader_poll_timeout_ms"
                aux_block)
require_present("${aux_block}" "wd_admission_pollfds"
                "auxiliary channel hello must share the pending admission poll set")
require_present("${aux_block}" "wd_server_negotiation_active(server, deadline_ns)"
                "required auxiliary channels must be bounded by an absolute deadline")
require_present("${server_source}" "wd_admission_service(&pending_aux, pfds + listen_pfd_idx"
                "late admission must progress with established sockets")
require_present("${server_source}" "wd_admission_clear(&pending_aux)"
                "pending connections must retire at the session boundary")

require_present("${aux_block}" "wd_tcp_aux_accept_timeout_ns(rtt_ms)"
                "server auxiliary deadline must follow the measured RTT")
require_present("${client_transport_source}" "wd_tcp_connect_batch(&peer, requests, count"
                "client must use the shared connection batch")
require_present("${client_transport_source}" "wd_tcp_aux_connect_timeout_ns(rtt_ms)"
                "client auxiliary deadline must follow the measured RTT")
require_present("${connect_source}" "SOCK_NONBLOCK"
                "client TCP connect must not block past the configured deadline")
require_present("${connect_source}" "poll(pfds, n,"
                "client TCP connect must poll the complete pending batch")
require_present("${client_source}" "open_auxiliary_tcp_sockets(state)"
                "client negotiation must establish auxiliary channels together")
require_absent("${client_source}" "open_input_tcp_socket(state)"
               "client negotiation must not establish auxiliary channels sequentially")

extract_between("${client_source}"
                "bool receive_server_config"
                "struct SummaryRepairCandidate"
                client_negotiation_block)
require_present("${client_negotiation_block}" "wd_tcp_reader_wait_for_message"
                "client negotiation must use the bounded incremental reader")
require_present("${client_negotiation_block}" "WD_TCP_NEGOTIATION_TIMEOUT_MS"
                "client negotiation must have an overall deadline")
require_absent("${client_negotiation_block}" "wd_recv_tcp_message"
               "client negotiation must not use blocking message reads")

message(STATUS "WayDisplay bounded negotiation contract verified")
