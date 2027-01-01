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

#ifndef _VKVIDEODECODER_VKVIDEODECODERLINEAROUTPUTPATH_H_
#define _VKVIDEODECODER_VKVIDEODECODERLINEAROUTPUTPATH_H_

#include <cstdint>

#include "vulkan/vulkan_core.h"

// How the decoder produces the linear (host-readable) picture it writes to a file.
enum class VkVideoDecoderLinearOutputPath : uint32_t {
    // The post-process compute filter writes its output image linear.
    ComputeFilter,
    // The decode writes a linear output image directly (distinct output, linear tiling listed).
    DecodeOutput,
    // A transfer copies the decode output to a linear image: on the decode queue when its family
    // has transfer, else on the decode copy family.
    TransferCopy,
};

// The linear output path, when the decoder writes its pictures to a file.
//   filterRequested     the post-process filter is enabled (--enablePostProcessFilter).
//   linearDecodeOutput  the device lists linear tiling for the decode output format (distinct mode).
//   decodeQueueFlags    the video decode family's queue flags.
//   haveComputeQueue    the device context has a compute queue.
//   filterUsageListed   the decode output format query, asked with the usage the filter adds
//                       (SAMPLED and STORAGE), lists the output format.
//   linearFilterOutputSupported
//                       vkGetPhysicalDeviceImageFormatProperties2 accepts the filter's linear output
//                       image: the output format, LINEAR tiling, its usage and create flags.
//   surfaceMode         the decoder decodes into surfaces of a decode device, and a copy brings each
//                       shown surface into the frame buffer.
// A decode family with transfer keeps the transfer copy. A decode family without transfer takes
// the filter's YCBCRCOPY into the linear image when the compute queue and both queries allow it. A
// surface mode keeps the transfer copy on every device: the filter waits for the decode only, not for
// the copy of the surface into the frame buffer, which is the picture it reads.
inline VkVideoDecoderLinearOutputPath VkVideoDecoderChooseLinearOutputPath(bool filterRequested, bool linearDecodeOutput,
                                                                           VkQueueFlags decodeQueueFlags, bool haveComputeQueue,
                                                                           bool filterUsageListed, bool linearFilterOutputSupported,
                                                                           bool surfaceMode) {
    if (filterRequested) {
        return VkVideoDecoderLinearOutputPath::ComputeFilter;
    }
    if (linearDecodeOutput) {
        return VkVideoDecoderLinearOutputPath::DecodeOutput;
    }
    const VkQueueFlags transferCapable = VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    if ((decodeQueueFlags & transferCapable) != 0) {
        return VkVideoDecoderLinearOutputPath::TransferCopy;
    }
    if (haveComputeQueue && filterUsageListed && linearFilterOutputSupported && !surfaceMode) {
        return VkVideoDecoderLinearOutputPath::ComputeFilter;
    }
    return VkVideoDecoderLinearOutputPath::TransferCopy;
}

#endif /* _VKVIDEODECODER_VKVIDEODECODERLINEAROUTPUTPATH_H_ */
