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
 * VkVaVideoFormat.h: the VA profiles and RT formats the driver knows, and what they are to Vulkan Video.
 */

#ifndef VK_VA_VIDEO_FORMAT_H_
#define VK_VA_VIDEO_FORMAT_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <vulkan/vulkan.h>

#include <cstdint>

namespace vk {
namespace video {
namespace vaapi {

// VA profiles by their values: libva names High 10 from version 2.18 on and the other two later, and a client
// with a newer libva than the driver's headers can use them.
constexpr VAProfile VkVaProfileH264High10 = static_cast<VAProfile>(36);
constexpr VAProfile VkVaProfileH264High422 = static_cast<VAProfile>(40);
constexpr VAProfile VkVaProfileH264High444Predictive = static_cast<VAProfile>(41);

// The codec of a profile, which may be the value of a client or a capture file that no VAProfile has.
inline bool VkVaIsH264Profile(int32_t profile) {
    return (profile == VAProfileH264ConstrainedBaseline) || (profile == VAProfileH264Main) || (profile == VAProfileH264High) ||
           (profile == VkVaProfileH264High10) || (profile == VkVaProfileH264High422) ||
           (profile == VkVaProfileH264High444Predictive);
}

// The H.265 format range extensions profiles: 12 bits per sample, 4:2:2 and 4:4:4.
inline bool VkVaIsH265RangeProfile(int32_t profile) {
    return (profile == VAProfileHEVCMain12) || (profile == VAProfileHEVCMain422_10) || (profile == VAProfileHEVCMain422_12) ||
           (profile == VAProfileHEVCMain444) || (profile == VAProfileHEVCMain444_10) || (profile == VAProfileHEVCMain444_12);
}

inline bool VkVaIsH265Profile(int32_t profile) {
    return (profile == VAProfileHEVCMain) || (profile == VAProfileHEVCMain10) || VkVaIsH265RangeProfile(profile);
}

// The chroma subsampling and bit depth of an RT format's surfaces, and the two-plane format of their images.
struct VkVaVideoFormat {
    uint32_t rtFormat;
    VkVideoChromaSubsamplingFlagBitsKHR chroma;
    VkVideoComponentBitDepthFlagBitsKHR bitDepth;
    VkFormat format;
};

inline constexpr VkVaVideoFormat kVkVaVideoFormats[] = {
    {VA_RT_FORMAT_YUV420, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
     VK_FORMAT_G8_B8R8_2PLANE_420_UNORM},
    {VA_RT_FORMAT_YUV420_10, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR,
     VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16},
    {VA_RT_FORMAT_YUV420_12, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR,
     VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16},
    {VA_RT_FORMAT_YUV422, VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
     VK_FORMAT_G8_B8R8_2PLANE_422_UNORM},
    {VA_RT_FORMAT_YUV422_10, VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR,
     VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16},
    {VA_RT_FORMAT_YUV422_12, VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR,
     VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16},
    {VA_RT_FORMAT_YUV444, VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
     VK_FORMAT_G8_B8R8_2PLANE_444_UNORM},
    {VA_RT_FORMAT_YUV444_10, VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR,
     VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16},
    {VA_RT_FORMAT_YUV444_12, VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR,
     VK_FORMAT_G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16},
};

// The bit depth flag of a depth in bits; VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR for a depth that
// has none.
inline VkVideoComponentBitDepthFlagsKHR VkVaBitDepthFlag(uint32_t bits) {
    switch (bits) {
        case 8:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        case 10:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
        case 12:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
        default:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR;
    }
}

// The chroma subsampling of an H.264 or H.265 chroma_format_idc (0 monochrome to 3 for 4:4:4).
inline VkVideoChromaSubsamplingFlagBitsKHR VkVaChromaOfFormatIdc(uint32_t chromaFormatIdc) {
    switch (chromaFormatIdc) {
        case 0:
            return VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
        case 2:
            return VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
        case 3:
            return VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        default:
            return VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    }
}

// The chroma subsampling of the surfaces that hold pictures of a chroma subsampling. A monochrome picture
// has 4:2:0 ones: clients create the surfaces with an RT format of the profile, and none has luma alone.
inline VkVideoChromaSubsamplingFlagsKHR VkVaSurfaceChroma(VkVideoChromaSubsamplingFlagsKHR chroma) {
    return (chroma == VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR)
               ? static_cast<VkVideoChromaSubsamplingFlagsKHR>(VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR)
               : chroma;
}

// The Vulkan side of one VA_RT_FORMAT_* bit, or nullptr for a format no video surface has.
inline const VkVaVideoFormat* VkVaFindVideoFormat(uint32_t rtFormat) {
    for (const VkVaVideoFormat& format : kVkVaVideoFormats) {
        if (format.rtFormat == rtFormat) {
            return &format;
        }
    }
    return nullptr;
}

// Whether an SPS's chroma_format_idc and bit depths, which H.264 and H.265 code alike, are the format's.
inline bool VkVaIsSpsFormat(const VkVaVideoFormat& format, uint32_t chromaFormatIdc, uint32_t bitDepthLumaMinus8,
                            uint32_t bitDepthChromaMinus8) {
    return (VkVaChromaOfFormatIdc(chromaFormatIdc) == format.chroma) &&
           (VkVaBitDepthFlag(bitDepthLumaMinus8 + 8) == static_cast<VkVideoComponentBitDepthFlagsKHR>(format.bitDepth)) &&
           (bitDepthChromaMinus8 == bitDepthLumaMinus8);
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_VIDEO_FORMAT_H_
