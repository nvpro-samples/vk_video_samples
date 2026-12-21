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

#ifndef _VKVIDEOENCODER_VKVIDEOENCODERPSNRPATH_H_
#define _VKVIDEOENCODER_VKVIDEOENCODERPSNRPATH_H_

#include <cstdint>

#include "vulkan/vulkan_core.h"

// Where the encoder's PSNR captures are recorded. A capture is a copy, a transfer command, and
// transfer commands are allowed on a queue whose family reports TRANSFER, GRAPHICS or COMPUTE.
// A video encode family need not report any of them (RADV's does not).
enum class VkVideoEncoderPsnrCapturePlacement : uint32_t {
    // Not captured; the plan's reason says why.
    Unavailable,
    // In the encode command buffer: the source capture ahead of the coding scope, the
    // reconstruction capture after it.
    EncodeCommandBuffer,
    // The source capture only: at the end of the input stage's command buffer, after the
    // stage hands the image to the encoder. The input stage runs on a family with transfer.
    InputStage,
    // The reconstruction capture only: a transfer filter on the compute queue. It waits on the
    // encode command buffer's semaphore, and the next encode waits on its semaphore.
    ComputeQueue,
};

struct VkVideoEncoderPsnrCapturePlan {
    VkVideoEncoderPsnrCapturePlacement recon{VkVideoEncoderPsnrCapturePlacement::Unavailable};
    VkVideoEncoderPsnrCapturePlacement source{VkVideoEncoderPsnrCapturePlacement::Unavailable};
    // Why the reconstruction is not captured; nullptr when it is.
    const char* reconUnavailableReason{nullptr};
};

// The capture placements for a device.
//   encodeQueueFlags          the video encode family's queue flags.
//   haveComputeQueue          the device context has a compute queue.
//   haveTransferFilter        the build has the compute filter (VK_VIDEO_SAMPLES_COMPUTE_FILTER_SUPPORTED).
//   dpbReadListed             the DPB format query, asked with the DPB images' full usage including
//                             TRANSFER_SRC, lists a format.
//   encodeDpbNotReadable      the driver quirk (VulkanVideoDriverQuirks): the driver lists TRANSFER_SRC for
//                             encode DPB images but a copy from them reads nothing. The query
//                             cannot show it; the plan treats it as an unlisted read.
inline VkVideoEncoderPsnrCapturePlan VkVideoEncoderChoosePsnrCapturePlan(VkQueueFlags encodeQueueFlags, bool haveComputeQueue,
                                                                         bool haveTransferFilter, bool dpbReadListed,
                                                                         bool encodeDpbNotReadable) {
    const VkQueueFlags transferCapable = VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    const bool encodeHasTransfer = (encodeQueueFlags & transferCapable) != 0;

    VkVideoEncoderPsnrCapturePlan plan;
    plan.source = encodeHasTransfer ? VkVideoEncoderPsnrCapturePlacement::EncodeCommandBuffer
                                    : VkVideoEncoderPsnrCapturePlacement::InputStage;

    if (encodeDpbNotReadable) {
        plan.reconUnavailableReason =
            "the driver's encode DPB images cannot be read: it lists VK_IMAGE_USAGE_TRANSFER_SRC_BIT for them, "
            "but each is a raw allocation of the encoder's reconstruction buffers with no plane layout "
            "(Mesa RADV radv_video_get_enc_dpb_image), so a copy reads nothing";
    } else if (!dpbReadListed) {
        plan.reconUnavailableReason =
            "the DPB format query, asked with VK_IMAGE_USAGE_TRANSFER_SRC_BIT, lists no format for this profile";
    } else if (encodeHasTransfer) {
        plan.recon = VkVideoEncoderPsnrCapturePlacement::EncodeCommandBuffer;
    } else if (!haveComputeQueue) {
        plan.reconUnavailableReason =
            "the video encode queue family has no transfer support and the device "
            "context has no compute queue";
    } else if (!haveTransferFilter) {
        plan.reconUnavailableReason =
            "the video encode queue family has no transfer support and the build has "
            "no compute filter (BUILD_ENCODER_COMPUTE_FILTER=OFF)";
    } else {
        plan.recon = VkVideoEncoderPsnrCapturePlacement::ComputeQueue;
    }
    return plan;
}

#endif /* _VKVIDEOENCODER_VKVIDEOENCODERPSNRPATH_H_ */
