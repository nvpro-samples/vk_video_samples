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
 * VkVideoEncoderChoosePsnrCapturePlan, without a device.
 *
 * The PSNR captures are copies. They stay in the encode command buffer where the encode family
 * allows transfer commands; otherwise the reconstruction goes to the compute queue and the
 * encoder-input capture to the input stage. The reconstruction is unavailable, with a reason,
 * when the DPB format query with TRANSFER_SRC lists nothing or no queue can run the copy.
 */

#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "VkVideoEncoder/VkVideoEncoderPsnrPath.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

using Placement = VkVideoEncoderPsnrCapturePlacement;

bool ReasonMentions(const VkVideoEncoderPsnrCapturePlan& plan, const char* text) {
    return (plan.reconUnavailableReason != nullptr) && (std::strstr(plan.reconUnavailableReason, text) != nullptr);
}

// An encode family with transfer (NVIDIA): both captures in the encode command buffer.
void EncodeFamilyWithTransfer() {
    const VkQueueFlags flags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT;
    const VkVideoEncoderPsnrCapturePlan plan = VkVideoEncoderChoosePsnrCapturePlan(flags, true, true, true, false);
    CHECK(plan.recon == Placement::EncodeCommandBuffer);
    CHECK(plan.source == Placement::EncodeCommandBuffer);
    CHECK(plan.reconUnavailableReason == nullptr);

    // Without a compute queue or the filter nothing changes: neither is used.
    const VkVideoEncoderPsnrCapturePlan bare = VkVideoEncoderChoosePsnrCapturePlan(flags, false, false, true, false);
    CHECK(bare.recon == Placement::EncodeCommandBuffer);
    CHECK(bare.source == Placement::EncodeCommandBuffer);
}

// GRAPHICS or COMPUTE imply transfer commands even without the TRANSFER bit.
void EncodeFamilyWithImpliedTransfer() {
    const VkVideoEncoderPsnrCapturePlan compute =
        VkVideoEncoderChoosePsnrCapturePlan(VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_COMPUTE_BIT, false, false, true, false);
    CHECK(compute.recon == Placement::EncodeCommandBuffer);
    CHECK(compute.source == Placement::EncodeCommandBuffer);
    const VkVideoEncoderPsnrCapturePlan graphics =
        VkVideoEncoderChoosePsnrCapturePlan(VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_GRAPHICS_BIT, false, false, true, false);
    CHECK(graphics.recon == Placement::EncodeCommandBuffer);
}

// An encode family without transfer (RADV): the reconstruction on the compute queue, the source
// capture in the input stage.
void EncodeFamilyWithoutTransfer() {
    const VkQueueFlags flags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR;
    const VkVideoEncoderPsnrCapturePlan plan = VkVideoEncoderChoosePsnrCapturePlan(flags, true, true, true, false);
    CHECK(plan.recon == Placement::ComputeQueue);
    CHECK(plan.source == Placement::InputStage);
    CHECK(plan.reconUnavailableReason == nullptr);

    const VkVideoEncoderPsnrCapturePlan noCompute = VkVideoEncoderChoosePsnrCapturePlan(flags, false, true, true, false);
    CHECK(noCompute.recon == Placement::Unavailable);
    CHECK(noCompute.source == Placement::InputStage);
    CHECK(ReasonMentions(noCompute, "no compute queue"));

    const VkVideoEncoderPsnrCapturePlan noFilter = VkVideoEncoderChoosePsnrCapturePlan(flags, true, false, true, false);
    CHECK(noFilter.recon == Placement::Unavailable);
    CHECK(noFilter.source == Placement::InputStage);
    CHECK(ReasonMentions(noFilter, "BUILD_ENCODER_COMPUTE_FILTER=OFF"));
}

// The format query is the gate: unlisted TRANSFER_SRC makes the reconstruction unavailable on
// every queue arrangement, and only then.
void DpbReadNotListed() {
    const VkQueueFlags arrangements[] = {VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT, VK_QUEUE_VIDEO_ENCODE_BIT_KHR};
    for (VkQueueFlags flags : arrangements) {
        const VkVideoEncoderPsnrCapturePlan plan = VkVideoEncoderChoosePsnrCapturePlan(flags, true, true, false, false);
        CHECK(plan.recon == Placement::Unavailable);
        CHECK(ReasonMentions(plan, "VK_IMAGE_USAGE_TRANSFER_SRC_BIT"));
        // The source capture reads the input image, not the DPB: the query does not gate it.
        CHECK(plan.source != Placement::Unavailable);
    }
}

// The driver quirk: a listed read of an encode DPB the driver cannot honour (RADV). Unavailable on
// every queue arrangement, with the driver's reason; the source capture is not affected.
void EncodeDpbNotReadable() {
    const VkQueueFlags arrangements[] = {VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT, VK_QUEUE_VIDEO_ENCODE_BIT_KHR};
    for (VkQueueFlags flags : arrangements) {
        for (bool listed : {true, false}) {
            const VkVideoEncoderPsnrCapturePlan plan = VkVideoEncoderChoosePsnrCapturePlan(flags, true, true, listed, true);
            CHECK(plan.recon == Placement::Unavailable);
            CHECK(ReasonMentions(plan, "radv_video_get_enc_dpb_image"));
            CHECK(plan.source != Placement::Unavailable);
        }
    }
    // Without the quirk the same device keeps the compute-queue capture.
    CHECK(VkVideoEncoderChoosePsnrCapturePlan(VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true, true, true, false).recon ==
          Placement::ComputeQueue);
}

}  // namespace

int main() {
    EncodeFamilyWithTransfer();
    EncodeFamilyWithImpliedTransfer();
    EncodeFamilyWithoutTransfer();
    DpbReadNotListed();
    EncodeDpbNotReadable();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("PSNR capture plan: all checks passed\n");
    return 0;
}
