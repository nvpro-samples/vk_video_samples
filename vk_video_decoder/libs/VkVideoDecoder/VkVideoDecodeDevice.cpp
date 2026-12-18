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

#include "VkVideoDecoder/VkVideoDecodeDevice.h"
#include "VkVideoDecoder/VkVideoDecodeJobPool.h"

#ifndef _WIN32
#include <unistd.h>
#endif

#include <algorithm>

#include "Logger.h"

#include "VkVideoCore/VkVideoCoreProfile.h"
#include "VkVideoCore/VulkanVideoCapabilities.h"

namespace vk {
namespace video {
namespace dec {

VkResult IDecodeDevice::Create(const VulkanDeviceContext* vkDevCtx, VkSharedBaseObj<IDecodeDevice>& device) {
    VkSharedBaseObj<VkVideoDecodeDevice> decodeDevice;
    const VkResult result = VkVideoDecodeDevice::Create(vkDevCtx, decodeDevice);
    if (result == VK_SUCCESS) {
        device = decodeDevice;
    }
    return result;
}

VkVideoDecodeDevice::VkVideoDecodeDevice(const VulkanDeviceContext* vkDevCtx) : m_vkDevCtx(vkDevCtx) {
    // The codecs the decode queue family lists: a profile of another codec is not probed.
    if (vkDevCtx->GetVideoDecodeQueueFamilyIdx() >= 0) {
        int32_t family = vkDevCtx->GetVideoDecodeQueueFamilyIdx();
        m_decodeCodecs = VulkanVideoCapabilities::GetSupportedCodecs(
            vkDevCtx, vkDevCtx->getPhysicalDevice(), &family, VK_QUEUE_VIDEO_DECODE_BIT_KHR,
            VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR | VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR |
                VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR | VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR);
    }
}

VkResult VkVideoDecodeDevice::Create(const VulkanDeviceContext* vkDevCtx, VkSharedBaseObj<VkVideoDecodeDevice>& device) {
    if ((vkDevCtx == nullptr) || (vkDevCtx->getPhysicalDevice() == VK_NULL_HANDLE)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    device.reset(new VkVideoDecodeDevice(vkDevCtx));
    return VK_SUCCESS;
}

VkResult VkVideoDecodeDevice::GetCapabilities(const VkVideoProfileInfoKHR& profile, DecodeCapabilities* pCapabilities) {
    if (pCapabilities == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkVideoCoreProfile videoProfile(&profile);
    VkVideoCapabilitiesKHR capabilities;
    VkVideoDecodeCapabilitiesKHR decodeCapabilities;
    VkResult result =
        VulkanVideoCapabilities::GetVideoDecodeCapabilities(m_vkDevCtx, videoProfile, capabilities, decodeCapabilities);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkFormat outputFormat = VK_FORMAT_UNDEFINED;
    VkFormat dpbFormat = VK_FORMAT_UNDEFINED;
    result = VulkanVideoCapabilities::GetSupportedVideoFormats(m_vkDevCtx, videoProfile, decodeCapabilities.flags, outputFormat,
                                                               dpbFormat);
    if (result != VK_SUCCESS) {
        return result;
    }
    pCapabilities->minCodedExtent = capabilities.minCodedExtent;
    pCapabilities->maxCodedExtent = capabilities.maxCodedExtent;
    pCapabilities->pictureAccessGranularity = capabilities.pictureAccessGranularity;
    pCapabilities->maxDpbSlots = capabilities.maxDpbSlots;
    pCapabilities->maxActiveReferencePictures = capabilities.maxActiveReferencePictures;
    pCapabilities->flags = capabilities.flags;
    pCapabilities->decodeFlags = decodeCapabilities.flags;
    pCapabilities->dpbFormat = dpbFormat;
    pCapabilities->outputFormat = outputFormat;
    return VK_SUCCESS;
}

VkResult VkVideoDecodeDevice::MakeView(DecodeSurface& surface) const {
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, surface.arrayLayer, 1};
    return VkImageResourceView::Create(m_vkDevCtx, surface.image, range, surface.view);
}

bool VkVideoDecodeDevice::SurfaceDpbProfile(const VkVideoProfileInfoKHR& profile, VkFormat* pFormat) const {
    // A probe: a profile the device does not decode is an answer, not an error, so the device asks
    // the Vulkan entry points directly and prints nothing. The answers are kept per profile.
    std::array<uint32_t, 6> key = {static_cast<uint32_t>(profile.videoCodecOperation),
                                   profile.chromaSubsampling,
                                   profile.lumaBitDepth,
                                   profile.chromaBitDepth,
                                   0,
                                   0};
    for (const auto* next = static_cast<const VkBaseInStructure*>(profile.pNext); next != nullptr; next = next->pNext) {
        switch (next->sType) {
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR: {
                const auto* codec = reinterpret_cast<const VkVideoDecodeH264ProfileInfoKHR*>(next);
                key[4] = static_cast<uint32_t>(codec->stdProfileIdc);
                key[5] = codec->pictureLayout;
                break;
            }
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR:
                key[4] = static_cast<uint32_t>(reinterpret_cast<const VkVideoDecodeH265ProfileInfoKHR*>(next)->stdProfileIdc);
                break;
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR: {
                const auto* codec = reinterpret_cast<const VkVideoDecodeAV1ProfileInfoKHR*>(next);
                key[4] = static_cast<uint32_t>(codec->stdProfile);
                key[5] = codec->filmGrainSupport;
                break;
            }
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR:
                key[4] = static_cast<uint32_t>(reinterpret_cast<const VkVideoDecodeVP9ProfileInfoKHR*>(next)->stdProfile);
                break;
            default:
                break;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto known = m_profileProbes.find(key);
        if (known != m_profileProbes.end()) {
            if (pFormat != nullptr) {
                *pFormat = known->second.format;
            }
            return known->second.decoded && known->second.dpb;
        }
    }
    ProfileProbe probe;
    if ((m_decodeCodecs & profile.videoCodecOperation) != 0) {
        VkVideoDecodeH264CapabilitiesKHR h264 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
        VkVideoDecodeH265CapabilitiesKHR h265 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
        VkVideoDecodeAV1CapabilitiesKHR av1 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
        VkVideoDecodeVP9CapabilitiesKHR vp9 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
        VkVideoDecodeCapabilitiesKHR decodeCapabilities = {VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR};
        switch (profile.videoCodecOperation) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
                decodeCapabilities.pNext = &h264;
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
                decodeCapabilities.pNext = &h265;
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
                decodeCapabilities.pNext = &av1;
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
                decodeCapabilities.pNext = &vp9;
                break;
            default:
                break;
        }
        VkVideoCapabilitiesKHR capabilities = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &decodeCapabilities};
        if ((decodeCapabilities.pNext != nullptr) &&
            (m_vkDevCtx->GetPhysicalDeviceVideoCapabilitiesKHR(m_vkDevCtx->getPhysicalDevice(), &profile, &capabilities) ==
             VK_SUCCESS)) {
            probe.decoded = true;
            probe.dpb = ((capabilities.flags & VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR) != 0) &&
                        ((decodeCapabilities.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR) != 0);
            // The profile's picture format: the first the device lists for DPB usage.
            const VkVideoProfileListInfoKHR profileList = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &profile};
            VkPhysicalDeviceVideoFormatInfoKHR formatInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &profileList,
                                                             VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR};
            uint32_t count = 1;
            VkVideoFormatPropertiesKHR formatProperties = {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR};
            const VkResult result = m_vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(m_vkDevCtx->getPhysicalDevice(),
                                                                                          &formatInfo, &count, &formatProperties);
            if (((result == VK_SUCCESS) || (result == VK_INCOMPLETE)) && (count != 0)) {
                probe.format = formatProperties.format;
            }
        }
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_profileProbes[key] = probe;
    if (pFormat != nullptr) {
        *pFormat = probe.format;
    }
    return probe.decoded && probe.dpb;
}

VkImageUsageFlags VkVideoDecodeDevice::GetSurfaceUsage(VkFormat format, const VkVideoProfileListInfoKHR* pProfiles) {
    return SurfaceUsage(format, pProfiles);
}

VkImageUsageFlags VkVideoDecodeDevice::SurfaceUsage(VkFormat format, const VkVideoProfileListInfoKHR* pProfiles) const {
    VkImageUsageFlags usage =
        VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((pProfiles != nullptr) && (pProfiles->profileCount != 0)) {
        for (uint32_t i = 0; i < pProfiles->profileCount; i++) {
            if (SurfaceDpbProfile(pProfiles->pProfiles[i], nullptr)) {
                usage |= VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
            }
        }
        return usage;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto known = m_profileIndependentUsage.find(format);
        if (known != m_profileIndependentUsage.end()) {
            return known->second;
        }
    }
    // A profile-independent surface can be decoded with any profile the device decodes into its
    // format: each codec's profiles at each chroma subsampling and bit depth.
    struct Candidate {
        VkVideoCodecOperationFlagBitsKHR codec;
        VkVideoChromaSubsamplingFlagBitsKHR chroma;
        VkVideoComponentBitDepthFlagBitsKHR depth;
        uint32_t profileIdc;
    };
    std::vector<Candidate> candidates;
    const VkVideoChromaSubsamplingFlagBitsKHR chromas[] = {
        VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR};
    const VkVideoComponentBitDepthFlagBitsKHR depths[] = {
        VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR};
    for (const VkVideoChromaSubsamplingFlagBitsKHR chroma : chromas) {
        const bool is420 = (chroma == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR);
        for (const VkVideoComponentBitDepthFlagBitsKHR depth : depths) {
            const bool is8 = (depth == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR);
            const bool is10 = (depth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR);
            candidates.push_back({VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, chroma, depth,
                                  static_cast<uint32_t>((is420 && is8) ? STD_VIDEO_H264_PROFILE_IDC_HIGH
                                                                       : STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE)});
            candidates.push_back({VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, chroma, depth,
                                  static_cast<uint32_t>((is420 && is8)    ? STD_VIDEO_H265_PROFILE_IDC_MAIN
                                                        : (is420 && is10) ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10
                                                                          : STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS)});
            candidates.push_back(
                {VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, chroma, depth,
                 static_cast<uint32_t>(
                     (is420 && !(depth == VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR)) ? STD_VIDEO_AV1_PROFILE_MAIN
                     : ((chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR) && !(depth == VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR))
                         ? STD_VIDEO_AV1_PROFILE_HIGH
                         : STD_VIDEO_AV1_PROFILE_PROFESSIONAL)});
            candidates.push_back({VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, chroma, depth,
                                  static_cast<uint32_t>(is420 ? (is8 ? STD_VIDEO_VP9_PROFILE_0 : STD_VIDEO_VP9_PROFILE_2)
                                                              : (is8 ? STD_VIDEO_VP9_PROFILE_1 : STD_VIDEO_VP9_PROFILE_3))});
        }
    }
    for (const Candidate& candidate : candidates) {
        const VkVideoCoreProfile profile(candidate.codec, candidate.chroma, candidate.depth, candidate.depth, candidate.profileIdc);
        VkFormat profileFormat = VK_FORMAT_UNDEFINED;
        if (SurfaceDpbProfile(*profile.GetProfile(), &profileFormat) && (profileFormat == format)) {
            usage |= VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
            break;
        }
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_profileIndependentUsage[format] = usage;
    return usage;
}

VkResult VkVideoDecodeDevice::SharingFamilies(const uint32_t* pQueueFamilyIndices, uint32_t queueFamilyIndexCount,
                                              std::vector<uint32_t>& families) const {
    families.assign(1, static_cast<uint32_t>(m_vkDevCtx->GetVideoDecodeQueueFamilyIdx()));
    if (queueFamilyIndexCount == 0) {
        return VK_SUCCESS;
    }
    if (pQueueFamilyIndices == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t familyCount = 0;
    m_vkDevCtx->GetPhysicalDeviceQueueFamilyProperties(m_vkDevCtx->getPhysicalDevice(), &familyCount, nullptr);
    for (uint32_t i = 0; i < queueFamilyIndexCount; i++) {
        const uint32_t family = pQueueFamilyIndices[i];
        if (family >= familyCount) {
            LOG_ERROR("A surface names queue family %u; the device has %u\n", family, familyCount);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (std::find(families.begin(), families.end(), family) == families.end()) {
            families.push_back(family);
        }
    }
    return VK_SUCCESS;
}

VkResult VkVideoDecodeDevice::CreateSurfaceImage(const SurfaceCreateInfo& info, std::shared_ptr<DecodeSurface>& surface) const {
    if ((info.format == VK_FORMAT_UNDEFINED) || (info.extent.width == 0) || (info.extent.height == 0)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    // Decode output, DPB usage where the profiles take surfaces as DPB slots, and transfer both ways
    // for copies into and out of the surface.
    const VkImageUsageFlags usage = SurfaceUsage(info.format, info.pProfiles) | info.consumerUsage;
    std::vector<uint32_t> families;
    VkResult result = SharingFamilies(info.pQueueFamilyIndices, info.queueFamilyIndexCount, families);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkImageCreateInfo createInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    createInfo.pNext = info.pProfiles;
    // Without a profile the surface is profile-independent (VK_KHR_video_maintenance1): it is made
    // before the stream's profile is known.
    createInfo.flags = (info.pProfiles == nullptr) ? VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR : 0;
    createInfo.imageType = VK_IMAGE_TYPE_2D;
    createInfo.format = info.format;
    createInfo.extent = {info.extent.width, info.extent.height, 1};
    createInfo.mipLevels = 1;
    createInfo.arrayLayers = 1;
    createInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    createInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    createInfo.usage = usage;
    createInfo.sharingMode = (families.size() > 1) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    createInfo.queueFamilyIndexCount = static_cast<uint32_t>(families.size());
    createInfo.pQueueFamilyIndices = families.data();
    createInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    // A dma-buf export with a DRM format modifier needs the device's modifier support.
    if (((info.exportHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) != 0) &&
        ((m_vkDevCtx->FindRequiredDeviceExtension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == nullptr) ||
         ((info.drmFormatModifier != 0) &&
          (m_vkDevCtx->FindRequiredDeviceExtension(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == nullptr)))) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    auto made = std::make_shared<DecodeSurface>();
    if (info.exportHandleTypes != 0) {
        // An OPAQUE_FD export alone keeps optimal tiling (the modifier sentinel UINT64_MAX).
        const bool opaqueOnly = (info.exportHandleTypes == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT);
        result =
            VkImageResource::CreateExportable(m_vkDevCtx, &createInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, info.exportHandleTypes,
                                              opaqueOnly ? UINT64_MAX : info.drmFormatModifier, made->image);
        made->exportHandleTypes = info.exportHandleTypes;
    } else {
        result = VkImageResource::Create(m_vkDevCtx, &createInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, made->image);
    }
    if (result != VK_SUCCESS) {
        return result;
    }
    made->format = info.format;
    made->extent = info.extent;
    made->usage = usage;
    result = MakeView(*made);
    if (result != VK_SUCCESS) {
        return result;
    }
    surface = std::move(made);
    return VK_SUCCESS;
}

SurfaceId VkVideoDecodeDevice::AddSurface(std::shared_ptr<DecodeSurface> surface) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // Ids are not reused while their surface exists; NoSurface is never an id.
    while ((m_nextId == NoSurface) || (m_surfaces.count(m_nextId) != 0)) {
        m_nextId++;
    }
    const SurfaceId id = m_nextId++;
    m_surfaces.emplace(id, std::move(surface));
    return id;
}

std::shared_ptr<DecodeSurface> VkVideoDecodeDevice::FindSurface(SurfaceId id) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_surfaces.find(id);
    return (found != m_surfaces.end()) ? found->second : nullptr;
}

VkResult VkVideoDecodeDevice::CreateSurfaces(const SurfaceCreateInfo& info, uint32_t count, SurfaceId* pIds) {
    if ((pIds == nullptr) && (count != 0)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (uint32_t i = 0; i < count; i++) {
        std::shared_ptr<DecodeSurface> surface;
        const VkResult result = CreateSurfaceImage(info, surface);
        if (result != VK_SUCCESS) {
            for (uint32_t j = 0; j < i; j++) {
                DestroySurface(pIds[j]);
                pIds[j] = NoSurface;
            }
            return result;
        }
        pIds[i] = AddSurface(std::move(surface));
    }
    return VK_SUCCESS;
}

VkResult VkVideoDecodeDevice::ImportSurface(const SurfaceImportInfo& info, SurfaceId* pId) {
    if (pId == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto surface = std::make_shared<DecodeSurface>();
    surface->format = info.format;
    surface->extent = info.extent;

    if (info.source == SurfaceImportInfo::Source::Image) {
        if (!info.image) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        surface->image = info.image;
        surface->arrayLayer = info.arrayLayer;
        surface->usage = info.image->GetImageCreateInfo().usage;
        const VkResult result = MakeView(*surface);
        if (result != VK_SUCCESS) {
            return result;
        }
        *pId = AddSurface(std::move(surface));
        return VK_SUCCESS;
    }

#ifdef _WIN32
    // The fd imports (OPAQUE_FD and dma-buf) are POSIX: on Windows only an image is imported.
    return VK_ERROR_FEATURE_NOT_PRESENT;
#else
    const bool opaque = (info.source == SurfaceImportInfo::Source::OpaqueFd);
    if ((info.fd < 0) || (!opaque && ((info.planeCount == 0) || (info.planeCount > MaxSurfacePlanes)))) {
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    // A dma-buf import names its layout by a DRM format modifier.
    if (!opaque && ((m_vkDevCtx->FindRequiredDeviceExtension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == nullptr) ||
                    (m_vkDevCtx->FindRequiredDeviceExtension(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == nullptr))) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    const VkExternalMemoryHandleTypeFlagBits handleType =
        opaque ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    const VkDevice device = m_vkDevCtx->getDevice();
    std::vector<uint32_t> families;
    VkResult result = SharingFamilies(info.pQueueFamilyIndices, info.queueFamilyIndexCount, families);
    if (result != VK_SUCCESS) {
        return result;
    }

    VkSubresourceLayout planeLayouts[MaxSurfacePlanes] = {};
    for (uint32_t p = 0; p < info.planeCount; p++) {
        // One layer and depth 1: the size, array and depth pitches are zero
        // (VkImageDrmFormatModifierExplicitCreateInfoEXT size-02267, arrayPitch-02268, depthPitch-02269).
        planeLayouts[p].offset = info.planeLayouts[p].offset;
        planeLayouts[p].rowPitch = info.planeLayouts[p].rowPitch;
    }
    VkExternalMemoryImageCreateInfo externalInfo = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    externalInfo.pNext = info.pProfiles;
    externalInfo.handleTypes = handleType;
    VkImageDrmFormatModifierExplicitCreateInfoEXT explicitInfo = {
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    explicitInfo.pNext = &externalInfo;
    explicitInfo.drmFormatModifier = info.drmFormatModifier;
    explicitInfo.drmFormatModifierPlaneCount = info.planeCount;
    explicitInfo.pPlaneLayouts = planeLayouts;

    const VkImageUsageFlags usage = SurfaceUsage(info.format, info.pProfiles) | info.consumerUsage;
    VkImageCreateInfo createInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    createInfo.pNext = opaque ? static_cast<const void*>(&externalInfo) : &explicitInfo;
    createInfo.flags = (info.pProfiles == nullptr) ? VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR : 0;
    createInfo.imageType = VK_IMAGE_TYPE_2D;
    createInfo.format = info.format;
    createInfo.extent = {info.extent.width, info.extent.height, 1};
    createInfo.mipLevels = 1;
    createInfo.arrayLayers = 1;
    createInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    createInfo.tiling = opaque ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    createInfo.usage = usage;
    createInfo.sharingMode = (families.size() > 1) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    createInfo.queueFamilyIndexCount = static_cast<uint32_t>(families.size());
    createInfo.pQueueFamilyIndices = families.data();
    createInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image = VK_NULL_HANDLE;
    result = m_vkDevCtx->CreateImage(device, &createInfo, nullptr, &image);
    if (result != VK_SUCCESS) {
        LOG_ERROR("ImportSurface(): the image with modifier 0x%llx was refused (%d)\n",
                  static_cast<unsigned long long>(info.drmFormatModifier), (int)result);
        return result;
    }
    VkMemoryRequirements requirements = {};
    m_vkDevCtx->GetImageMemoryRequirements(device, image, &requirements);
    // An OPAQUE_FD comes from this device with the image's own memory types; a dma-buf says which it
    // can be imported as.
    VkMemoryFdPropertiesKHR fdProperties = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    fdProperties.memoryTypeBits = requirements.memoryTypeBits;
    if (!opaque) {
        result =
            m_vkDevCtx->GetMemoryFdPropertiesKHR(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, info.fd, &fdProperties);
    }
    const uint32_t memoryTypes = requirements.memoryTypeBits & fdProperties.memoryTypeBits;
    if ((result != VK_SUCCESS) || (memoryTypes == 0)) {
        LOG_ERROR("ImportSurface(): no memory type takes the imported memory (%d; image 0x%x, fd 0x%x)\n", (int)result,
                  requirements.memoryTypeBits, fdProperties.memoryTypeBits);
        m_vkDevCtx->DestroyImage(device, image, nullptr);
        return (result != VK_SUCCESS) ? result : VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    VkPhysicalDeviceMemoryProperties memoryProperties = {};
    m_vkDevCtx->GetMemoryProperties(memoryProperties);
    uint32_t memoryTypeIndex = UINT32_MAX;
    for (uint32_t pass = 0; (pass < 2) && (memoryTypeIndex == UINT32_MAX); pass++) {
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; i++) {
            const bool deviceLocal = (memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
            if (((memoryTypes & (1u << i)) != 0) && ((pass == 1) || deviceLocal)) {
                memoryTypeIndex = i;
                break;
            }
        }
    }

    // The memory takes the duplicate when the allocation succeeds; the caller keeps its own fd.
    const int fd = dup(info.fd);
    if (fd < 0) {
        m_vkDevCtx->DestroyImage(device, image, nullptr);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = image;
    VkImportMemoryFdInfoKHR importInfo = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    importInfo.pNext = &dedicated;
    importInfo.handleType = handleType;
    importInfo.fd = fd;
    VkMemoryAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocateInfo.pNext = &importInfo;
    allocateInfo.allocationSize = (info.allocationSize != 0) ? info.allocationSize : requirements.size;
    allocateInfo.memoryTypeIndex = memoryTypeIndex;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    result = m_vkDevCtx->AllocateMemory(device, &allocateInfo, nullptr, &memory);
    if (result != VK_SUCCESS) {
        LOG_ERROR("ImportSurface(): the import of %llu bytes was refused (%d)\n",
                  static_cast<unsigned long long>(allocateInfo.allocationSize), (int)result);
        close(fd);
        m_vkDevCtx->DestroyImage(device, image, nullptr);
        return result;
    }
    result = m_vkDevCtx->BindImageMemory(device, image, memory, 0);
    if (result != VK_SUCCESS) {
        m_vkDevCtx->FreeMemory(device, memory, nullptr);
        m_vkDevCtx->DestroyImage(device, image, nullptr);
        return result;
    }
    result = VkImageResource::CreateFromImport(m_vkDevCtx, image, memory, allocateInfo.allocationSize, &createInfo, surface->image);
    if (result != VK_SUCCESS) {
        m_vkDevCtx->FreeMemory(device, memory, nullptr);
        m_vkDevCtx->DestroyImage(device, image, nullptr);
        return result;
    }
    surface->usage = usage;
    result = MakeView(*surface);
    if (result != VK_SUCCESS) {
        return result;
    }
    *pId = AddSurface(std::move(surface));
    return VK_SUCCESS;
#endif  // _WIN32
}

VkResult VkVideoDecodeDevice::DestroySurface(SurfaceId id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    // The contexts hold the surface while a job or a DPB slot uses it: the image goes with the last.
    return (m_surfaces.erase(id) != 0) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
}

VkResult VkVideoDecodeDevice::ExportSurface(SurfaceId id, SurfaceExportInfo* pExport) {
    const std::shared_ptr<DecodeSurface> surface = FindSurface(id);
    if (!surface || (pExport == nullptr)) {
        return VK_ERROR_UNKNOWN;
    }
    if (!surface->image->IsExportable()) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
#ifdef _WIN32
    return VK_ERROR_FEATURE_NOT_PRESENT;
#else
    int fd = -1;
    pExport->handleType = (surface->exportHandleTypes == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT)
                              ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
                              : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    const VkResult result = surface->image->ExportNativeHandle(pExport->handleType, &fd);
    if (result != VK_SUCCESS) {
        return result;
    }
    pExport->fd = fd;
    pExport->drmFormatModifier = surface->image->GetDrmFormatModifier();
    pExport->allocationSize = surface->image->GetImageDeviceMemorySize();
    pExport->planeCount = std::min(surface->image->GetMemoryPlaneCount(), MaxSurfacePlanes);
    for (uint32_t p = 0; p < pExport->planeCount; p++) {
        surface->image->GetMemoryPlaneLayout(p, pExport->planeLayouts[p]);
    }
    return VK_SUCCESS;
#endif
}

VkResult VkVideoDecodeDevice::WaitSurface(SurfaceId id, uint64_t timeoutNs) {
    const std::shared_ptr<DecodeSurface> surface = FindSurface(id);
    if (!surface) {
        return VK_ERROR_UNKNOWN;
    }
    // The accesses are taken under the surface's lock and waited for without it, so a decode of the
    // surface on another thread is not held up; that decode replaces them, not these.
    SurfaceWriter writer;
    const std::vector<SurfaceWait> waits = surface->Waits(SurfaceAccessKind::Write, nullptr, &writer);
    if (!waits.empty()) {
        std::vector<VkSemaphore> semaphores;
        std::vector<uint64_t> values;
        for (const SurfaceWait& wait : waits) {
            semaphores.push_back(wait.timeline->Semaphore());
            values.push_back(wait.value);
        }
        const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,    nullptr,           0,
                                              static_cast<uint32_t>(semaphores.size()), semaphores.data(), values.data()};
        const VkResult result = m_vkDevCtx->WaitSemaphores(m_vkDevCtx->getDevice(), &waitInfo, timeoutNs);
        if (result != VK_SUCCESS) {
            return result;
        }
    }
    return writer.status ? writer.status->Read() : VK_SUCCESS;
}

VkResult VkVideoDecodeDevice::QuerySurface(SurfaceId id, SurfaceStatus* pStatus) {
    const std::shared_ptr<DecodeSurface> surface = FindSurface(id);
    if (!surface || (pStatus == nullptr)) {
        return VK_ERROR_UNKNOWN;
    }
    SurfaceWriter writer;
    const std::vector<SurfaceWait> waits = surface->Waits(SurfaceAccessKind::Write, nullptr, &writer);
    pStatus->busy = false;
    pStatus->decodeResult = VK_SUCCESS;
    pStatus->queryStatus = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
    pStatus->completeTimelineValue = writer.value;
    for (const SurfaceWait& wait : waits) {
        uint64_t value = 0;
        const VkResult result = m_vkDevCtx->GetSemaphoreCounterValue(m_vkDevCtx->getDevice(), wait.timeline->Semaphore(), &value);
        if (result != VK_SUCCESS) {
            return result;
        }
        pStatus->busy = pStatus->busy || (value < wait.value);
    }
    if (pStatus->busy) {
        pStatus->decodeResult = VK_NOT_READY;
        pStatus->queryStatus = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
    } else if (writer.status) {
        pStatus->decodeResult = writer.status->Read(&pStatus->queryStatus);
    }
    return VK_SUCCESS;
}

VkResult VkVideoDecodeDevice::CreateTimeline(VkSharedBaseObj<SurfaceTimeline>& timeline) {
    VkSharedBaseObj<DecodeTimeline> made;
    const VkResult result = DecodeTimeline::Create(m_vkDevCtx, made);
    if (result == VK_SUCCESS) {
        timeline = made;
    }
    return result;
}

VkResult VkVideoDecodeDevice::GetSurfaceAccess(SurfaceId id, SurfaceAccessKind kind, SurfaceAccess* pAccess) {
    const std::shared_ptr<DecodeSurface> surface = FindSurface(id);
    if (!surface || (pAccess == nullptr)) {
        return VK_ERROR_UNKNOWN;
    }
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    pAccess->waits = surface->Waits(kind, &layout);
    pAccess->image = surface->image->GetImage();
    pAccess->view = surface->view->GetImageView();
    pAccess->arrayLayer = surface->arrayLayer;
    pAccess->format = surface->format;
    pAccess->extent = surface->extent;
    pAccess->codedExtent = surface->codedExtent;
    pAccess->sharingMode = surface->image->GetImageCreateInfo().sharingMode;
    pAccess->layout = layout;
    return VK_SUCCESS;
}

VkResult VkVideoDecodeDevice::SetSurfaceAccess(SurfaceId id, SurfaceAccessKind kind, VkImageLayout layout,
                                               const VkSharedBaseObj<SurfaceTimeline>& timeline, uint64_t value) {
    const std::shared_ptr<DecodeSurface> surface = FindSurface(id);
    if (!surface || !timeline || (timeline->Semaphore() == VK_NULL_HANDLE)) {
        return VK_ERROR_UNKNOWN;
    }
    return surface->SetAccess(kind, layout, timeline, value) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
}

}  // namespace dec
}  // namespace video
}  // namespace vk
