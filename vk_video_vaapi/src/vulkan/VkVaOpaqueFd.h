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

#pragma once

#if VA_API_SUPPORT

#include "VkVaDevice.h"
#include "va_vulkan_opaque_fd.h"

namespace vk::video::vaapi {

// A test client serializes all accesses to a surface, including reads as a reference.
// One read-only handoff owns one timeline. Never reuse the payload across clients.
class VkVaOpaqueLease {
   public:
    static std::unique_ptr<VkVaOpaqueLease> TryCreate(VkVaDevice& device, VkFormat format, VkExtent2D extent, bool encodeInput);
    ~VkVaOpaqueLease();
    bool Busy() const { return m_busy.load(); }
    VAStatus Export(dec::SurfaceId id, uint32_t width, uint32_t height, VkvaOpaqueFrame& output);
    VAStatus Reclaim(dec::SurfaceId id, uint64_t timeoutNs);

   private:
    explicit VkVaOpaqueLease(VkVaDevice& device) : m_device(device) {}
    VkResult Transfer(const dec::SurfaceAccess& access, bool release, uint64_t* completed);
    void Reset();
    VkVaDevice& m_device;
    VkvaOpaqueFrame m_description{};
    VkSemaphore m_timeline = VK_NULL_HANDLE;
    std::atomic<bool> m_busy{false};
};

}  // namespace vk::video::vaapi

#endif  // VA_API_SUPPORT
