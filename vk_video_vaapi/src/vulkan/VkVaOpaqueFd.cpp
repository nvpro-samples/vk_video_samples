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

#if VA_API_SUPPORT

#include "VkVaOpaqueFd.h"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "VkCodecUtils/VkImageResource.h"

namespace vk::video::vaapi {
namespace {
constexpr auto kMemory = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr auto kSync = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr uint64_t kTimeout = 10'000'000'000ull;
}  // namespace

std::unique_ptr<VkVaOpaqueLease> VkVaOpaqueLease::TryCreate(VkVaDevice& device, VkFormat format, VkExtent2D extent,
                                                            bool encodeInput) {
    const char* enabled = getenv("VULKAN_VA_OPAQUE_FD");
    auto& vk = device.vkDevCtx;
    if (!enabled || strcmp(enabled, "1") || !vk.FindRequiredDeviceExtension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) ||
        !vk.FindRequiredDeviceExtension(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
        return {};
    }
    const auto physical = vk.getPhysicalDevice();
    VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkPhysicalDeviceExternalSemaphoreInfo sem = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, &type, kSync};
    VkExternalSemaphoreProperties caps = {VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vk.GetPhysicalDeviceExternalSemaphoreProperties(physical, &sem, &caps);
    constexpr uint32_t required = VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    if ((caps.externalSemaphoreFeatures & required) != required) {
        return {};
    }
    VkPhysicalDeviceExternalImageFormatInfo ext = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, nullptr, kMemory};
    VkPhysicalDeviceImageFormatInfo2 query = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ext};
    query.format = format;
    query.type = VK_IMAGE_TYPE_2D;
    query.tiling = VK_IMAGE_TILING_OPTIMAL;
    query.usage = device.SurfaceUsage(format);
    if (encodeInput) {
        query.usage |= VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
    }
    query.flags = VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR;
    VkExternalImageFormatProperties external = {VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 properties = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &external};
    constexpr uint32_t both = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
    if (vk.GetPhysicalDeviceImageFormatProperties2(physical, &query, &properties) != VK_SUCCESS ||
        (external.externalMemoryProperties.externalMemoryFeatures & both) != both ||
        extent.width > properties.imageFormatProperties.maxExtent.width ||
        extent.height > properties.imageFormatProperties.maxExtent.height) {
        return {};
    }

    std::unique_ptr<VkVaOpaqueLease> lease(new VkVaOpaqueLease(device));
    auto& desc = lease->m_description;
    desc.size = sizeof(desc);
    desc.memory_fd = desc.timeline_fd = -1;
    desc.flags = query.flags;
    desc.usage = query.usage;
    desc.format = format;
    desc.width = extent.width;
    desc.height = extent.height;
    desc.dedicated =
        (external.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
    VkPhysicalDeviceIDProperties ids = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 deviceProps = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids};
    vk.GetPhysicalDeviceProperties2(physical, &deviceProps);
    memcpy(desc.device_uuid, ids.deviceUUID, VK_UUID_SIZE);
    memcpy(desc.driver_uuid, ids.driverUUID, VK_UUID_SIZE);
    // Match VkVideoDecodeDevice::SharingFamilies, including order and duplicate removal.
    uint32_t extra[2];
    const auto count = device.SurfaceSharingFamilies(encodeInput, extra);
    desc.families[0] = static_cast<uint32_t>(vk.GetVideoDecodeQueueFamilyIdx());
    desc.family_count = 1;
    for (uint32_t i = 0; i < count; ++i) {
        const auto end = desc.families + desc.family_count;
        if (std::find(desc.families, end, extra[i]) == end) {
            desc.families[desc.family_count++] = extra[i];
        }
    }
    if (desc.family_count == 1) {
        desc.family_count = 0;
    }
    return lease;
}

void VkVaOpaqueLease::Reset() {
    if (m_timeline != VK_NULL_HANDLE) {
        auto& vk = m_device.vkDevCtx;
        vk.DestroySemaphore(vk.getDevice(), m_timeline, nullptr);
        m_timeline = VK_NULL_HANDLE;
    }
    m_busy = false;
}

VkVaOpaqueLease::~VkVaOpaqueLease() { Reset(); }

VkResult VkVaOpaqueLease::Transfer(const dec::SurfaceAccess& access, bool release, uint64_t* completed) {
    // Keep both halves of the external transfer in GENERAL. Restore the actual VA layout on return.
    const auto record = [&](VkCommandBuffer cmd) {
        constexpr auto all = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        constexpr auto memory = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.image = access.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        const auto localTransition = [&] {
            if (access.layout == VK_IMAGE_LAYOUT_GENERAL) {
                return;
            }
            barrier.oldLayout = release ? access.layout : VK_IMAGE_LAYOUT_GENERAL;
            barrier.newLayout = release ? VK_IMAGE_LAYOUT_GENERAL : access.layout;
            barrier.srcStageMask = barrier.dstStageMask = all;
            barrier.srcAccessMask = barrier.dstAccessMask = memory;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            m_device.vkDevCtx.CmdPipelineBarrier2KHR(cmd, &dependency);
        };
        if (release) {
            localTransition();
        }
        uint32_t local = access.sharingMode == VK_SHARING_MODE_CONCURRENT ? VK_QUEUE_FAMILY_IGNORED : m_device.CommandFamily();
        barrier.oldLayout = barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = release ? local : VK_QUEUE_FAMILY_EXTERNAL;
        barrier.dstQueueFamilyIndex = release ? VK_QUEUE_FAMILY_EXTERNAL : local;
        barrier.srcStageMask = release ? all : VK_PIPELINE_STAGE_2_NONE;
        barrier.dstStageMask = release ? VK_PIPELINE_STAGE_2_NONE : all;
        barrier.srcAccessMask = release ? memory : VK_ACCESS_2_NONE;
        barrier.dstAccessMask = release ? VK_ACCESS_2_NONE : memory;
        m_device.vkDevCtx.CmdPipelineBarrier2KHR(cmd, &dependency);
        if (!release) {
            localTransition();
        }
    };
    return m_device.RunOpaqueTransfer(record, access, m_timeline, release, completed);
}

VAStatus VkVaOpaqueLease::Export(dec::SurfaceId id, uint32_t width, uint32_t height, VkvaOpaqueFrame& output) {
    if (Busy()) {
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
    if (output.size != sizeof(output)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    auto& decode = *m_device.decodeDevice;
    auto& vk = m_device.vkDevCtx;
    const auto dev = vk.getDevice();
    const auto source = decode.FindSurface(id);
    if (!source || source->exportHandleTypes != kMemory || source->usage != m_description.usage || source->arrayLayer != 0) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    const auto ready = decode.WaitSurface(id, kTimeout);
    if (ready != VK_SUCCESS) {
        return ready == VK_TIMEOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_DECODING_ERROR;
    }
    dec::SurfaceAccess access{};
    if (decode.GetSurfaceAccess(id, dec::SurfaceAccessKind::Write, &access) != VK_SUCCESS ||
        access.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    VkvaOpaqueFrame desc = m_description;
    desc.visible_width = width;
    desc.visible_height = height;
    desc.memory_type_index = source->image->GetMemoryTypeIndex();
    // Mirror VkImageResource::CreateExportable and VulkanDeviceMemoryImpl's alignment rule.
    VkMemoryDedicatedRequirements dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 requirements = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
    VkImageMemoryRequirementsInfo2 info = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, nullptr, access.image};
    vk.GetImageMemoryRequirements2(dev, &info, &requirements);
    desc.dedicated |= dedicated.requiresDedicatedAllocation;
    const auto& req = requirements.memoryRequirements;
    desc.allocation_size = desc.dedicated ? req.size : (req.size + req.alignment - 1) & ~(req.alignment - 1);

    // Export both descriptors before giving up ownership. A failed export leaves the VA image usable.
    VkExportSemaphoreCreateInfo exportInfo = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr, kSync};
    VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, &exportInfo, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo create = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
    VkResult result = vk.CreateSemaphore(dev, &create, nullptr, &m_timeline);
    if (result != VK_SUCCESS) {
        return VkVaStatusOf(result);
    }
    VkSemaphoreGetFdInfoKHR semaphore = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, m_timeline, kSync};
    result = vk.GetSemaphoreFdKHR(dev, &semaphore, &desc.timeline_fd);
    if (result == VK_SUCCESS) {
        result = source->image->ExportNativeHandle(kMemory, &desc.memory_fd);
    }
    uint64_t completed = 0;
    if (result == VK_SUCCESS) {
        result = Transfer(access, true, &completed);
    }
    if (result != VK_SUCCESS) {
        if (desc.memory_fd >= 0) close(desc.memory_fd);
        if (desc.timeline_fd >= 0) close(desc.timeline_fd);
        Reset();
        return VkVaStatusOf(result);
    }
    m_busy = true;
    output = desc;
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaOpaqueLease::Reclaim(dec::SurfaceId id, uint64_t timeoutNs) {
    if (!Busy()) {
        return VA_STATUS_SUCCESS;
    }
    // Never enqueue an unfulfilled external wait on the driver's shared copy queue.
    const uint64_t done = 2;
    VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &m_timeline, &done};
    auto& vk = m_device.vkDevCtx;
    VkResult result = vk.WaitSemaphores(vk.getDevice(), &wait, std::min(timeoutNs, kTimeout));
    if (result != VK_SUCCESS) {
        return result == VK_TIMEOUT ? VA_STATUS_ERROR_TIMEDOUT : VkVaStatusOf(result);
    }
    dec::SurfaceAccess access{};
    auto& decode = *m_device.decodeDevice;
    result = decode.GetSurfaceAccess(id, dec::SurfaceAccessKind::Write, &access);
    uint64_t completed = 0;
    if (result == VK_SUCCESS) {
        result = Transfer(access, false, &completed);
    }
    if (result == VK_SUCCESS) {
        result = decode.SetSurfaceAccess(id, dec::SurfaceAccessKind::Write, access.layout, m_device.copyTimeline, completed);
    }
    if (result != VK_SUCCESS) {
        return VkVaStatusOf(result);
    }
    Reset();
    return VA_STATUS_SUCCESS;
}

}  // namespace vk::video::vaapi

#endif  // VA_API_SUPPORT
