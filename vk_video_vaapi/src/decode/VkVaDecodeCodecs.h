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
 * VkVaDecodeCodecs.h: the translator of each codec (VkVaDecode.h), one source file each.
 */

#ifndef VK_VA_DECODE_CODECS_H_
#define VK_VA_DECODE_CODECS_H_

#if VA_API_SUPPORT

#include "VkVaDecode.h"

namespace vk {
namespace video {
namespace vaapi {

std::unique_ptr<VkVaDecodeTranslator> CreateH264Translator(VAProfile profile);
std::unique_ptr<VkVaDecodeTranslator> CreateH265Translator(VAProfile profile);
std::unique_ptr<VkVaDecodeTranslator> CreateAV1Translator(VAProfile profile);
std::unique_ptr<VkVaDecodeTranslator> CreateVP9Translator(VAProfile profile);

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

// Fills the packet's reference entries, names and setup from the reference state of the job.
void VkVaFillPacketReferences(VkVaDecodeJob* job);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_DECODE_CODECS_H_
