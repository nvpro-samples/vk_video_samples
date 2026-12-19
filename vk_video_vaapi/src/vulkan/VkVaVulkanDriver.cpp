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
 * vulkan_drv_video.so: the init functions libva calls (VkVaDriver.h explains the two names).
 *
 *   LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=<build>/vk_video_vaapi/drivers \
 *   ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i <stream> ...
 */

#if VA_API_SUPPORT

#include "VkVaDriver.h"
#include "VkVaVulkanBackend.h"

extern "C" {

__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx);
__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx) {
    return vk::video::vaapi::VkVaInitVulkanDriver(ctx);
}

#if VA_MINOR_VERSION > 0
__attribute__((visibility("default"))) VAStatus VKVA_DRIVER_INIT_CURRENT(VADriverContextP ctx);
__attribute__((visibility("default"))) VAStatus VKVA_DRIVER_INIT_CURRENT(VADriverContextP ctx) {
    return vk::video::vaapi::VkVaInitVulkanDriver(ctx);
}
#endif

}  // extern "C"

#endif  // VA_API_SUPPORT
