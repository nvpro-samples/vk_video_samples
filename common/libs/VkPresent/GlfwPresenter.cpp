/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "VkPresent/GlfwPresenter.h"

#include <cstdlib>
#include <cstring>
#include <mutex>

// The Vulkan types come from the samples' headers through Shell.h; GLFW declares its Vulkan
// functions against them.
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "Logger.h"

namespace {

std::mutex g_glfwLock;
bool g_glfwReady = false;

void OnGlfwError(int code, const char* description) { LOG_ERROR("GLFW error 0x%x: %s\n", code, description); }

// GLFW stays initialized for the rest of the process: the extension names it returns live until
// glfwTerminate(), and the device context keeps pointers to them.
bool InitGlfw() {
    std::lock_guard<std::mutex> lock(g_glfwLock);
    if (!g_glfwReady) {
        glfwSetErrorCallback(OnGlfwError);
        // VVS_PRESENT_PLATFORM selects the window system, for example X11 in a Wayland session.
        const char* platform = std::getenv("VVS_PRESENT_PLATFORM");
        if (platform != nullptr) {
            if (std::strcmp(platform, "x11") == 0) {
                glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
            } else if (std::strcmp(platform, "wayland") == 0) {
                glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WAYLAND);
            } else if (std::strcmp(platform, "win32") == 0) {
                glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WIN32);
            }
        }
        if (glfwInit() != GLFW_TRUE) {
            return false;
        }
        g_glfwReady = true;
    }
    return true;
}

}  // namespace

VkResult GlfwPresenter::GetRequiredInstanceExtensions(std::vector<const char*>& extensions) {
    extensions.clear();
    if (!InitGlfw()) {
        LOG_ERROR("No window system is available to present to.\n");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (glfwVulkanSupported() != GLFW_TRUE) {
        LOG_ERROR("GLFW found no Vulkan loader.\n");
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    uint32_t count = 0;
    const char** names = glfwGetRequiredInstanceExtensions(&count);
    if (names == nullptr) {
        LOG_ERROR("The window system offers no Vulkan surface extension.\n");
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    extensions.assign(names, names + count);
    return VK_SUCCESS;
}

VkResult GlfwPresenter::Create(const VulkanDeviceContext* vkDevCtx, const Configuration& configuration,
                               VkSharedBaseObj<Shell>& displayShell) {
    if (!InitGlfw()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    displayShell = std::make_shared<GlfwPresenter>(vkDevCtx, configuration);
    return displayShell ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

GlfwPresenter::GlfwPresenter(const VulkanDeviceContext* vkDevCtx, const Configuration& configuration)
    : Shell(vkDevCtx, configuration), m_window(nullptr), m_quitLoop(false) {}

GlfwPresenter::~GlfwPresenter() { CloseWindow(); }

bool GlfwPresenter::CanPresent(VkPhysicalDevice physicalDevice, uint32_t queueFamily) const {
    return glfwGetPhysicalDevicePresentationSupport(m_ctx.devCtx->getInstance(), physicalDevice, queueFamily) == GLFW_TRUE;
}

VkSurfaceKHR GlfwPresenter::CreateSurface(VkInstance instance) {
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    Shell::AssertSuccess(glfwCreateWindowSurface(instance, m_window, nullptr, &surface));
    return surface;
}

bool GlfwPresenter::OpenWindow() {
    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    m_window =
        glfwCreateWindow(m_settings.m_initialWidth, m_settings.m_initialHeight, m_settings.m_windowName.c_str(), nullptr, nullptr);
    if (m_window == nullptr) {
        return false;
    }
    glfwSetWindowUserPointer(m_window, this);
    glfwSetKeyCallback(m_window, OnKey);
    glfwSetWindowCloseCallback(m_window, OnClose);
    glfwSetFramebufferSizeCallback(m_window, OnFramebufferSize);
    return true;
}

void GlfwPresenter::CloseWindow() {
    if (m_window != nullptr) {
        glfwDestroyWindow(m_window);
        m_window = nullptr;
    }
}

void GlfwPresenter::HandleKey(int key) {
    FrameProcessor::Key frameKey = FrameProcessor::KEY_UNKNOWN;
    switch (key) {
        case GLFW_KEY_ESCAPE:
            frameKey = FrameProcessor::KEY_ESC;
            break;
        case GLFW_KEY_UP:
            frameKey = FrameProcessor::KEY_UP;
            break;
        case GLFW_KEY_DOWN:
            frameKey = FrameProcessor::KEY_DOWN;
            break;
        case GLFW_KEY_LEFT:
            frameKey = FrameProcessor::KEY_LEFT;
            break;
        case GLFW_KEY_RIGHT:
            frameKey = FrameProcessor::KEY_RIGHT;
            break;
        case GLFW_KEY_PAGE_UP:
            frameKey = FrameProcessor::KEY_PAGE_UP;
            break;
        case GLFW_KEY_PAGE_DOWN:
            frameKey = FrameProcessor::KEY_PAGE_DOWN;
            break;
        case GLFW_KEY_SPACE:
            frameKey = FrameProcessor::KEY_SPACE;
            break;
        default:
            break;
    }
    if (!m_frameProcessor->OnKey(frameKey)) {
        QuitLoop();
    }
}

void GlfwPresenter::HandleClose() {
    if (!m_frameProcessor->OnKey(FrameProcessor::KEY_SHUTDOWN)) {
        QuitLoop();
    } else {
        // The frame processor keeps running: the window stays open.
        glfwSetWindowShouldClose(m_window, GLFW_FALSE);
    }
}

void GlfwPresenter::OnKey(GLFWwindow* window, int key, int, int action, int) {
    if ((action == GLFW_PRESS) || (action == GLFW_REPEAT)) {
        static_cast<GlfwPresenter*>(glfwGetWindowUserPointer(window))->HandleKey(key);
    }
}

void GlfwPresenter::OnClose(GLFWwindow* window) { static_cast<GlfwPresenter*>(glfwGetWindowUserPointer(window))->HandleClose(); }

void GlfwPresenter::OnFramebufferSize(GLFWwindow* window, int width, int height) {
    // A minimized window has no extent to present to; the loop waits until it has one again.
    if ((width > 0) && (height > 0)) {
        static_cast<GlfwPresenter*>(glfwGetWindowUserPointer(window))->ResizeSwapchain(width, height);
    }
}

void GlfwPresenter::QuitLoop() {
    m_quitLoop = true;
    // Wakes a loop that waits for events, as it does while the window is minimized.
    glfwPostEmptyEvent();
}

void GlfwPresenter::RunLoop() {
    if (!OpenWindow()) {
        LOG_ERROR("Could not open a window to present to.\n");
        return;
    }
    CreateContext();

    int width = 0, height = 0;
    glfwGetFramebufferSize(m_window, &width, &height);
    ResizeSwapchain(width, height);

    m_quitLoop = false;
    while (!m_quitLoop) {
        glfwPollEvents();
        if (m_quitLoop) {
            break;
        }
        if (glfwGetWindowAttrib(m_window, GLFW_ICONIFIED) == GLFW_TRUE) {
            glfwWaitEvents();
            continue;
        }
        if (m_ctx.swapchainOutOfDate) {
            glfwGetFramebufferSize(m_window, &width, &height);
            if ((width == 0) || (height == 0)) {
                glfwWaitEvents();
                continue;
            }
            ResizeSwapchain(width, height, true);
        }

        if (!AcquireBackBuffer()) {
            continue;
        }
        PresentBackBuffer();
    }

    DestroyContext();
    CloseWindow();
}
