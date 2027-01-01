# vvs_report_fetched(<name>): prints the commit FetchContent checked out for <name>, so that a build
# log names exactly the code it built against. With FETCHCONTENT_FULLY_DISCONNECTED the checkout is
# whatever the build tree already holds, which the declared GIT_TAG does not tell.
include_guard(GLOBAL)

function(vvs_report_fetched _name)
    string(TOLOWER "${_name}" _lower)
    set(_dir "${${_lower}_SOURCE_DIR}")
    find_package(Git QUIET)
    set(_commit "")
    if(GIT_FOUND AND EXISTS "${_dir}/.git")
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${_dir}" rev-parse HEAD
                        OUTPUT_VARIABLE _commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    if(_commit STREQUAL "")
        message(STATUS "Fetched ${_name}: ${_dir}, commit unknown (no git checkout)")
    else()
        message(STATUS "Fetched ${_name}: ${_commit}")
    endif()
endfunction()

# vvs_require_fetch_source(<name> <what to install instead>): with FETCHCONTENT_FULLY_DISCONNECTED,
# FetchContent downloads nothing and takes <name>'s sources from FETCHCONTENT_SOURCE_DIR_<NAME> or
# from the build tree's earlier checkout. When neither exists, the configure stops here and says what
# to provide, instead of FetchContent continuing on an empty directory. Packaging builds configure
# disconnected (debhelper's cmake build system sets it).
function(vvs_require_fetch_source _name _instead)
    if(NOT FETCHCONTENT_FULLY_DISCONNECTED)
        return()
    endif()
    string(TOUPPER "${_name}" _upper)
    string(TOLOWER "${_name}" _lower)
    if(FETCHCONTENT_SOURCE_DIR_${_upper})
        if(NOT EXISTS "${FETCHCONTENT_SOURCE_DIR_${_upper}}/CMakeLists.txt")
            message(FATAL_ERROR "FETCHCONTENT_SOURCE_DIR_${_upper} is ${FETCHCONTENT_SOURCE_DIR_${_upper}}, "
                                "which holds no CMakeLists.txt: point it at an unpacked ${_name} source tree.")
        endif()
        return()
    endif()
    set(_base "${FETCHCONTENT_BASE_DIR}")
    if(NOT _base)
        set(_base "${CMAKE_BINARY_DIR}/_deps")
    endif()
    if(EXISTS "${_base}/${_lower}-src/CMakeLists.txt")
        return()
    endif()
    message(FATAL_ERROR "FETCHCONTENT_FULLY_DISCONNECTED is set and ${_name} would be downloaded. "
                        "Set FETCHCONTENT_SOURCE_DIR_${_upper} to an unpacked ${_name} source tree, "
                        "or ${_instead}.")
endfunction()
