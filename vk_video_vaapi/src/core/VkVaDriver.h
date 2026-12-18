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
 * VkVaDriver.h: the VA driver core of one display.
 *
 * It implements every VA entry point libva requires, owns the object tables and the picture records,
 * and hands device work to a backend. Environment:
 *   VULKAN_VA_LOG          error (default), warning, info or debug
 *   VULKAN_VA_CAPTURE_DIR  writes a capture of every display into this directory (VkVaTrace.h)
 * Messages go to libva's error and info callbacks, never to stdout, which belongs to the application.
 */

#ifndef VK_VA_DRIVER_H_
#define VK_VA_DRIVER_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_backend.h>

#include <memory>
#include <string>

#include "VkVaBackend.h"
#include "VkVaObjects.h"
#include "VkVaTrace.h"

// libva at VA-API 1.M looks for __vaDriverInit_1_M down to __vaDriverInit_1_0 and calls the first it
// finds. A driver exports __vaDriverInit_1_0, so that every libva 2.x loads it, and the version of the
// headers it was built with. The vtable has the same size since VA-API 1.0, so filling it whole is
// safe on any libva 2.x.
#define VKVA_DRIVER_INIT_NAME_(major, minor) __vaDriverInit_##major##_##minor
#define VKVA_DRIVER_INIT_NAME(major, minor) VKVA_DRIVER_INIT_NAME_(major, minor)
#define VKVA_DRIVER_INIT_CURRENT VKVA_DRIVER_INIT_NAME(VA_MAJOR_VERSION, VA_MINOR_VERSION)

#define VKVA_VERSION_STRING "0.1.0"

namespace vk {
namespace video {
namespace vaapi {

enum class VkVaLogLevel { Error = 0, Warning = 1, Info = 2, Debug = 3 };

class VkVaDriver {
   public:
    // Sets up ctx for a display: its driver data, vtable, limits and vendor string.
    static VAStatus Initialize(VADriverContextP ctx, std::unique_ptr<VkVaBackend> backend);

    static VkVaDriver* From(VADriverContextP ctx) { return static_cast<VkVaDriver*>(ctx->pDriverData); }

    VkVaDriver(VADriverContextP ctx, std::unique_ptr<VkVaBackend> backend);
    ~VkVaDriver();

    void Log(VkVaLogLevel level, const char* format, ...) __attribute__((format(printf, 3, 4)));

    const VADriverContextP ctx;
    const std::unique_ptr<VkVaBackend> backend;
    VkVaObjectTable<VkVaConfig> configs{VkVaObjectKind::Config};
    VkVaObjectTable<VkVaContext> contexts{VkVaObjectKind::Context};
    VkVaObjectTable<VkVaSurface> surfaces{VkVaObjectKind::Surface};
    VkVaObjectTable<VkVaBuffer> buffers{VkVaObjectKind::Buffer};
    VkVaObjectTable<VkVaImage> images{VkVaObjectKind::Image};
    VkVaTraceWriter capture;

   private:
    VkVaLogLevel m_logLevel = VkVaLogLevel::Error;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_DRIVER_H_
