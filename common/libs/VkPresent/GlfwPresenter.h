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

#ifndef GLFW_PRESENTER_H
#define GLFW_PRESENTER_H

#include <atomic>
#include <vector>

#include "VkPresent/Shell.h"

struct GLFWwindow;

// The demos' presenter: a Shell whose window, events and Vulkan surface come from GLFW. GLFW chooses
// the window system at run time, Wayland when the session offers it and X11 otherwise, Win32 on
// Windows; VVS_PRESENT_PLATFORM=x11|wayland|win32 asks for one. Only the demos and test applications
// that present link it.
class GlfwPresenter : public Shell {
   public:
    // Initializes GLFW for the process, once, and returns the instance extensions its surfaces need.
    // Fails when no window system can be opened, for example without a display.
    static VkResult GetRequiredInstanceExtensions(std::vector<const char*>& extensions);

    // Creates the shell. GetRequiredInstanceExtensions() must have succeeded first.
    static VkResult Create(const VulkanDeviceContext* vkDevCtx, const Configuration& configuration,
                           VkSharedBaseObj<Shell>& displayShell);

    GlfwPresenter(const VulkanDeviceContext* vkDevCtx, const Configuration& configuration);
    ~GlfwPresenter() override;

    bool CanPresent(VkPhysicalDevice physicalDevice, uint32_t queueFamily) const override;

    // Opens the window, presents until the frame processor or the user ends the loop, then closes it.
    void RunLoop() override;
    // Ends the loop from any thread.
    void QuitLoop() override;

   private:
    VkSurfaceKHR CreateSurface(VkInstance instance) override;

    bool OpenWindow();
    void CloseWindow();
    void HandleKey(int key);
    void HandleClose();

    static void OnKey(GLFWwindow* window, int key, int scancode, int action, int mods);
    static void OnClose(GLFWwindow* window);
    static void OnFramebufferSize(GLFWwindow* window, int width, int height);

    GLFWwindow* m_window;
    std::atomic<bool> m_quitLoop;
};

#endif  // GLFW_PRESENTER_H
