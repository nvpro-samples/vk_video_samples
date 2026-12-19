# GLFW opens the windows of the demos and test applications that present. No library links it.
#
# VVS_GLFW_SOURCE chooses where it comes from:
#   AUTO    a system GLFW 3.4 or newer when CMake finds one, otherwise release 3.4 fetched and built
#   SYSTEM  a system GLFW 3.4 or newer, or a configure error
#   FETCH   release 3.4 fetched and built with the project
# Release 3.4 is the first with the window system chosen at run time; a fetched GLFW builds its X11
# and Wayland back ends on Linux and picks Wayland when the session offers it, X11 otherwise.

set(VVS_GLFW_SOURCE "AUTO" CACHE STRING "Where GLFW comes from: AUTO, SYSTEM or FETCH")
set_property(CACHE VVS_GLFW_SOURCE PROPERTY STRINGS AUTO SYSTEM FETCH)

if(NOT TARGET glfw)
    if(NOT VVS_GLFW_SOURCE STREQUAL "FETCH")
        if(VVS_GLFW_SOURCE STREQUAL "SYSTEM")
            find_package(glfw3 3.4 CONFIG REQUIRED)
        else()
            find_package(glfw3 3.4 CONFIG QUIET)
        endif()
    endif()
    if(glfw3_FOUND)
        message(STATUS "GLFW: using the system package ${glfw3_VERSION}")
    else()
        message(STATUS "GLFW: fetching release 3.4")
        set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
        set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            set(GLFW_BUILD_X11 ON CACHE BOOL "Build GLFW's X11 back end")
            set(GLFW_BUILD_WAYLAND ON CACHE BOOL "Build GLFW's Wayland back end")
        endif()
        FetchContent_Declare(
            glfw
            GIT_REPOSITORY https://github.com/glfw/glfw.git
            GIT_TAG 3.4
            GIT_SHALLOW TRUE
            EXCLUDE_FROM_ALL
        )
        FetchContent_MakeAvailable(glfw)
        # GLFW builds with its own warning settings, not the project's -Wcast-qual set.
        if(NOT MSVC)
            target_compile_options(glfw PRIVATE -w)
        endif()
    endif()
endif()
