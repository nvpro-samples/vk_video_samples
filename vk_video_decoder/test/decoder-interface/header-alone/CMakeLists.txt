# Each public header of the decode interface compiles on its own: a producer
# that includes only the header it uses, a VA-API driver or a packet recorder,
# must not depend on what another header happens to include first.
#
# Only the include paths and defines given below: none of those the rest of
# the build sets for its directories, which a header could otherwise lean on.
set_property(DIRECTORY PROPERTY INCLUDE_DIRECTORIES "")
set_property(DIRECTORY PROPERTY COMPILE_DEFINITIONS "")

# Each check is an object library left out of the default build; its test
# builds it, so a header that does not compile alone fails that test. It
# compiles at C++17 with warnings as errors (with MSVC, the warning settings of
# the whole build) and the window-system defines a consumer on that platform
# may have, against the Vulkan headers the build uses.
if(MSVC)
    set(DECODE_INTERFACE_PROBE_WARNINGS "")
    set(DECODE_INTERFACE_PROBE_PLATFORMS VK_USE_PLATFORM_WIN32_KHR)
else()
    set(DECODE_INTERFACE_PROBE_WARNINGS -Wall -Wextra -Werror)
    set(DECODE_INTERFACE_PROBE_PLATFORMS
        VK_USE_PLATFORM_XLIB_KHR
        VK_USE_PLATFORM_XCB_KHR
        VK_USE_PLATFORM_WAYLAND_KHR)
endif()
foreach(DECODE_INTERFACE_HEADER VkVideoDecodePacket.h VkVideoDecodeDevice.h)
    string(REPLACE "." "_" DECODE_INTERFACE_PROBE_NAME ${DECODE_INTERFACE_HEADER})
    set(DECODE_INTERFACE_PROBE ${CMAKE_CURRENT_BINARY_DIR}/${DECODE_INTERFACE_PROBE_NAME}_alone.cpp)
    file(WRITE ${DECODE_INTERFACE_PROBE}
         "#include \"vkvideo_parser/${DECODE_INTERFACE_HEADER}\"\n")
    set(DECODE_INTERFACE_PROBE_TARGET vk-video-dec-header-alone-${DECODE_INTERFACE_PROBE_NAME})
    add_library(${DECODE_INTERFACE_PROBE_TARGET} OBJECT EXCLUDE_FROM_ALL ${DECODE_INTERFACE_PROBE})
    set_target_properties(${DECODE_INTERFACE_PROBE_TARGET} PROPERTIES
                          CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_include_directories(${DECODE_INTERFACE_PROBE_TARGET} PRIVATE
                               ${CMAKE_CURRENT_SOURCE_DIR}/../../../include
                               ${VULKAN_HEADERS_INCLUDE_DIR}
                               ${VULKAN_VIDEO_APIS_INCLUDE}
                               ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
                               ${CMAKE_CURRENT_SOURCE_DIR}/../../../../common/libs/VkVideoDpb/include)
    target_compile_definitions(${DECODE_INTERFACE_PROBE_TARGET} PRIVATE ${DECODE_INTERFACE_PROBE_PLATFORMS})
    target_compile_options(${DECODE_INTERFACE_PROBE_TARGET} PRIVATE ${DECODE_INTERFACE_PROBE_WARNINGS})
    add_test(NAME vk-video-dec-header-alone-${DECODE_INTERFACE_HEADER}
             COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                     --target ${DECODE_INTERFACE_PROBE_TARGET} --config $<CONFIG>)
    # Two builds must not run in one build tree at once.
    set_tests_properties(vk-video-dec-header-alone-${DECODE_INTERFACE_HEADER} PROPERTIES
                         LABELS "device-free" RESOURCE_LOCK vk-video-build-tree)
endforeach()
