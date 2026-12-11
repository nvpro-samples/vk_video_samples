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

// vk_ycbcr_mip_test: mipmapped Y'CbCr images (VK_NV_ycbcr_image_mipmaps).
//
// For every format, extent and level count it checks, texel by texel against a CPU reference:
//   query     the feature, maxMipLevels (complete chain for optimal tiling; 1 for linear tiling,
//             external handle types and sparse images) and the Y'CbCr mipmap properties
//             (VkYcbcrImageMipmapsImageFormatPropertiesNV) of every query
//   copy      every plane, level and layer uploaded from a buffer and read back
//   levels    every level generated on the GPU from level 0 with a 2x2 box filter, through
//             single-level storage views of each plane
//   l2l       level k copied into level k+1 of the same image, from the last level up
//   linear    every plane and level copied into a linear image and read through host memory
//   video     (NV12, H.264 decode profile) an UNDEFINED transition of one level leaves the other
//             levels unchanged
//   edge      every level generated three ways from a level 0 whose last row and column stand out:
//             compute (the levels test's 2x2 box through storage views), the texture unit (a sampled
//             view of the previous level, linear filter, clamp to edge) and conventional mip
//             generation of each plane in a separate conventional mip chain, plain and in its Y'CbCr
//             mode, where a level one texel smaller than the conventional level has its last column
//             and row repeated into the conventional level's extra column and row (the edge
//             extension). With --dump <dir>, every plane level of every generator is written as PGM.
// In each subsampled dimension, level k of the plane with the largest dimensions is the previous
// level halved and aligned down to the divisor, never below the divisor, and a plane subsampled by
// a divisor d is exactly that divided by d, so every level is a whole subsampled picture and the
// subsampled planes form a conventional chain (the rule of VK_NV_ycbcr_image_mipmaps).
//
// Exit status: 0 all checks passed, 1 a check failed, 77 no usable device.

#include <vulkan/vulkan.h>
#include "vulkan_ycbcr_image_mipmaps_nv.h"

#include <dlfcn.h>
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

const uint32_t kDownsampleR8[] = {
#include "downsample_r8ui.inc"
};
const uint32_t kDownsampleRG8[] = {
#include "downsample_rg8ui.inc"
};
const uint32_t kDownsampleR16[] = {
#include "downsample_r16ui.inc"
};
const uint32_t kDownsampleRG16[] = {
#include "downsample_rg16ui.inc"
};
const uint32_t kSampledR8[] = {
#include "downsample_sampled_r8.inc"
};
const uint32_t kSampledRG8[] = {
#include "downsample_sampled_rg8.inc"
};
const uint32_t kSampledR16[] = {
#include "downsample_sampled_r16.inc"
};
const uint32_t kSampledRG16[] = {
#include "downsample_sampled_rg16.inc"
};
const uint32_t kMipgenR8[] = {
#include "mipgen_r8ui.inc"
};
const uint32_t kMipgenRG8[] = {
#include "mipgen_rg8ui.inc"
};
const uint32_t kMipgenR16[] = {
#include "mipgen_r16ui.inc"
};
const uint32_t kMipgenRG16[] = {
#include "mipgen_rg16ui.inc"
};

// ---------------------------------------------------------------------------------------------
// Vulkan entry points

// clang-format off
#define VK_GLOBAL_FUNCS(X)                    \
    X(vkCreateInstance)                       \
    X(vkEnumerateInstanceExtensionProperties)
#define VK_INSTANCE_FUNCS(X)                     \
    X(vkDestroyInstance)                         \
    X(vkEnumeratePhysicalDevices)                \
    X(vkGetPhysicalDeviceProperties)             \
    X(vkGetPhysicalDeviceProperties2)            \
    X(vkGetPhysicalDeviceFeatures2)              \
    X(vkGetPhysicalDeviceQueueFamilyProperties)  \
    X(vkGetPhysicalDeviceMemoryProperties)       \
    X(vkGetPhysicalDeviceFormatProperties)       \
    X(vkGetPhysicalDeviceImageFormatProperties2) \
    X(vkEnumerateDeviceExtensionProperties)      \
    X(vkCreateDevice)                            \
    X(vkGetDeviceProcAddr)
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
    X(vkGetImageSubresourceLayout)   \
    X(vkCreateImageView)             \
    X(vkDestroyImageView)            \
    X(vkCmdPipelineBarrier)          \
    X(vkCmdCopyBufferToImage)        \
    X(vkCmdCopyImageToBuffer)        \
    X(vkCmdCopyImage)                \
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
    X(vkCmdDispatch)                 \
    X(vkCmdPushConstants)            \
    X(vkCreateSampler)               \
    X(vkDestroySampler)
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
// Formats

struct PlaneDesc {
    VkFormat linearFormat;   // single-plane format of a linear copy of the plane
    VkFormat storageFormat;  // integer view format used by the downsampling shader
    uint32_t texelBytes;
    uint32_t components;
    uint32_t wDiv, hDiv;
};

struct FormatDesc {
    const char* name;
    VkFormat format;
    uint32_t planeCount;
    bool packed422;  // single plane, 2x1 texel blocks of 4 bytes
    PlaneDesc planes[3];
};

const FormatDesc kFormats[] = {
    {"NV12",
     VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
     2,
     false,
     {{VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 1, 1}, {VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_UINT, 2, 2, 2, 2}}},
    {"P010",
     VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
     2,
     false,
     {{VK_FORMAT_R16_UNORM, VK_FORMAT_R16_UINT, 2, 1, 1, 1}, {VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_UINT, 4, 2, 2, 2}}},
    {"P016",
     VK_FORMAT_G16_B16R16_2PLANE_420_UNORM,
     2,
     false,
     {{VK_FORMAT_R16_UNORM, VK_FORMAT_R16_UINT, 2, 1, 1, 1}, {VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_UINT, 4, 2, 2, 2}}},
    {"I420",
     VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM,
     3,
     false,
     {{VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 1, 1},
      {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 2, 2},
      {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 2, 2}}},
    {"NV16",
     VK_FORMAT_G8_B8R8_2PLANE_422_UNORM,
     2,
     false,
     {{VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 1, 1}, {VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_UINT, 2, 2, 2, 1}}},
    {"YUV444",
     VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM,
     3,
     false,
     {{VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 1, 1},
      {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 1, 1},
      {VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, 1, 1, 1, 1}}},
    {"YUY2", VK_FORMAT_G8B8G8R8_422_UNORM, 1, true, {{VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, 4, 4, 2, 1}}},
};

uint32_t CompleteChain(uint32_t w, uint32_t h) {
    uint32_t levels = 1;
    for (uint32_t m = std::max(w, h); m > 1; m >>= 1) {
        levels++;
    }
    return levels;
}

struct PlaneLevel {
    uint32_t width;  // texels (packed: luma texels)
    uint32_t height;
    uint32_t rowBytes;  // tightly packed row
    size_t size() const { return size_t(rowBytes) * height; }
};

// The level extent of the plane with the largest dimensions in a dimension subsampled by `div`:
// halve and align down to the divisor, at least the divisor, so every level is a whole subsampled
// picture (an odd luma extent with subsampled chroma is not valid Y'CbCr). With div 1 it is the
// conventional chain.
uint32_t LumaLevelExtent(uint32_t extent0, uint32_t level, uint32_t div) {
    if (div == 1) {
        return std::max(1u, extent0 >> level);
    }
    uint32_t e = extent0;
    for (uint32_t k = 0; k < level; k++) {
        e = std::max(div, (e / 2) / div * div);
    }
    return e;
}

// The extent of a plane at a level: the largest plane follows LumaLevelExtent, every other plane is
// that divided by its divisor, exactly.
PlaneLevel GetPlaneLevel(FormatDesc const& f, uint32_t plane, uint32_t w0, uint32_t h0, uint32_t level) {
    uint32_t wDiv = 1, hDiv = 1;
    for (uint32_t p = 0; p < f.planeCount; p++) {
        wDiv = std::max(wDiv, f.planes[p].wDiv);
        hDiv = std::max(hDiv, f.planes[p].hDiv);
    }
    uint32_t const lw = LumaLevelExtent(w0, level, wDiv);
    uint32_t const lh = LumaLevelExtent(h0, level, hDiv);
    PlaneLevel p{};
    if (f.packed422) {
        p.width = lw;
        p.height = lh;
        p.rowBytes = (lw / 2) * 4;
        return p;
    }
    PlaneDesc const& d = f.planes[plane];
    p.width = lw / d.wDiv;
    p.height = lh / d.hDiv;
    p.rowBytes = p.width * d.texelBytes;
    return p;
}

VkImageAspectFlags PlaneAspect(FormatDesc const& f, uint32_t plane) {
    return (f.planeCount == 1) ? VK_IMAGE_ASPECT_COLOR_BIT : (VK_IMAGE_ASPECT_PLANE_0_BIT << plane);
}

uint8_t Pattern(uint32_t seed, uint32_t plane, uint32_t layer, uint32_t level, uint32_t x, uint32_t byteInRow, uint32_t y) {
    uint32_t h = seed * 0x9E3779B1u ^ (plane * 0x85EBCA77u) ^ (layer * 0xC2B2AE3Du) ^ (level * 0x27D4EB2Fu);
    h ^= (byteInRow + 0x165667B1u) * 0x9E3779B1u;
    h ^= (y + 0x61C88647u) * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 13;
    static_cast<void>(x);
    return static_cast<uint8_t>(h);
}

// Host copy of an image: [plane][layer][level] tightly packed levels.
struct HostImage {
    std::vector<std::vector<std::vector<std::vector<uint8_t>>>> data;
    std::vector<uint8_t>& at(uint32_t p, uint32_t l, uint32_t k) { return data[p][l][k]; }
};

// ---------------------------------------------------------------------------------------------
// Device

struct Context {
    void* loader = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    bool hasVideoDecodeH264 = false;
    bool verbose = false;
};

uint32_t FindMemoryType(Context const& ctx, uint32_t typeBits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < ctx.memoryProperties.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && ((ctx.memoryProperties.memoryTypes[i].propertyFlags & flags) == flags)) {
            return i;
        }
    }
    std::fprintf(stderr, "no memory type for bits 0x%x flags 0x%x\n", typeBits, flags);
    std::exit(1);
}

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

// Returns 77 (skip) or 0.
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
    app.pApplicationName = "vk_ycbcr_mip_test";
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
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vkGetPhysicalDeviceProperties2(pd, &props);
        std::string const uuid = UuidString(id.deviceUUID);
        bool const selected = deviceSelector.empty()
                                  ? HasDeviceExtension(pd, VK_NV_YCBCR_IMAGE_MIPMAPS_EXTENSION_NAME)
                                  : ((uuid.find(deviceSelector) != std::string::npos) ||
                                     (std::string(props.properties.deviceName).find(deviceSelector) != std::string::npos));
        if (selected) {
            ctx.physicalDevice = pd;
            ctx.properties = props.properties;
            std::printf("device: %s (%s)\n", props.properties.deviceName, uuid.c_str());
            break;
        }
    }
    if (ctx.physicalDevice == VK_NULL_HANDLE) {
        std::fprintf(stderr, "no device selected\n");
        return 77;
    }
    // The feature query and vkCreateDevice chain VkPhysicalDeviceVulkan11Features and
    // VkPhysicalDeviceVulkan13Features, which a device of an earlier version neither provides
    // nor accepts.
    if (ctx.properties.apiVersion < VK_API_VERSION_1_3) {
        std::fprintf(stderr, "the device supports Vulkan %u.%u, the test needs 1.3\n",
                     VK_API_VERSION_MAJOR(ctx.properties.apiVersion), VK_API_VERSION_MINOR(ctx.properties.apiVersion));
        return 77;
    }
    if (!HasDeviceExtension(ctx.physicalDevice, VK_NV_YCBCR_IMAGE_MIPMAPS_EXTENSION_NAME)) {
        std::fprintf(stderr, "%s is not supported by the device\n", VK_NV_YCBCR_IMAGE_MIPMAPS_EXTENSION_NAME);
        return 77;
    }
    vkGetPhysicalDeviceMemoryProperties(ctx.physicalDevice, &ctx.memoryProperties);

    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physicalDevice, &familyCount, families.data());
    ctx.queueFamily = UINT32_MAX;
    for (uint32_t i = 0; i < familyCount; i++) {
        if (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            ctx.queueFamily = i;
            break;
        }
    }
    if (ctx.queueFamily == UINT32_MAX) {
        return 77;
    }

    std::vector<const char*> extensions{VK_NV_YCBCR_IMAGE_MIPMAPS_EXTENSION_NAME};
    ctx.hasVideoDecodeH264 = HasDeviceExtension(ctx.physicalDevice, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) &&
                             HasDeviceExtension(ctx.physicalDevice, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME) &&
                             HasDeviceExtension(ctx.physicalDevice, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME);
    if (ctx.hasVideoDecodeH264) {
        extensions.push_back(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME);
        extensions.push_back(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME);
        extensions.push_back(VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME);
    }

    VkPhysicalDeviceYcbcrImageMipmapsFeaturesNV mipFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_IMAGE_MIPMAPS_FEATURES_NV};
    VkPhysicalDeviceVulkan13Features features13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &mipFeatures};
    VkPhysicalDeviceVulkan11Features features11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &features13};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features11};
    vkGetPhysicalDeviceFeatures2(ctx.physicalDevice, &features);
    std::printf("features: ycbcrImageMipmaps=%u samplerYcbcrConversion=%u\n", mipFeatures.ycbcrImageMipmaps,
                features11.samplerYcbcrConversion);
    if (!mipFeatures.ycbcrImageMipmaps || !features11.samplerYcbcrConversion) {
        std::fprintf(stderr, "ycbcrImageMipmaps or samplerYcbcrConversion is not supported\n");
        return 77;
    }
    // Enable only what the test uses.
    VkPhysicalDeviceYcbcrImageMipmapsFeaturesNV enableMip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_IMAGE_MIPMAPS_FEATURES_NV};
    enableMip.ycbcrImageMipmaps = VK_TRUE;
    VkPhysicalDeviceVulkan13Features enable13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &enableMip};
    enable13.synchronization2 = features13.synchronization2;
    VkPhysicalDeviceVulkan11Features enable11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &enable13};
    enable11.samplerYcbcrConversion = VK_TRUE;
    VkPhysicalDeviceFeatures2 enable{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &enable11};

    float const priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = ctx.queueFamily;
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
    vkGetDeviceQueue(ctx.device, ctx.queueFamily, 0, &ctx.queue);

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = ctx.queueFamily;
    CHECK_VK(vkCreateCommandPool(ctx.device, &cpci, nullptr, &ctx.commandPool));
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = ctx.commandPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    CHECK_VK(vkAllocateCommandBuffers(ctx.device, &cbai, &ctx.commandBuffer));
    return 0;
}

void DestroyContext(Context& ctx) {
    if (ctx.device != VK_NULL_HANDLE) {
        vkDestroyCommandPool(ctx.device, ctx.commandPool, nullptr);
        vkDestroyDevice(ctx.device, nullptr);
    }
    if (ctx.instance != VK_NULL_HANDLE) {
        vkDestroyInstance(ctx.instance, nullptr);
    }
    if (ctx.loader != nullptr) {
        dlclose(ctx.loader);
    }
}

VkCommandBuffer Begin(Context& ctx) {
    CHECK_VK(vkResetCommandPool(ctx.device, ctx.commandPool, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CHECK_VK(vkBeginCommandBuffer(ctx.commandBuffer, &bi));
    return ctx.commandBuffer;
}

void Submit(Context& ctx) {
    CHECK_VK(vkEndCommandBuffer(ctx.commandBuffer));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &ctx.commandBuffer;
    CHECK_VK(vkQueueSubmit(ctx.queue, 1, &si, VK_NULL_HANDLE));
    CHECK_VK(vkQueueWaitIdle(ctx.queue));
}

void FullBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0,
                         nullptr);
}

void Transition(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to, uint32_t baseLevel = 0,
                uint32_t levelCount = VK_REMAINING_MIP_LEVELS) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, levelCount, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &b);
}

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* mapped = nullptr;
    VkDeviceSize size = 0;
};

Buffer CreateStagingBuffer(Context& ctx, VkDeviceSize size) {
    Buffer b;
    b.size = std::max<VkDeviceSize>(size, 4);
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = b.size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    CHECK_VK(vkCreateBuffer(ctx.device, &bci, nullptr, &b.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(ctx.device, b.buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex =
        FindMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK_VK(vkAllocateMemory(ctx.device, &mai, nullptr, &b.memory));
    CHECK_VK(vkBindBufferMemory(ctx.device, b.buffer, b.memory, 0));
    CHECK_VK(vkMapMemory(ctx.device, b.memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&b.mapped)));
    return b;
}

void DestroyBuffer(Context& ctx, Buffer& b) {
    vkDestroyBuffer(ctx.device, b.buffer, nullptr);
    vkFreeMemory(ctx.device, b.memory, nullptr);
    b = Buffer{};
}

struct TestImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct Config {
    FormatDesc const* format;
    uint32_t width, height, levels, layers;
    bool storage;  // created with storage usage for per-plane views
};

VkResult CreateTestImage(Context& ctx, Config const& cfg, TestImage& out, void const* pNext = nullptr,
                         VkImageUsageFlags extraUsage = 0) {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, pNext};
    ici.flags = cfg.storage ? (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) : 0;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = cfg.format->format;
    ici.extent = {cfg.width, cfg.height, 1};
    ici.mipLevels = cfg.levels;
    ici.arrayLayers = cfg.layers;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (cfg.storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0) |
                extraUsage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(ctx.device, &ici, nullptr, &out.image);
    if (r != VK_SUCCESS) {
        return r;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(ctx.device, out.image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = FindMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CHECK_VK(vkAllocateMemory(ctx.device, &mai, nullptr, &out.memory));
    CHECK_VK(vkBindImageMemory(ctx.device, out.image, out.memory, 0));
    return VK_SUCCESS;
}

void DestroyTestImage(Context& ctx, TestImage& img) {
    vkDestroyImage(ctx.device, img.image, nullptr);
    vkFreeMemory(ctx.device, img.memory, nullptr);
    img = TestImage{};
}

HostImage MakePattern(Config const& cfg, uint32_t seed) {
    HostImage h;
    FormatDesc const& f = *cfg.format;
    h.data.resize(f.planeCount);
    for (uint32_t p = 0; p < f.planeCount; p++) {
        h.data[p].resize(cfg.layers);
        for (uint32_t l = 0; l < cfg.layers; l++) {
            h.data[p][l].resize(cfg.levels);
            for (uint32_t k = 0; k < cfg.levels; k++) {
                PlaneLevel const pl = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                auto& v = h.data[p][l][k];
                v.resize(pl.size());
                for (uint32_t y = 0; y < pl.height; y++) {
                    for (uint32_t b = 0; b < pl.rowBytes; b++) {
                        v[size_t(y) * pl.rowBytes + b] = Pattern(seed, p, l, k, 0, b, y);
                    }
                }
            }
        }
    }
    return h;
}

// Copies the selected levels between a buffer laid out like `layout` (planes, layers, levels in
// order) and the image. toImage selects the direction.
void CopyLevels(Context& ctx, Config const& cfg, VkImage image, Buffer& buffer, HostImage const& layout, bool toImage,
                uint32_t firstLevel, uint32_t levelCount) {
    FormatDesc const& f = *cfg.format;
    std::vector<VkBufferImageCopy> regions;
    VkDeviceSize offset = 0;
    for (uint32_t p = 0; p < f.planeCount; p++) {
        for (uint32_t l = 0; l < cfg.layers; l++) {
            for (uint32_t k = 0; k < cfg.levels; k++) {
                PlaneLevel const pl = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                if ((k >= firstLevel) && (k < firstLevel + levelCount)) {
                    VkBufferImageCopy r{};
                    r.bufferOffset = offset;
                    r.imageSubresource = {PlaneAspect(f, p), k, l, 1};
                    r.imageExtent = {pl.width, pl.height, 1};
                    regions.push_back(r);
                }
                offset += layout.data[p][l][k].size();
                offset = (offset + 3) & ~VkDeviceSize(3);
            }
        }
    }
    VkCommandBuffer cb = Begin(ctx);
    FullBarrier(cb);
    if (toImage) {
        vkCmdCopyBufferToImage(cb, buffer.buffer, image, VK_IMAGE_LAYOUT_GENERAL, uint32_t(regions.size()), regions.data());
    } else {
        vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_GENERAL, buffer.buffer, uint32_t(regions.size()), regions.data());
    }
    FullBarrier(cb);
    Submit(ctx);
}

VkDeviceSize StagingSize(HostImage const& h) {
    VkDeviceSize n = 0;
    for (auto const& p : h.data)
        for (auto const& l : p)
            for (auto const& k : l) n += (k.size() + 3) & ~size_t(3);
    return n;
}

void WriteStaging(Buffer& b, HostImage const& h) {
    VkDeviceSize offset = 0;
    for (auto const& p : h.data)
        for (auto const& l : p)
            for (auto const& k : l) {
                std::memcpy(b.mapped + offset, k.data(), k.size());
                offset += (k.size() + 3) & ~size_t(3);
            }
}

void ReadStaging(Buffer const& b, HostImage& h) {
    VkDeviceSize offset = 0;
    for (auto& p : h.data)
        for (auto& l : p)
            for (auto& k : l) {
                std::memcpy(k.data(), b.mapped + offset, k.size());
                offset += (k.size() + 3) & ~size_t(3);
            }
}

void Upload(Context& ctx, Config const& cfg, VkImage image, HostImage const& h, uint32_t firstLevel = 0,
            uint32_t levelCount = UINT32_MAX) {
    Buffer b = CreateStagingBuffer(ctx, StagingSize(h));
    WriteStaging(b, h);
    CopyLevels(ctx, cfg, image, b, h, true, firstLevel, std::min(levelCount, cfg.levels));
    DestroyBuffer(ctx, b);
}

HostImage Download(Context& ctx, Config const& cfg, VkImage image, HostImage const& layout) {
    HostImage out = layout;
    Buffer b = CreateStagingBuffer(ctx, StagingSize(layout));
    std::memset(b.mapped, 0xCD, size_t(b.size));
    CopyLevels(ctx, cfg, image, b, layout, false, 0, cfg.levels);
    ReadStaging(b, out);
    DestroyBuffer(ctx, b);
    return out;
}

// Compares two host images; skipLevel excludes one level from the comparison.
bool Compare(Context const& ctx, Config const& cfg, const char* test, HostImage const& expected, HostImage const& actual,
             uint32_t skipLevel = UINT32_MAX) {
    FormatDesc const& f = *cfg.format;
    uint64_t mismatches = 0;
    for (uint32_t p = 0; p < f.planeCount; p++) {
        for (uint32_t l = 0; l < cfg.layers; l++) {
            for (uint32_t k = 0; k < cfg.levels; k++) {
                if (k == skipLevel) {
                    continue;
                }
                PlaneLevel const pl = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                auto const& e = expected.data[p][l][k];
                auto const& a = actual.data[p][l][k];
                for (size_t i = 0; i < e.size(); i++) {
                    if (e[i] != a[i]) {
                        if (mismatches < 4) {
                            std::printf(
                                "    %s mismatch: plane %u layer %u level %u (%ux%u) row %zu byte %zu: expected 0x%02x got "
                                "0x%02x\n",
                                test, p, l, k, pl.width, pl.height, i / pl.rowBytes, i % pl.rowBytes, e[i], a[i]);
                        }
                        mismatches++;
                    }
                }
            }
        }
    }
    if (mismatches != 0) {
        std::printf("    %s: %" PRIu64 " mismatching bytes\n", test, mismatches);
    }
    static_cast<void>(ctx);
    return mismatches == 0;
}

// ---------------------------------------------------------------------------------------------
// Tests

int g_failures = 0;
int g_passes = 0;
int g_skips = 0;
std::string g_testFilter;

bool Selected(const char* test) { return g_testFilter.empty() || (g_testFilter == test); }

void Report(Config const& cfg, const char* test, bool ok, const char* note = "") {
    std::printf("%-5s %-7s %-6s %5ux%-5u levels %2u layers %u %s\n", ok ? "PASS" : "FAIL", test, cfg.format->name, cfg.width,
                cfg.height, cfg.levels, cfg.layers, note);
    (ok ? g_passes : g_failures)++;
}

// The Y'CbCr mipmap properties a query returned, or why they are not valid.
struct MipProps {
    VkYcbcrImageMipmapsImageFormatPropertiesNV props;
    bool valid;
    char error[96];
};

// Checks the rules of VkYcbcrImageMipmapsImageFormatPropertiesNV: the implementation writes each
// member as VK_TRUE or VK_FALSE (the query pre-fills them with another value), all are VK_FALSE when
// maxMipLevels is 1 or the format does not require a sampler Y'CbCr conversion, and either of the
// other two implies multiLevelViews.
MipProps CheckMipProps(VkYcbcrImageMipmapsImageFormatPropertiesNV const& p, uint32_t maxMipLevels, bool ycbcr) {
    MipProps r{p, true, ""};
    auto isBool = [](VkBool32 v) { return (v == VK_TRUE) || (v == VK_FALSE); };
    if (!isBool(p.multiLevelViews) || !isBool(p.multiLevelYcbcrConversion) || !isBool(p.preciseLevelDimensions)) {
        std::snprintf(r.error, sizeof(r.error), "properties not written (%u %u %u)", p.multiLevelViews, p.multiLevelYcbcrConversion,
                      p.preciseLevelDimensions);
        r.valid = false;
    } else if (((maxMipLevels <= 1) || !ycbcr) && (p.multiLevelViews || p.multiLevelYcbcrConversion || p.preciseLevelDimensions)) {
        std::snprintf(r.error, sizeof(r.error), "properties not VK_FALSE with maxMipLevels %u", maxMipLevels);
        r.valid = false;
    } else if ((p.multiLevelYcbcrConversion || p.preciseLevelDimensions) && !p.multiLevelViews) {
        std::snprintf(r.error, sizeof(r.error), "multiLevelYcbcrConversion or preciseLevelDimensions without multiLevelViews");
        r.valid = false;
    }
    return r;
}

uint32_t QueryMaxMipLevels(Context& ctx, VkFormat format, VkImageTiling tiling, VkImageCreateFlags flags, VkImageUsageFlags usage,
                           void const* pNext, VkResult* pResult = nullptr, MipProps* pMipProps = nullptr, bool ycbcr = true) {
    VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, pNext};
    info.format = format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = tiling;
    info.usage = usage;
    info.flags = flags;
    VkYcbcrImageMipmapsImageFormatPropertiesNV mip{VK_STRUCTURE_TYPE_YCBCR_IMAGE_MIPMAPS_IMAGE_FORMAT_PROPERTIES_NV};
    mip.multiLevelViews = mip.multiLevelYcbcrConversion = mip.preciseLevelDimensions = 0x5A5A5A5Au;
    VkExternalImageFormatProperties ext{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES, &mip};
    VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &ext};
    VkResult r = vkGetPhysicalDeviceImageFormatProperties2(ctx.physicalDevice, &info, &props);
    if (pResult != nullptr) {
        *pResult = r;
    }
    uint32_t const maxMipLevels = (r == VK_SUCCESS) ? props.imageFormatProperties.maxMipLevels : 0;
    if ((pMipProps != nullptr) && (r == VK_SUCCESS)) {
        *pMipProps = CheckMipProps(mip, maxMipLevels, ycbcr);
    }
    return maxMipLevels;
}

// Returns false when the format is not supported with optimal tiling, so its tests are skipped.
bool TestQueries(Context& ctx, FormatDesc const& f, bool report) {
    Config cfg{&f, 0, 0, 0, 1, false};
    VkImageUsageFlags const usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkResult optimalResult;
    MipProps optimalProps{}, linearProps{}, extProps{}, sparseProps{}, sampledProps{};
    uint32_t const optimal =
        QueryMaxMipLevels(ctx, f.format, VK_IMAGE_TILING_OPTIMAL, 0, usage, nullptr, &optimalResult, &optimalProps);
    if (optimalResult != VK_SUCCESS) {
        std::printf("SKIP  %-7s %-6s not supported with optimal tiling (%d)\n", "all", f.name, optimalResult);
        g_skips++;
        return false;
    }
    VkResult linearResult;
    uint32_t const linear =
        QueryMaxMipLevels(ctx, f.format, VK_IMAGE_TILING_LINEAR, 0, usage, nullptr, &linearResult, &linearProps);
    VkPhysicalDeviceExternalImageFormatInfo extInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    extInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkResult extResult;
    uint32_t const external = QueryMaxMipLevels(ctx, f.format, VK_IMAGE_TILING_OPTIMAL, 0, usage, &extInfo, &extResult, &extProps);
    VkResult sparseResult;
    uint32_t const sparse = QueryMaxMipLevels(ctx, f.format, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_CREATE_SPARSE_BINDING_BIT, usage,
                                              nullptr, &sparseResult, &sparseProps);
    // Shader usages do not change maxMipLevels, and the properties stay consistent with them.
    VkResult sampledResult;
    uint32_t const sampled = QueryMaxMipLevels(ctx, f.format, VK_IMAGE_TILING_OPTIMAL, 0, usage | VK_IMAGE_USAGE_SAMPLED_BIT,
                                               nullptr, &sampledResult, &sampledProps);
    uint32_t const fullChain = CompleteChain(ctx.properties.limits.maxImageDimension2D, ctx.properties.limits.maxImageDimension2D);
    bool ok = (optimal == fullChain) && ((linearResult != VK_SUCCESS) || (linear == 1)) &&
              ((extResult != VK_SUCCESS) || (external == 1)) && ((sparseResult != VK_SUCCESS) || (sparse == 1)) &&
              ((sampledResult != VK_SUCCESS) || (sampled == optimal));
    char note[200];
    std::snprintf(note, sizeof(note), "maxMipLevels optimal %u (complete chain %u), linear %u, opaque-fd %u, sparse %u, sampled %u",
                  optimal, fullChain, linear, external, sparse, sampled);
    if (report) {
        Report(cfg, "query", ok, note);
    }

    // The Y'CbCr mipmap properties of each successful query.
    struct {
        char const* name;
        VkResult result;
        MipProps const* p;
    } const all[] = {{"optimal", optimalResult, &optimalProps},
                     {"linear", linearResult, &linearProps},
                     {"opaque-fd", extResult, &extProps},
                     {"sparse", sparseResult, &sparseProps},
                     {"sampled", sampledResult, &sampledProps}};
    bool propsOk = true;
    std::string propsNote = "multiLevelViews/multiLevelYcbcrConversion/preciseLevelDimensions";
    for (auto const& q : all) {
        if (q.result != VK_SUCCESS) {
            continue;
        }
        char one[128];
        if (q.p->valid) {
            std::snprintf(one, sizeof(one), " %s %u/%u/%u", q.name, q.p->props.multiLevelViews,
                          q.p->props.multiLevelYcbcrConversion, q.p->props.preciseLevelDimensions);
        } else {
            std::snprintf(one, sizeof(one), " %s: %s", q.name, q.p->error);
            propsOk = false;
        }
        propsNote += one;
    }
    if (report) {
        Report(cfg, "props", propsOk, propsNote.c_str());
    }
    return true;
}

// A format that does not require a sampler Y'CbCr conversion reports VK_FALSE for every Y'CbCr mipmap
// property, also with a complete mip chain.
void TestPropsNonYcbcr(Context& ctx) {
    static FormatDesc const r8{"R8", VK_FORMAT_R8_UNORM};
    Config cfg{&r8, 0, 0, 0, 1, false};
    VkResult result;
    MipProps mip{};
    uint32_t const levels =
        QueryMaxMipLevels(ctx, VK_FORMAT_R8_UNORM, VK_IMAGE_TILING_OPTIMAL, 0,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, nullptr, &result, &mip, false);
    char note[160];
    std::snprintf(note, sizeof(note), "R8_UNORM maxMipLevels %u: %s", levels,
                  mip.valid ? "multiLevelViews/multiLevelYcbcrConversion/preciseLevelDimensions 0/0/0" : mip.error);
    Report(cfg, "props", (result == VK_SUCCESS) && mip.valid, note);
}

void TestCopy(Context& ctx, Config const& cfg) {
    TestImage img;
    if (CreateTestImage(ctx, cfg, img) != VK_SUCCESS) {
        Report(cfg, "copy", false, "vkCreateImage failed");
        return;
    }
    VkCommandBuffer cb = Begin(ctx);
    Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Submit(ctx);
    HostImage const pattern = MakePattern(cfg, 1);
    Upload(ctx, cfg, img.image, pattern);
    HostImage const readback = Download(ctx, cfg, img.image, pattern);
    Report(cfg, "copy", Compare(ctx, cfg, "copy", pattern, readback));
    DestroyTestImage(ctx, img);
}

void TestLevelToLevel(Context& ctx, Config const& cfg) {
    if (cfg.levels < 2) {
        return;
    }
    FormatDesc const& f = *cfg.format;
    TestImage img;
    if (CreateTestImage(ctx, cfg, img) != VK_SUCCESS) {
        Report(cfg, "l2l", false, "vkCreateImage failed");
        return;
    }
    VkCommandBuffer cb = Begin(ctx);
    Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Submit(ctx);
    HostImage const pattern = MakePattern(cfg, 2);
    Upload(ctx, cfg, img.image, pattern);

    // Level k+1 <- the top-left corner of level k, from the last level up so that every source
    // still holds the pattern.
    HostImage expected = pattern;
    std::vector<VkImageCopy> regions;
    for (uint32_t k = cfg.levels - 1; k-- > 0;) {
        for (uint32_t p = 0; p < f.planeCount; p++) {
            PlaneLevel const src = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
            PlaneLevel const dst = GetPlaneLevel(f, p, cfg.width, cfg.height, k + 1);
            uint32_t copyWidth = dst.width;
            if (f.packed422 && ((copyWidth & 1u) != 0u)) {
                // A region of a 2x1-block format either is whole blocks or ends at the level edge,
                // in both the source and the destination.
                copyWidth &= ~1u;
            }
            if (copyWidth == 0) {
                continue;
            }
            for (uint32_t l = 0; l < cfg.layers; l++) {
                VkImageCopy r{};
                r.srcSubresource = {PlaneAspect(f, p), k, l, 1};
                r.dstSubresource = {PlaneAspect(f, p), k + 1, l, 1};
                r.extent = {copyWidth, dst.height, 1};
                regions.push_back(r);
                uint32_t const copyBytes = f.packed422 ? (copyWidth / 2) * 4 : copyWidth * f.planes[p].texelBytes;
                for (uint32_t y = 0; y < dst.height; y++) {
                    std::memcpy(&expected.data[p][l][k + 1][size_t(y) * dst.rowBytes],
                                &pattern.data[p][l][k][size_t(y) * src.rowBytes], copyBytes);
                }
            }
        }
        cb = Begin(ctx);
        FullBarrier(cb);
        vkCmdCopyImage(cb, img.image, VK_IMAGE_LAYOUT_GENERAL, img.image, VK_IMAGE_LAYOUT_GENERAL, uint32_t(regions.size()),
                       regions.data());
        FullBarrier(cb);
        Submit(ctx);
        regions.clear();
    }
    HostImage const readback = Download(ctx, cfg, img.image, pattern);
    Report(cfg, "l2l", Compare(ctx, cfg, "l2l", expected, readback));
    DestroyTestImage(ctx, img);
}

struct DownsamplePipelines {
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipelines[4]{};  // r8ui, rg8ui, r16ui, rg16ui
    VkDescriptorPool pool = VK_NULL_HANDLE;
};

DownsamplePipelines CreateDownsamplePipelines(Context& ctx) {
    DownsamplePipelines d;
    VkDescriptorSetLayoutBinding bindings[3]{};
    for (uint32_t i = 0; i < 3; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorType = (i < 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 3;
    dslci.pBindings = bindings;
    CHECK_VK(vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &d.setLayout));
    VkPushConstantRange const pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &d.setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pushRange;
    CHECK_VK(vkCreatePipelineLayout(ctx.device, &plci, nullptr, &d.layout));
    struct {
        const uint32_t* code;
        size_t size;
    } const shaders[4] = {{kDownsampleR8, sizeof(kDownsampleR8)},
                          {kDownsampleRG8, sizeof(kDownsampleRG8)},
                          {kDownsampleR16, sizeof(kDownsampleR16)},
                          {kDownsampleRG16, sizeof(kDownsampleRG16)}};
    for (uint32_t i = 0; i < 4; i++) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = shaders[i].size;
        smci.pCode = shaders[i].code;
        VkShaderModule module;
        CHECK_VK(vkCreateShaderModule(ctx.device, &smci, nullptr, &module));
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        cpci.layout = d.layout;
        CHECK_VK(vkCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &d.pipelines[i]));
        vkDestroyShaderModule(ctx.device, module, nullptr);
    }
    VkDescriptorPoolSize const poolSizes[2]{{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * 1024},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1024;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = poolSizes;
    CHECK_VK(vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &d.pool));
    return d;
}

void DestroyDownsamplePipelines(Context& ctx, DownsamplePipelines& d) {
    for (VkPipeline p : d.pipelines) {
        vkDestroyPipeline(ctx.device, p, nullptr);
    }
    vkDestroyDescriptorPool(ctx.device, d.pool, nullptr);
    vkDestroyPipelineLayout(ctx.device, d.layout, nullptr);
    vkDestroyDescriptorSetLayout(ctx.device, d.setLayout, nullptr);
}

uint32_t PipelineIndex(PlaneDesc const& d) {
    if (d.texelBytes == 1) return 0;
    if ((d.texelBytes == 2) && (d.components == 2)) return 1;
    if (d.texelBytes == 2) return 2;
    return 3;
}

bool StorageSupported(Context& ctx, FormatDesc const& f) {
    if (f.packed422) {
        return false;
    }
    for (uint32_t p = 0; p < f.planeCount; p++) {
        VkFormatProperties props;
        vkGetPhysicalDeviceFormatProperties(ctx.physicalDevice, f.planes[p].storageFormat, &props);
        if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0) {
            return false;
        }
    }
    return true;
}

// The CPU model of downsample.comp on one plane: a 2x2 box with reads clamped to the source edge.
void BoxReduce(PlaneDesc const& d, std::vector<uint8_t> const& src, PlaneLevel const& s, std::vector<uint8_t>& dst,
               PlaneLevel const& t) {
    uint32_t const componentBytes = d.texelBytes / d.components;
    for (uint32_t y = 0; y < t.height; y++) {
        for (uint32_t x = 0; x < t.width; x++) {
            for (uint32_t c = 0; c < d.components; c++) {
                uint32_t sum = 0;
                for (uint32_t j = 0; j < 2; j++) {
                    for (uint32_t i = 0; i < 2; i++) {
                        uint32_t const sx = std::min(2 * x + i, s.width - 1);
                        uint32_t const sy = std::min(2 * y + j, s.height - 1);
                        size_t const o = size_t(sy) * s.rowBytes + size_t(sx) * d.texelBytes + c * componentBytes;
                        sum += (componentBytes == 1) ? src[o] : uint32_t(src[o] | (src[o + 1] << 8));
                    }
                }
                uint32_t const v = (sum + 2) / 4;
                size_t const o = size_t(y) * t.rowBytes + size_t(x) * d.texelBytes + c * componentBytes;
                dst[o] = uint8_t(v);
                if (componentBytes == 2) {
                    dst[o + 1] = uint8_t(v >> 8);
                }
            }
        }
    }
}

VkImageView CreatePlaneLevelView(Context& ctx, Config const& cfg, VkImage image, uint32_t plane, uint32_t level, uint32_t layer) {
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &usage};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = cfg.format->planes[plane].storageFormat;
    vci.subresourceRange = {PlaneAspect(*cfg.format, plane), level, 1, layer, 1};
    VkImageView view;
    CHECK_VK(vkCreateImageView(ctx.device, &vci, nullptr, &view));
    return view;
}

void TestGenerateLevels(Context& ctx, Config cfg, DownsamplePipelines& pipes) {
    if ((cfg.levels < 2) || !StorageSupported(ctx, *cfg.format)) {
        return;
    }
    cfg.storage = true;
    FormatDesc const& f = *cfg.format;
    TestImage img;
    if (CreateTestImage(ctx, cfg, img) != VK_SUCCESS) {
        Report(cfg, "levels", false, "vkCreateImage failed");
        return;
    }
    VkCommandBuffer cb = Begin(ctx);
    Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Submit(ctx);
    HostImage expected = MakePattern(cfg, 3);
    Upload(ctx, cfg, img.image, expected, 0, 1);

    std::vector<VkImageView> views;
    // Each dispatch records the extents its two views report (imageSize) in one slot: the source
    // level's and the destination level's, which must be the level rule's for that plane.
    struct ViewSizeSlot {
        uint32_t plane, layer, level;
    };
    std::vector<ViewSizeSlot> slots;
    Buffer sizes = CreateStagingBuffer(ctx, VkDeviceSize(16) * f.planeCount * cfg.layers * cfg.levels);
    std::memset(sizes.mapped, 0xff, size_t(sizes.size));
    CHECK_VK(vkResetDescriptorPool(ctx.device, pipes.pool, 0));
    cb = Begin(ctx);
    FullBarrier(cb);
    for (uint32_t k = 1; k < cfg.levels; k++) {
        for (uint32_t p = 0; p < f.planeCount; p++) {
            PlaneDesc const& d = f.planes[p];
            PlaneLevel const s = GetPlaneLevel(f, p, cfg.width, cfg.height, k - 1);
            PlaneLevel const t = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
            for (uint32_t l = 0; l < cfg.layers; l++) {
                BoxReduce(d, expected.data[p][l][k - 1], s, expected.data[p][l][k], t);
                VkImageView const srcView = CreatePlaneLevelView(ctx, cfg, img.image, p, k - 1, l);
                VkImageView const dstView = CreatePlaneLevelView(ctx, cfg, img.image, p, k, l);
                views.push_back(srcView);
                views.push_back(dstView);
                VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                dsai.descriptorPool = pipes.pool;
                dsai.descriptorSetCount = 1;
                dsai.pSetLayouts = &pipes.setLayout;
                VkDescriptorSet set;
                CHECK_VK(vkAllocateDescriptorSets(ctx.device, &dsai, &set));
                VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, srcView, VK_IMAGE_LAYOUT_GENERAL},
                                                  {VK_NULL_HANDLE, dstView, VK_IMAGE_LAYOUT_GENERAL}};
                VkDescriptorBufferInfo const sizesInfo{sizes.buffer, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet writes[3]{};
                for (uint32_t i = 0; i < 3; i++) {
                    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    writes[i].dstSet = set;
                    writes[i].dstBinding = i;
                    writes[i].descriptorCount = 1;
                    writes[i].descriptorType = (i < 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    writes[i].pImageInfo = (i < 2) ? &infos[i] : nullptr;
                    writes[i].pBufferInfo = (i < 2) ? nullptr : &sizesInfo;
                }
                vkUpdateDescriptorSets(ctx.device, 3, writes, 0, nullptr);
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes.pipelines[PipelineIndex(d)]);
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes.layout, 0, 1, &set, 0, nullptr);
                uint32_t const slot = static_cast<uint32_t>(slots.size());
                slots.push_back({p, l, k});
                vkCmdPushConstants(cb, pipes.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(slot), &slot);
                vkCmdDispatch(cb, (t.width + 7) / 8, (t.height + 7) / 8, 1);
            }
        }
        FullBarrier(cb);
    }
    Submit(ctx);
    for (VkImageView v : views) {
        vkDestroyImageView(ctx.device, v, nullptr);
    }
    HostImage const readback = Download(ctx, cfg, img.image, expected);
    Report(cfg, "levels", Compare(ctx, cfg, "levels", expected, readback));

    // The view extents against the level rule (GetPlaneLevel), for every plane, layer and level.
    bool sizesOk = true;
    char note[200] = "";
    for (size_t i = 0; i < slots.size(); i++) {
        int32_t got[4];
        std::memcpy(got, sizes.mapped + 16 * i, sizeof(got));
        PlaneLevel const s = GetPlaneLevel(f, slots[i].plane, cfg.width, cfg.height, slots[i].level - 1);
        PlaneLevel const t = GetPlaneLevel(f, slots[i].plane, cfg.width, cfg.height, slots[i].level);
        // A packed 4:2:2 plane's storage view has one texel per 2x1 block.
        uint32_t const wScale = f.packed422 ? 2u : 1u;
        int32_t const want[4] = {int32_t(s.width / wScale), int32_t(s.height), int32_t(t.width / wScale), int32_t(t.height)};
        if (std::memcmp(got, want, sizeof(got)) != 0) {
            if (sizesOk) {
                std::snprintf(note, sizeof(note), "plane %u layer %u level %u: views %dx%d, %dx%d; rule %dx%d, %dx%d",
                              slots[i].plane, slots[i].layer, slots[i].level, got[0], got[1], got[2], got[3], want[0], want[1],
                              want[2], want[3]);
            }
            sizesOk = false;
        }
    }
    if (sizesOk) {
        std::snprintf(note, sizeof(note), "%zu views of %u levels", 2 * slots.size(), cfg.levels);
    }
    Report(cfg, "sizes", sizesOk, note);
    DestroyBuffer(ctx, sizes);
    DestroyTestImage(ctx, img);
}

// ---------------------------------------------------------------------------------------------
// Edge test: the levels generated by compute, by the texture unit and by conventional mip
// generation with its Y'CbCr mode, and the edge extension of a level one texel smaller than the
// conventional level.

struct EdgePipelines {
    VkDescriptorSetLayout sampledSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout mipgenSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout sampledLayout = VK_NULL_HANDLE;
    VkPipelineLayout mipgenLayout = VK_NULL_HANDLE;
    VkPipeline sampled[4]{};  // r8, rg8, r16, rg16
    VkPipeline mipgen[4]{};   // r8ui, rg8ui, r16ui, rg16ui
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
};

struct MipgenPush {
    int32_t ycbcrWidth, ycbcrHeight;
    uint32_t ycbcrMode;
};

VkPipeline CreateComputePipeline(Context& ctx, VkPipelineLayout layout, uint32_t const* code, size_t size) {
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = size;
    smci.pCode = code;
    VkShaderModule module;
    CHECK_VK(vkCreateShaderModule(ctx.device, &smci, nullptr, &module));
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    cpci.layout = layout;
    VkPipeline pipeline;
    CHECK_VK(vkCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline));
    vkDestroyShaderModule(ctx.device, module, nullptr);
    return pipeline;
}

EdgePipelines CreateEdgePipelines(Context& ctx) {
    EdgePipelines e;
    VkDescriptorSetLayoutBinding bindings[2]{};
    for (uint32_t i = 0; i < 2; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 2;
    dslci.pBindings = bindings;
    CHECK_VK(vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &e.mipgenSetLayout));
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    CHECK_VK(vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &e.sampledSetLayout));

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &e.sampledSetLayout;
    CHECK_VK(vkCreatePipelineLayout(ctx.device, &plci, nullptr, &e.sampledLayout));
    VkPushConstantRange const pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(MipgenPush)};
    plci.pSetLayouts = &e.mipgenSetLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pushRange;
    CHECK_VK(vkCreatePipelineLayout(ctx.device, &plci, nullptr, &e.mipgenLayout));

    struct {
        const uint32_t* code;
        size_t size;
    } const sampled[4] = {{kSampledR8, sizeof(kSampledR8)},
                          {kSampledRG8, sizeof(kSampledRG8)},
                          {kSampledR16, sizeof(kSampledR16)},
                          {kSampledRG16, sizeof(kSampledRG16)}};
    struct {
        const uint32_t* code;
        size_t size;
    } const mipgen[4] = {{kMipgenR8, sizeof(kMipgenR8)},
                         {kMipgenRG8, sizeof(kMipgenRG8)},
                         {kMipgenR16, sizeof(kMipgenR16)},
                         {kMipgenRG16, sizeof(kMipgenRG16)}};
    for (uint32_t i = 0; i < 4; i++) {
        e.sampled[i] = CreateComputePipeline(ctx, e.sampledLayout, sampled[i].code, sampled[i].size);
        e.mipgen[i] = CreateComputePipeline(ctx, e.mipgenLayout, mipgen[i].code, mipgen[i].size);
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    CHECK_VK(vkCreateSampler(ctx.device, &sci, nullptr, &e.sampler));

    VkDescriptorPoolSize const poolSizes[2]{{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * 1024},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1024;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = poolSizes;
    CHECK_VK(vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &e.pool));
    return e;
}

void DestroyEdgePipelines(Context& ctx, EdgePipelines& e) {
    for (uint32_t i = 0; i < 4; i++) {
        vkDestroyPipeline(ctx.device, e.sampled[i], nullptr);
        vkDestroyPipeline(ctx.device, e.mipgen[i], nullptr);
    }
    vkDestroySampler(ctx.device, e.sampler, nullptr);
    vkDestroyDescriptorPool(ctx.device, e.pool, nullptr);
    vkDestroyPipelineLayout(ctx.device, e.sampledLayout, nullptr);
    vkDestroyPipelineLayout(ctx.device, e.mipgenLayout, nullptr);
    vkDestroyDescriptorSetLayout(ctx.device, e.sampledSetLayout, nullptr);
    vkDestroyDescriptorSetLayout(ctx.device, e.mipgenSetLayout, nullptr);
    e = EdgePipelines{};
}

// One component of a texel of a tightly packed plane level.
uint32_t GetTexel(PlaneDesc const& d, std::vector<uint8_t> const& v, PlaneLevel const& pl, uint32_t x, uint32_t y, uint32_t c) {
    uint32_t const cb = d.texelBytes / d.components;
    size_t const o = size_t(y) * pl.rowBytes + size_t(x) * d.texelBytes + c * cb;
    return (cb == 1) ? v[o] : uint32_t(v[o] | (v[o + 1] << 8));
}

void SetTexel(PlaneDesc const& d, std::vector<uint8_t>& v, PlaneLevel const& pl, uint32_t x, uint32_t y, uint32_t c,
              uint32_t value) {
    uint32_t const cb = d.texelBytes / d.components;
    size_t const o = size_t(y) * pl.rowBytes + size_t(x) * d.texelBytes + c * cb;
    v[o] = uint8_t(value);
    if (cb == 2) {
        v[o + 1] = uint8_t(value >> 8);
    }
}

// A plane level with conventional dimensions, max(1, extent0 >> k) of the plane's level 0.
PlaneLevel ConventionalPlaneLevel(FormatDesc const& f, uint32_t plane, uint32_t w0, uint32_t h0, uint32_t level) {
    PlaneLevel const base = GetPlaneLevel(f, plane, w0, h0, 0);
    PlaneLevel p{};
    p.width = std::max(1u, base.width >> level);
    p.height = std::max(1u, base.height >> level);
    p.rowBytes = p.width * f.planes[plane].texelBytes;
    return p;
}

// Level 0 of the edge test: ramps, with the last column and row of every plane set apart (luma
// 235, Cb 240, Cr 16), so a repeated edge is visible in the dumps. 16-bit formats hold the 8-bit
// value in the high byte.
HostImage MakeEdgePattern(Config const& cfg) {
    FormatDesc const& f = *cfg.format;
    HostImage h = MakePattern(cfg, 0);
    for (uint32_t p = 0; p < f.planeCount; p++) {
        PlaneDesc const& d = f.planes[p];
        PlaneLevel const pl = GetPlaneLevel(f, p, cfg.width, cfg.height, 0);
        uint32_t const shift = (d.texelBytes / d.components == 2) ? 8 : 0;
        for (uint32_t l = 0; l < cfg.layers; l++) {
            auto& v = h.data[p][l][0];
            for (uint32_t y = 0; y < pl.height; y++) {
                for (uint32_t x = 0; x < pl.width; x++) {
                    bool const edge = (x == pl.width - 1) || (y == pl.height - 1);
                    for (uint32_t c = 0; c < d.components; c++) {
                        uint32_t value;
                        if (p == 0) {
                            value = edge ? 235 : 16 + ((x * 5 + y * 3) % 200);
                        } else {
                            // Cb (component 0, or plane 1 of a 3-plane format) ramps across, Cr down.
                            bool const isCb = (d.components == 2) ? (c == 0) : (p == 1);
                            value = edge ? (isCb ? 240 : 16) : (isCb ? 64 + (x * 3) % 128 : 64 + (y * 3) % 128);
                        }
                        SetTexel(d, v, pl, x, y, c, value << shift);
                    }
                }
            }
        }
    }
    return h;
}

// Writes each component of a plane level as a PGM file (16-bit components big-endian, maxval 65535).
void DumpPlaneLevel(std::string const& path, PlaneDesc const& d, PlaneLevel const& pl, std::vector<uint8_t> const& v) {
    uint32_t const cb = d.texelBytes / d.components;
    for (uint32_t c = 0; c < d.components; c++) {
        std::string const name = (d.components == 1) ? path + ".pgm" : path + (c == 0 ? "_cb.pgm" : "_cr.pgm");
        FILE* fp = std::fopen(name.c_str(), "wb");
        if (fp == nullptr) {
            std::printf("    cannot write %s\n", name.c_str());
            continue;
        }
        std::fprintf(fp, "P5\n%u %u\n%u\n", pl.width, pl.height, (cb == 1) ? 255u : 65535u);
        for (uint32_t y = 0; y < pl.height; y++) {
            for (uint32_t x = 0; x < pl.width; x++) {
                uint32_t const t = GetTexel(d, v, pl, x, y, c);
                if (cb == 1) {
                    std::fputc(int(t), fp);
                } else {
                    std::fputc(int(t >> 8), fp);
                    std::fputc(int(t & 0xff), fp);
                }
            }
        }
        std::fclose(fp);
    }
}

std::string PlaneName(FormatDesc const& f, uint32_t p) {
    if (p == 0) return "y";
    if (f.planes[p].components == 2) return "cbcr";
    return (p == 1) ? "cb" : "cr";
}

void DumpYcbcrLevels(std::string const& dir, char const* gen, Config const& cfg, HostImage const& h, uint32_t levels) {
    FormatDesc const& f = *cfg.format;
    std::filesystem::create_directories(dir + "/" + gen);
    for (uint32_t p = 0; p < f.planeCount; p++) {
        for (uint32_t k = 0; k < levels; k++) {
            PlaneLevel const pl = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
            char name[256];
            std::snprintf(name, sizeof(name), "%s/%s/%s_L%02u_%ux%u", dir.c_str(), gen, PlaneName(f, p).c_str(), k, pl.width,
                          pl.height);
            DumpPlaneLevel(name, f.planes[p], pl, h.data[p][0][k]);
        }
    }
}

VkImageView CreateView(Context& ctx, VkImage image, VkFormat format, VkImageAspectFlags aspect, uint32_t level,
                       VkImageUsageFlags usage) {
    VkImageViewUsageCreateInfo u{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    u.usage = usage;
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &u};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {aspect, level, 1, 0, 1};
    VkImageView view;
    CHECK_VK(vkCreateImageView(ctx.device, &vci, nullptr, &view));
    return view;
}

VkDescriptorSet AllocateSet(Context& ctx, VkDescriptorPool pool, VkDescriptorSetLayout layout) {
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &layout;
    VkDescriptorSet set;
    CHECK_VK(vkAllocateDescriptorSets(ctx.device, &dsai, &set));
    return set;
}

void WriteSet(Context& ctx, VkDescriptorSet set, VkDescriptorType type0, VkImageView v0, VkSampler sampler, VkImageView v1) {
    VkDescriptorImageInfo infos[2] = {{sampler, v0, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, v1, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; i++) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = (i == 0) ? type0 : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(ctx.device, 2, writes, 0, nullptr);
}

bool EdgeSupported(Context& ctx, FormatDesc const& f) {
    if (!StorageSupported(ctx, f)) {
        return false;
    }
    for (uint32_t p = 0; p < f.planeCount; p++) {
        VkFormatProperties props;
        vkGetPhysicalDeviceFormatProperties(ctx.physicalDevice, f.planes[p].linearFormat, &props);
        VkFormatFeatureFlags const need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((props.optimalTilingFeatures & need) != need) {
            return false;
        }
    }
    return true;
}

// The largest difference per component between two host images over the given levels.
uint32_t MaxDifference(FormatDesc const& f, Config const& cfg, HostImage const& a, HostImage const& b, uint32_t levels) {
    uint32_t worst = 0;
    for (uint32_t p = 0; p < f.planeCount; p++) {
        for (uint32_t k = 0; k < levels; k++) {
            PlaneLevel const pl = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
            for (uint32_t y = 0; y < pl.height; y++) {
                for (uint32_t x = 0; x < pl.width; x++) {
                    for (uint32_t c = 0; c < f.planes[p].components; c++) {
                        uint32_t const u = GetTexel(f.planes[p], a.data[p][0][k], pl, x, y, c);
                        uint32_t const v = GetTexel(f.planes[p], b.data[p][0][k], pl, x, y, c);
                        worst = std::max(worst, (u > v) ? u - v : v - u);
                    }
                }
            }
        }
    }
    return worst;
}

void TestEdge(Context& ctx, Config cfg, DownsamplePipelines& pipes, EdgePipelines& edge, std::string const& dumpRoot) {
    FormatDesc const& f = *cfg.format;
    if ((cfg.levels < 2) || !EdgeSupported(ctx, f)) {
        return;
    }
    cfg.storage = true;
    cfg.layers = 1;
    std::string dump;
    if (!dumpRoot.empty()) {
        char d[256];
        std::snprintf(d, sizeof(d), "%s/%s_%ux%u", dumpRoot.c_str(), f.name, cfg.width, cfg.height);
        dump = d;
    }

    // The expected Y'CbCr levels: the 2x2 box of the previous level, clamped to its edge.
    HostImage expected = MakeEdgePattern(cfg);
    for (uint32_t k = 1; k < cfg.levels; k++) {
        for (uint32_t p = 0; p < f.planeCount; p++) {
            BoxReduce(f.planes[p], expected.data[p][0][k - 1], GetPlaneLevel(f, p, cfg.width, cfg.height, k - 1),
                      expected.data[p][0][k], GetPlaneLevel(f, p, cfg.width, cfg.height, k));
        }
    }
    if (!dump.empty()) {
        DumpYcbcrLevels(dump, "model", cfg, expected, cfg.levels);
    }

    // 1. Compute: downsample.comp through single-level storage views of each plane.
    {
        TestImage img;
        CHECK_VK(CreateTestImage(ctx, cfg, img, nullptr, VK_IMAGE_USAGE_SAMPLED_BIT));
        VkCommandBuffer cb = Begin(ctx);
        Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        Submit(ctx);
        Upload(ctx, cfg, img.image, expected, 0, 1);
        Buffer sizes = CreateStagingBuffer(ctx, VkDeviceSize(16) * f.planeCount * cfg.levels);
        std::vector<VkImageView> views;
        CHECK_VK(vkResetDescriptorPool(ctx.device, pipes.pool, 0));
        cb = Begin(ctx);
        FullBarrier(cb);
        uint32_t slot = 0;
        for (uint32_t k = 1; k < cfg.levels; k++) {
            for (uint32_t p = 0; p < f.planeCount; p++) {
                PlaneDesc const& d = f.planes[p];
                PlaneLevel const t = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                VkImageView const src =
                    CreateView(ctx, img.image, d.storageFormat, PlaneAspect(f, p), k - 1, VK_IMAGE_USAGE_STORAGE_BIT);
                VkImageView const dst =
                    CreateView(ctx, img.image, d.storageFormat, PlaneAspect(f, p), k, VK_IMAGE_USAGE_STORAGE_BIT);
                views.push_back(src);
                views.push_back(dst);
                VkDescriptorSet const set = AllocateSet(ctx, pipes.pool, pipes.setLayout);
                VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, src, VK_IMAGE_LAYOUT_GENERAL},
                                                  {VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL}};
                VkDescriptorBufferInfo const sizesInfo{sizes.buffer, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet writes[3]{};
                for (uint32_t i = 0; i < 3; i++) {
                    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    writes[i].dstSet = set;
                    writes[i].dstBinding = i;
                    writes[i].descriptorCount = 1;
                    writes[i].descriptorType = (i < 2) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    writes[i].pImageInfo = (i < 2) ? &infos[i] : nullptr;
                    writes[i].pBufferInfo = (i < 2) ? nullptr : &sizesInfo;
                }
                vkUpdateDescriptorSets(ctx.device, 3, writes, 0, nullptr);
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes.pipelines[PipelineIndex(d)]);
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes.layout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(cb, pipes.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(slot), &slot);
                slot++;
                vkCmdDispatch(cb, (t.width + 7) / 8, (t.height + 7) / 8, 1);
            }
            FullBarrier(cb);
        }
        Submit(ctx);
        for (VkImageView v : views) {
            vkDestroyImageView(ctx.device, v, nullptr);
        }
        HostImage const got = Download(ctx, cfg, img.image, expected);
        if (!dump.empty()) {
            DumpYcbcrLevels(dump, "compute", cfg, got, cfg.levels);
        }
        Report(cfg, "edge-cs", Compare(ctx, cfg, "edge-cs", expected, got), "compute 2x2 box through storage views");
        DestroyBuffer(ctx, sizes);
        DestroyTestImage(ctx, img);
    }

    // 2. Texture unit: a sampled view of the previous level (UNORM, linear, clamp to edge).
    {
        TestImage img;
        CHECK_VK(CreateTestImage(ctx, cfg, img, nullptr, VK_IMAGE_USAGE_SAMPLED_BIT));
        VkCommandBuffer cb = Begin(ctx);
        Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        Submit(ctx);
        Upload(ctx, cfg, img.image, expected, 0, 1);
        std::vector<VkImageView> views;
        CHECK_VK(vkResetDescriptorPool(ctx.device, edge.pool, 0));
        cb = Begin(ctx);
        FullBarrier(cb);
        for (uint32_t k = 1; k < cfg.levels; k++) {
            for (uint32_t p = 0; p < f.planeCount; p++) {
                PlaneDesc const& d = f.planes[p];
                PlaneLevel const t = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                VkImageView const src =
                    CreateView(ctx, img.image, d.linearFormat, PlaneAspect(f, p), k - 1, VK_IMAGE_USAGE_SAMPLED_BIT);
                VkImageView const dst =
                    CreateView(ctx, img.image, d.linearFormat, PlaneAspect(f, p), k, VK_IMAGE_USAGE_STORAGE_BIT);
                views.push_back(src);
                views.push_back(dst);
                VkDescriptorSet const set = AllocateSet(ctx, edge.pool, edge.sampledSetLayout);
                WriteSet(ctx, set, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, src, edge.sampler, dst);
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, edge.sampled[PipelineIndex(d)]);
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, edge.sampledLayout, 0, 1, &set, 0, nullptr);
                vkCmdDispatch(cb, (t.width + 7) / 8, (t.height + 7) / 8, 1);
            }
            FullBarrier(cb);
        }
        Submit(ctx);
        for (VkImageView v : views) {
            vkDestroyImageView(ctx.device, v, nullptr);
        }
        HostImage const got = Download(ctx, cfg, img.image, expected);
        if (!dump.empty()) {
            DumpYcbcrLevels(dump, "sampler", cfg, got, cfg.levels);
        }
        // Each level against the integer 2x2 box of the level the texture unit made before it: the
        // filter's arithmetic and the UNORM conversion round on their own terms, within one 8-bit
        // step (256 for 16-bit components) per level, and the chain carries those steps along.
        HostImage step = got;
        for (uint32_t k = 1; k < cfg.levels; k++) {
            for (uint32_t p = 0; p < f.planeCount; p++) {
                BoxReduce(f.planes[p], got.data[p][0][k - 1], GetPlaneLevel(f, p, cfg.width, cfg.height, k - 1), step.data[p][0][k],
                          GetPlaneLevel(f, p, cfg.width, cfg.height, k));
            }
        }
        uint32_t const worst = MaxDifference(f, cfg, step, got, cfg.levels);
        uint32_t const limit = (f.planes[0].texelBytes / f.planes[0].components == 2) ? 256u : 1u;
        char note[160];
        std::snprintf(note, sizeof(note), "texture unit, linear, clamp to edge: largest difference per level %u (limit %u)", worst,
                      limit);
        Report(cfg, "edge-tex", worst <= limit, note);
        DestroyTestImage(ctx, img);
    }

    // 3. Conventional mip generation of each plane in a separate conventional chain: plain (mode 0)
    //    and in its Y'CbCr mode (mode 1), then the Y'CbCr levels copied into the Y'CbCr image.
    TestImage ycbcr;
    CHECK_VK(CreateTestImage(ctx, cfg, ycbcr, nullptr, VK_IMAGE_USAGE_SAMPLED_BIT));
    {
        VkCommandBuffer cb = Begin(ctx);
        Transition(cb, ycbcr.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        Submit(ctx);
        Upload(ctx, cfg, ycbcr.image, expected, 0, 1);
    }
    uint32_t copiedLevels = cfg.levels;  // levels of the Y'CbCr image the conventional chains produce
    bool modeOk[2] = {true, true};
    uint32_t extColumns = 0, extRows = 0, extCorners = 0, extTexels = 0;
    for (uint32_t p = 0; p < f.planeCount; p++) {
        PlaneDesc const& d = f.planes[p];
        PlaneLevel const base = GetPlaneLevel(f, p, cfg.width, cfg.height, 0);
        uint32_t const convLevels = CompleteChain(base.width, base.height);
        // The Y'CbCr levels a conventional chain can hold: those no larger than the conventional
        // level (the 2-texel luma floor of the last levels can exceed a 1-texel conventional level).
        uint32_t holds = std::min(convLevels, cfg.levels);
        for (uint32_t k = 1; k < holds; k++) {
            PlaneLevel const y = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
            PlaneLevel const c = ConventionalPlaneLevel(f, p, cfg.width, cfg.height, k);
            if ((y.width > c.width) || (y.height > c.height)) {
                holds = k;
                break;
            }
        }
        copiedLevels = std::min(copiedLevels, holds);
        for (uint32_t mode = 0; mode < 2; mode++) {
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = d.storageFormat;
            ici.extent = {base.width, base.height, 1};
            ici.mipLevels = convLevels;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            TestImage conv;
            CHECK_VK(vkCreateImage(ctx.device, &ici, nullptr, &conv.image));
            VkMemoryRequirements req;
            vkGetImageMemoryRequirements(ctx.device, conv.image, &req);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = FindMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            CHECK_VK(vkAllocateMemory(ctx.device, &mai, nullptr, &conv.memory));
            CHECK_VK(vkBindImageMemory(ctx.device, conv.image, conv.memory, 0));

            // The conventional levels in a staging buffer, level after level.
            std::vector<PlaneLevel> cl(convLevels);
            std::vector<VkDeviceSize> offsets(convLevels);
            VkDeviceSize total = 0;
            for (uint32_t k = 0; k < convLevels; k++) {
                cl[k] = ConventionalPlaneLevel(f, p, cfg.width, cfg.height, k);
                offsets[k] = total;
                total += (cl[k].size() + 3) & ~VkDeviceSize(3);
            }
            Buffer staging = CreateStagingBuffer(ctx, total);
            std::memcpy(staging.mapped, expected.data[p][0][0].data(), expected.data[p][0][0].size());

            VkCommandBuffer cb = Begin(ctx);
            Transition(cb, conv.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            VkBufferImageCopy up{};
            up.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            up.imageExtent = {cl[0].width, cl[0].height, 1};
            vkCmdCopyBufferToImage(cb, staging.buffer, conv.image, VK_IMAGE_LAYOUT_GENERAL, 1, &up);
            FullBarrier(cb);
            CHECK_VK(vkResetDescriptorPool(ctx.device, edge.pool, 0));
            std::vector<VkImageView> views;
            uint32_t const genLevels = (mode == 0) ? convLevels : holds;
            for (uint32_t k = 1; k < genLevels; k++) {
                VkImageView const src =
                    CreateView(ctx, conv.image, d.storageFormat, VK_IMAGE_ASPECT_COLOR_BIT, k - 1, VK_IMAGE_USAGE_STORAGE_BIT);
                VkImageView const dst =
                    CreateView(ctx, conv.image, d.storageFormat, VK_IMAGE_ASPECT_COLOR_BIT, k, VK_IMAGE_USAGE_STORAGE_BIT);
                views.push_back(src);
                views.push_back(dst);
                VkDescriptorSet const set = AllocateSet(ctx, edge.pool, edge.mipgenSetLayout);
                WriteSet(ctx, set, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, src, VK_NULL_HANDLE, dst);
                PlaneLevel const y = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                MipgenPush const push{int32_t(y.width), int32_t(y.height), mode};
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, edge.mipgen[PipelineIndex(d)]);
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, edge.mipgenLayout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(cb, edge.mipgenLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
                vkCmdDispatch(cb, (cl[k].width + 7) / 8, (cl[k].height + 7) / 8, 1);
                FullBarrier(cb);
            }
            std::vector<VkBufferImageCopy> downs;
            for (uint32_t k = 0; k < genLevels; k++) {
                VkBufferImageCopy r{};
                r.bufferOffset = offsets[k];
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, k, 0, 1};
                r.imageExtent = {cl[k].width, cl[k].height, 1};
                downs.push_back(r);
            }
            vkCmdCopyImageToBuffer(cb, conv.image, VK_IMAGE_LAYOUT_GENERAL, staging.buffer, uint32_t(downs.size()), downs.data());
            if (mode == 1) {
                // The Y'CbCr region of each conventional level into the Y'CbCr image's level.
                std::vector<VkImageCopy> copies;
                for (uint32_t k = 1; k < holds; k++) {
                    PlaneLevel const y = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                    VkImageCopy c{};
                    c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, k, 0, 1};
                    c.dstSubresource = {PlaneAspect(f, p), k, 0, 1};
                    c.extent = {y.width, y.height, 1};
                    copies.push_back(c);
                }
                if (!copies.empty()) {
                    vkCmdCopyImage(cb, conv.image, VK_IMAGE_LAYOUT_GENERAL, ycbcr.image, VK_IMAGE_LAYOUT_GENERAL,
                                   uint32_t(copies.size()), copies.data());
                }
            }
            FullBarrier(cb);
            Submit(ctx);
            for (VkImageView v : views) {
                vkDestroyImageView(ctx.device, v, nullptr);
            }

            // Expected conventional levels: mode 0 the plain chain; mode 1 the Y'CbCr level, its last
            // column and row repeated over the rest of the conventional level.
            std::vector<uint8_t> prev = expected.data[p][0][0];
            for (uint32_t k = 1; k < genLevels; k++) {
                std::vector<uint8_t> want(cl[k].size());
                if (mode == 0) {
                    BoxReduce(d, prev, cl[k - 1], want, cl[k]);
                    prev = want;
                } else {
                    PlaneLevel const y = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                    auto const& lv = expected.data[p][0][k];
                    for (uint32_t ty = 0; ty < cl[k].height; ty++) {
                        for (uint32_t tx = 0; tx < cl[k].width; tx++) {
                            for (uint32_t c = 0; c < d.components; c++) {
                                SetTexel(d, want, cl[k], tx, ty, c,
                                         GetTexel(d, lv, y, std::min(tx, y.width - 1), std::min(ty, y.height - 1), c));
                            }
                        }
                    }
                    bool const col = cl[k].width > y.width, row = cl[k].height > y.height;
                    extColumns += col;
                    extRows += row;
                    extCorners += (col && row);
                    extTexels += cl[k].width * cl[k].height - y.width * y.height;
                }
                std::vector<uint8_t> got(staging.mapped + offsets[k], staging.mapped + offsets[k] + cl[k].size());
                if (got != want) {
                    if (modeOk[mode]) {
                        std::printf("    edge-conv mode %u: plane %u level %u (%ux%u) differs\n", mode, p, k, cl[k].width,
                                    cl[k].height);
                    }
                    modeOk[mode] = false;
                }
                if (!dump.empty()) {
                    std::string const dir = dump + (mode == 0 ? "/conventional" : "/conventional-ycbcr");
                    std::filesystem::create_directories(dir);
                    PlaneLevel const y = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
                    char name[256];
                    std::snprintf(name, sizeof(name), "%s/%s_L%02u_%ux%u_ycbcr_%ux%u", dir.c_str(), PlaneName(f, p).c_str(), k,
                                  cl[k].width, cl[k].height, y.width, y.height);
                    DumpPlaneLevel(name, d, cl[k], got);
                }
            }
            DestroyBuffer(ctx, staging);
            vkDestroyImage(ctx.device, conv.image, nullptr);
            vkFreeMemory(ctx.device, conv.memory, nullptr);
        }
    }
    char note[200];
    std::snprintf(note, sizeof(note), "conventional chain = 2x2 box model");
    Report(cfg, "edge-cv0", modeOk[0], note);
    std::snprintf(note, sizeof(note),
                  "Y'CbCr mode: %u levels with an extension column, %u with a row, %u corners, %u replicated texels", extColumns,
                  extRows, extCorners, extTexels);
    Report(cfg, "edge-cv1", modeOk[1], note);

    // The Y'CbCr image the conventional chains filled equals the compute result for every level they hold.
    HostImage const got = Download(ctx, cfg, ycbcr.image, expected);
    if (!dump.empty()) {
        DumpYcbcrLevels(dump, "conventional-copied", cfg, got, copiedLevels);
    }
    bool same = true;
    for (uint32_t p = 0; p < f.planeCount; p++) {
        for (uint32_t k = 0; k < copiedLevels; k++) {
            same = same && (got.data[p][0][k] == expected.data[p][0][k]);
        }
    }
    std::snprintf(note, sizeof(note), "Y'CbCr levels 0-%u copied from the conventional chains (the rest below the 2-texel floor)",
                  copiedLevels - 1);
    Report(cfg, "edge-cp", same, note);
    DestroyTestImage(ctx, ycbcr);
}

void TestLinear(Context& ctx, Config const& cfg) {
    FormatDesc const& f = *cfg.format;
    if (f.packed422) {
        return;
    }
    TestImage img;
    if (CreateTestImage(ctx, cfg, img) != VK_SUCCESS) {
        Report(cfg, "linear", false, "vkCreateImage failed");
        return;
    }
    VkCommandBuffer cb = Begin(ctx);
    Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Submit(ctx);
    HostImage const pattern = MakePattern(cfg, 4);
    Upload(ctx, cfg, img.image, pattern);

    bool ok = true;
    for (uint32_t p = 0; p < f.planeCount && ok; p++) {
        for (uint32_t k = 0; k < cfg.levels && ok; k++) {
            PlaneLevel const pl = GetPlaneLevel(f, p, cfg.width, cfg.height, k);
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = f.planes[p].linearFormat;
            ici.extent = {pl.width, pl.height, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_LINEAR;
            ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkImage linear;
            CHECK_VK(vkCreateImage(ctx.device, &ici, nullptr, &linear));
            VkMemoryRequirements req;
            vkGetImageMemoryRequirements(ctx.device, linear, &req);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = req.size;
            mai.memoryTypeIndex =
                FindMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkDeviceMemory memory;
            CHECK_VK(vkAllocateMemory(ctx.device, &mai, nullptr, &memory));
            CHECK_VK(vkBindImageMemory(ctx.device, linear, memory, 0));

            cb = Begin(ctx);
            Transition(cb, linear, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            VkImageCopy r{};
            r.srcSubresource = {PlaneAspect(f, p), k, 0, 1};
            r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.extent = {pl.width, pl.height, 1};
            vkCmdCopyImage(cb, img.image, VK_IMAGE_LAYOUT_GENERAL, linear, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
            FullBarrier(cb);
            Submit(ctx);

            VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
            VkSubresourceLayout layout;
            vkGetImageSubresourceLayout(ctx.device, linear, &sub, &layout);
            uint8_t* mapped = nullptr;
            CHECK_VK(vkMapMemory(ctx.device, memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&mapped)));
            auto const& e = pattern.data[p][0][k];
            for (uint32_t y = 0; y < pl.height && ok; y++) {
                if (std::memcmp(mapped + layout.offset + size_t(y) * layout.rowPitch, &e[size_t(y) * pl.rowBytes], pl.rowBytes) !=
                    0) {
                    std::printf("    linear mismatch: plane %u level %u (%ux%u) row %u\n", p, k, pl.width, pl.height, y);
                    ok = false;
                }
            }
            vkUnmapMemory(ctx.device, memory);
            vkDestroyImage(ctx.device, linear, nullptr);
            vkFreeMemory(ctx.device, memory, nullptr);
        }
    }
    Report(cfg, "linear", ok);
    DestroyTestImage(ctx, img);
}

// A video-profile image (NV12, H.264 decode): the UNDEFINED -> VIDEO_DECODE_DST transition of one
// level initializes that level only.
void TestVideoTransition(Context& ctx, Config cfg) {
    if (!ctx.hasVideoDecodeH264 || (cfg.format->format != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) || (cfg.levels < 3)) {
        return;
    }
    VkVideoDecodeH264ProfileInfoKHR h264{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR};
    h264.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
    h264.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;
    VkVideoProfileInfoKHR profile{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, &h264};
    profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
    profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    profile.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    profile.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR};
    list.profileCount = 1;
    list.pProfiles = &profile;

    VkImageUsageFlags const usage =
        VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    uint32_t const maxLevels = QueryMaxMipLevels(ctx, cfg.format->format, VK_IMAGE_TILING_OPTIMAL, 0, usage, &list);
    if (maxLevels < cfg.levels) {
        char note[96];
        std::snprintf(note, sizeof(note), "maxMipLevels with the video profile %u", maxLevels);
        Report(cfg, "video", false, note);
        return;
    }
    TestImage img;
    if (CreateTestImage(ctx, cfg, img, &list, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR) != VK_SUCCESS) {
        Report(cfg, "video", false, "vkCreateImage with the video profile failed");
        return;
    }
    VkCommandBuffer cb = Begin(ctx);
    Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    Submit(ctx);
    HostImage const pattern = MakePattern(cfg, 5);
    Upload(ctx, cfg, img.image, pattern);
    bool ok = Compare(ctx, cfg, "video-copy", pattern, Download(ctx, cfg, img.image, pattern));

    uint32_t const level = 1;
    cb = Begin(ctx);
    Transition(cb, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, level, 1);
    Transition(cb, img.image, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_IMAGE_LAYOUT_GENERAL, level, 1);
    Submit(ctx);
    ok = Compare(ctx, cfg, "video", pattern, Download(ctx, cfg, img.image, pattern), level) && ok;
    Report(cfg, "video", ok, "levels other than 1 unchanged");
    DestroyTestImage(ctx, img);
}

}  // namespace

int main(int argc, char** argv) {
    // Driver messages go to stderr; line-buffered results keep them next to the test they follow.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::string deviceSelector;
    std::string formatFilter;
    bool quick = false;
    std::string dumpDir;
    Context ctx;
    for (int i = 1; i < argc; i++) {
        std::string const a = argv[i];
        if ((a == "--device") && (i + 1 < argc)) {
            deviceSelector = argv[++i];
        } else if ((a == "--format") && (i + 1 < argc)) {
            formatFilter = argv[++i];
        } else if ((a == "--test") && (i + 1 < argc)) {
            g_testFilter = argv[++i];
        } else if ((a == "--dump") && (i + 1 < argc)) {
            dumpDir = argv[++i];
        } else if (a == "--quick") {
            quick = true;
        } else if (a == "--verbose") {
            ctx.verbose = true;
        } else {
            std::printf(
                "usage: %s [--device <uuid or name substring>] [--format NV12|P010|P016|I420|NV16|YUV444|YUY2]\n"
                "          [--test query|copy|l2l|levels|linear|video|edge] [--quick] [--dump <dir>]\n",
                argv[0]);
            return (a == "--help") ? 0 : 1;
        }
    }

    int const init = CreateContext(ctx, deviceSelector);
    if (init != 0) {
        DestroyContext(ctx);
        return init;
    }
    DownsamplePipelines pipes = CreateDownsamplePipelines(ctx);
    EdgePipelines edgePipes = CreateEdgePipelines(ctx);

    struct Extent {
        uint32_t w, h;
    };
    std::vector<Extent> const extents = quick ? std::vector<Extent>{{1920, 1080}, {130, 66}}
                                              : std::vector<Extent>{{1920, 1080}, {1920, 1088}, {1024, 512}, {1922, 1082},
                                                                    {1040, 520},  {4160, 64},   {130, 66},   {2, 2}};
    if (Selected("query")) {
        TestPropsNonYcbcr(ctx);
    }
    for (FormatDesc const& f : kFormats) {
        if (!formatFilter.empty() && (formatFilter != f.name)) {
            continue;
        }
        if (quick && (std::string(f.name) != "NV12") && (std::string(f.name) != "P010") && (std::string(f.name) != "YUY2")) {
            continue;
        }
        if (!TestQueries(ctx, f, Selected("query"))) {
            continue;
        }
        for (Extent const& e : extents) {
            uint32_t const full = CompleteChain(e.w, e.h);
            std::vector<uint32_t> levelCounts{full};
            if (!quick && (full > 3)) {
                levelCounts.push_back(3);
            }
            for (uint32_t levels : levelCounts) {
                Config cfg{&f, e.w, e.h, levels, 1, false};
                if (Selected("copy")) TestCopy(ctx, cfg);
                if (Selected("l2l")) TestLevelToLevel(ctx, cfg);
                if (Selected("levels")) TestGenerateLevels(ctx, cfg, pipes);
                if (Selected("linear")) TestLinear(ctx, cfg);
                if (Selected("video")) TestVideoTransition(ctx, cfg);
            }
        }
        // Edge: extents whose luma levels go one texel below the conventional levels.
        if (Selected("edge")) {
            for (Extent const& e : std::vector<Extent>{{1920, 1080}, {1922, 1082}, {130, 66}}) {
                if (quick && (e.w != 1920)) {
                    continue;
                }
                TestEdge(ctx, Config{&f, e.w, e.h, CompleteChain(e.w, e.h), 1, false}, pipes, edgePipes, dumpDir);
            }
        }
        // Arrays: each plane holds its layers, each layer all its levels.
        Config array{&f, 1920, 1080, CompleteChain(1920, 1080), 3, false};
        if (Selected("copy")) TestCopy(ctx, array);
        if (Selected("l2l")) TestLevelToLevel(ctx, array);
        if (Selected("levels")) TestGenerateLevels(ctx, array, pipes);
    }

    DestroyEdgePipelines(ctx, edgePipes);
    DestroyDownsamplePipelines(ctx, pipes);
    DestroyContext(ctx);
    std::printf("\n%d passed, %d failed, %d formats skipped\n", g_passes, g_failures, g_skips);
    return (g_failures == 0) ? 0 : 1;
}
