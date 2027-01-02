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
 * VkVideoEncodePictureSize.h: the most bytes a coded picture takes.
 *
 * A bitstream buffer must hold the largest coded picture an encoder can produce. At the lowest QPs noise codes into
 * more bytes than the raw picture has.
 */

#ifndef VK_VIDEO_ENCODE_PICTURE_SIZE_H_
#define VK_VIDEO_ENCODE_PICTURE_SIZE_H_

#include <vulkan/vulkan.h>

#include <cstdint>

#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace enc {

// The most bytes the blocks of a coded picture of extent luma samples take, without the units and headers around them: a
// multiple of the samples at their own bit depth. The largest pictures are noise at the lowest QP. There every transform
// coefficient is large, and the codecs' escape codes spend two bits on each bit of its magnitude.
// - H.265 and AV1: up to 2.3 times the raw samples.
// - H.264 with CAVLC: up to 28 bits for a coefficient of 8-bit samples, 3.5 times.
// - H.264 with CABAC: up to 3.3 times. An escape has 14 prefix bins that cost next to nothing, but a picture must have 3
//   bits to every 4 bins (7.4.2.10), and encoders add cabac_zero_words until it does.
// The standards also limit the size of a picture or a macroblock (A.3). These limits are lower, but encoders exceed them.
inline VkDeviceSize MaxPictureBytes(const EncodeFormat& format, VkExtent2D extent) {
    // Whole blocks of 64x64 luma samples, and the samples of all components to every two luma samples.
    const VkDeviceSize luma = ((static_cast<VkDeviceSize>(extent.width) + 63) & ~VkDeviceSize(63)) *
                              ((static_cast<VkDeviceSize>(extent.height) + 63) & ~VkDeviceSize(63));
    const VkDeviceSize samples = (format.chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR)   ? 6
                                 : (format.chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR) ? 4
                                                                                                         : 3;
    const VkDeviceSize bits = (format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR)    ? 8
                              : (format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) ? 10
                                                                                             : 12;
    const VkDeviceSize raw = luma / 2 * samples * bits / 8;
    return (format.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ? raw / 2 * 7 : raw / 2 * 5;
}

}  // namespace enc
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_ENCODE_PICTURE_SIZE_H_
