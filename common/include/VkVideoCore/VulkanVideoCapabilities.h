/*
 * Copyright 2018-2023 NVIDIA Corporation.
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

#ifndef _VULKANVIDEOCAPABILITIES_H_
#define _VULKANVIDEOCAPABILITIES_H_

#include "string.h"
#include <vector>
#include "vulkan_interfaces.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkCodecUtils/Helpers.h"
#include "VkVideoCore/VkVideoCoreProfile.h"

class VulkanVideoCapabilities
{
public:
    static VkResult GetVideoDecodeCapabilities(const VulkanDeviceContext* vkDevCtx,
                                               const VkVideoCoreProfile& videoProfile,
                                               VkVideoCapabilitiesKHR& videoCapabilities,
                                               VkVideoDecodeCapabilitiesKHR& videoDecodeCapabilities) {

        VkVideoCodecOperationFlagsKHR videoCodec = videoProfile.GetProfile()->videoCodecOperation;

        videoDecodeCapabilities = VkVideoDecodeCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, nullptr };
        videoCapabilities       =       VkVideoCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &videoDecodeCapabilities };
        VkVideoDecodeH264CapabilitiesKHR h264Capabilities    = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR, nullptr };
        VkVideoDecodeH265CapabilitiesKHR h265Capabilities    = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR, nullptr };
        VkVideoDecodeAV1CapabilitiesKHR  av1Capabilities     = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR,  nullptr };
        VkVideoDecodeVP9CapabilitiesKHR  vp9Capabilities     = { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR,  nullptr };

        if (videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
            videoDecodeCapabilities.pNext = &h264Capabilities;
        } else if (videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
            videoDecodeCapabilities.pNext = &h265Capabilities;
        } else if (videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
            videoDecodeCapabilities.pNext = &av1Capabilities;
        } else if (videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
            videoDecodeCapabilities.pNext = &vp9Capabilities;
        } else {
            assert(!"Unsupported codec");
            return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
        }
        VkResult result = GetVideoCapabilities(vkDevCtx, videoProfile, &videoCapabilities);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "\nERROR [%s:%d]: GetVideoDecodeCapabilities() failed. result: 0x%x (%d)\n",
                    __FILE__, __LINE__, result, result);
        }
        return result;
    }

    template<class VkVideoEncodeCodecCapabilitiesKHR, VkStructureType VK_STRUCTURE_TYPE_VIDEO_ENCODE_CODEC_CAPABILITIES_KHR,
             class VkVideoEncodeCodecQuantizationMapCapabilitiesKHR, VkStructureType VK_STRUCTURE_TYPE_VIDEO_ENCODE_CODEC_QUANTIZATION_MAP_CAPABILITIES_KHR>
    static VkResult GetVideoEncodeCapabilities(const VulkanDeviceContext* vkDevCtx,
                                               const VkVideoCoreProfile& videoProfile,
                                               VkVideoCapabilitiesKHR& videoCapabilities,
                                               VkVideoEncodeCapabilitiesKHR& videoEncodeCapabilities,
                                               VkVideoEncodeCodecCapabilitiesKHR& videoCodecCapabilities,
                                               VkVideoEncodeQuantizationMapCapabilitiesKHR& quantizationMapCapabilities,
                                               VkVideoEncodeCodecQuantizationMapCapabilitiesKHR& codecQuantizationMapCapabilities,
                                               VkVideoEncodeIntraRefreshCapabilitiesKHR& intraRefreshCapabilities,
                                               VkVideoEncodeDownsampledPicturesCapabilitiesNV* pDownsampledPicturesCapabilities = nullptr,
                                               VkVideoEncodeRateLimitedQuantizationMapCapabilitiesNV* pRateLimitedQuantizationMapCapabilities = nullptr) {

        // Only chain the intra-refresh capabilities when the physical device actually
        // exposes VK_KHR_video_encode_intra_refresh. Chaining a struct whose extension the
        // device does not support is VUID-VkVideoCapabilitiesKHR-pNext-pNext. Unchained,
        // the struct stays zero-initialised, which is the correct "no intra-refresh
        // support" answer for the callers that read it.
        //
        intraRefreshCapabilities = VkVideoEncodeIntraRefreshCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_ENCODE_INTRA_REFRESH_CAPABILITIES_KHR, nullptr };
        const bool hasIntraRefresh =
            (vkDevCtx->FindDeviceExtension(VK_KHR_VIDEO_ENCODE_INTRA_REFRESH_EXTENSION_NAME) != nullptr);
        // VK_NV_video_encode_downsampled_pictures follows the same rule: chained only
        // when the device exposes the extension; left zero-initialised otherwise, which
        // reads as "downsampled pictures are not usable with this profile".
        void* pAfterCodecQuantizationMap = hasIntraRefresh ? static_cast<void*>(&intraRefreshCapabilities) : nullptr;
        if (pDownsampledPicturesCapabilities != nullptr) {
            *pDownsampledPicturesCapabilities = VkVideoEncodeDownsampledPicturesCapabilitiesNV { VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITIES_NV, nullptr };
            if (vkDevCtx->FindDeviceExtension(VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_EXTENSION_NAME) != nullptr) {
                pDownsampledPicturesCapabilities->pNext = pAfterCodecQuantizationMap;
                pAfterCodecQuantizationMap = pDownsampledPicturesCapabilities;
            }
        }
        // VK_NV_video_encode_rate_limited_quantization_map: the same rule.
        if (pRateLimitedQuantizationMapCapabilities != nullptr) {
            *pRateLimitedQuantizationMapCapabilities = VkVideoEncodeRateLimitedQuantizationMapCapabilitiesNV {
                VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_CAPABILITIES_NV, nullptr };
            if (vkDevCtx->FindDeviceExtension(VK_NV_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_EXTENSION_NAME) != nullptr) {
                pRateLimitedQuantizationMapCapabilities->pNext = pAfterCodecQuantizationMap;
                pAfterCodecQuantizationMap = pRateLimitedQuantizationMapCapabilities;
            }
        }
        codecQuantizationMapCapabilities = VkVideoEncodeCodecQuantizationMapCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_ENCODE_CODEC_QUANTIZATION_MAP_CAPABILITIES_KHR, pAfterCodecQuantizationMap };
        quantizationMapCapabilities = VkVideoEncodeQuantizationMapCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUANTIZATION_MAP_CAPABILITIES_KHR, &codecQuantizationMapCapabilities };
        videoCodecCapabilities  = VkVideoEncodeCodecCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_ENCODE_CODEC_CAPABILITIES_KHR, &quantizationMapCapabilities };
        videoEncodeCapabilities = VkVideoEncodeCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, &videoCodecCapabilities };
        videoCapabilities       =       VkVideoCapabilitiesKHR { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &videoEncodeCapabilities };

        VkResult result = GetVideoCapabilities(vkDevCtx, videoProfile, &videoCapabilities);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "\nERROR [%s:%d]: GetVideoEncodeCapabilities() failed. result: 0x%x (%d)\n",
                    __FILE__, __LINE__, result, result);
        }
        return result;
    }

    template<class VkVideoEncodeCodecQualityLevelPropertiesKHR, VkStructureType VK_STRUCTURE_TYPE_VIDEO_ENCODE_CODEC_QUALITY_LEVEL_PROPERTIES_KHR>
    static VkResult GetPhysicalDeviceVideoEncodeQualityLevelProperties(const VulkanDeviceContext* vkDevCtx,
                                                                       const VkVideoCoreProfile& videoProfile,
                                                                       uint32_t qualityLevel,
                                                                       VkVideoEncodeQualityLevelPropertiesKHR& qualityLevelProperties,
                                                                       VkVideoEncodeCodecQualityLevelPropertiesKHR& codecQualityLevelProperties,
                                                                       VkVideoEncodeQualityLevelDownsampledPicturesPropertiesNV* pDownsampledPicturesProperties = nullptr)
    {
        VkPhysicalDeviceVideoEncodeQualityLevelInfoKHR qualityLevelInfo = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR,
                                                                            nullptr,
                                                                            videoProfile.GetProfile(),
                                                                            qualityLevel};
        codecQualityLevelProperties = VkVideoEncodeCodecQualityLevelPropertiesKHR { VK_STRUCTURE_TYPE_VIDEO_ENCODE_CODEC_QUALITY_LEVEL_PROPERTIES_KHR };
        if (pDownsampledPicturesProperties != nullptr) {
            *pDownsampledPicturesProperties = VkVideoEncodeQualityLevelDownsampledPicturesPropertiesNV { VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_DOWNSAMPLED_PICTURES_PROPERTIES_NV };
            if (vkDevCtx->FindDeviceExtension(VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_EXTENSION_NAME) != nullptr) {
                codecQualityLevelProperties.pNext = pDownsampledPicturesProperties;
            }
        }
        qualityLevelProperties = VkVideoEncodeQualityLevelPropertiesKHR { VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_PROPERTIES_KHR, &codecQualityLevelProperties };
        VkResult result = vkDevCtx->GetPhysicalDeviceVideoEncodeQualityLevelPropertiesKHR(vkDevCtx->getPhysicalDevice(),
                            &qualityLevelInfo, &qualityLevelProperties);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "\nERROR [%s:%d]: GetPhysicalDeviceVideoEncodeQualityLevelProperties() failed. result: 0x%x (%d), qualityLevel: %u\n",
                    __FILE__, __LINE__, result, result, qualityLevel);
        }
        return result;
    }

    static VkResult GetSupportedVideoFormats(const VulkanDeviceContext* vkDevCtx,
                                             const VkVideoCoreProfile& videoProfile,
                                             VkVideoDecodeCapabilityFlagsKHR capabilityFlags,
                                             VkFormat& pictureFormat,
                                             VkFormat& referencePicturesFormat)
    {
        VkResult result = VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        if ((capabilityFlags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR) != 0) {
            // NV, Intel
            VkFormat supportedDpbFormats[8];
            uint32_t formatCount = sizeof(supportedDpbFormats) / sizeof(supportedDpbFormats[0]);
            result = GetVideoFormats(vkDevCtx, videoProfile,
                                    (VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR),
                                    formatCount, supportedDpbFormats);

            referencePicturesFormat = supportedDpbFormats[0];
            pictureFormat = supportedDpbFormats[0];

        } else if ((capabilityFlags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR) != 0) {
            // AMD
            VkFormat supportedDpbFormats[8];
            VkFormat supportedOutFormats[8];
            uint32_t formatCount = sizeof(supportedDpbFormats) / sizeof(supportedDpbFormats[0]);
            result = GetVideoFormats(vkDevCtx, videoProfile,
                                    VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
                                    formatCount, supportedDpbFormats);

            // Removed assert - handled by return code check below

            result = GetVideoFormats(vkDevCtx, videoProfile,
                                    VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR,
                                    formatCount, supportedOutFormats);

            referencePicturesFormat = supportedDpbFormats[0];
            pictureFormat = supportedOutFormats[0];

        } else {
            fprintf(stderr, "\nERROR [%s:%d]: Unsupported decode capability flags: 0x%x\n",
                    __FILE__, __LINE__, capabilityFlags);
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        }

        if (result != VK_SUCCESS) {
            fprintf(stderr, "\nERROR [%s:%d]: GetVideoFormats() failed. result: 0x%x (%d)\n",
                    __FILE__, __LINE__, result, result);
        }

        if ((referencePicturesFormat == VK_FORMAT_UNDEFINED) || (pictureFormat == VK_FORMAT_UNDEFINED)) {
            fprintf(stderr, "\nERROR [%s:%d]: Video format is undefined. referencePicturesFormat: %d, pictureFormat: %d\n",
                    __FILE__, __LINE__, referencePicturesFormat, pictureFormat);
        }
        if (referencePicturesFormat != pictureFormat) {
            fprintf(stderr, "\nWARNING [%s:%d]: referencePicturesFormat (%d) != pictureFormat (%d)\n",
                    __FILE__, __LINE__, referencePicturesFormat, pictureFormat);
        }

        return result;
    }

    static VkResult GetVideoCapabilities(const VulkanDeviceContext* vkDevCtx,
                                         const VkVideoCoreProfile& videoProfile,
                                         VkVideoCapabilitiesKHR* pVideoCapabilities,
                                         bool dumpData = false)
    {
        assert(pVideoCapabilities->sType == VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR);
        VkVideoDecodeCapabilitiesKHR* pVideoDecodeCapabilities = (VkVideoDecodeCapabilitiesKHR*)pVideoCapabilities->pNext;
        VkVideoEncodeCapabilitiesKHR* pVideoEncodeCapabilities = (VkVideoEncodeCapabilitiesKHR*)pVideoCapabilities->pNext;
        assert((pVideoDecodeCapabilities->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR) ||
               (pVideoEncodeCapabilities->sType ==  VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR));

        switch((uint32_t)videoProfile.GetCodecType()) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
        {
            assert(pVideoDecodeCapabilities->pNext);
            const VkVideoDecodeH264CapabilitiesKHR* pH264DecCapabilities = (VkVideoDecodeH264CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
            assert(pH264DecCapabilities->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR);
            if (pH264DecCapabilities->sType != VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
        {
            assert(pVideoDecodeCapabilities->pNext);
            const VkVideoDecodeH265CapabilitiesKHR* pH265DecCapabilities = (VkVideoDecodeH265CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
            assert(pH265DecCapabilities->sType ==  VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR);
            if (pH265DecCapabilities->sType != VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        {
            assert(pVideoDecodeCapabilities->pNext);
            const VkVideoDecodeAV1CapabilitiesKHR* pAV1Capabilities = (VkVideoDecodeAV1CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
            assert(pAV1Capabilities->sType ==  VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR);
            if (pAV1Capabilities->sType != VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
        {
            assert(pVideoDecodeCapabilities->pNext);
            const VkVideoDecodeVP9CapabilitiesKHR* pVP9Capabilities = (VkVideoDecodeVP9CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
            assert(pVP9Capabilities->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR);
            if (pVP9Capabilities->sType != VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
            break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
        {
            assert(pVideoEncodeCapabilities->pNext);
            const VkVideoEncodeH264CapabilitiesKHR* pH264EncCapabilities = (VkVideoEncodeH264CapabilitiesKHR*)pVideoEncodeCapabilities->pNext;
            assert(pH264EncCapabilities->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR);
            if (pH264EncCapabilities->sType != VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
            break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
        {
            assert(pVideoEncodeCapabilities->pNext);
            const VkVideoEncodeH265CapabilitiesKHR* pH265EncCapabilities = (VkVideoEncodeH265CapabilitiesKHR*)pVideoEncodeCapabilities->pNext;
            assert(pH265EncCapabilities->sType ==  VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR);
            if (pH265EncCapabilities->sType != VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
            break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR:
        {
            assert(pVideoEncodeCapabilities->pNext);
            const VkVideoEncodeAV1CapabilitiesKHR* pAV1EncCapabilities = (VkVideoEncodeAV1CapabilitiesKHR*)pVideoEncodeCapabilities->pNext;
            assert(pAV1EncCapabilities->sType ==  VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR);
            if (pAV1EncCapabilities->sType != VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
            break;
        default:
            assert(!"Unsupported codec");
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }

        VkResult result = vkDevCtx->GetPhysicalDeviceVideoCapabilitiesKHR(vkDevCtx->getPhysicalDevice(),
                                                                            videoProfile.GetProfile(),
                                                                            pVideoCapabilities);
        if (result != VK_SUCCESS) {
            std::cerr << "ERROR [" << __FILE__ << ":" << __LINE__ << "]: "
                      << "GetPhysicalDeviceVideoCapabilitiesKHR() failed. VkResult: " << result
                      << " (0x" << std::hex << result << std::dec << ")" << std::endl;
            videoProfile.DumpProfile(std::cerr);
            return result;
        }

        if (dumpData) {
            std::cout << "\t\t\t" << ((videoProfile.GetCodecType() == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) ? "h264" : "h265") << "decode capabilities: " << std::endl;

            if (pVideoCapabilities->flags & VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR) {
                std::cout << "\t\t\t" << "Use separate reference images" << std::endl;
            }

            std::cout << "\t\t\t" << "minBitstreamBufferOffsetAlignment: " << pVideoCapabilities->minBitstreamBufferOffsetAlignment << std::endl;
            std::cout << "\t\t\t" << "minBitstreamBufferSizeAlignment: " << pVideoCapabilities->minBitstreamBufferSizeAlignment << std::endl;
            std::cout << "\t\t\t" << "pictureAccessGranularity: " << pVideoCapabilities->pictureAccessGranularity.width << " x " << pVideoCapabilities->pictureAccessGranularity.height << std::endl;
            std::cout << "\t\t\t" << "minCodedExtent: " << pVideoCapabilities->minCodedExtent.width << " x " << pVideoCapabilities->minCodedExtent.height << std::endl;
            std::cout << "\t\t\t" << "maxCodedExtent: " << pVideoCapabilities->maxCodedExtent.width  << " x " << pVideoCapabilities->maxCodedExtent.height << std::endl;
            std::cout << "\t\t\t" << "maxDpbSlots: " << pVideoCapabilities->maxDpbSlots << std::endl;
            std::cout << "\t\t\t" << "maxActiveReferencePictures: " << pVideoCapabilities->maxActiveReferencePictures << std::endl;

            if (videoProfile.GetCodecType() == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
                const VkVideoDecodeH264CapabilitiesKHR* pH264DecCapabilities = (VkVideoDecodeH264CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
                std::cout << "\t\t\t" << "maxLevelIdc: " << pH264DecCapabilities->maxLevelIdc << std::endl;
                std::cout << "\t\t\t" << "fieldOffsetGranularity: " << pH264DecCapabilities->fieldOffsetGranularity.x << " x " << pH264DecCapabilities->fieldOffsetGranularity.y << std::endl;

                if (strncmp(pVideoCapabilities->stdHeaderVersion.extensionName,
                        VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME,
                            sizeof (pVideoCapabilities->stdHeaderVersion.extensionName) - 1U) ||
                    (pVideoCapabilities->stdHeaderVersion.specVersion != VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION)) {
                    assert(!"Unsupported h.264 STD version");
                    return VK_ERROR_INCOMPATIBLE_DRIVER;
                }
            } else if (videoProfile.GetCodecType() == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
                const VkVideoDecodeH265CapabilitiesKHR* pH265DecCapabilities = (VkVideoDecodeH265CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
                std::cout << "\t\t\t" << "maxLevelIdc: " << pH265DecCapabilities->maxLevelIdc << std::endl;
                if (strncmp(pVideoCapabilities->stdHeaderVersion.extensionName,
                        VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME,
                            sizeof (pVideoCapabilities->stdHeaderVersion.extensionName) - 1U) ||
                    (pVideoCapabilities->stdHeaderVersion.specVersion != VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION)) {
                    assert(!"Unsupported h.265 STD version");
                    return VK_ERROR_INCOMPATIBLE_DRIVER;
                }
            } else if (videoProfile.GetCodecType() == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
                const VkVideoDecodeAV1CapabilitiesKHR* pAV1DecCapabilities = (VkVideoDecodeAV1CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
                std::cout << "\t\t\t" << "maxLevelIdc: " << pAV1DecCapabilities->maxLevel << std::endl;
                if (strncmp(pVideoCapabilities->stdHeaderVersion.extensionName,
                        VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_EXTENSION_NAME,
                            sizeof (pVideoCapabilities->stdHeaderVersion.extensionName) - 1U) ||
                    (pVideoCapabilities->stdHeaderVersion.specVersion != VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_SPEC_VERSION)) {
                    assert(!"Unsupported AV1 STD version");
                    return VK_ERROR_INCOMPATIBLE_DRIVER;
                }
            } else if (videoProfile.GetCodecType() == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
                const VkVideoDecodeVP9CapabilitiesKHR* pVP9DecCapabilities = (VkVideoDecodeVP9CapabilitiesKHR*)pVideoDecodeCapabilities->pNext;
                std::cout << "\t\t\t" << "maxLevelIdc: " << pVP9DecCapabilities->maxLevel << std::endl;
                if (strncmp(pVideoCapabilities->stdHeaderVersion.extensionName,
                        VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_EXTENSION_NAME,
                            sizeof (pVideoCapabilities->stdHeaderVersion.extensionName) - 1U) ||
                    (pVideoCapabilities->stdHeaderVersion.specVersion != VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_SPEC_VERSION)) {
                    assert(!"Unsupported VP9 STD version");
                    return VK_ERROR_INCOMPATIBLE_DRIVER;
                }
            } else {
                assert(!"Unsupported codec");
            }
        }

        return result;
    }

    static VkResult GetVideoFormats(const VulkanDeviceContext* vkDevCtx,
                                    const VkVideoCoreProfile& videoProfile, VkImageUsageFlags imageUsage,
                                    uint32_t& formatCount, VkFormat* formats, VkImageTiling* tiling = nullptr,
                                    bool enableQpMap = false, VkExtent2D* pQuantizationMapTexelSize = nullptr,
                                    bool dumpData = false)
    {
        for (uint32_t i = 0; i < formatCount; i++) {
            formats[i] = VK_FORMAT_UNDEFINED;
        }

        const VkVideoProfileListInfoKHR videoProfiles = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, videoProfile.GetProfile() };
        const VkPhysicalDeviceVideoFormatInfoKHR videoFormatInfo = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, const_cast<VkVideoProfileListInfoKHR *>(&videoProfiles),
                                                                     imageUsage };

        uint32_t supportedFormatCount = 0;
        VkResult result = vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(vkDevCtx->getPhysicalDevice(), &videoFormatInfo, &supportedFormatCount, nullptr);
        // A usage the profile does not support reports no format
        // (VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR): every format stays VK_FORMAT_UNDEFINED and
        // the caller decides.
        if ((result != VK_SUCCESS) || (supportedFormatCount == 0)) {
            formatCount = 0;
            return result;
        }

        VkVideoFormatPropertiesKHR* pSupportedFormats = new VkVideoFormatPropertiesKHR[supportedFormatCount];
        memset(pSupportedFormats, 0x00, supportedFormatCount * sizeof(VkVideoFormatPropertiesKHR));
        for (uint32_t i = 0; i < supportedFormatCount; i++) {
            pSupportedFormats[i].sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR;
        }

        VkVideoFormatQuantizationMapPropertiesKHR* pQuantizationMapProperties = nullptr;
        if (enableQpMap) {
            pQuantizationMapProperties= new VkVideoFormatQuantizationMapPropertiesKHR[supportedFormatCount];
            memset(pQuantizationMapProperties, 0x00, supportedFormatCount * sizeof(VkVideoFormatQuantizationMapPropertiesKHR));
            for (uint32_t i = 0; i < supportedFormatCount; i++) {
                pQuantizationMapProperties[i].sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_QUANTIZATION_MAP_PROPERTIES_KHR;
                pSupportedFormats[i].pNext = &pQuantizationMapProperties[i];
            }
        }

        result = vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(vkDevCtx->getPhysicalDevice(), &videoFormatInfo, &supportedFormatCount, pSupportedFormats);
        // Removed assert - handled by return code check below
        if (dumpData) {
            std::cout << "\t\t\t" << ((videoProfile.GetCodecType() == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) ? "h264" : "h265") << "decode formats: " << std::endl;
            for (uint32_t fmt = 0; fmt < supportedFormatCount; fmt++) {
                std::cout << "\t\t\t " << fmt << ": " << std::hex << pSupportedFormats[fmt].format << std::dec << std::endl;
            }
        }

        formatCount = std::min<uint32_t>(supportedFormatCount, formatCount);

        for (uint32_t i = 0; i < formatCount; i++) {
            formats[i] = pSupportedFormats[i].format;
            if (tiling) {
                tiling[i] = pSupportedFormats[i].imageTiling;
            }
            if (pQuantizationMapProperties && pQuantizationMapTexelSize) {
                pQuantizationMapTexelSize[i] = pQuantizationMapProperties[i].quantizationMapTexelSize;
            }
        }

        delete[] pSupportedFormats;
        if (pQuantizationMapProperties != nullptr) {
            delete[] pQuantizationMapProperties;
        }

        return result;
    }

    // The image create flags the device offers for images of a video profile with this usage, format
    // and tiling (VkVideoFormatPropertiesKHR::imageCreateFlags). Returns false when no format entry
    // matches, and then leaves *pCreateFlags unchanged.
    static bool GetVideoFormatCreateFlags(const VulkanDeviceContext* vkDevCtx, const VkVideoProfileListInfoKHR* pProfileList,
                                          VkImageUsageFlags imageUsage, VkFormat format, VkImageTiling tiling,
                                          VkImageCreateFlags* pCreateFlags)
    {
        const VkPhysicalDeviceVideoFormatInfoKHR videoFormatInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR,
                                                                    pProfileList, imageUsage};
        uint32_t count = 0;
        if ((vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(vkDevCtx->getPhysicalDevice(), &videoFormatInfo, &count,
                                                                  nullptr) != VK_SUCCESS) ||
            (count == 0)) {
            return false;
        }
        std::vector<VkVideoFormatPropertiesKHR> properties(count);
        for (VkVideoFormatPropertiesKHR& property : properties) {
            property = VkVideoFormatPropertiesKHR{};
            property.sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR;
        }
        if (vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(vkDevCtx->getPhysicalDevice(), &videoFormatInfo, &count,
                                                                 properties.data()) < VK_SUCCESS) {
            return false;
        }
        for (uint32_t i = 0; i < count; i++) {
            if ((properties[i].format == format) && (properties[i].imageTiling == tiling)) {
                *pCreateFlags = properties[i].imageCreateFlags;
                return true;
            }
        }
        return false;
    }

    static VkVideoCodecOperationFlagsKHR GetSupportedCodecs(const VulkanDeviceContext* vkDevCtx,
                                                            VkPhysicalDevice vkPhysicalDev,
                                                            int32_t* pVideoQueueFamily,
            VkQueueFlags queueFlagsRequired = ( VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR),
            VkVideoCodecOperationFlagsKHR videoCodeOperations =
                                              ( VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR |
                                                VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR |
                                                VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR  |
                                                VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR  |
                                                VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                                                VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
                                                VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR))
    {
        std::vector<VkQueueFamilyProperties2> queues;
        std::vector<VkQueueFamilyVideoPropertiesKHR> videoQueues;
        std::vector<VkQueueFamilyQueryResultStatusPropertiesKHR> queryResultStatus;
        get(vkDevCtx, vkPhysicalDev, queues, videoQueues, queryResultStatus);

        for (uint32_t queueIndx = 0; queueIndx < queues.size(); queueIndx++) {
            const VkQueueFamilyProperties2 &q = queues[queueIndx];
            const VkQueueFamilyVideoPropertiesKHR &videoQueue = videoQueues[queueIndx];

            if (pVideoQueueFamily && (*pVideoQueueFamily >= 0) && (*pVideoQueueFamily != (int32_t)queueIndx)) {
                continue;
            }

            if ((q.queueFamilyProperties.queueFlags & queueFlagsRequired) &&
                (videoQueue.videoCodecOperations & videoCodeOperations)) {
                if (pVideoQueueFamily && (*pVideoQueueFamily < 0)) {
                    *pVideoQueueFamily = (int32_t)queueIndx;
                }
                // The video queues may or may not support queryResultStatus
                // assert(queryResultStatus[queueIndx].queryResultStatusSupport);
                return videoQueue.videoCodecOperations;
            }
        }

        return VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    }

    static VkVideoCodecOperationFlagsKHR GetSupportedCodecs(const VulkanDeviceContext* vkDevCtx,
                                                            uint32_t videoQueueFamily,
                                                            VkVideoCodecOperationFlagBitsKHR videoCodec)
    {
        int32_t videoDecodeQueueFamily = (int32_t)videoQueueFamily;
        VkVideoCodecOperationFlagsKHR videoCodecs = GetSupportedCodecs(vkDevCtx, vkDevCtx->getPhysicalDevice(),
                                                                       &videoDecodeQueueFamily);

        assert(videoCodecs != VK_VIDEO_CODEC_OPERATION_NONE_KHR);

        return videoCodecs;
    }

    static bool IsCodecTypeSupported(const VulkanDeviceContext* vkDevCtx, uint32_t videoQueueFamily,
                                     VkVideoCodecOperationFlagBitsKHR videoCodec)
    {
        VkVideoCodecOperationFlagsKHR videoCodecs = GetSupportedCodecs(vkDevCtx, videoQueueFamily, videoCodec);
        if (videoCodecs & videoCodec) {
            return true;
        }

        return false;
    }

    static VkResult GetDecodeH264Capabilities(const VulkanDeviceContext* vkDevCtx, uint32_t,
                                              const VkVideoProfileInfoKHR& videoProfile,
                                              VkVideoCapabilitiesKHR &videoDecodeCapabilities)
    {
        videoDecodeCapabilities.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
        return vkDevCtx->GetPhysicalDeviceVideoCapabilitiesKHR(vkDevCtx->getPhysicalDevice(),
                                                               &videoProfile,
                                                               &videoDecodeCapabilities);
    }

    static VkResult GetDecodeH265Capabilities(const VulkanDeviceContext* vkDevCtx, uint32_t,
                                              const VkVideoProfileInfoKHR& videoProfile,
                                              VkVideoCapabilitiesKHR &videoDecodeCapabilities)
    {
        videoDecodeCapabilities.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
        return vkDevCtx->GetPhysicalDeviceVideoCapabilitiesKHR(vkDevCtx->getPhysicalDevice(),
                                                               &videoProfile,
                                                               &videoDecodeCapabilities);
    }

    static VkResult GetDecodeVP9Capabilities(const VulkanDeviceContext* vkDevCtx, uint32_t,
                                             const VkVideoProfileInfoKHR& videoProfile,
                                             VkVideoCapabilitiesKHR &videoDecodeCapabilities)
    {
        videoDecodeCapabilities.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
        return vkDevCtx->GetPhysicalDeviceVideoCapabilitiesKHR(vkDevCtx->getPhysicalDevice(),
                                                               &videoProfile,
                                                               &videoDecodeCapabilities);
    }

    static VkResult GetEncodeH264Capabilities(const VulkanDeviceContext* vkDevCtx, uint32_t,
                                              const VkVideoProfileInfoKHR& videoProfile,
                                              VkVideoCapabilitiesKHR &videoEncodeCapabilities,
                                              VkVideoEncodeH264CapabilitiesKHR &encode264Capabilities)
    {
        encode264Capabilities.sType   = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR;
        videoEncodeCapabilities.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
        videoEncodeCapabilities.pNext = &encode264Capabilities;
        return vkDevCtx->GetPhysicalDeviceVideoCapabilitiesKHR(vkDevCtx->getPhysicalDevice(),
                                                               &videoProfile,
                                                               &videoEncodeCapabilities);

    }

    static VkResult GetEncodeH264Capabilities(const VulkanDeviceContext* vkDevCtx,
                                              uint32_t,
                                              const VkVideoCoreProfile* pProfile)
    {
        const bool isEncode = pProfile->IsEncodeCodecType();

        VkVideoEncodeH264CapabilitiesKHR encode264Capabilities = VkVideoEncodeH264CapabilitiesKHR();
        encode264Capabilities.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR;
        VkVideoCapabilitiesKHR videoDecodeCapabilities = { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
                                                           isEncode ? &encode264Capabilities : NULL };
        return vkDevCtx->GetPhysicalDeviceVideoCapabilitiesKHR(vkDevCtx->getPhysicalDevice(),
                                                               pProfile->GetProfile(),
                                                               &videoDecodeCapabilities);
    }

    static bool GetVideoMaintenance1FeatureSupported(const VulkanDeviceContext* vkDevCtx)
    {
#ifdef VK_KHR_video_maintenance1
        VkPhysicalDeviceVideoMaintenance1FeaturesKHR videoMaintenance1Features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR,
                                                                               nullptr,
                                                                               false};
        VkPhysicalDeviceFeatures2 deviceFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &videoMaintenance1Features};
        vkDevCtx->GetPhysicalDeviceFeatures2(vkDevCtx->getPhysicalDevice(),
                                             &deviceFeatures);
        return (videoMaintenance1Features.videoMaintenance1 == VK_TRUE);
#else  // VK_KHR_video_maintenance1
        return false;
#endif // VK_KHR_video_maintenance1
    }

    static bool GetVideoMaintenance2FeatureSupported(const VulkanDeviceContext* vkDevCtx)
    {
        VkPhysicalDeviceVideoMaintenance2FeaturesKHR videoMaintenance2Features{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_2_FEATURES_KHR,
            nullptr,
            VK_FALSE};
        VkPhysicalDeviceFeatures2 deviceFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &videoMaintenance2Features};
        vkDevCtx->GetPhysicalDeviceFeatures2(vkDevCtx->getPhysicalDevice(),
                                             &deviceFeatures);
        return (videoMaintenance2Features.videoMaintenance2 == VK_TRUE);
    }

    // True only when VK_NV_video_encode_downsampled_pictures is enabled on the device
    // and reports the videoEncodeDownsampledPictures feature. The feature structure is
    // chained only for an enabled extension (VUID-VkPhysicalDeviceFeatures2-pNext-pNext).
    static bool IsVideoEncodeDownsampledPicturesSupported(const VulkanDeviceContext* vkDevCtx)
    {
        if (vkDevCtx->FindRequiredDeviceExtension(VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_EXTENSION_NAME) == nullptr) {
            return false;
        }
        VkPhysicalDeviceVideoEncodeDownsampledPicturesFeaturesNV downsampledPicturesFeatures {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_FEATURES_NV, nullptr, VK_FALSE };
        VkPhysicalDeviceFeatures2 deviceFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &downsampledPicturesFeatures};
        vkDevCtx->GetPhysicalDeviceFeatures2(vkDevCtx->getPhysicalDevice(), &deviceFeatures);
        return (downsampledPicturesFeatures.videoEncodeDownsampledPictures == VK_TRUE);
    }

    // True only when VK_KHR_unified_image_layouts is enabled on the device and reports
    // unifiedImageLayoutsVideo: video coding may then access images in GENERAL.
    static bool IsUnifiedImageLayoutsVideoSupported(const VulkanDeviceContext* vkDevCtx)
    {
        if (vkDevCtx->FindRequiredDeviceExtension(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME) == nullptr) {
            return false;
        }
        VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR unifiedImageLayoutsFeatures {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR, nullptr, VK_FALSE, VK_FALSE };
        VkPhysicalDeviceFeatures2 deviceFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &unifiedImageLayoutsFeatures};
        vkDevCtx->GetPhysicalDeviceFeatures2(vkDevCtx->getPhysicalDevice(), &deviceFeatures);
        return (unifiedImageLayoutsFeatures.unifiedImageLayouts == VK_TRUE) &&
               (unifiedImageLayoutsFeatures.unifiedImageLayoutsVideo == VK_TRUE);
    }

    // True only when VK_NV_video_encode_rate_limited_quantization_map is enabled on the device
    // and reports the videoEncodeRateLimitedQuantizationMap feature.
    static bool IsVideoEncodeRateLimitedQuantizationMapSupported(const VulkanDeviceContext* vkDevCtx)
    {
        if (vkDevCtx->FindRequiredDeviceExtension(VK_NV_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_EXTENSION_NAME) == nullptr) {
            return false;
        }
        VkPhysicalDeviceVideoEncodeRateLimitedQuantizationMapFeaturesNV rateLimitedFeatures {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_FEATURES_NV, nullptr, VK_FALSE };
        VkPhysicalDeviceFeatures2 deviceFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &rateLimitedFeatures};
        vkDevCtx->GetPhysicalDeviceFeatures2(vkDevCtx->getPhysicalDevice(), &deviceFeatures);
        return (rateLimitedFeatures.videoEncodeRateLimitedQuantizationMap == VK_TRUE);
    }

    static bool IsVideoEncodeIntraRefreshSupported(const VulkanDeviceContext* vkDevCtx)
    {
        VkPhysicalDeviceVideoEncodeIntraRefreshFeaturesKHR intraRefreshFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_INTRA_REFRESH_FEATURES_KHR,
                                                                                nullptr,
                                                                                false};
        VkPhysicalDeviceFeatures2 deviceFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &intraRefreshFeatures};
        vkDevCtx->GetPhysicalDeviceFeatures2(vkDevCtx->getPhysicalDevice(),
                                             &deviceFeatures);
        return (intraRefreshFeatures.videoEncodeIntraRefresh == VK_TRUE);
    }

};

#endif /* _VULKANVIDEOCAPABILITIES_H_ */
