if(NOT DEFINED WAYDISPLAY_SOURCE_DIR)
    message(FATAL_ERROR "WAYDISPLAY_SOURCE_DIR is required")
endif()

set(_server_source "${WAYDISPLAY_SOURCE_DIR}/src/server/wd_server_net.c")
file(READ "${_server_source}" _content)

# Normalize formatting whitespace without changing the ownership checks.
string(REGEX REPLACE "[ \t\r\n]+" " " _content "${_content}")
string(REGEX MATCH "struct wd_tcp_message control_message *;" _control_declaration "${_content}")
string(REGEX MATCH "wd_tcp_reader_destroy *[(] *& *control_reader *[)] *;" _control_destroy "${_content}")
set(_control_begin -1)
set(_control_end -1)
if(_control_declaration AND _control_destroy)
    string(FIND "${_content}" "${_control_declaration}" _control_begin)
    string(FIND "${_content}" "${_control_destroy}" _control_end)
endif()
if(_control_begin EQUAL -1 OR _control_end EQUAL -1 OR _control_end LESS _control_begin)
    message(FATAL_ERROR "could not locate established control-channel reader lifetime")
endif()

math(EXPR _control_length "${_control_end} - ${_control_begin}")
string(SUBSTRING "${_content}" ${_control_begin} ${_control_length} _control_loop)

if(_control_loop MATCHES "free[ \t\r\n]*\\([ \t\r\n]*payload[ \t\r\n]*\\)")
    message(FATAL_ERROR "control reader payload is a wd_buffer view and must not be freed directly")
endif()

# The handlers borrow the established message. The reader loop owns one
# release after dispatch, including when the handler asks it to disconnect.
string(REGEX MATCH
    "wd_server_dispatch_established_control *[(][^;]*& *control_message[^;]*[)] *; *wd_tcp_message_release *[(] *& *control_message *[)] *;"
    _dispatch_release "${_control_loop}")
if(NOT _dispatch_release)
    message(FATAL_ERROR "the established control dispatch must immediately release its borrowed message")
endif()
