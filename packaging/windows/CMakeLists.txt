cmake_minimum_required(VERSION 3.24)
include(../../cmake/WayDisplayVersion.cmake)
project(WayDisplayWindows VERSION "${WAYDISPLAY_VERSION}" LANGUAGES C CXX)
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Select a 64-bit Windows toolchain")
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
include(FetchContent)
# Use the same official x64 runtime with either compiler. GNU ld can link
# directly to a PE DLL, while MSVC uses its matching import library.
FetchContent_Declare(sdl3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.2/SDL3-devel-3.4.2-VC.zip
    URL_HASH SHA256=fd4c60400634df13a86b69432b22b32f23bccd6a2f4c6a34b42b471c65eb4fd2
    TLS_VERIFY TRUE)
FetchContent_MakeAvailable(sdl3)
set(sdl_runtime "${sdl3_SOURCE_DIR}/lib/x64/SDL3.dll")
add_library(SDL3 SHARED IMPORTED)
set_target_properties(SDL3 PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${sdl3_SOURCE_DIR}/include"
    IMPORTED_LOCATION "${sdl_runtime}"
    IMPORTED_IMPLIB "${sdl3_SOURCE_DIR}/lib/x64/SDL3.lib")
if(MINGW)
    set_property(TARGET SDL3 PROPERTY IMPORTED_IMPLIB "${sdl_runtime}")
endif()

FetchContent_Declare(zstd
    URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
    URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
    TLS_VERIFY TRUE
    SOURCE_SUBDIR build/cmake)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "")
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "")
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "")
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "")
set(ZSTD_USE_STATIC_RUNTIME ON CACHE BOOL "")
FetchContent_MakeAvailable(zstd)

FetchContent_Declare(opus
    URL https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz
    URL_HASH SHA256=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
    TLS_VERIFY TRUE)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "")
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "")
set(OPUS_BUILD_TESTING OFF CACHE BOOL "")
FetchContent_MakeAvailable(opus)
install(FILES ${opus_SOURCE_DIR}/COPYING DESTINATION . RENAME Opus-LICENSE.txt COMPONENT Client)

get_filename_component(root "../.." ABSOLUTE)
add_executable(waydisplay-client
    ${root}/src/windows/client.cpp
    ${root}/src/client/video_keyframe_recovery.c
    ${root}/src/client/video_packet_validation.c
    ${root}/src/client/video_transition.c
    ${root}/src/client/sdl_input.cpp
    ${root}/src/client/client_config_validation.cpp
    ${root}/src/common/wd_protocol_dispatch.c
    ${root}/src/common/wd_selection.c
    ${root}/src/common/wd_tile.c
    ${root}/src/common/wd_tile_packet.c
    ${root}/src/common/wd_zstd.c)
target_include_directories(waydisplay-client PRIVATE
    ${root}/include ${root}/src/client ${opus_SOURCE_DIR}/include ${zstd_SOURCE_DIR}/lib)
target_compile_features(waydisplay-client PRIVATE c_std_11 cxx_std_20)
target_compile_definitions(waydisplay-client PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
target_link_libraries(waydisplay-client PRIVATE SDL3 opus libzstd_static ws2_32)
if(MINGW)
    target_link_options(waydisplay-client PRIVATE -static -s)
endif()
install(TARGETS waydisplay-client RUNTIME DESTINATION . COMPONENT Client)
install(FILES ${root}/LICENSE README.md DESTINATION . COMPONENT Client)
install(FILES ${zstd_SOURCE_DIR}/LICENSE DESTINATION . RENAME Zstandard-LICENSE.txt COMPONENT Client)
install(FILES "${sdl_runtime}" DESTINATION . COMPONENT Client)
install(FILES "${sdl3_SOURCE_DIR}/LICENSE.txt" DESTINATION . RENAME SDL3-LICENSE.txt COMPONENT Client)

enable_language(RC)
set_property(SOURCE ${root}/src/windows/launcher.rc APPEND PROPERTY
    OBJECT_DEPENDS "${root}/src/client/icons/waydisplay.ico")
target_sources(waydisplay-client PRIVATE
    ${root}/src/windows/launcher.rc
    ${root}/src/windows/memory.c)
foreach(module auth backend binding credentials identity kdf lite rekey replay tls udp)
    target_sources(waydisplay-client PRIVATE ${root}/src/security/wd_security_${module}.c)
endforeach()
target_include_directories(waydisplay-client PRIVATE ${root}/src/security ${CRYPTO_ROOT}/include)
if(MSVC)
    target_compile_options(waydisplay-client PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:/FI${root}/src/windows/compat.h>")
    target_link_libraries(waydisplay-client PRIVATE ${CRYPTO_ROOT}/libssl.lib ${CRYPTO_ROOT}/libcrypto.lib)
else()
    target_compile_options(waydisplay-client PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:-include${root}/src/windows/compat.h>")
    target_link_libraries(waydisplay-client PRIVATE ${CRYPTO_ROOT}/libssl.a ${CRYPTO_ROOT}/libcrypto.a)
endif()
target_link_libraries(waydisplay-client PRIVATE ws2_32 crypt32 bcrypt advapi32 user32)
install(FILES ${CRYPTO_ROOT}/LICENSE.txt DESTINATION . RENAME OpenSSL-LICENSE.txt COMPONENT Client)

set(FFMPEG_ROOT "" CACHE PATH "Windows x64 shared FFmpeg prefix from build-codecs.sh")
if(NOT EXISTS "${FFMPEG_ROOT}/include/libavcodec/avcodec.h")
    message(FATAL_ERROR "Build the decoder DLLs with packaging/windows/build-codecs.sh and set FFMPEG_ROOT")
endif()
target_include_directories(waydisplay-client SYSTEM PRIVATE "${FFMPEG_ROOT}/include")
foreach(component avcodec avutil swscale)
    file(GLOB dll "${FFMPEG_ROOT}/bin/${component}-*.dll")
    list(LENGTH dll count)
    if(NOT count EQUAL 1)
        message(FATAL_ERROR "Expected one Windows ${component} DLL in ${FFMPEG_ROOT}/bin")
    endif()
    if(MSVC)
        get_filename_component(name "${dll}" NAME)
        set(import_lib "${CMAKE_CURRENT_BINARY_DIR}/${component}.lib")
        execute_process(COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/name:${name}"
                        "/def:${FFMPEG_ROOT}/lib/${component}.def" "/out:${import_lib}"
                        COMMAND_ERROR_IS_FATAL ANY)
    else()
        set(import_lib "${FFMPEG_ROOT}/lib/lib${component}.dll.a")
    endif()
    target_link_libraries(waydisplay-client PRIVATE "${import_lib}")
    install(FILES "${dll}" DESTINATION . COMPONENT Client)
endforeach()
install(FILES "${FFMPEG_ROOT}/FFmpeg-LICENSE.txt" "${FFMPEG_ROOT}/dav1d-LICENSE.txt" DESTINATION . COMPONENT Client)
install(DIRECTORY "${FFMPEG_ROOT}/sources/" DESTINATION sources COMPONENT Client)
install(FILES build-codecs.sh DESTINATION sources COMPONENT Client)

# Optional runtime checks. Keep these separate from the portable Client component.
option(WAYDISPLAY_WINDOWS_TESTS "Build the Windows session checks" OFF)
if(WAYDISPLAY_WINDOWS_TESTS)
    enable_testing()
    add_executable(waydisplay-windows-test
        ${root}/tests/windows/test_session.cpp ${root}/src/common/wd_selection.c)
    target_include_directories(waydisplay-windows-test PRIVATE ${root}/src/windows
        "$<TARGET_PROPERTY:waydisplay-client,INCLUDE_DIRECTORIES>")
    target_compile_features(waydisplay-windows-test PRIVATE c_std_11 cxx_std_20)
    target_compile_options(waydisplay-windows-test PRIVATE "$<TARGET_PROPERTY:waydisplay-client,COMPILE_OPTIONS>")
    target_compile_definitions(waydisplay-windows-test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    target_link_libraries(waydisplay-windows-test PRIVATE SDL3 opus user32)
    if(MINGW)
        target_link_options(waydisplay-windows-test PRIVATE -static)
    endif()
    add_custom_command(TARGET waydisplay-windows-test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${sdl_runtime}" "$<TARGET_FILE_DIR:waydisplay-windows-test>")
    add_test(NAME waydisplay.windows_session COMMAND waydisplay-windows-test)
endif()
