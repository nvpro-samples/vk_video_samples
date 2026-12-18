/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * VkVaVulkanBackend.h: the VA driver core of a display over Vulkan Video (VkVaVulkanBackend.cpp).
 */

#ifndef VK_VA_VULKAN_BACKEND_H_
#define VK_VA_VULKAN_BACKEND_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_backend.h>

namespace vk {
namespace video {
namespace vaapi {

// __vaDriverInit_1_*: the device of the display's DRM node (VkVaDevice.h), and the driver core over
// it. Fails, so that libva tries its next driver, when no Vulkan device drives the node.
VAStatus VkVaInitVulkanDriver(VADriverContextP ctx);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_VULKAN_BACKEND_H_
