# vkvideo-present: the presenter of the demos and test applications. It owns the window, the
# Vulkan surface, the swapchain and the present loop, on GLFW. It is a static library linked only
# by applications that present; no library of the samples links it or GLFW.
#
# The executables compile VkCodecUtils themselves (VulkanDeviceContext and the dispatch table), so
# this library is built with the same include paths and resolves those symbols in them.

include(Glfw)

add_library(vkvideo-present STATIC
    Shell.cpp
    Shell.h
    GlfwPresenter.cpp
    GlfwPresenter.h
)

target_include_directories(vkvideo-present
    PUBLIC
        ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
        ${VULKAN_VIDEO_APIS_INCLUDE}
        ${VULKAN_VIDEO_APIS_INCLUDE}/vulkan
        ${VULKAN_VIDEO_APIS_INCLUDE}/nvidia_utils/vulkan
)

target_compile_definitions(vkvideo-present PRIVATE VK_NO_PROTOTYPES)
if(WIN32)
    target_compile_definitions(vkvideo-present PRIVATE WIN32_LEAN_AND_MEAN)
endif()

target_link_libraries(vkvideo-present PRIVATE glfw)
# The sources include the generated dispatch table, which must exist before they compile.
add_dependencies(vkvideo-present GenerateDispatchTables)
set_target_properties(vkvideo-present PROPERTIES POSITION_INDEPENDENT_CODE ON)
