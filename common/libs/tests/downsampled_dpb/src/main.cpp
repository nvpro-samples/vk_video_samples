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

// vk_downsampled_dpb_test: DPB images created for VK_NV_video_encode_downsampled_pictures, whose
// downsampled reconstructions the implementation keeps with the DPB pictures, against the same
// images created without VkVideoEncodeDownsampledPictureImageCreateInfoNV, per encode codec the
// device supports:
//
//   maxmip    vkGetPhysicalDeviceImageFormatProperties2 reports maxMipLevels 1 for an NV12 encode
//             DPB image with the structure
//
// and, where the implementation supports NV12 encode DPB images with storage and transfer usage
// (VK_IMAGE_CREATE_EXTENDED_USAGE_BIT), with and without the structure:
//
//   layers    every layer of level 0, uploaded with copies, reads back texel-exact through 2D_ARRAY
//             storage views of each plane in a compute shader
//   imgsize   imageSize() of a 2D_ARRAY storage view of each plane is the plane's extent and the
//             layer count
//   bounds    (robustImageAccess) a store to, and a load from, the first column and the first row
//             past a plane's extent through its storage view are discarded and read 0
//
// Exit status: 0 all checks passed, 1 a check failed, 77 no usable device.

#include <vulkan/vulkan.h>
#include "vulkan_video_encode_downsampled_pictures_nv.h"

#include <dlfcn.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

const uint32_t kReadLayersR8[] = {
#include "readlayers_r8ui.inc"
};
const uint32_t kReadLayersRG8[] = {
#include "readlayers_rg8ui.inc"
};
const uint32_t kProbeR8[] = {
#include "probe_r8ui.inc"
};
const uint32_t kProbeRG8[] = {
#include "probe_rg8ui.inc"
};

// clang-format off
#define VK_GLOBAL_FUNCS(X) \
    X(vkCreateInstance)
#define VK_INSTANCE_FUNCS(X)                     \
    X(vkDestroyInstance)                         \
    X(vkEnumeratePhysicalDevices)                \
    X(vkGetPhysicalDeviceProperties2)            \
    X(vkGetPhysicalDeviceFeatures2)              \
    X(vkGetPhysicalDeviceQueueFamilyProperties)  \
    X(vkGetPhysicalDeviceMemoryProperties)       \
    X(vkGetPhysicalDeviceImageFormatProperties2) \
    X(vkEnumerateDeviceExtensionProperties)      \
    X(vkCreateDevice)                            \
    X(vkGetDeviceProcAddr)                       \
    X(vkGetPhysicalDeviceVideoCapabilitiesKHR)
#define VK_DEVICE_FUNCS(X)           \
    X(vkDestroyDevice)               \
    X(vkGetDeviceQueue)              \
    X(vkCreateCommandPool)           \
    X(vkDestroyCommandPool)          \
    X(vkAllocateCommandBuffers)      \
    X(vkBeginCommandBuffer)          \
    X(vkEndCommandBuffer)            \
    X(vkQueueSubmit)                 \
    X(vkQueueWaitIdle)               \
    X(vkResetCommandPool)            \
    X(vkCreateBuffer)                \
    X(vkDestroyBuffer)               \
    X(vkGetBufferMemoryRequirements) \
    X(vkAllocateMemory)              \
    X(vkFreeMemory)                  \
    X(vkBindBufferMemory)            \
    X(vkMapMemory)                   \
    X(vkUnmapMemory)                 \
    X(vkCreateImage)                 \
    X(vkDestroyImage)                \
    X(vkGetImageMemoryRequirements)  \
    X(vkBindImageMemory)             \
    X(vkCreateImageView)             \
    X(vkDestroyImageView)            \
    X(vkCmdPipelineBarrier)          \
    X(vkCmdCopyBufferToImage)        \
    X(vkCmdCopyImageToBuffer)        \
    X(vkCmdCopyBufferToImage2)       \
    X(vkCmdCopyImageToBuffer2)       \
    X(vkCreateShaderModule)          \
    X(vkDestroyShaderModule)         \
    X(vkCreateDescriptorSetLayout)   \
    X(vkDestroyDescriptorSetLayout)  \
    X(vkCreatePipelineLayout)        \
    X(vkDestroyPipelineLayout)       \
    X(vkCreateComputePipelines)      \
    X(vkDestroyPipeline)             \
    X(vkCreateDescriptorPool)        \
    X(vkDestroyDescriptorPool)       \
    X(vkResetDescriptorPool)         \
    X(vkAllocateDescriptorSets)      \
    X(vkUpdateDescriptorSets)        \
    X(vkCmdBindPipeline)             \
    X(vkCmdBindDescriptorSets)       \
    X(vkCmdPushConstants)            \
    X(vkCmdDispatch)
// clang-format on

#define DECLARE(fn) PFN_##fn fn = nullptr;
VK_GLOBAL_FUNCS(DECLARE)
VK_INSTANCE_FUNCS(DECLARE)
VK_DEVICE_FUNCS(DECLARE)
#undef DECLARE
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;

#define CHECK_VK(expr)                                                                      \
    do {                                                                                    \
        VkResult r_ = (expr);                                                               \
        if (r_ != VK_SUCCESS) {                                                             \
            std::fprintf(stderr, "%s:%d: %s failed (%d)\n", __FILE__, __LINE__, #expr, r_); \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

// ---------------------------------------------------------------------------------------------
// Device

struct Queue {
    uint32_t family = UINT32_MAX;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
};

struct Context {
    void* loader = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    VkDevice device = VK_NULL_HANDLE;
    Queue compute;  // graphics/compute family: uploads, read-backs, shaders
    std::vector<VkVideoCodecOperationFlagBitsKHR> codecs;
    bool robustImageAccess = false;
};

bool HasDeviceExtension(VkPhysicalDevice pd, const char* name) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> exts(count);
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &count, exts.data());
    for (auto const& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

std::string UuidString(const uint8_t* u) {
    char s[64];
    std::snprintf(s, sizeof(s), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3],
                  u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    return s;
}

// An NV12 encode profile of one codec, with its codec structure, and the profile list that names it.
struct Profile {
    VkVideoEncodeH264ProfileInfoKHR h264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR};
    VkVideoEncodeH265ProfileInfoKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR};
    VkVideoEncodeAV1ProfileInfoKHR av1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR};
    VkVideoProfileInfoKHR profile{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
    VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR};

    explicit Profile(VkVideoCodecOperationFlagBitsKHR codec) {
        h264.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
        h265.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
        av1.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
        profile.pNext = (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)   ? static_cast<const void*>(&h264)
                        : (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ? static_cast<const void*>(&h265)
                                                                                  : static_cast<const void*>(&av1);
        profile.videoCodecOperation = codec;
        profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
        profile.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        profile.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        list.profileCount = 1;
        list.pProfiles = &profile;
    }
    Profile(Profile const&) = delete;
    Profile& operator=(Profile const&) = delete;
};

const char* CodecName(VkVideoCodecOperationFlagBitsKHR codec) {
    return (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)   ? "H.264"
           : (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ? "H.265"
                                                                     : "AV1";
}

bool ProfileSupported(Context const& ctx, VkVideoCodecOperationFlagBitsKHR codec) {
    Profile p(codec);
    VkVideoEncodeH264CapabilitiesKHR h264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
    VkVideoEncodeH265CapabilitiesKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    VkVideoEncodeAV1CapabilitiesKHR av1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR};
    VkVideoEncodeCapabilitiesKHR encode{VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR};
    encode.pNext = (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)   ? static_cast<void*>(&h264)
                   : (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ? static_cast<void*>(&h265)
                                                                             : static_cast<void*>(&av1);
    VkVideoCapabilitiesKHR caps{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &encode};
    return vkGetPhysicalDeviceVideoCapabilitiesKHR(ctx.physicalDevice, &p.profile, &caps) == VK_SUCCESS;
}

void CreateQueue(Context& ctx, Queue& q) {
    vkGetDeviceQueue(ctx.device, q.family, 0, &q.queue);
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = q.family;
    CHECK_VK(vkCreateCommandPool(ctx.device, &cpci, nullptr, &q.pool));
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = q.pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    CHECK_VK(vkAllocateCommandBuffers(ctx.device, &cbai, &q.cb));
}

int CreateContext(Context& ctx, std::string const& deviceSelector) {
    ctx.loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (ctx.loader == nullptr) {
        std::fprintf(stderr, "libvulkan.so.1 not found\n");
        return 77;
    }
    vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(ctx.loader, "vkGetInstanceProcAddr"));
#define LOAD_GLOBAL(fn) fn = reinterpret_cast<PFN_##fn>(vkGetInstanceProcAddr(VK_NULL_HANDLE, #fn));
    VK_GLOBAL_FUNCS(LOAD_GLOBAL)
#undef LOAD_GLOBAL

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "vk_downsampled_dpb_test";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, nullptr, &ctx.instance) != VK_SUCCESS) {
        std::fprintf(stderr, "vkCreateInstance failed\n");
        return 77;
    }
#define LOAD_INSTANCE(fn) fn = reinterpret_cast<PFN_##fn>(vkGetInstanceProcAddr(ctx.instance, #fn));
    VK_INSTANCE_FUNCS(LOAD_INSTANCE)
#undef LOAD_INSTANCE

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(ctx.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(ctx.instance, &count, devices.data());
    uint32_t apiVersion = 0;
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vkGetPhysicalDeviceProperties2(pd, &props);
        std::string const uuid = UuidString(id.deviceUUID);
        bool const selected = deviceSelector.empty()
                                  ? HasDeviceExtension(pd, VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_EXTENSION_NAME)
                                  : ((uuid.find(deviceSelector) != std::string::npos) ||
                                     (std::string(props.properties.deviceName).find(deviceSelector) != std::string::npos));
        if (selected) {
            ctx.physicalDevice = pd;
            apiVersion = props.properties.apiVersion;
            std::printf("device: %s (%s)\n", props.properties.deviceName, uuid.c_str());
            break;
        }
    }
    if (ctx.physicalDevice == VK_NULL_HANDLE) {
        std::fprintf(stderr, "no device selected\n");
        return 77;
    }
    // The checks call the Vulkan 1.3 copy commands (vkCmdCopyBufferToImage2,
    // vkCmdCopyImageToBuffer2) and chain VkPhysicalDeviceVulkan13Features, which a device of an
    // earlier version neither provides nor accepts.
    if (apiVersion < VK_API_VERSION_1_3) {
        std::fprintf(stderr, "the device supports Vulkan %u.%u, the test needs 1.3\n", VK_API_VERSION_MAJOR(apiVersion),
                     VK_API_VERSION_MINOR(apiVersion));
        return 77;
    }
    std::vector<const char*> extensions{VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
                                        VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_EXTENSION_NAME};
    for (const char* name : extensions) {
        if (!HasDeviceExtension(ctx.physicalDevice, name)) {
            std::fprintf(stderr, "%s is not supported by the device\n", name);
            return 77;
        }
    }
    struct {
        const char* extension;
        VkVideoCodecOperationFlagBitsKHR codec;
    } const codecExtensions[] = {
        {VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR},
        {VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR},
        {VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR},
    };
    for (auto const& c : codecExtensions) {
        if (HasDeviceExtension(ctx.physicalDevice, c.extension)) {
            extensions.push_back(c.extension);
            if (ProfileSupported(ctx, c.codec)) {
                ctx.codecs.push_back(c.codec);
            }
        }
    }
    if (ctx.codecs.empty()) {
        std::fprintf(stderr, "no 4:2:0 8-bit encode profile is supported\n");
        return 77;
    }
    vkGetPhysicalDeviceMemoryProperties(ctx.physicalDevice, &ctx.memoryProperties);

    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physicalDevice, &familyCount, families.data());
    for (uint32_t i = 0; i < familyCount; i++) {
        VkQueueFlags const flags = families[i].queueFlags;
        if ((ctx.compute.family == UINT32_MAX) && ((flags & VK_QUEUE_COMPUTE_BIT) != 0)) {
            ctx.compute.family = i;
        }
    }
    if (ctx.compute.family == UINT32_MAX) {
        return 77;
    }

    VkPhysicalDeviceVideoEncodeDownsampledPicturesFeaturesNV downsampled{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_FEATURES_NV};
    VkPhysicalDeviceVulkan13Features features13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &downsampled};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features13};
    vkGetPhysicalDeviceFeatures2(ctx.physicalDevice, &features);
    if (!downsampled.videoEncodeDownsampledPictures) {
        std::fprintf(stderr, "videoEncodeDownsampledPictures is not supported\n");
        return 77;
    }
    VkPhysicalDeviceVideoEncodeDownsampledPicturesFeaturesNV enableDownsampled{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_FEATURES_NV};
    enableDownsampled.videoEncodeDownsampledPictures = VK_TRUE;
    VkPhysicalDeviceVulkan13Features enable13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &enableDownsampled};
    enable13.synchronization2 = features13.synchronization2;
    enable13.robustImageAccess = features13.robustImageAccess;
    ctx.robustImageAccess = (features13.robustImageAccess == VK_TRUE);
    VkPhysicalDeviceFeatures2 enable{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &enable13};

    float const priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = ctx.compute.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &enable};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    dci.ppEnabledExtensionNames = extensions.data();
    CHECK_VK(vkCreateDevice(ctx.physicalDevice, &dci, nullptr, &ctx.device));
#define LOAD_DEVICE(fn) fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(ctx.device, #fn));
    VK_DEVICE_FUNCS(LOAD_DEVICE)
#undef LOAD_DEVICE
    CreateQueue(ctx, ctx.compute);
    return 0;
}

void DestroyContext(Context& ctx) {
    if (ctx.device != VK_NULL_HANDLE) {
        if (ctx.compute.pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(ctx.device, ctx.compute.pool, nullptr);
        }
        vkDestroyDevice(ctx.device, nullptr);
    }
    if (ctx.instance != VK_NULL_HANDLE) {
        vkDestroyInstance(ctx.instance, nullptr);
    }
    if (ctx.loader != nullptr) {
        dlclose(ctx.loader);
    }
}

VkCommandBuffer Begin(Context& ctx, Queue& q) {
    CHECK_VK(vkResetCommandPool(ctx.device, q.pool, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CHECK_VK(vkBeginCommandBuffer(q.cb, &bi));
    return q.cb;
}

void Submit(Queue& q) {
    CHECK_VK(vkEndCommandBuffer(q.cb));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &q.cb;
    CHECK_VK(vkQueueSubmit(q.queue, 1, &si, VK_NULL_HANDLE));
    CHECK_VK(vkQueueWaitIdle(q.queue));
}

void FullBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0,
                         nullptr);
}

void Transition(VkCommandBuffer cb, VkImage image, uint32_t layers, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &b);
}

uint32_t FindMemoryType(Context const& ctx, uint32_t typeBits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < ctx.memoryProperties.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && ((ctx.memoryProperties.memoryTypes[i].propertyFlags & flags) == flags)) {
            return i;
        }
    }
    return UINT32_MAX;
}

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

Buffer CreateBuffer(Context& ctx, VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer b;
    b.size = size;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    CHECK_VK(vkCreateBuffer(ctx.device, &bci, nullptr, &b.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(ctx.device, b.buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex =
        FindMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK_VK(vkAllocateMemory(ctx.device, &mai, nullptr, &b.memory));
    CHECK_VK(vkBindBufferMemory(ctx.device, b.buffer, b.memory, 0));
    CHECK_VK(vkMapMemory(ctx.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped));
    return b;
}

void DestroyBuffer(Context& ctx, Buffer& b) {
    vkDestroyBuffer(ctx.device, b.buffer, nullptr);
    vkFreeMemory(ctx.device, b.memory, nullptr);
    b = Buffer();
}

// ---------------------------------------------------------------------------------------------
// Images: NV12, plane 0 R8 (1 byte), plane 1 R8G8 (2 bytes) at half width and height.

constexpr VkFormat kFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
constexpr VkImageCreateFlags kFlags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

struct Config {
    VkVideoCodecOperationFlagBitsKHR codec;
    uint32_t width, height, layers;
};

// The extent of a plane of a picture of width w and height h.
VkExtent2D PlaneExtent(uint32_t plane, uint32_t w, uint32_t h) {
    return (plane == 0) ? VkExtent2D{w, h} : VkExtent2D{(w + 1) / 2, (h + 1) / 2};
}

uint32_t PlaneBytes(uint32_t plane) { return (plane == 0) ? 1u : 2u; }

// Every plane of every layer at the given extent, tightly packed: layer by layer, plane by plane.
struct HostPicture {
    uint32_t width = 0, height = 0, layers = 0;
    std::vector<uint8_t> planes[2];
};

HostPicture MakePattern(uint32_t width, uint32_t height, uint32_t layers, uint32_t seed) {
    HostPicture p;
    p.width = width;
    p.height = height;
    p.layers = layers;
    for (uint32_t plane = 0; plane < 2; plane++) {
        VkExtent2D const e = PlaneExtent(plane, width, height);
        uint32_t const rowBytes = e.width * PlaneBytes(plane);
        p.planes[plane].resize(size_t(rowBytes) * e.height * layers);
        for (uint32_t layer = 0; layer < layers; layer++) {
            for (uint32_t y = 0; y < e.height; y++) {
                for (uint32_t x = 0; x < rowBytes; x++) {
                    p.planes[plane][(size_t(layer) * e.height + y) * rowBytes + x] =
                        uint8_t(seed * 31u + layer * 97u + plane * 53u + x * 7u + y * 13u + ((x * y) % 17u));
                }
            }
        }
    }
    return p;
}

bool ComparePictures(HostPicture const& expected, HostPicture const& actual, std::string& where) {
    for (uint32_t plane = 0; plane < 2; plane++) {
        if (expected.planes[plane] != actual.planes[plane]) {
            VkExtent2D const e = PlaneExtent(plane, expected.width, expected.height);
            uint32_t const rowBytes = e.width * PlaneBytes(plane);
            for (size_t i = 0; i < expected.planes[plane].size(); i++) {
                if (expected.planes[plane][i] != actual.planes[plane][i]) {
                    size_t const layerBytes = size_t(rowBytes) * e.height;
                    char s[160];
                    std::snprintf(s, sizeof(s), "plane %u layer %zu row %zu byte %zu: expected %u, got %u", plane, i / layerBytes,
                                  (i % layerBytes) / rowBytes, i % rowBytes, expected.planes[plane][i], actual.planes[plane][i]);
                    where = s;
                    return false;
                }
            }
        }
    }
    return true;
}

struct TestImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

VkResult CreateImage(Context& ctx, Config const& cfg, bool marked, TestImage& out, bool allocate) {
    Profile profile(cfg.codec);
    VkVideoEncodeDownsampledPictureImageCreateInfoNV downsampled{
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURE_IMAGE_CREATE_INFO_NV, &profile.list,
        VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_2X2_BIT_NV};
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = marked ? static_cast<const void*>(&downsampled) : static_cast<const void*>(&profile.list);
    ici.flags = kFlags;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = kFormat;
    ici.extent = {cfg.width, cfg.height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = cfg.layers;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = kUsage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult result = vkCreateImage(ctx.device, &ici, nullptr, &out.image);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(ctx.device, out.image, &req);
    out.size = req.size;
    if (allocate) {
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = FindMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        CHECK_VK(vkAllocateMemory(ctx.device, &mai, nullptr, &out.memory));
        CHECK_VK(vkBindImageMemory(ctx.device, out.image, out.memory, 0));
    }
    return VK_SUCCESS;
}

void DestroyImage(Context& ctx, TestImage& img) {
    vkDestroyImage(ctx.device, img.image, nullptr);
    if (img.memory != VK_NULL_HANDLE) {
        vkFreeMemory(ctx.device, img.memory, nullptr);
    }
    img = TestImage();
}

VkDeviceSize PictureBytes(HostPicture const& p) { return VkDeviceSize(p.planes[0].size() + p.planes[1].size()); }

// Copies between a buffer holding p's layout and every plane and layer of the image.
void CopyPicture(VkCommandBuffer cb, VkImage image, Buffer const& buffer, HostPicture const& p, bool toImage) {
    std::vector<VkBufferImageCopy2> regions;
    VkDeviceSize offset = 0;
    for (uint32_t plane = 0; plane < 2; plane++) {
        VkExtent2D const e = PlaneExtent(plane, p.width, p.height);
        VkDeviceSize const layerBytes = VkDeviceSize(e.width) * PlaneBytes(plane) * e.height;
        for (uint32_t layer = 0; layer < p.layers; layer++) {
            VkBufferImageCopy2 r{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
            r.bufferOffset = offset + layer * layerBytes;
            r.imageSubresource = {(plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1};
            r.imageExtent = {e.width, e.height, 1};
            regions.push_back(r);
        }
        offset += layerBytes * p.layers;
    }
    if (toImage) {
        VkCopyBufferToImageInfo2 info{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
        info.srcBuffer = buffer.buffer;
        info.dstImage = image;
        info.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info.regionCount = static_cast<uint32_t>(regions.size());
        info.pRegions = regions.data();
        vkCmdCopyBufferToImage2(cb, &info);
    } else {
        VkCopyImageToBufferInfo2 info{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2};
        info.srcImage = image;
        info.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info.dstBuffer = buffer.buffer;
        info.regionCount = static_cast<uint32_t>(regions.size());
        info.pRegions = regions.data();
        vkCmdCopyImageToBuffer2(cb, &info);
    }
}

void WriteBuffer(Buffer& b, HostPicture const& p) {
    std::memcpy(b.mapped, p.planes[0].data(), p.planes[0].size());
    std::memcpy(static_cast<uint8_t*>(b.mapped) + p.planes[0].size(), p.planes[1].data(), p.planes[1].size());
}

void ReadBuffer(Buffer const& b, HostPicture& p) {
    std::memcpy(p.planes[0].data(), b.mapped, p.planes[0].size());
    std::memcpy(p.planes[1].data(), static_cast<const uint8_t*>(b.mapped) + p.planes[0].size(), p.planes[1].size());
}

HostPicture Download(Context& ctx, Queue& q, VkImage image, HostPicture const& layout) {
    Buffer b = CreateBuffer(ctx, PictureBytes(layout), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkCommandBuffer cb = Begin(ctx, q);
    FullBarrier(cb);
    CopyPicture(cb, image, b, layout, false);
    FullBarrier(cb);
    Submit(q);
    HostPicture out = layout;
    ReadBuffer(b, out);
    DestroyBuffer(ctx, b);
    return out;
}

void Upload(Context& ctx, Queue& q, VkImage image, HostPicture const& p) {
    Buffer b = CreateBuffer(ctx, PictureBytes(p), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    WriteBuffer(b, p);
    VkCommandBuffer cb = Begin(ctx, q);
    FullBarrier(cb);
    CopyPicture(cb, image, b, p, true);
    FullBarrier(cb);
    Submit(q);
    DestroyBuffer(ctx, b);
}

// ---------------------------------------------------------------------------------------------
// Reading every layer of a plane through a 2D_ARRAY storage view

struct ReadPipelines {
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipelines[2] = {};
    VkDescriptorPool pool = VK_NULL_HANDLE;
};

ReadPipelines CreateReadPipelines(Context& ctx) {
    ReadPipelines r;
    VkDescriptorSetLayoutBinding bindings[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 2;
    dslci.pBindings = bindings;
    CHECK_VK(vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &r.setLayout));
    VkPushConstantRange const pushConstants{VK_SHADER_STAGE_COMPUTE_BIT, 0, 3 * sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &r.setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pushConstants;
    CHECK_VK(vkCreatePipelineLayout(ctx.device, &plci, nullptr, &r.layout));
    struct {
        const uint32_t* code;
        size_t size;
    } const shaders[2] = {{kReadLayersR8, sizeof(kReadLayersR8)}, {kReadLayersRG8, sizeof(kReadLayersRG8)}};
    for (uint32_t i = 0; i < 2; i++) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = shaders[i].size;
        smci.pCode = shaders[i].code;
        VkShaderModule module;
        CHECK_VK(vkCreateShaderModule(ctx.device, &smci, nullptr, &module));
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        cpci.layout = r.layout;
        CHECK_VK(vkCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &r.pipelines[i]));
        vkDestroyShaderModule(ctx.device, module, nullptr);
    }
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 2;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = sizes;
    CHECK_VK(vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &r.pool));
    return r;
}

void DestroyReadPipelines(Context& ctx, ReadPipelines& r) {
    vkDestroyDescriptorPool(ctx.device, r.pool, nullptr);
    for (VkPipeline p : r.pipelines) {
        vkDestroyPipeline(ctx.device, p, nullptr);
    }
    vkDestroyPipelineLayout(ctx.device, r.layout, nullptr);
    vkDestroyDescriptorSetLayout(ctx.device, r.setLayout, nullptr);
}

// Reads level 0 of every layer of both planes through 2D_ARRAY storage views of each plane.
HostPicture ReadThroughStorageViews(Context& ctx, ReadPipelines& r, VkImage image, HostPicture const& layout) {
    HostPicture out = layout;
    CHECK_VK(vkResetDescriptorPool(ctx.device, r.pool, 0));
    VkImageView views[2] = {};
    Buffer texels[2];
    VkCommandBuffer cb = Begin(ctx, ctx.compute);
    FullBarrier(cb);
    for (uint32_t plane = 0; plane < 2; plane++) {
        VkExtent2D const e = PlaneExtent(plane, layout.width, layout.height);
        VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        usage.usage = VK_IMAGE_USAGE_STORAGE_BIT;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &usage};
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        vci.format = (plane == 0) ? VK_FORMAT_R8_UINT : VK_FORMAT_R8G8_UINT;
        vci.subresourceRange = {(plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 1, 0, layout.layers};
        CHECK_VK(vkCreateImageView(ctx.device, &vci, nullptr, &views[plane]));
        uint32_t const components = PlaneBytes(plane);
        texels[plane] = CreateBuffer(ctx, VkDeviceSize(e.width) * e.height * layout.layers * components * sizeof(uint32_t),
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = r.pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &r.setLayout;
        VkDescriptorSet set;
        CHECK_VK(vkAllocateDescriptorSets(ctx.device, &dsai, &set));
        VkDescriptorImageInfo dii{VK_NULL_HANDLE, views[plane], VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo dbi{texels[plane].buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        writes[0].dstSet = set;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[0].pImageInfo = &dii;
        writes[1].dstSet = set;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[1].pBufferInfo = &dbi;
        vkUpdateDescriptorSets(ctx.device, 2, writes, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r.pipelines[plane]);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r.layout, 0, 1, &set, 0, nullptr);
        uint32_t const planeExtent[3] = {e.width, e.height, layout.layers};
        vkCmdPushConstants(cb, r.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(planeExtent), planeExtent);
        vkCmdDispatch(cb, (e.width + 7) / 8, (e.height + 7) / 8, layout.layers);
    }
    FullBarrier(cb);
    Submit(ctx.compute);
    for (uint32_t plane = 0; plane < 2; plane++) {
        const uint32_t* t = static_cast<const uint32_t*>(texels[plane].mapped);
        for (size_t i = 0; i < out.planes[plane].size(); i++) {
            out.planes[plane][i] = uint8_t(t[i]);
        }
        vkDestroyImageView(ctx.device, views[plane], nullptr);
        DestroyBuffer(ctx, texels[plane]);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Checks

int g_failures = 0;
int g_passes = 0;

void Report(Config const& cfg, const char* test, const char* image, bool ok, std::string const& note) {
    std::printf("%s  %-6s %-6s %4ux%-4u layers %u  %-8s %s\n", ok ? "PASS" : "FAIL", test, CodecName(cfg.codec), cfg.width,
                cfg.height, cfg.layers, image, note.c_str());
    (ok ? g_passes : g_failures)++;
}

void CheckMaxMipLevels(Context& ctx, Config const& cfg) {
    Profile profile(cfg.codec);
    VkVideoEncodeDownsampledPictureImageCreateInfoNV downsampled{
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURE_IMAGE_CREATE_INFO_NV, &profile.list,
        VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_2X2_BIT_NV};
    VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &downsampled};
    info.format = kFormat;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR;
    VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    VkResult const result = vkGetPhysicalDeviceImageFormatProperties2(ctx.physicalDevice, &info, &props);
    char note[96];
    std::snprintf(note, sizeof(note), "result %d, maxMipLevels %u", result, props.imageFormatProperties.maxMipLevels);
    Report(cfg, "maxmip", "marked", (result == VK_SUCCESS) && (props.imageFormatProperties.maxMipLevels == 1), note);
}

// Whether the implementation supports the storage-view checks' image: an NV12 encode DPB image
// with storage and transfer usage, with or without the structure, of the configuration's extent
// and layer count.
bool StorageImageSupported(Context& ctx, Config const& cfg, bool marked) {
    Profile profile(cfg.codec);
    VkVideoEncodeDownsampledPictureImageCreateInfoNV downsampled{
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURE_IMAGE_CREATE_INFO_NV, &profile.list,
        VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_2X2_BIT_NV};
    VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    info.pNext = marked ? static_cast<const void*>(&downsampled) : static_cast<const void*>(&profile.list);
    info.format = kFormat;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = kUsage;
    info.flags = kFlags;
    VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    if (vkGetPhysicalDeviceImageFormatProperties2(ctx.physicalDevice, &info, &props) != VK_SUCCESS) {
        return false;
    }
    VkImageFormatProperties const& p = props.imageFormatProperties;
    return (p.maxExtent.width >= cfg.width) && (p.maxExtent.height >= cfg.height) && (p.maxArrayLayers >= cfg.layers);
}

void CheckLayers(Context& ctx, ReadPipelines& pipes, Config const& cfg, bool marked) {
    TestImage img;
    if (CreateImage(ctx, cfg, marked, img, true) != VK_SUCCESS) {
        Report(cfg, "layers", marked ? "marked" : "plain", false, "vkCreateImage failed");
        return;
    }
    VkCommandBuffer cb = Begin(ctx, ctx.compute);
    Transition(cb, img.image, cfg.layers, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Submit(ctx.compute);

    HostPicture const picture = MakePattern(cfg.width, cfg.height, cfg.layers, 1);
    Upload(ctx, ctx.compute, img.image, picture);
    std::string where;
    bool const copiesOk = ComparePictures(picture, Download(ctx, ctx.compute, img.image, picture), where);
    bool const viewsOk = copiesOk && ComparePictures(picture, ReadThroughStorageViews(ctx, pipes, img.image, picture), where);
    Report(cfg, "layers", marked ? "marked" : "plain", viewsOk,
           !copiesOk ? ("copies: " + where) : (!viewsOk ? ("storage views: " + where) : std::string()));

    DestroyImage(ctx, img);
}

// ---------------------------------------------------------------------------------------------
// Probing a plane through a 2D_ARRAY storage view: imageSize(), and stores and loads past the extent

struct ProbePipelines {
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipelines[2] = {};
    VkDescriptorPool pool = VK_NULL_HANDLE;
};

struct ProbeConstants {
    uint32_t mode;
    int32_t x0, y0, x1, y1;
    uint32_t sentinel;
};

ProbePipelines CreateProbePipelines(Context& ctx) {
    ProbePipelines r;
    VkDescriptorSetLayoutBinding bindings[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 2;
    dslci.pBindings = bindings;
    CHECK_VK(vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &r.setLayout));
    VkPushConstantRange const pushConstants{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ProbeConstants)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &r.setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pushConstants;
    CHECK_VK(vkCreatePipelineLayout(ctx.device, &plci, nullptr, &r.layout));
    struct {
        const uint32_t* code;
        size_t size;
    } const shaders[2] = {{kProbeR8, sizeof(kProbeR8)}, {kProbeRG8, sizeof(kProbeRG8)}};
    for (uint32_t i = 0; i < 2; i++) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = shaders[i].size;
        smci.pCode = shaders[i].code;
        VkShaderModule module;
        CHECK_VK(vkCreateShaderModule(ctx.device, &smci, nullptr, &module));
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        cpci.layout = r.layout;
        CHECK_VK(vkCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &r.pipelines[i]));
        vkDestroyShaderModule(ctx.device, module, nullptr);
    }
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = sizes;
    CHECK_VK(vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &r.pool));
    return r;
}

void DestroyProbePipelines(Context& ctx, ProbePipelines& r) {
    vkDestroyDescriptorPool(ctx.device, r.pool, nullptr);
    for (VkPipeline p : r.pipelines) {
        vkDestroyPipeline(ctx.device, p, nullptr);
    }
    vkDestroyPipelineLayout(ctx.device, r.layout, nullptr);
    vkDestroyDescriptorSetLayout(ctx.device, r.setLayout, nullptr);
}

// Runs the probe dispatches over one plane of every layer of the image and returns the shader's
// result: imageSize() in [0..2], the loads in [3..4].
std::vector<uint32_t> ProbePlane(Context& ctx, ProbePipelines& r, VkImage image, uint32_t plane, uint32_t layers,
                                 std::vector<ProbeConstants> const& dispatches) {
    CHECK_VK(vkResetDescriptorPool(ctx.device, r.pool, 0));
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &usage};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vci.format = (plane == 0) ? VK_FORMAT_R8_UINT : VK_FORMAT_R8G8_UINT;
    vci.subresourceRange = {(plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 1, 0, layers};
    VkImageView view;
    CHECK_VK(vkCreateImageView(ctx.device, &vci, nullptr, &view));
    Buffer result = CreateBuffer(ctx, 5 * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    std::memset(result.mapped, 0xff, 5 * sizeof(uint32_t));
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = r.pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &r.setLayout;
    VkDescriptorSet set;
    CHECK_VK(vkAllocateDescriptorSets(ctx.device, &dsai, &set));
    VkDescriptorImageInfo dii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo dbi{result.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    writes[0].dstSet = set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[0].pImageInfo = &dii;
    writes[1].dstSet = set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &dbi;
    vkUpdateDescriptorSets(ctx.device, 2, writes, 0, nullptr);
    VkCommandBuffer cb = Begin(ctx, ctx.compute);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r.pipelines[plane]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r.layout, 0, 1, &set, 0, nullptr);
    for (ProbeConstants const& d : dispatches) {
        FullBarrier(cb);
        vkCmdPushConstants(cb, r.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(d), &d);
        vkCmdDispatch(cb, 1, 1, 1);
    }
    FullBarrier(cb);
    Submit(ctx.compute);
    std::vector<uint32_t> out(static_cast<const uint32_t*>(result.mapped), static_cast<const uint32_t*>(result.mapped) + 5);
    vkDestroyImageView(ctx.device, view, nullptr);
    DestroyBuffer(ctx, result);
    return out;
}

void CheckSizeAndBounds(Context& ctx, ProbePipelines& probe, Config const& cfg, bool marked) {
    TestImage img;
    if (CreateImage(ctx, cfg, marked, img, true) != VK_SUCCESS) {
        Report(cfg, "imgsize", marked ? "marked" : "plain", false, "vkCreateImage failed");
        return;
    }
    VkCommandBuffer cb = Begin(ctx, ctx.compute);
    Transition(cb, img.image, cfg.layers, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Submit(ctx.compute);

    std::string sizes, bounds;
    bool sizeOk = true, boundsOk = true;
    for (uint32_t plane = 0; plane < 2; plane++) {
        VkExtent2D const e = PlaneExtent(plane, cfg.width, cfg.height);
        std::vector<uint32_t> const s = ProbePlane(ctx, probe, img.image, plane, cfg.layers, {{0, 0, 0, 0, 0, 0}});
        char note[96];
        std::snprintf(note, sizeof(note), "%splane %u %ux%ux%u", plane ? ", " : "", plane, s[0], s[1], s[2]);
        sizes += note;
        sizeOk = sizeOk && (s[0] == e.width) && (s[1] == e.height) && (s[2] == cfg.layers);
        if (ctx.robustImageAccess) {
            int32_t const w = static_cast<int32_t>(e.width), h = static_cast<int32_t>(e.height);
            std::vector<uint32_t> const b =
                ProbePlane(ctx, probe, img.image, plane, cfg.layers, {{1, w, 0, 0, h, 0x5a}, {2, w, 0, 0, h, 0}});
            std::snprintf(note, sizeof(note), "%splane %u (%d,0) %u (0,%d) %u", plane ? ", " : "", plane, w, b[3], h, b[4]);
            bounds += note;
            boundsOk = boundsOk && (b[3] == 0) && (b[4] == 0);
        }
    }
    Report(cfg, "imgsize", marked ? "marked" : "plain", sizeOk, sizes);
    if (ctx.robustImageAccess) {
        Report(cfg, "bounds", marked ? "marked" : "plain", boundsOk, bounds);
    }
    DestroyImage(ctx, img);
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::string deviceSelector;
    for (int i = 1; i < argc; i++) {
        std::string const arg = argv[i];
        if ((arg == "--device") && (i + 1 < argc)) {
            deviceSelector = argv[++i];
        } else {
            std::printf("usage: %s [--device <uuid or name substring>]\n", argv[0]);
            return (arg == "--help") ? 0 : 1;
        }
    }

    Context ctx;
    int const status = CreateContext(ctx, deviceSelector);
    if (status != 0) {
        DestroyContext(ctx);
        return status;
    }
    if (!ctx.robustImageAccess) {
        std::printf("robustImageAccess is not supported: the bounds checks are not run\n");
    }
    ReadPipelines pipes = CreateReadPipelines(ctx);
    ProbePipelines probe = CreateProbePipelines(ctx);
    struct {
        uint32_t width, height, layers;
    } const extents[] = {{352, 288, 3}, {1920, 1088, 3}, {1922, 1082, 2}};
    for (VkVideoCodecOperationFlagBitsKHR const codec : ctx.codecs) {
        for (auto const& e : extents) {
            Config const cfg{codec, e.width, e.height, e.layers};
            CheckMaxMipLevels(ctx, cfg);
            for (bool const marked : {false, true}) {
                if (!StorageImageSupported(ctx, cfg, marked)) {
                    std::printf("SKIP  %-6s %4ux%-4u layers %u  %-8s storage and transfer usage is not supported\n",
                                CodecName(cfg.codec), cfg.width, cfg.height, cfg.layers, marked ? "marked" : "plain");
                    continue;
                }
                CheckLayers(ctx, pipes, cfg, marked);
                CheckSizeAndBounds(ctx, probe, cfg, marked);
            }
        }
    }
    DestroyProbePipelines(ctx, probe);
    DestroyReadPipelines(ctx, pipes);
    DestroyContext(ctx);

    std::printf("%d passed, %d failed\n", g_passes, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
