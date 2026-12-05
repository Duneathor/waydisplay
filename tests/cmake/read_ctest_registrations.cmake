set(_ctest_command "${WAYDISPLAY_CTEST_COMMAND}" --test-dir "${WAYDISPLAY_TEST_DIR}" --show-only=json-v1)
if(NOT "${WAYDISPLAY_TEST_CONFIG}" STREQUAL "")
    list(APPEND _ctest_command -C "${WAYDISPLAY_TEST_CONFIG}")
endif()
execute_process(
    COMMAND ${_ctest_command}
    RESULT_VARIABLE _ctest_result
    OUTPUT_VARIABLE _ctest_json
    ERROR_VARIABLE _ctest_error
)
if(NOT "${_ctest_result}" STREQUAL "0")
    message(FATAL_ERROR "Could not list CTest tests (${_ctest_result}): ${_ctest_error}")
endif()

set(_registered_tests)
string(JSON _test_count LENGTH "${_ctest_json}" tests)
set(_index 0)
while(_index LESS _test_count)
    string(JSON _test_name GET "${_ctest_json}" tests ${_index} name)
    list(APPEND _registered_tests "${_test_name}")
    math(EXPR _index "${_index} + 1")
endwhile()
