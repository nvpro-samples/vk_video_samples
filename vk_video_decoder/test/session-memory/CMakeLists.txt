# The memory a decode session binds, at the stream's size and at the device's largest.
#
# vk-video-session-memory creates a decode session for each codec and profile the
# device decodes, at a list of picture sizes and at the device's largest, with
# the DPB slots the decoder gives that codec's sessions, and prints the memory
# the session asks for. It binds nothing and decodes nothing.

set(VKCODECUTILS_DIR ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}/VkCodecUtils)
add_executable(vk-video-session-memory
    Main.cpp
    ${VKCODECUTILS_DIR}/VulkanDeviceContext.cpp
    ${VKCODECUTILS_DIR}/Helpers.cpp
    ${VKCODECUTILS_DIR}/nvVkFormats.cpp
    ${VK_DISPATCH_TABLE_SOURCE}
    ${VK_DISPATCH_TABLE_HEADER}
    )
add_dependencies(vk-video-session-memory GenerateDispatchTables)
target_compile_definitions(vk-video-session-memory PRIVATE
    VK_NO_PROTOTYPES
    VK_ENABLE_BETA_EXTENSIONS
    VK_USE_VIDEO_QUEUE
    VK_USE_VIDEO_DECODE_QUEUE
    VK_USE_VIDEO_ENCODE_QUEUE)
target_include_directories(vk-video-session-memory PRIVATE
    ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
    ${CMAKE_CURRENT_BINARY_DIR}/../../)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(vk-video-session-memory PRIVATE dl pthread)
endif()
set_target_properties(vk-video-session-memory PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
