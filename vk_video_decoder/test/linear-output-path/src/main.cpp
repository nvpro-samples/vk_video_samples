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
 * VkVideoDecoderChooseLinearOutputPath, without a device.
 *
 * A requested filter writes the linear output; then a decode that writes linear output itself;
 * then a decode family with transfer copies it, as before. A decode family without transfer has
 * the compute filter write it when there is a compute queue, the format query lists the filter's
 * usage and the image-format query accepts the linear filter output, and otherwise, and in a surface
 * mode, copies it on the decode copy family.
 */

#include <cstdio>
#include <initializer_list>

#include "VkVideoDecoder/VkVideoDecoderLinearOutputPath.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

using Path = VkVideoDecoderLinearOutputPath;

const VkQueueFlags kDecodeWithTransfer = VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT;
const VkQueueFlags kDecodeOnly = VK_QUEUE_VIDEO_DECODE_BIT_KHR;

// --enablePostProcessFilter wins on every device.
void FilterRequested() {
    for (VkQueueFlags flags : {kDecodeWithTransfer, kDecodeOnly}) {
        CHECK(VkVideoDecoderChooseLinearOutputPath(true, false, flags, false, false, true, false) == Path::ComputeFilter);
        CHECK(VkVideoDecoderChooseLinearOutputPath(true, true, flags, true, true, true, false) == Path::ComputeFilter);
    }
}

// A linear decode output needs no copy and no filter.
void LinearDecodeOutput() {
    for (VkQueueFlags flags : {kDecodeWithTransfer, kDecodeOnly}) {
        CHECK(VkVideoDecoderChooseLinearOutputPath(false, true, flags, true, true, true, false) == Path::DecodeOutput);
    }
}

// A decode family with transfer (NVIDIA) keeps the copy, whatever else the device offers.
void DecodeFamilyWithTransfer() {
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeWithTransfer, true, true, true, false) == Path::TransferCopy);
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeWithTransfer, false, false, true, false) == Path::TransferCopy);
    // GRAPHICS or COMPUTE imply transfer commands.
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly | VK_QUEUE_COMPUTE_BIT, true, true, true, false) ==
          Path::TransferCopy);
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly | VK_QUEUE_GRAPHICS_BIT, true, true, true, false) ==
          Path::TransferCopy);
}

// A decode family without transfer (RADV): the filter when the compute queue and the query allow
// it, else the copy on the decode copy family.
void DecodeFamilyWithoutTransfer() {
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly, true, true, true, false) == Path::ComputeFilter);
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly, false, true, true, false) == Path::TransferCopy);
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly, true, false, true, false) == Path::TransferCopy);
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly, false, false, true, false) == Path::TransferCopy);
    // The linear filter output image the image-format query refuses: the copy.
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly, true, true, false, false) == Path::TransferCopy);
    // On a decode family with transfer the pre-check changes nothing.
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeWithTransfer, true, true, false, false) == Path::TransferCopy);
}

// A surface mode: the picture reaches the frame buffer with a copy of its own, which the filter does not wait for.
void SurfaceMode() {
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeOnly, true, true, true, true) == Path::TransferCopy);
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, false, kDecodeWithTransfer, true, true, true, true) == Path::TransferCopy);
    CHECK(VkVideoDecoderChooseLinearOutputPath(false, true, kDecodeOnly, true, true, true, true) == Path::DecodeOutput);
}

}  // namespace

int main() {
    FilterRequested();
    LinearDecodeOutput();
    DecodeFamilyWithTransfer();
    DecodeFamilyWithoutTransfer();
    SurfaceMode();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("Decoder linear output path: all checks passed\n");
    return 0;
}
