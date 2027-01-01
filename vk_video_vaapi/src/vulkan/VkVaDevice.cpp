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

#include "VkVaDevice.h"
#include "VkVaVideoProc.h"

#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "Logger.h"
#include "VkVaDecode.h"
#include "VkVaEncodeSession.h"
#include "VkVideoCore/VkVideoCoreProfile.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

// NVIDIA's uncompressed block-linear layout with a block height of two GOBs. The NVIDIA driver gives
// every video image without a modifier this layout, and a decode needs its references in the block
// height of its target, so surfaces of every size use it.
constexpr uint64_t kNvidiaTwoGobModifier = 0x0300000000606011ull;
constexpr uint32_t kNvidiaVendorId = 0x10de;

// The device of each DRM node, created at its first use. A process keeps its devices across vaTerminate and
// vaInitialize, until it exits (VkVaDevice::DestroyUnused).
std::mutex g_devicesMutex;
std::map<dev_t, VkVaDevice*>& Devices() {
    static std::map<dev_t, VkVaDevice*>* devices = new std::map<dev_t, VkVaDevice*>();
    return *devices;
}

bool HasTranslator(VAProfile profile) { return VkVaDecodeTranslator::Create(profile) != nullptr; }

#if VKVA_SHARED_SURFACE_SYNC
// The kernel adds a sync file to a dma-buf's fences (DMA_BUF_IOCTL_IMPORT_SYNC_FILE) since Linux 6.0.
bool KernelImportsSyncFiles() {
    struct utsname name = {};
    unsigned major = 0;
    return (uname(&name) == 0) && (sscanf(name.release, "%u", &major) == 1) && (major >= 6);
}
#endif

}  // namespace

VAStatus VkVaStatusOf(VkResult result) {
    switch (result) {
        case VK_SUCCESS:
            return VA_STATUS_SUCCESS;
        case VK_TIMEOUT:
            return VA_STATUS_ERROR_TIMEDOUT;
        case VK_ERROR_OUT_OF_HOST_MEMORY:
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        case VK_ERROR_FORMAT_NOT_SUPPORTED:
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        case VK_ERROR_INVALID_EXTERNAL_HANDLE:
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        default:
            return VA_STATUS_ERROR_OPERATION_FAILED;
    }
}

VAStatus VkVaDevice::Get(int drmFd, VkVaDevice** device, std::string* error) {
    struct stat node = {};
    if ((drmFd < 0) || (fstat(drmFd, &node) != 0) || !S_ISCHR(node.st_mode)) {
        *error = "libva gave no DRM device";
        return VA_STATUS_ERROR_INVALID_DISPLAY;
    }
    std::lock_guard<std::mutex> lock(g_devicesMutex);
    auto found = Devices().find(node.st_rdev);
    if ((found != Devices().end()) && !found->second->lost) {
        const pid_t process = found->second->m_process;
        if ((process != 0) && (process != getpid())) {
            *error = "the Vulkan device belongs to process " + std::to_string(process) + ", which forked this one";
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        *device = found->second;
        (*device)->m_displays++;
        return VA_STATUS_SUCCESS;
    }
    VkVaDevice* created = new VkVaDevice();
    const VAStatus status = created->Init(node.st_rdev, error);
    if (status != VA_STATUS_SUCCESS) {
        // A device that failed half way is not destroyed: its Vulkan objects may be live.
        return status;
    }
    // A lost device's entry is replaced, not reused; the lost device stays allocated.
    Devices()[node.st_rdev] = created;
    created->m_displays = 1;
    *device = created;
    return VA_STATUS_SUCCESS;
}

void VkVaDevice::Release() {
    std::lock_guard<std::mutex> lock(g_devicesMutex);
    m_displays--;
    if ((m_displays == 0) && (vkDevCtx.getDevice() != VK_NULL_HANDLE)) {
        // Whatever the Vulkan driver made since vkCreateDevice goes after the device.
        DestroyUnusedAtExit();
    }
}

void VkVaDevice::DestroyUnusedAtExit() { std::atexit(DestroyUnused); }

void VkVaDevice::DestroyUnused() {
    static std::atomic<bool> called{false};
    if (called.exchange(true)) {
        return;
    }
    // exit() can come while vaInitialize holds the lock, on another thread or, in a signal handler, on this one.
    std::unique_lock<std::mutex> lock(g_devicesMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        return;
    }
    for (auto it = Devices().begin(); it != Devices().end();) {
        VkVaDevice* const device = it->second;
        if ((device->m_displays == 0) && (device->vkDevCtx.getDevice() != VK_NULL_HANDLE) && !device->lost &&
            (device->m_process == getpid())) {
            it = Devices().erase(it);
            delete device;
        } else {
            ++it;
        }
    }
}

VkVaDevice::~VkVaDevice() {
    if (vkDevCtx.getDevice() == VK_NULL_HANDLE) {
        return;
    }
    vkDevCtx.DeviceWaitIdle();
    for (CopySlot& slot : m_copySlots) {
        if (slot.inFlight) {
            Retire(slot, true);
        }
        vkDevCtx.DestroyFence(vkDevCtx, slot.fence, nullptr);
    }
    vkDevCtx.DestroyCommandPool(vkDevCtx, m_commandPool, nullptr);
    vkDevCtx.DestroySemaphore(vkDevCtx, m_fenceSemaphore, nullptr);
    // The timeline of the copies and the decode device go next, then vkDevCtx with the VkDevice and the instance.
}

VkPhysicalDevice VkVaDevice::SelectPhysicalDevice(dev_t node, std::string* error) {
    const VkInstance instance = vkDevCtx.getInstance();
    uint32_t count = 0;
    if ((vkDevCtx.EnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS) || (count == 0)) {
        *error = "no Vulkan physical device";
        return VK_NULL_HANDLE;
    }
    std::vector<VkPhysicalDevice> devices(count);
    vkDevCtx.EnumeratePhysicalDevices(instance, &count, devices.data());

    vk::DeviceUuidUtils wantedUuid;
    const char* uuidText = getenv("VULKAN_VA_DEVICE_UUID");
    if ((uuidText != nullptr) && (wantedUuid.StringToUUID(uuidText) == 0)) {
        *error = std::string("VULKAN_VA_DEVICE_UUID is not a UUID: ") + uuidText;
        return VK_NULL_HANDLE;
    }
    for (VkPhysicalDevice device : devices) {
        VkPhysicalDeviceIDProperties idProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceDrmPropertiesEXT drm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        uint32_t extensionCount = 0;
        vkDevCtx.EnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
        std::vector<VkExtensionProperties> extensions(extensionCount);
        vkDevCtx.EnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data());
        bool hasDrm = false;
        for (const VkExtensionProperties& extension : extensions) {
            hasDrm = hasDrm || (strcmp(extension.extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0);
        }
        idProperties.pNext = hasDrm ? &drm : nullptr;
        VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idProperties};
        vkDevCtx.GetPhysicalDeviceProperties2(device, &properties);
        if (wantedUuid) {
            if (wantedUuid.Compare(idProperties.deviceUUID)) {
                const bool onNode = hasDrm && ((drm.hasPrimary && (makedev(static_cast<unsigned>(drm.primaryMajor),
                                                                           static_cast<unsigned>(drm.primaryMinor)) == node)) ||
                                               (drm.hasRender && (makedev(static_cast<unsigned>(drm.renderMajor),
                                                                          static_cast<unsigned>(drm.renderMinor)) == node)));
                if (hasDrm && !onNode) {
                    nodeMismatch = std::string("VULKAN_VA_DEVICE_UUID selects ") + properties.properties.deviceName +
                                   " (render node " + std::to_string(drm.renderMinor) + "), not the GPU of the DRM node " +
                                   std::to_string(major(node)) + ":" + std::to_string(minor(node)) +
                                   " libva opened: buffers allocated on that node belong to another GPU";
                }
                return device;
            }
            continue;
        }
        if (hasDrm && ((drm.hasPrimary &&
                        (makedev(static_cast<unsigned>(drm.primaryMajor), static_cast<unsigned>(drm.primaryMinor)) == node)) ||
                       (drm.hasRender &&
                        (makedev(static_cast<unsigned>(drm.renderMajor), static_cast<unsigned>(drm.renderMinor)) == node)))) {
            return device;
        }
    }
    *error = wantedUuid ? std::string("no Vulkan device has the UUID ") + uuidText
                        : "no Vulkan device drives DRM node " + std::to_string(major(node)) + ":" + std::to_string(minor(node));
    return VK_NULL_HANDLE;
}

VAStatus VkVaDevice::Init(dev_t node, std::string* error) {
    // The samples' libraries write information to stdout, which belongs to the application (ffmpeg
    // ... -f h264 - writes the stream there): only warnings and errors, to stderr.
    Logger::instance().setLogLevel(static_cast<int>(LogLevel::LOG_WARNING));

    static const char* const requiredDeviceExtensions[] = {
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
        // Profile-independent surfaces, and the parameter sets of each picture inline.
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME,
        nullptr,
    };
    static const char* const optionalDeviceExtensions[] = {
        // Private VA images do not use external memory or sync files.
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_QUANTIZATION_MAP_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_INTRA_REFRESH_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
        VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
        // The processing filter's descriptors (VulkanFilterYuvCompute): the processing configuration needs it.
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
        // Surfaces in GENERAL for every video use (unifiedImageLayoutsVideo): a decode's reference read and
        // an encode read then need no layout transition, so neither waits for the other. VulkanDeviceContext
        // creates the device with the features the GPU reports for an enabled extension, and
        // VulkanVideoCapabilities::IsUnifiedImageLayoutsVideoSupported() tells the decode and encode
        // contexts whether to use GENERAL.
        VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME,
        // The two-plane 4:4:4 formats, which 4:4:4 pictures decode into and encode from.
        VK_EXT_YCBCR_2PLANE_444_FORMATS_EXTENSION_NAME,
        nullptr,
    };
    const char* validation = getenv("VULKAN_VA_VALIDATION");
    const bool validate = (validation != nullptr) && (strcmp(validation, "1") == 0);
    if (validate) {
        static const char* const layers[] = {"VK_LAYER_KHRONOS_validation", nullptr};
        static const char* const instanceExtensions[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME, nullptr};
        vkDevCtx.AddReqInstanceLayers(layers);
        vkDevCtx.AddReqInstanceExtensions(instanceExtensions);
    }
    vkDevCtx.AddReqDeviceExtensions(requiredDeviceExtensions);
    vkDevCtx.AddOptDeviceExtensions(optionalDeviceExtensions);
    // Other libraries of the application may hold entry points of the same Vulkan loader.
    vkDevCtx.RetainLoaderHandle();

    VkResult result = vkDevCtx.InitVulkanDevice("vulkan_drv_video", VK_NULL_HANDLE, false);
    if (result != VK_SUCCESS) {
        *error = "no Vulkan instance (" + std::to_string(result) + ")";
        return VA_STATUS_ERROR_UNKNOWN;
    }
    if (validate) {
        vkDevCtx.InitDebugReport(true, false);
    }
    const VkPhysicalDevice physicalDevice = SelectPhysicalDevice(node, error);
    if (physicalDevice == VK_NULL_HANDLE) {
        return VA_STATUS_ERROR_UNKNOWN;
    }
    // Decode, compute, and encode where the GPU has it. Video families with transfers where the GPU has a
    // decode family with them; a GPU whose video families have none (Mesa's ANV and RADV) copies on the
    // family VulkanDeviceContext chooses for the copies of decoded images
    // (GetVideoDecodeCopyQueueFamilyIdx()).
    uint32_t familyCount = 0;
    vkDevCtx.GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkDevCtx.GetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families.data());
    const VkQueueFlags decodeTransfer = VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT;
    const bool videoTransfers = std::any_of(families.begin(), families.end(), [&](const VkQueueFamilyProperties& family) {
        return (family.queueFlags & decodeTransfer) == decodeTransfer;
    });
    const VkQueueFlags transfer = videoTransfers ? VK_QUEUE_TRANSFER_BIT : 0;
    const VkQueueFlags decodeMask = VK_QUEUE_VIDEO_DECODE_BIT_KHR | transfer;
    const VkQueueFlags encodeMask = VK_QUEUE_VIDEO_ENCODE_BIT_KHR | transfer;
    result = vkDevCtx.InitPhysicalDevice(-1, vk::DeviceUuidUtils(),
                                         VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_COMPUTE_BIT,
                                         nullptr, decodeMask, VulkanDeviceContext::VIDEO_CODEC_OPERATIONS_DECODE, encodeMask,
                                         VulkanDeviceContext::VIDEO_CODEC_OPERATIONS_ENCODE, physicalDevice);
    bool encode = (result == VK_SUCCESS);
    if (!encode) {
        result = vkDevCtx.InitPhysicalDevice(-1, vk::DeviceUuidUtils(), VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_COMPUTE_BIT,
                                             nullptr, decodeMask, VulkanDeviceContext::VIDEO_CODEC_OPERATIONS_DECODE, encodeMask,
                                             VulkanDeviceContext::VIDEO_CODEC_OPERATIONS_ENCODE, physicalDevice);
    }
    if ((result == VK_SUCCESS) && (vkDevCtx.GetVideoDecodeCopyQueueFamilyIdx() < 0)) {
        result = VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (result != VK_SUCCESS) {
        *error = "the Vulkan device has no video decode queue and a queue for its copies, or lacks a required extension";
        return VA_STATUS_ERROR_UNKNOWN;
    }
    // The codecs whose extension the device has, and for VP9 decode and AV1 encode their feature too:
    // the device is created with the feature of every codec it is given, and refused without it (an
    // RTX 3080 Ti has VK_KHR_video_encode_av1 without videoEncodeAV1).
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR vp9Features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR};
    VkPhysicalDeviceVideoEncodeAV1FeaturesKHR av1EncodeFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    // Only the structures of extensions the device has.
    if (vkDevCtx.FindDeviceExtension(VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME) != nullptr) {
        vp9Features.pNext = features.pNext;
        features.pNext = &vp9Features;
    }
    if (vkDevCtx.FindDeviceExtension(VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME) != nullptr) {
        av1EncodeFeatures.pNext = features.pNext;
        features.pNext = &av1EncodeFeatures;
    }
    vkDevCtx.GetPhysicalDeviceFeatures2(physicalDevice, &features);
    const struct {
        const char* extension;
        VkVideoCodecOperationFlagBitsKHR codec;
        bool feature;
    } codecs[] = {
        {VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, true},
        {VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, true},
        {VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, true},
        {VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR,
         vp9Features.videoDecodeVP9 == VK_TRUE},
        {VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, true},
        {VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, true},
        {VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME, VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR,
         av1EncodeFeatures.videoEncodeAV1 == VK_TRUE},
    };
    VkVideoCodecOperationFlagsKHR codecOperations = 0;
    for (const auto& codec : codecs) {
        if (codec.feature && (vkDevCtx.FindRequiredDeviceExtension(codec.extension) != nullptr)) {
            codecOperations |= codec.codec;
        }
    }
    m_codecOperations = codecOperations;
    m_encodeQueue = encode;
    // The decode device answers surface usage from the physical device; its surfaces, timelines and
    // copies wait for CreateDevice().
    result = vk::video::dec::VkVideoDecodeDevice::Create(&vkDevCtx, decodeDevice);
    if (result != VK_SUCCESS) {
        *error = "no decode device (" + std::to_string(result) + ")";
        return VA_STATUS_ERROR_UNKNOWN;
    }

    ProbeSurfaces();
    Probe();
    caps = VkVaTranslateCapabilities(probe, HasTranslator);
#if VKVA_SHARED_SURFACE_SYNC
    // Only shareable decode configurations need a completion contract. A sync-file
    // fence additionally needs a semaphore FD and kernel support on the receiving end.
    const bool sharedImages =
        std::any_of(m_surfaces.begin(), m_surfaces.end(), [](const auto& pair) { return pair.second.Shared(); });
    if (sharedImages && vkDevCtx.FindRequiredDeviceExtension(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
        VkPhysicalDeviceExternalSemaphoreInfo info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, nullptr,
                                                      VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        VkExternalSemaphoreProperties properties = {VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vkDevCtx.GetPhysicalDeviceExternalSemaphoreProperties(physicalDevice, &info, &properties);
        dmabufFence = ((properties.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0) &&
                      KernelImportsSyncFiles();
    }
    const uint32_t sharedSurfaceSync = VKVA_SHARED_SURFACE_SYNC_END_PICTURE | VKVA_SHARED_SURFACE_SYNC_CLIENT |
                                       (dmabufFence ? VKVA_SHARED_SURFACE_SYNC_DMABUF_FENCE : 0);
    for (VkVaProfileCaps& entry : caps.configs) {
        const bool shared = std::any_of(probe.decode.begin(), probe.decode.end(), [&](const VkVaDecodeProbe& decode) {
            return (decode.candidate.profile == entry.profile) && (decode.candidate.rtFormat & entry.rtFormats) &&
                   Surfaces(decode.candidate.format).Shared();
        });
        if (shared && (entry.entrypoint == VAEntrypointVLD)) {
            entry.attributes.emplace_back(VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC, sharedSurfaceSync);
        }
    }
#endif
    // The encode configurations: those whose Vulkan profiles the device encodes, when its surfaces can
    // be encode inputs.
    if (probe.surfacesEncodeInput) {
        encodeProbes =
            VkVaProbeEncode(vkDevCtx, VkVaEncodeProfiles(m_codecOperations), [this](const VkVideoFormatPropertiesKHR& input) {
                const auto surface = Surfaces(input.format);
                return surface.encodeInput && surface.AcceptsTiling(input.imageTiling);
            });
        for (const auto& [profile, entrypoint] : VkVaEncodeConfigurations()) {
            if (!VkVaSupportsEncode(probe, profile)) {
                continue;
            }
            VkVaProfileCaps encode;
            if (VkVaEncodeProfileCaps(profile, entrypoint, encodeProbes, &encode)) {
                VkVaAddEncodeCaps(std::move(encode), &caps);
            }
        }
    }
    // The processing configuration (VkVaVideoProc.h), after every decode and encode one: the default layout of
    // a Y'CbCr RT format stays a decode one. It takes the Y'CbCr surfaces of all of them.
    if (SupportsVideoProc()) {
        uint32_t offered = 0;
        for (const VkVaProfileCaps& entry : caps.configs) {
            offered |= entry.rtFormats;
        }
        uint32_t yuvRtFormats = 0;
        for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
            if ((offered & video.rtFormat) && SupportsVideoProcImage(video.format)) {
                yuvRtFormats |= video.rtFormat;
            }
        }
        if (yuvRtFormats != 0) {
            const bool bgra = SupportsVideoProcBgra();
            caps.configs.push_back(VkVaVideoProcProfileCaps(yuvRtFormats, bgra, caps.maxSurfaceWidth, caps.maxSurfaceHeight));
            caps.imageFormats.push_back(VkVaProcImageFormat(VA_FOURCC_RGBA));
            caps.imageFormats.push_back(VkVaProcImageFormat(VA_FOURCC_RGBX));
            if (bgra) {
                caps.imageFormats.push_back(VkVaProcImageFormat(VA_FOURCC_BGRA));
                caps.imageFormats.push_back(VkVaProcImageFormat(VA_FOURCC_BGRX));
            }
        }
    }
    if (caps.configs.empty()) {
        *error = "the device decodes no profile the driver offers";
        return VA_STATUS_ERROR_UNKNOWN;
    }
    return VA_STATUS_SUCCESS;
}

bool VkVaDevice::SupportsVideoProc() const {
    if ((vkDevCtx.GetComputeQueueFamilyIdx() < 0) ||
        (vkDevCtx.FindRequiredDeviceExtension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == nullptr)) {
        return false;
    }
    // The filter writes and reads the planes of Y'CbCr images and RGBA pixels as storage images.
    for (const VkFormat format :
         {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R8G8B8A8_UNORM}) {
        VkFormatProperties properties = {};
        vkDevCtx.GetPhysicalDeviceFormatProperties(vkDevCtx.getPhysicalDevice(), format, &properties);
        if ((properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0) {
            return false;
        }
    }
    return true;
}

bool VkVaDevice::SupportsVideoProcImage(VkFormat format) const {
    VkPhysicalDeviceImageFormatInfo2 info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    info.format = format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = kProcImageUsage;
    info.flags = kProcPlaneViews;
    VkImageFormatProperties2 properties = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    return vkDevCtx.GetPhysicalDeviceImageFormatProperties2(vkDevCtx.getPhysicalDevice(), &info, &properties) == VK_SUCCESS;
}

bool VkVaDevice::SupportsVideoProcBgra() const {
    // SPIR-V has no image format for B8G8R8A8_UNORM: the filter reads and writes such an image without one.
    VkFormatProperties properties = {};
    vkDevCtx.GetPhysicalDeviceFormatProperties(vkDevCtx.getPhysicalDevice(), VK_FORMAT_B8G8R8A8_UNORM, &properties);
    VkPhysicalDeviceFeatures features = {};
    vkDevCtx.GetPhysicalDeviceFeatures(vkDevCtx.getPhysicalDevice(), &features);
    return ((properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0) &&
           features.shaderStorageImageReadWithoutFormat && features.shaderStorageImageWriteWithoutFormat;
}

VAStatus VkVaDevice::CreateDevice(std::string* error) {
    std::lock_guard<std::mutex> lock(m_createMutex);
    if (m_createTried) {
        *error = m_createError;
        return m_createStatus;
    }
    m_createTried = true;
    m_createStatus = CreateDeviceOnce(&m_createError);
    *error = m_createError;
    return m_createStatus;
}

VAStatus VkVaDevice::CreateDeviceOnce(std::string* error) {
    m_process = getpid();
    // Every decode queue of the family: on NVIDIA GPUs each is one decode engine, and the decode
    // contexts spread their pictures over them (VkVaVulkanBackend::CreateDecodeContext).
    VkResult result = vkDevCtx.CreateVulkanDevice(-1, m_encodeQueue ? 1 : 0, m_codecOperations, false, false, false, true);
    if (result != VK_SUCCESS) {
        *error = "vkCreateDevice failed (" + std::to_string(result) + ")";
        return VA_STATUS_ERROR_UNKNOWN;
    }
    DestroyUnusedAtExit();
    result = decodeDevice->CreateTimeline(copyTimeline);
    if (result != VK_SUCCESS) {
        *error = "no timeline for the surface copies (" + std::to_string(result) + ")";
        return VA_STATUS_ERROR_UNKNOWN;
    }

    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = static_cast<uint32_t>(vkDevCtx.GetVideoDecodeCopyQueueFamilyIdx());
    m_commandFamily = poolInfo.queueFamilyIndex;
    VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;
    const VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkDevCtx.CreateCommandPool(vkDevCtx, &poolInfo, nullptr, &m_commandPool) != VK_SUCCESS) {
        *error = "no command pool on the copy queue family";
        return VA_STATUS_ERROR_UNKNOWN;
    }
    allocateInfo.commandPool = m_commandPool;
    for (CopySlot& slot : m_copySlots) {
        if ((vkDevCtx.AllocateCommandBuffers(vkDevCtx, &allocateInfo, &slot.commandBuffer) != VK_SUCCESS) ||
            (vkDevCtx.CreateFence(vkDevCtx, &fenceInfo, nullptr, &slot.fence) != VK_SUCCESS)) {
            *error = "no command buffers for the surface copies";
            return VA_STATUS_ERROR_UNKNOWN;
        }
    }
    return VA_STATUS_SUCCESS;
}

uint32_t VkVaDevice::SurfaceSharingFamilies(bool shareWithEncode, uint32_t families[2]) const {
    uint32_t count = 0;
    if (shareWithEncode && (vkDevCtx.GetVideoEncodeQueueFamilyIdx() >= 0)) {
        families[count++] = static_cast<uint32_t>(vkDevCtx.GetVideoEncodeQueueFamilyIdx());
    }
    if (vkDevCtx.HasSeparateVideoDecodeCopyQueueFamily()) {
        families[count++] = static_cast<uint32_t>(vkDevCtx.GetVideoDecodeCopyQueueFamilyIdx());
    }
    return count;
}

bool VkVaDevice::ModifierSupports(VkFormat format, uint64_t modifier, VkImageUsageFlags usage, bool shareWithEncode,
                                  bool importing) const {
    // The families of the surface as the decode device makes it: the decode family and the others, each
    // once. One family is no sharing: the decode device makes such a surface exclusive to it.
    uint32_t families[3] = {static_cast<uint32_t>(vkDevCtx.GetVideoDecodeQueueFamilyIdx())};
    uint32_t others[2];
    uint32_t familyCount = 1;
    const uint32_t otherCount = SurfaceSharingFamilies(shareWithEncode, others);
    for (uint32_t i = 0; i < otherCount; i++) {
        if (std::find(families, families + familyCount, others[i]) == (families + familyCount)) {
            families[familyCount++] = others[i];
        }
    }
    const bool concurrent = (familyCount > 1);
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierInfo = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
    modifierInfo.drmFormatModifier = modifier;
    modifierInfo.sharingMode = concurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    modifierInfo.queueFamilyIndexCount = concurrent ? familyCount : 0;
    modifierInfo.pQueueFamilyIndices = concurrent ? families : nullptr;
    VkPhysicalDeviceExternalImageFormatInfo externalInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                                                            &modifierInfo, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkPhysicalDeviceImageFormatInfo2 imageInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &externalInfo};
    imageInfo.format = format;
    imageInfo.type = VK_IMAGE_TYPE_2D;
    imageInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imageInfo.usage = usage;
    imageInfo.flags = VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR;
    VkExternalImageFormatProperties externalProperties = {VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 imageProperties = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &externalProperties};
    const VkExternalMemoryFeatureFlags needed =
        importing ? VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT : VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
    return (vkDevCtx.GetPhysicalDeviceImageFormatProperties2(vkDevCtx.getPhysicalDevice(), &imageInfo, &imageProperties) ==
            VK_SUCCESS) &&
           ((externalProperties.externalMemoryProperties.externalMemoryFeatures & needed) != 0);
}

VkImageUsageFlags VkVaDevice::SurfaceUsage(VkFormat format) const {
    return decodeDevice->GetSurfaceUsage(format, nullptr) | kConsumerUsage;
}

void VkVaDevice::ProbeSurfaces() {
    const VkPhysicalDevice physicalDevice = vkDevCtx.getPhysicalDevice();
    const bool dmaBuf = vkDevCtx.FindRequiredDeviceExtension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                        vkDevCtx.FindRequiredDeviceExtension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const bool modifiers = dmaBuf && vkDevCtx.FindRequiredDeviceExtension(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    if (dmaBuf) {
        // The legacy PRIME path reads a buffer and copies into a VA-owned image. It
        // can work even when no video image supports an external modifier.
        VkPhysicalDeviceExternalBufferInfo info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkExternalBufferProperties properties = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkDevCtx.GetPhysicalDeviceExternalBufferProperties(physicalDevice, &info, &properties);
        const auto features = properties.externalMemoryProperties.externalMemoryFeatures;
        // ImportLinearSource binds a regular, non-dedicated transfer buffer.
        m_linearImport = (features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0 &&
                         (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) == 0;
    }

    VkPhysicalDeviceProperties properties = {};
    vkDevCtx.GetPhysicalDeviceProperties(physicalDevice, &properties);
    const bool twoPlane444 = vkDevCtx.FindRequiredDeviceExtension(VK_EXT_YCBCR_2PLANE_444_FORMATS_EXTENSION_NAME) != nullptr;
    for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
        const VkFormat format = video.format;
        VkVaSurfaceCaps& surface = m_surfaces[format];
        if ((video.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR) && !twoPlane444) {
            continue;
        }
        const VkImageUsageFlags usage = SurfaceUsage(format);
        // libva's clients take 4:2:2 and 4:4:4 as packed or three-plane pixels, which the two-plane image is not:
        // those surfaces are private, and their pixels go through image copies.
        if (modifiers && (video.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR)) {
            const VkFormatFeatureFlags2 required =
                VK_FORMAT_FEATURE_2_VIDEO_DECODE_OUTPUT_BIT_KHR |
                ((usage & VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR) ? VK_FORMAT_FEATURE_2_VIDEO_DECODE_DPB_BIT_KHR : 0);
            VkDrmFormatModifierPropertiesList2EXT list = {VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT};
            VkFormatProperties2 formatProperties = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
            vkDevCtx.GetPhysicalDeviceFormatProperties2(physicalDevice, format, &formatProperties);
            std::vector<VkDrmFormatModifierProperties2EXT> rows(list.drmFormatModifierCount);
            if (!rows.empty()) {
                list.pDrmFormatModifierProperties = rows.data();
                vkDevCtx.GetPhysicalDeviceFormatProperties2(physicalDevice, format, &formatProperties);
                rows.resize(list.drmFormatModifierCount);
            }
            for (const auto& row : rows) {
                if ((row.drmFormatModifierTilingFeatures & required) != required) {
                    continue;
                }
                const uint64_t mod = row.drmFormatModifier;
                const bool preferred = properties.vendorID == kNvidiaVendorId && mod == kNvidiaTwoGobModifier;
                // ExportSurface describes exactly two memory planes to libva.
                if (row.drmFormatModifierPlaneCount == 2 && (!surface.modifier || preferred) &&
                    ModifierSupports(format, mod, usage, false, false)) {
                    surface.modifier = mod;
                }
                surface.importable = surface.importable || ModifierSupports(format, mod, usage, false, true);
            }
        }

        // Match the profile-independent allocation in VkVideoDecodeDevice, including
        // the combined usage of the formats that an encode can read.
        const auto optimal = [&](VkImageUsageFlags flags) {
            VkPhysicalDeviceImageFormatInfo2 info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
            info.format = format;
            info.type = VK_IMAGE_TYPE_2D;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.flags = VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR;
            info.usage = flags;
            VkImageFormatProperties2 result = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            return vkDevCtx.GetPhysicalDeviceImageFormatProperties2(physicalDevice, &info, &result) == VK_SUCCESS;
        };
        surface.usable = surface.modifier || optimal(usage);
        if (surface.usable && m_encodeQueue && (video.bitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR)) {
            const VkImageUsageFlags encodeUsage = usage | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
            surface.encodeInput =
                surface.modifier ? ModifierSupports(format, *surface.modifier, encodeUsage, true, false) : optimal(encodeUsage);
            probe.surfacesEncodeInput |= surface.encodeInput;
        }
    }
    // The legacy probe file records one example modifier and whether any input supports encode.
    probe.surfaceModifier = Surfaces(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM).modifier.value_or(0);
}

void VkVaDevice::Probe() {
    const VkPhysicalDevice physicalDevice = vkDevCtx.getPhysicalDevice();
    VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    vkDevCtx.GetPhysicalDeviceProperties2(physicalDevice, &properties);
    probe.deviceName = properties.properties.deviceName;
    probe.driverName = driver.driverName;
    probe.driverInfo = driver.driverInfo;
    m_eglNamesRg = (driver.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    probe.vendorId = properties.properties.vendorID;
    probe.deviceId = properties.properties.deviceID;

    for (const VkVaDecodeCandidate& candidate : VkVaDecodeCandidates()) {
        VkVaDecodeProbe decode;
        decode.candidate = candidate;
        // Several VA profiles are one Vulkan profile at one format: its answers are copied.
        const auto known = std::find_if(probe.decode.begin(), probe.decode.end(), [&](const VkVaDecodeProbe& other) {
            return (other.candidate.codec == candidate.codec) && (other.candidate.stdProfile == candidate.stdProfile) &&
                   (other.candidate.format == candidate.format);
        });
        if (known != probe.decode.end()) {
            decode = *known;
            decode.candidate = candidate;
            probe.decode.push_back(decode);
            continue;
        }
        const auto surface = Surfaces(candidate.format);
        if (!surface.usable || !(m_codecOperations & candidate.codec)) {
            decode.result = VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
            probe.decode.push_back(decode);
            continue;
        }
        auto query = [&](VkVideoDecodeH264PictureLayoutFlagBitsKHR layout, VkVaDecodeProbe* out) {
            const VkVideoCoreProfile profile(candidate.codec, candidate.chroma, candidate.bitDepth, candidate.bitDepth,
                                             candidate.stdProfile, layout);
            VkVideoDecodeH264CapabilitiesKHR h264 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
            VkVideoDecodeH265CapabilitiesKHR h265 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
            VkVideoDecodeAV1CapabilitiesKHR av1 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
            VkVideoDecodeVP9CapabilitiesKHR vp9 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
            VkVideoDecodeCapabilitiesKHR decodeCapabilities = {VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR};
            switch (candidate.codec) {
                case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
                    decodeCapabilities.pNext = &h264;
                    break;
                case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
                    decodeCapabilities.pNext = &h265;
                    break;
                case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
                    decodeCapabilities.pNext = &av1;
                    break;
                default:
                    decodeCapabilities.pNext = &vp9;
                    break;
            }
            VkVideoCapabilitiesKHR capabilities = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &decodeCapabilities};
            out->result = vkDevCtx.GetPhysicalDeviceVideoCapabilitiesKHR(physicalDevice, profile.GetProfile(), &capabilities);
            if (out->result != VK_SUCCESS) {
                return;
            }
            out->minCodedExtent = capabilities.minCodedExtent;
            out->maxCodedExtent = capabilities.maxCodedExtent;
            out->pictureAccessGranularity = capabilities.pictureAccessGranularity;
            out->minBitstreamBufferOffsetAlignment = capabilities.minBitstreamBufferOffsetAlignment;
            out->minBitstreamBufferSizeAlignment = capabilities.minBitstreamBufferSizeAlignment;
            out->maxDpbSlots = capabilities.maxDpbSlots;
            out->maxActiveReferencePictures = capabilities.maxActiveReferencePictures;
            out->flags = capabilities.flags;
            out->decodeFlags = decodeCapabilities.flags;

            // The surface format is listed when the device decodes into it and keeps references in it. The two
            // usages are queried apart: one query with both lists formats only where the device makes one image
            // both (DPB_AND_OUTPUT_COINCIDE), and a device with distinct DPB images lists none. The decode
            // output is asked with the usage a surface carries besides it (transfers both ways, sampled for
            // the consumers), as the spec defines an image's list: the query with its full usage.
            const VkVideoProfileListInfoKHR profiles = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1,
                                                        profile.GetProfile()};
            auto listed = [&](VkImageUsageFlags usage) {
                VkPhysicalDeviceVideoFormatInfoKHR formatInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR,
                                                                 &profiles};
                formatInfo.imageUsage = usage;
                uint32_t count = 0;
                if ((vkDevCtx.GetPhysicalDeviceVideoFormatPropertiesKHR(physicalDevice, &formatInfo, &count, nullptr) !=
                     VK_SUCCESS) ||
                    (count == 0)) {
                    return false;
                }
                std::vector<VkVideoFormatPropertiesKHR> formats(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
                if (vkDevCtx.GetPhysicalDeviceVideoFormatPropertiesKHR(physicalDevice, &formatInfo, &count, formats.data()) !=
                    VK_SUCCESS) {
                    return false;
                }
                for (uint32_t i = 0; i < count; i++) {
                    if ((formats[i].format == candidate.format) && surface.AcceptsTiling(formats[i].imageTiling)) {
                        return true;
                    }
                }
                return false;
            };
            out->formatListed = listed(VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | kConsumerUsage) &&
                                listed(VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR);
        };
        query(VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, &decode);
        if ((candidate.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) && (decode.result == VK_SUCCESS)) {
            VkVaDecodeProbe interlaced;
            query(VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_INTERLACED_INTERLEAVED_LINES_BIT_KHR, &interlaced);
            decode.interlaced = (interlaced.result == VK_SUCCESS) && interlaced.formatListed;
        }
        probe.decode.push_back(decode);
    }
}

VkResult VkVaDevice::Retire(CopySlot& slot, bool wait) {
    VkResult result = wait ? vkDevCtx.WaitForFences(vkDevCtx, 1, &slot.fence, VK_TRUE, 10ull * 1000 * 1000 * 1000)
                           : vkDevCtx.GetFenceStatus(vkDevCtx, slot.fence);
    if ((result == VK_NOT_READY) || (result == VK_TIMEOUT)) {
        return result;
    }
    if (result == VK_ERROR_DEVICE_LOST) {
        lost = true;
    }
    // Completed, or lost with the device: the commands use nothing any more.
    slot.inFlight = false;
    std::function<void()> completed = std::move(slot.completed);
    slot.completed = nullptr;
    if (completed) {
        completed();
    }
    return result;
}

VkResult VkVaDevice::SubmitLocked(const std::function<void(VkCommandBuffer)>& record, const vk::video::dec::SurfaceAccess& after,
                                  std::function<void()> completed, uint64_t* pCopyValue, CopySlot** pSlot) {
    // A submission that fails before the queue takes it releases what completed holds at once.
    const auto failed = [&completed](VkResult failure) {
        if (completed) {
            completed();
        }
        return failure;
    };
    for (CopySlot& inFlight : m_copySlots) {
        if (inFlight.inFlight && (Retire(inFlight, false) == VK_ERROR_DEVICE_LOST)) {
            return failed(VK_ERROR_DEVICE_LOST);
        }
    }
    // Every slot still in flight: the next one in turn holds the oldest submission.
    CopySlot& slot = m_copySlots[m_nextSlot];
    VkResult result = slot.inFlight ? Retire(slot, true) : VK_SUCCESS;
    if (result != VK_SUCCESS) {
        return failed(result);
    }
    m_nextSlot = (m_nextSlot + 1) % kCopySlots;

    result = vkDevCtx.ResetCommandBuffer(slot.commandBuffer, 0);
    const VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if ((result != VK_SUCCESS) || ((result = vkDevCtx.BeginCommandBuffer(slot.commandBuffer, &beginInfo)) != VK_SUCCESS)) {
        return failed(result);
    }
    record(slot.commandBuffer);
    if ((result = vkDevCtx.EndCommandBuffer(slot.commandBuffer)) != VK_SUCCESS) {
        return failed(result);
    }
    VkCommandBufferSubmitInfoKHR commandBufferInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR, nullptr, slot.commandBuffer,
                                                      0};
    // The surface's accesses, on any queue, before the copy; the copy's value on copyTimeline after it.
    std::vector<VkSemaphoreSubmitInfoKHR> waits;
    for (const vk::video::dec::SurfaceWait& access : after.waits) {
        VkSemaphoreSubmitInfoKHR wait = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        wait.semaphore = access.timeline->Semaphore();
        wait.value = access.value;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        waits.push_back(wait);
    }
    VkSemaphoreSubmitInfoKHR signal = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
    signal.semaphore = copyTimeline->Semaphore();
    signal.value = m_copyValue + 1;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
    VkSubmitInfo2KHR submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
    submitInfo.waitSemaphoreInfoCount = static_cast<uint32_t>(waits.size());
    submitInfo.pWaitSemaphoreInfos = waits.data();
    submitInfo.commandBufferInfoCount = 1;
    submitInfo.pCommandBufferInfos = &commandBufferInfo;
    submitInfo.signalSemaphoreInfoCount = 1;
    submitInfo.pSignalSemaphoreInfos = &signal;
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    VkSemaphoreSubmitInfoKHR signals[2] = {signal, signal};
    if (m_externalSignal) {
        signals[1].semaphore = m_externalSignal;
        signals[1].value = 1;
        submitInfo.signalSemaphoreInfoCount = 2;
        submitInfo.pSignalSemaphoreInfos = signals;
    }
    if (m_externalWait) {
        VkSemaphoreSubmitInfoKHR wait = signal;
        wait.semaphore = m_externalWait;
        wait.value = 2;
        waits.push_back(wait);
        submitInfo.waitSemaphoreInfoCount = static_cast<uint32_t>(waits.size());
        submitInfo.pWaitSemaphoreInfos = waits.data();
    }
#endif
    if ((result = vkDevCtx.ResetFences(vkDevCtx, 1, &slot.fence)) != VK_SUCCESS) {
        return failed(result);
    }
    result = vkDevCtx.HasSeparateVideoDecodeCopyQueueFamily()
                 ? vkDevCtx.MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE_COPY, 0, 1, &submitInfo, slot.fence)
                 : vkDevCtx.MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE, vkDevCtx.GetVideoDecodeDefaultQueueIndex(), 1,
                                                     &submitInfo, slot.fence);
    if (result != VK_SUCCESS) {
        if (result == VK_ERROR_DEVICE_LOST) {
            lost = true;
        }
        return failed(result);
    }
    m_copyValue = signal.value;
    *pCopyValue = signal.value;
    slot.inFlight = true;
    slot.completed = std::move(completed);
    if (pSlot) {
        *pSlot = &slot;
    }
    return VK_SUCCESS;
}

VkResult VkVaDevice::SubmitCommands(const std::function<void(VkCommandBuffer)>& record, const vk::video::dec::SurfaceAccess& after,
                                    std::function<void()> completed, uint64_t* pCopyValue) {
    std::lock_guard<std::mutex> lock(m_commandMutex);
    return SubmitLocked(record, after, std::move(completed), pCopyValue, nullptr);
}

void VkVaDevice::RetireCompleted() {
    std::lock_guard<std::mutex> lock(m_commandMutex);
    for (CopySlot& slot : m_copySlots) {
        if (slot.inFlight) {
            Retire(slot, false);
        }
    }
}

VkResult VkVaDevice::RunCommands(const std::function<void(VkCommandBuffer)>& record, const vk::video::dec::SurfaceAccess& after,
                                 uint64_t* pCopyValue) {
    std::lock_guard<std::mutex> lock(m_commandMutex);
    CopySlot* slot = nullptr;
    const VkResult result = SubmitLocked(record, after, nullptr, pCopyValue, &slot);
    return (result == VK_SUCCESS) ? Retire(*slot, true) : result;
}

#if VKVA_EXPERIMENTAL_OPAQUE_FD
VkResult VkVaDevice::RunOpaqueTransfer(const std::function<void(VkCommandBuffer)>& record,
                                       const vk::video::dec::SurfaceAccess& after, VkSemaphore timeline, bool release,
                                       uint64_t* copyValue) {
    std::lock_guard<std::mutex> lock(m_commandMutex);
    CopySlot* slot = nullptr;
    VkSemaphore& external = release ? m_externalSignal : m_externalWait;
    external = timeline;
    VkResult result = SubmitLocked(record, after, nullptr, copyValue, &slot);
    external = VK_NULL_HANDLE;
    if (result != VK_SUCCESS) {
        return result;
    }
    // The reader's bounded wait precedes submission. Once submitted, the transfer owns
    // the semaphore until the fence retires. Never retry the ownership barrier itself.
    do {
        result = Retire(*slot, true);
    } while (result == VK_TIMEOUT);
    return result;
}
#endif

#if VKVA_SHARED_SURFACE_SYNC
VkResult VkVaDevice::AddDmaBufFence(const vk::video::dec::SurfaceAccess& after, const int* dmabufFds, uint32_t count) {
    std::lock_guard<std::mutex> lock(m_fenceMutex);
    VkResult result = VK_SUCCESS;
    if (m_fenceSemaphore == VK_NULL_HANDLE) {
        VkExportSemaphoreCreateInfo exportInfo = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr,
                                                  VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        const VkSemaphoreCreateInfo createInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &exportInfo};
        if ((result = vkDevCtx.CreateSemaphore(vkDevCtx, &createInfo, nullptr, &m_fenceSemaphore)) != VK_SUCCESS) {
            return result;
        }
    }
    const VkSemaphoreGetFdInfoKHR getFd = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, m_fenceSemaphore,
                                           VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    // A failed export leaves a pending or signaled binary payload. Export and discard that signal
    // before reusing the semaphore. If the retry fails, keep using the host fallback.
    if (m_fenceExportPending) {
        int stale = -1;
        if ((result = vkDevCtx.GetSemaphoreFdKHR(vkDevCtx, &getFd, &stale)) != VK_SUCCESS) {
            return result;
        }
        if (stale >= 0) {
            close(stale);
        }
        m_fenceExportPending = false;
    }
    // An empty submission on the decode queue that waits for what a read of the surface waits for, its
    // last write (the decode), and signals the binary semaphore after it.
    std::vector<VkSemaphoreSubmitInfoKHR> waits;
    for (const vk::video::dec::SurfaceWait& access : after.waits) {
        VkSemaphoreSubmitInfoKHR wait = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        wait.semaphore = access.timeline->Semaphore();
        wait.value = access.value;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        waits.push_back(wait);
    }
    VkSemaphoreSubmitInfoKHR signal = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
    signal.semaphore = m_fenceSemaphore;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
    VkSubmitInfo2KHR submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
    submitInfo.waitSemaphoreInfoCount = static_cast<uint32_t>(waits.size());
    submitInfo.pWaitSemaphoreInfos = waits.data();
    submitInfo.signalSemaphoreInfoCount = 1;
    submitInfo.pSignalSemaphoreInfos = &signal;
    result = vkDevCtx.MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE, vkDevCtx.GetVideoDecodeDefaultQueueIndex(), 1,
                                               &submitInfo, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) {
        if (result == VK_ERROR_DEVICE_LOST) {
            lost = true;
        }
        return result;
    }
    // The signal's sync file. The export resets the binary semaphore, so the next decode signals it again;
    // -1 stands for a signal that already happened, with nothing to wait for.
    int syncFile = -1;
    if ((result = vkDevCtx.GetSemaphoreFdKHR(vkDevCtx, &getFd, &syncFile)) != VK_SUCCESS) {
        m_fenceExportPending = true;
        return result;
    }
    if (syncFile < 0) {
        return VK_SUCCESS;
    }
    // The decode is the dma-buf's write: a reader of its fences waits for it.
    struct dma_buf_import_sync_file import = {};
    import.flags = DMA_BUF_SYNC_WRITE;
    import.fd = syncFile;
    // Importing a sync file does not consume its descriptor. Publish it to both images even if
    // the first import fails, then report any failure so the caller can wait for this picture.
    for (uint32_t i = 0; i < count; i++) {
        if (ioctl(dmabufFds[i], DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import) != 0) {
            const int error = errno;
            LOG_S_WARN << "DMA_BUF_IOCTL_IMPORT_SYNC_FILE failed: " << strerror(error) << std::endl;
            result = VK_ERROR_UNKNOWN;
        }
    }
    close(syncFile);
    return result;
}
#endif

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
