# Each public header of the decode interface compiles on its own: see
# header-alone/CMakeLists.txt.
add_subdirectory(header-alone)

# The status a surface reports for its last decode, without a device: the
# VkResult of each result status, and the job status that keeps what its query
# reported, also when that is available some time after the job's completion.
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
