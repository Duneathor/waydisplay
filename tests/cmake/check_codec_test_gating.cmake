cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/read_ctest_registrations.cmake")

foreach(_suffix IN ITEMS
        VIDEO_ENCODER
        VIDEO_DECODER
        VIDEO_ENCODER_VAAPI
        VIDEO_DECODER_VAAPI
        VIDEO_RESIZE_ROUNDTRIP
        VIDEO_CODEC_ROUNDTRIP)
    string(TOLOWER "${_suffix}" _test_suffix)
    set(_test_name "waydisplay.${_test_suffix}")
    if(WAYDISPLAY_EXPECT_${_suffix})
        if(NOT _test_name IN_LIST _registered_tests)
            message(FATAL_ERROR "Expected codec test is not registered: ${_test_name}")
        endif()
    elseif(_test_name IN_LIST _registered_tests)
        message(FATAL_ERROR "Codec test registered without its backend: ${_test_name}")
    endif()
endforeach()
