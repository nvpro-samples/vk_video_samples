# Each public header of the decode interface compiles on its own: a producer
# that includes only the header it uses, a VA-API driver or a packet recorder,
# must not depend on what another header happens to include first.
#
# Syntax-only, at -std=c++17 with warnings as errors and the window-system
# defines a consumer may have, against the Vulkan headers the build uses.
foreach(DECODE_INTERFACE_HEADER VkVideoDecodePacket.h VkVideoDecodeDevice.h)
    string(REPLACE "." "_" DECODE_INTERFACE_PROBE_NAME ${DECODE_INTERFACE_HEADER})
    set(DECODE_INTERFACE_PROBE ${CMAKE_CURRENT_BINARY_DIR}/${DECODE_INTERFACE_PROBE_NAME}_alone.cpp)
    file(WRITE ${DECODE_INTERFACE_PROBE}
         "#include \"vkvideo_parser/${DECODE_INTERFACE_HEADER}\"\nint main() { return 0; }\n")
    add_test(NAME vk-video-dec-header-alone-${DECODE_INTERFACE_HEADER}
             COMMAND ${CMAKE_CXX_COMPILER}
                     -std=c++17 -fsyntax-only
                     -Wall -Wextra -Werror
                     -I${CMAKE_CURRENT_SOURCE_DIR}/../../include
                     -I${VULKAN_HEADERS_INCLUDE_DIR}
                     -I${VULKAN_VIDEO_APIS_INCLUDE}
                     -I${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
                     -I${CMAKE_CURRENT_SOURCE_DIR}/../../../common/libs/VkVideoDpb/include
                     -DVK_USE_PLATFORM_XLIB_KHR
                     -DVK_USE_PLATFORM_XCB_KHR
                     -DVK_USE_PLATFORM_WAYLAND_KHR
                     ${DECODE_INTERFACE_PROBE})
    set_tests_properties(vk-video-dec-header-alone-${DECODE_INTERFACE_HEADER} PROPERTIES LABELS "device-free")
endforeach()

# The status a surface reports for its last decode, without a device: the
# VkResult of each result status, and the job status that reads its query once.
find_package(Threads REQUIRED)
add_executable(vk-video-dec-status-test src/DecodeStatusTest.cpp)
target_include_directories(vk-video-dec-status-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs
    ${VULKAN_HEADERS_INCLUDE_DIR}
    ${VULKAN_VIDEO_APIS_INCLUDE}
    ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../common/libs/VkVideoDpb/include)
target_link_libraries(vk-video-dec-status-test PRIVATE Threads::Threads)
add_test(NAME DecodeSurfaceStatus COMMAND vk-video-dec-status-test)
set_tests_properties(DecodeSurfaceStatus PROPERTIES LABELS "device-free")

# The access record of a surface, without a device: a read waits for the last write only, a write
# waits for the last write and every read since, one entry per timeline.
add_executable(vk-video-dec-surface-access-test src/SurfaceAccessTest.cpp)
target_include_directories(vk-video-dec-surface-access-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../libs
    ${VULKAN_HEADERS_INCLUDE_DIR}
    ${VULKAN_VIDEO_APIS_INCLUDE}
    ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../common/libs/VkVideoDpb/include)
target_link_libraries(vk-video-dec-surface-access-test PRIVATE Threads::Threads)
add_test(NAME DecodeSurfaceAccess COMMAND vk-video-dec-surface-access-test)
set_tests_properties(DecodeSurfaceAccess PROPERTIES LABELS "device-free")
