cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/read_ctest_registrations.cmake")

foreach(_name IN ITEMS
        waydisplay.wlroots_scene_graph
        waydisplay.wlroots_scene_lifecycle)
    if(WAYDISPLAY_EXPECT_WLROOTS_TESTS)
        if(NOT _name IN_LIST _registered_tests)
            message(FATAL_ERROR "Expected wlroots test is not registered: ${_name}")
        endif()
    elseif(_name IN_LIST _registered_tests)
        message(FATAL_ERROR "wlroots test registered without wlroots server: ${_name}")
    endif()
endforeach()
