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
 * VkVaEncodeRate.h: an encode context's rate control and quality level, as a VA client states them.
 *
 * The configuration's VAConfigAttribRateControl gives the mode: CQP, CBR and VBR become Vulkan's
 * DISABLED, CBR and VBR, never DEFAULT. Each codec's sequence parameters give the GOP hints and a
 * bitrate; the misc parameters, in call order, refine them: rate control (bitrate, window, QP
 * bounds, reset), frame rate, HRD, the largest frame and quality level. VA quality level 1 is the best and N, the
 * configuration's VAConfigAttribEncQualityRange, the fastest: they become Vulkan levels N - 1 to 0.
 * The packet sends rate control and quality level together, with a reset on the session's first
 * picture.
 */

#ifndef VK_VA_ENCODE_RATE_H_
#define VK_VA_ENCODE_RATE_H_

#if VA_API_SUPPORT

#include <cstdint>
#include <string>
#include <vector>

#include "VkVaEncodeInput.h"
#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

struct VkVaEncodeRate {
    VkVideoEncodeRateControlModeFlagBitsKHR mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    uint64_t averageBitrate = 0;
    uint64_t maxBitrate = 0;
    uint32_t frameRateNumerator = 30;
    uint32_t frameRateDenominator = 1;
    uint32_t virtualBufferSizeInMs = 1000;
    uint32_t initialVirtualBufferSizeInMs = 500;
    uint32_t qualityLevel = 0;
    uint32_t gopFrameCount = 0;
    uint32_t idrPeriod = 0;
    uint32_t consecutiveBFrameCount = 0;
    bool useMinQp = false;
    bool useMaxQp = false;
    int32_t minQp = 0;
    int32_t maxQp = 0;
    // The largest coded picture in bytes (VAEncMiscParameterBufferMaxFrameSize, in bits); 0 for none.
    uint32_t maxFrameSize = 0;
    // VA's bit stuffing, on unless the rate control buffer sets disable_bit_stuffing: CBR keeps its
    // bitrate with filler (EncodeRateControl::fillerData). The implementation's state does not hold it,
    // so it is not compared.
    bool bitStuffing = true;
    // Rate control per temporal layer (VkVaSetRateLayers): one entry per layer of the coded sequence,
    // two or more, from the rate control and frame rate buffers naming that layer (temporal_id); empty
    // for one layer, which the fields above describe, and then averageBitrate and maxBitrate are the
    // layers' sums. VA's per-layer value is passed as Vulkan's per-layer value.
    std::vector<enc::EncodeRateControl::Layer> layers;
    bool dyadicLayers = false;
    // The coded sequence's temporal layers (EncodeRateControl::temporalLayers), under every mode.
    uint32_t temporalLayers = 1;

    bool operator==(const VkVaEncodeRate& o) const;
    bool operator!=(const VkVaEncodeRate& o) const { return !(*this == o); }
};

// The rate control a context starts with: the configuration's mode and the default quality level,
// the middle of the range (P4 of NVENC's seven presets), which VA quality level 0 asks for.
VkVaEncodeRate VkVaInitialRate(const VkVaEncodeConfig& config);

// A sequence parameter buffer's rate fields: the intra and IDR periods, ip_period and the bitrate,
// which a rate-control misc parameter overrides.
void VkVaApplySequenceRate(uint32_t intraPeriod, uint32_t idrPeriod, uint32_t ipPeriod, uint32_t bitsPerSecond,
                           VkVaEncodeRate* rate);

// The rate control layers of a coded sequence of the given temporal layers: one per layer where the
// client's configuration asks for rate control per layer (VkVaEncodeConfig::rateControlLayers, from
// VAConfigAttribEncRateControlExt) and the mode is CBR or VBR; none otherwise, where va.h has the driver
// ignore the buffers' temporal_id. A layer keeps its values while the count stays. The temporal layer count
// holds under every mode.
void VkVaSetRateLayers(const VkVaEncodeConfig& config, const VkVaTemporalLayers& temporal, VkVaEncodeRate* rate);

// The picture's misc parameters, in call order; *reset when a rate-control parameter asks for a
// reset. false, with the reason, for rate control without a bitrate, and for QP bounds past the
// codec's QPs (51 for H.264 and H.265, quantizer index 255 for AV1) or a minimum above the maximum.
bool VkVaApplyMiscRate(const VkVaEncodeConfig& config, const std::vector<const VkVaEncodeBuffer*>& misc, VkVaEncodeRate* rate,
                       bool* reset, std::string* error);

// The packet's rate control. control: a reset with rate control and quality level on the session's
// first picture or when reset is set, rate control and quality level when they differ from sent.
void VkVaRateControlOf(const VkVaEncodeRate& rate, const VkVaEncodeRate& sent, bool sessionStarted, bool reset,
                       enc::EncodeRateControl* rc);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_RATE_H_
