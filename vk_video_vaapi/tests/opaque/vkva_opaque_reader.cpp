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

// A second Vulkan device consumes one frame. It shares no driver objects with the producer.
#include "vkva_opaque_reader.h"

#include <fcntl.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <vector>

namespace {

bool Fail(const char* reason) {
    fprintf(stderr, "vkva-opaque-reader: %s\n", reason);
    return false;
}

bool Check(VkResult status, const char* operation) {
    if (status != VK_SUCCESS) {
        fprintf(stderr, "vkva-opaque-reader: %s returned %d\n", operation, status);
    }
    return status == VK_SUCCESS;
}

#define VKVA_TRY(call)                           \
    do {                                         \
        if (!Check((call), #call)) return false; \
    } while (false)

template <typename T>
T Info(VkStructureType type) {
    T info = {};
    info.sType = type;
    return info;
}

// Each successful OPAQUE_FD import consumes exactly the duplicate passed to it.
int Duplicate(int fd) {
    const int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) {
        perror("vkva-opaque-reader: duplicate fd");
    }
    return copy;
}

struct Reader {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t family = VK_QUEUE_FAMILY_IGNORED;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory pixels = VK_NULL_HANDLE;
    VkSemaphore timeline = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory readback = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool pending = false;

    ~Reader() {
        // This is a standalone test. On timeout, leave live resources to process exit.
        if (pending) {
            return;
        }
        if (device) {
            vkDestroyFence(device, fence, nullptr);
            vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, readback, nullptr);
            vkDestroySemaphore(device, timeline, nullptr);
            vkDestroyImage(device, image, nullptr);
            vkFreeMemory(device, pixels, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        vkDestroyInstance(instance, nullptr);
    }

    bool Open(const VkvaOpaqueFrame& frame);
    bool Import(const VkvaOpaqueFrame& frame);
    bool Copy(const VkvaOpaqueFrame& frame, VkDeviceSize lumaBytes, void* dst);
};

bool Reader::Open(const VkvaOpaqueFrame& frame) {
    auto app = Info<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.apiVersion = VK_API_VERSION_1_3;
    auto create = Info<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    create.pApplicationInfo = &app;
    VKVA_TRY(vkCreateInstance(&create, nullptr, &instance));
    uint32_t count = 0;
    VKVA_TRY(vkEnumeratePhysicalDevices(instance, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count);
    VKVA_TRY(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
    for (uint32_t i = 0; i < count; i++) {
        auto ids = Info<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
        auto properties = Info<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        properties.pNext = &ids;
        vkGetPhysicalDeviceProperties2(devices[i], &properties);
        if (!memcmp(ids.deviceUUID, frame.device_uuid, VK_UUID_SIZE) && !memcmp(ids.driverUUID, frame.driver_uuid, VK_UUID_SIZE)) {
            if (properties.properties.apiVersion < VK_API_VERSION_1_3) {
                return Fail("the test reader needs Vulkan 1.3");
            }
            physical = devices[i];
            break;
        }
    }
    if (!physical) {
        return Fail("no matching device and driver UUIDs");
    }

    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> queues(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, queues.data());
    for (uint32_t i = 0; i < frame.family_count; i++) {
        const uint32_t index = frame.families[i];
        if (index >= count || std::find(frame.families, frame.families + i, index) != frame.families + i) {
            return Fail("invalid sharing family list");
        }
    }
    for (uint32_t i = 0; i < (frame.family_count ? frame.family_count : count); i++) {
        const uint32_t index = frame.family_count ? frame.families[i] : i;
        const auto& q = queues[index];
        // The crop must also meet the transfer granularity in the half-size UV plane.
        const auto fits = [](uint32_t visible, uint32_t extent, uint32_t alignment) {
            return visible == extent || (alignment && (visible / 2) % alignment == 0);
        };
        if (q.queueCount && (q.queueFlags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) &&
            fits(frame.visible_width, frame.width, q.minImageTransferGranularity.width) &&
            fits(frame.visible_height, frame.height, q.minImageTransferGranularity.height)) {
            family = index;
            break;
        }
    }
    if (family == VK_QUEUE_FAMILY_IGNORED) {
        return Fail("no eligible transfer queue for the visible image");
    }

    const char* extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
                                VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
                                VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME};
    auto video =
        Info<VkPhysicalDeviceVideoMaintenance1FeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR);
    video.videoMaintenance1 = VK_TRUE;
    auto sync = Info<VkPhysicalDeviceSynchronization2Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES);
    sync.pNext = &video;
    sync.synchronization2 = VK_TRUE;
    auto sem = Info<VkPhysicalDeviceTimelineSemaphoreFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
    sem.pNext = &sync;
    sem.timelineSemaphore = VK_TRUE;
    const float priority = 1.0f;
    auto queue = Info<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queue.queueFamilyIndex = family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    auto info = Info<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    info.pNext = &sem;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.ppEnabledExtensionNames = extensions;
    info.enabledExtensionCount = std::size(extensions) - ((frame.usage & VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR) ? 0 : 1);
    VKVA_TRY(vkCreateDevice(physical, &info, nullptr, &device));
    return true;
}

bool Reader::Import(const VkvaOpaqueFrame& frame) {
    auto external = Info<VkExternalMemoryImageCreateInfo>(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    auto info = Info<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    info.pNext = &external;
    info.flags = frame.flags;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = static_cast<VkFormat>(frame.format);
    info.extent = {frame.width, frame.height, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = frame.usage;
    info.sharingMode = frame.family_count ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    info.queueFamilyIndexCount = frame.family_count;
    info.pQueueFamilyIndices = frame.family_count ? frame.families : nullptr;
    VKVA_TRY(vkCreateImage(device, &info, nullptr, &image));

    auto imageInfo = Info<VkImageMemoryRequirementsInfo2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2);
    imageInfo.image = image;
    auto dedicated = Info<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    auto req = Info<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
    req.pNext = &dedicated;
    vkGetImageMemoryRequirements2(device, &imageInfo, &req);
    // OPAQUE_FD requires the producer's exact size and type. vkGetMemoryFdPropertiesKHR
    // is for other handle types and cannot supply these values for this import.
    if (frame.allocation_size < req.memoryRequirements.size || frame.memory_type_index >= VK_MAX_MEMORY_TYPES ||
        !(req.memoryRequirements.memoryTypeBits & (1u << frame.memory_type_index)) ||
        (dedicated.requiresDedicatedAllocation && !frame.dedicated)) {
        return Fail("incompatible memory allocation");
    }
    auto dedicatedInfo = Info<VkMemoryDedicatedAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
    dedicatedInfo.image = image;
    auto importInfo = Info<VkImportMemoryFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
    importInfo.pNext = frame.dedicated ? &dedicatedInfo : nullptr;
    importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    auto alloc = Info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    alloc.pNext = &importInfo;
    alloc.memoryTypeIndex = frame.memory_type_index;
    alloc.allocationSize = frame.allocation_size;
    importInfo.fd = Duplicate(frame.memory_fd);
    if (importInfo.fd < 0) {
        return false;
    }
    if (!Check(vkAllocateMemory(device, &alloc, nullptr, &pixels), "import image memory")) {
        close(importInfo.fd);
        return false;
    }
    VKVA_TRY(vkBindImageMemory(device, image, pixels, 0));

    auto importFd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(vkGetDeviceProcAddr(device, "vkImportSemaphoreFdKHR"));
    if (!importFd) {
        return Fail("vkImportSemaphoreFdKHR unavailable");
    }
    auto type = Info<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    auto query = Info<VkPhysicalDeviceExternalSemaphoreInfo>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO);
    query.pNext = &type;
    query.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    auto properties = Info<VkExternalSemaphoreProperties>(VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES);
    vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &query, &properties);
    if (!(properties.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT)) {
        return Fail("timeline semaphore import unavailable");
    }
    auto semaphore = Info<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    semaphore.pNext = &type;
    VKVA_TRY(vkCreateSemaphore(device, &semaphore, nullptr, &timeline));
    auto payload = Info<VkImportSemaphoreFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR);
    payload.semaphore = timeline;
    payload.handleType = query.handleType;
    payload.fd = Duplicate(frame.timeline_fd);
    if (payload.fd < 0) {
        return false;
    }
    if (!Check(importFd(device, &payload), "vkImportSemaphoreFdKHR")) {
        close(payload.fd);
        return false;
    }
    return true;
}

bool Reader::Copy(const VkvaOpaqueFrame& frame, VkDeviceSize lumaBytes, void* dst) {
    auto output = Info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    output.size = lumaBytes + lumaBytes / 2;
    output.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    output.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKVA_TRY(vkCreateBuffer(device, &output, nullptr, &buffer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    const auto required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    auto alloc = Info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    alloc.allocationSize = requirements.size;
    alloc.memoryTypeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
        const auto flags = memory.memoryTypes[i].propertyFlags;
        if ((requirements.memoryTypeBits & (1u << i)) && ((flags & required) == required)) {
            alloc.memoryTypeIndex = i;
            if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
                break;
            }
        }
    }
    if (alloc.memoryTypeIndex == UINT32_MAX) {
        return Fail("no coherent host readback memory");
    }
    VKVA_TRY(vkAllocateMemory(device, &alloc, nullptr, &readback));
    VKVA_TRY(vkBindBufferMemory(device, buffer, readback, 0));

    auto create = Info<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    create.queueFamilyIndex = family;
    VKVA_TRY(vkCreateCommandPool(device, &create, nullptr, &pool));
    auto allocate = Info<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocate.commandPool = pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer cmd;
    VKVA_TRY(vkAllocateCommandBuffers(device, &allocate, &cmd));
    auto begin = Info<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKVA_TRY(vkBeginCommandBuffer(cmd, &begin));

    // Preserve the producer's GENERAL layout for both planes throughout the handoff.
    const auto barrier = [&](bool acquire) {
        const uint32_t local = frame.family_count ? VK_QUEUE_FAMILY_IGNORED : family;
        auto transfer = Info<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
        transfer.srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : local;
        transfer.dstQueueFamilyIndex = acquire ? local : VK_QUEUE_FAMILY_EXTERNAL;
        transfer.oldLayout = transfer.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        transfer.image = image;
        transfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (acquire) {
            transfer.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            transfer.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        } else {
            transfer.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            transfer.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        }
        auto host = Info<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
        host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        auto dependency = Info<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &transfer;
        dependency.memoryBarrierCount = acquire ? 0 : 1;
        dependency.pMemoryBarriers = &host;
        vkCmdPipelineBarrier2(cmd, &dependency);
    };
    barrier(true);
    VkBufferImageCopy planes[2] = {};
    planes[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
    planes[0].imageExtent = {frame.visible_width, frame.visible_height, 1};
    planes[1].bufferOffset = lumaBytes;
    planes[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
    planes[1].imageExtent = {frame.visible_width / 2, frame.visible_height / 2, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 2, planes);
    barrier(false);
    VKVA_TRY(vkEndCommandBuffer(cmd));

    auto wait = Info<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
    wait.semaphore = timeline;
    wait.value = 1;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    auto signal = wait;
    signal.value = 2;
    auto command = Info<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
    command.commandBuffer = cmd;
    auto submit = Info<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
    submit.waitSemaphoreInfoCount = submit.signalSemaphoreInfoCount = submit.commandBufferInfoCount = 1;
    submit.pWaitSemaphoreInfos = &wait;
    submit.pSignalSemaphoreInfos = &signal;
    submit.pCommandBufferInfos = &command;
    auto fenceInfo = Info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    VKVA_TRY(vkCreateFence(device, &fenceInfo, nullptr, &fence));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    VKVA_TRY(vkQueueSubmit2(queue, 1, &submit, fence));
    const VkResult status = vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000ULL);
    pending = status != VK_SUCCESS && status != VK_ERROR_DEVICE_LOST;
    if (!Check(status, "waiting for image readback and release")) {
        return false;
    }
    void* mapped = nullptr;
    VKVA_TRY(vkMapMemory(device, readback, 0, output.size, 0, &mapped));
    memcpy(dst, mapped, static_cast<size_t>(output.size));
    vkUnmapMemory(device, readback);
    return true;
}

#undef VKVA_TRY
}  // namespace

extern "C" int vkvaReadOpaqueFd(const VkvaOpaqueFrame* frame, void* dst, size_t capacity) {
    if (!frame || !dst || frame->size != sizeof(*frame) || frame->memory_fd < 0 || frame->timeline_fd < 0 ||
        frame->memory_fd == frame->timeline_fd || frame->family_count == 1 || frame->family_count > std::size(frame->families) ||
        !frame->visible_width || !frame->visible_height || frame->visible_width > frame->width ||
        frame->visible_height > frame->height ||
        ((frame->width | frame->height | frame->visible_width | frame->visible_height) & 1u) ||
        !(frame->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(frame->usage & VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR) ||
        !(frame->flags & VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR) || (frame->flags & VK_IMAGE_CREATE_DISJOINT_BIT)) {
        Fail("invalid opaque frame descriptor");
        return 1;
    }
    const bool p010 = frame->format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const uint64_t samples = uint64_t(frame->visible_width) * frame->visible_height;
    if ((!p010 && frame->format != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) || samples / 2 > capacity / (p010 ? 6 : 3)) {
        Fail("unsupported format or insufficient destination capacity");
        return 1;
    }
    Reader reader;
    return (reader.Open(*frame) && reader.Import(*frame) && reader.Copy(*frame, samples * (p010 ? 2 : 1), dst)) ? 0 : 1;
}
