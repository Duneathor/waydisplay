# Catch partial wlroots upgrades even when the server target is disabled.
if(NOT DEFINED WAYDISPLAY_SOURCE_DIR OR NOT EXISTS "${WAYDISPLAY_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "WAYDISPLAY_SOURCE_DIR must point at the WayDisplay checkout")
endif()

# Arch packaging may be relocated or absent from a non-Arch source bundle.
set(_pkgbuild_path "")
foreach(_candidate IN ITEMS packaging/arch/PKGBUILD PKGBUILD)
    if(EXISTS "${WAYDISPLAY_SOURCE_DIR}/${_candidate}")
        set(_pkgbuild_path "${_candidate}")
        break()
    endif()
endforeach()

foreach(_relative_path IN ITEMS
    cmake/WayDisplayDependencies.cmake
    cmake/WayDisplayTargets.cmake
    .github/workflows/ci.yml
)
    file(READ "${WAYDISPLAY_SOURCE_DIR}/${_relative_path}" _contents)
    if(_contents MATCHES "wlroots[- ]?0\\.19|wlroots0\\.19")
        message(FATAL_ERROR "Stale wlroots 0.19 reference in ${_relative_path}")
    endif()
endforeach()

file(READ "${WAYDISPLAY_SOURCE_DIR}/cmake/WayDisplayDependencies.cmake" _dependencies)
file(READ "${WAYDISPLAY_SOURCE_DIR}/.github/workflows/ci.yml" _ci)
if(_pkgbuild_path)
    file(READ "${WAYDISPLAY_SOURCE_DIR}/${_pkgbuild_path}" _pkgbuild)
    if(_pkgbuild MATCHES "wlroots[- ]?0\\.19|wlroots0\\.19")
        message(FATAL_ERROR "Stale wlroots 0.19 reference in ${_pkgbuild_path}")
    endif()
    foreach(_contract IN ITEMS
        "'wlroots0.20'"
        "wlroots-0.20"
    )
        string(FIND "${_pkgbuild}" "${_contract}" _offset)
        if(_offset EQUAL -1)
            message(FATAL_ERROR "Missing ${_contract} in ${_pkgbuild_path}")
        endif()
    endforeach()
else()
    message(STATUS "PKGBUILD not present; skipping Arch packaging checks only")
endif()
string(FIND "${_dependencies}" "IMPORTED_TARGET \"wlroots-0.20>=0.20.0\"" _offset)
if(_offset EQUAL -1)
    message(FATAL_ERROR "CMake must require wlroots-0.20 >= 0.20.0")
endif()
string(FIND "${_ci}" "pkg-config --modversion wlroots-0.20" _offset)
if(_offset EQUAL -1)
    message(FATAL_ERROR "Full-runtime CI must check the wlroots-0.20 module")
endif()
