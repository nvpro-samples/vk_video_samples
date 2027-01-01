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

#if VA_API_SUPPORT

#include "VkVaEncodeRate.h"

#include <algorithm>
#include <cstdint>

namespace vk {
namespace video {
namespace vaapi {

namespace {

// The largest QP a QP bound may name: H.264 and H.265 QPs, AV1 quantizer indices.
uint32_t MaxQpOf(VAProfile profile) { return (profile == VAProfileAV1Profile0) ? 255u : 51u; }

// A buffer of bits as milliseconds at bitsPerSecond, rounded up, within [1, UINT32_MAX].
uint32_t MillisecondsOf(uint64_t bits, uint64_t bitsPerSecond) {
    const uint64_t ms = (bits * 1000 + bitsPerSecond - 1) / bitsPerSecond;
    return static_cast<uint32_t>(std::min<uint64_t>(std::max<uint64_t>(ms, 1), UINT32_MAX));
}

}  // namespace

bool VkVaEncodeRate::operator==(const VkVaEncodeRate& o) const {
    return (mode == o.mode) && (averageBitrate == o.averageBitrate) && (maxBitrate == o.maxBitrate) &&
           (frameRateNumerator == o.frameRateNumerator) && (frameRateDenominator == o.frameRateDenominator) &&
           (virtualBufferSizeInMs == o.virtualBufferSizeInMs) && (initialVirtualBufferSizeInMs == o.initialVirtualBufferSizeInMs) &&
           (qualityLevel == o.qualityLevel) && (gopFrameCount == o.gopFrameCount) && (idrPeriod == o.idrPeriod) &&
           (consecutiveBFrameCount == o.consecutiveBFrameCount) && (useMinQp == o.useMinQp) && (useMaxQp == o.useMaxQp) &&
           (minQp == o.minQp) && (maxQp == o.maxQp) && (maxFrameSize == o.maxFrameSize) && (dyadicLayers == o.dyadicLayers) &&
           (temporalLayers == o.temporalLayers) &&
           std::equal(layers.begin(), layers.end(), o.layers.begin(), o.layers.end(),
                      [](const enc::EncodeRateControl::Layer& a, const enc::EncodeRateControl::Layer& b) {
                          return (a.averageBitrate == b.averageBitrate) && (a.maxBitrate == b.maxBitrate) &&
                                 (a.frameRateNumerator == b.frameRateNumerator) &&
                                 (a.frameRateDenominator == b.frameRateDenominator);
                      });
}

void VkVaSetRateLayers(const VkVaEncodeConfig& config, const VkVaTemporalLayers& temporal, VkVaEncodeRate* rate) {
    rate->temporalLayers = temporal.count;
    const bool layered = (config.rateControlLayers > 1) && (temporal.count > 1) &&
                         (rate->mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
    if (!layered) {
        rate->layers.clear();
        rate->dyadicLayers = false;
        return;
    }
    rate->layers.resize(temporal.count);
    rate->dyadicLayers = temporal.Dyadic();
}

VkVaEncodeRate VkVaInitialRate(const VkVaEncodeConfig& config) {
    VkVaEncodeRate rate;
    switch (config.rateControl) {
        case VA_RC_CBR:
            rate.mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
            break;
        case VA_RC_VBR:
            rate.mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
            break;
        default:
            rate.mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
            break;
    }
    rate.qualityLevel = std::min(3u, (config.qualityLevels > 0) ? config.qualityLevels - 1 : 0u);
    return rate;
}

void VkVaApplySequenceRate(uint32_t intraPeriod, uint32_t idrPeriod, uint32_t ipPeriod, uint32_t bitsPerSecond,
                           VkVaEncodeRate* rate) {
    rate->gopFrameCount = intraPeriod;
    rate->idrPeriod = idrPeriod;
    rate->consecutiveBFrameCount = (ipPeriod > 1) ? ipPeriod - 1 : 0;
    if ((rate->maxBitrate == 0) && (bitsPerSecond != 0)) {
        rate->maxBitrate = bitsPerSecond;
        rate->averageBitrate = bitsPerSecond;
    }
}

bool VkVaApplyMiscRate(const VkVaEncodeConfig& config, const std::vector<const VkVaEncodeBuffer*>& misc, VkVaEncodeRate* rate,
                       bool* reset, std::string* error) {
    // The HRD's buffer in bits, applied after the rate control buffer, whichever comes first.
    const VAEncMiscParameterHRD* hrdSeen = nullptr;
    VAEncMiscParameterHRD hrdLast = {};
    for (const VkVaEncodeBuffer* miscBuffer : misc) {
        const VkVaEncodeBuffer& buffer = *miscBuffer;
        VAEncMiscParameterRateControl rc;
        VAEncMiscParameterFrameRate fps;
        VAEncMiscParameterHRD hrd;
        VAEncMiscParameterBufferQualityLevel quality;
        VAEncMiscParameterBufferMaxFrameSize frameSize;
        if (VkVaMiscAs(buffer, VAEncMiscParameterTypeRateControl, &rc)) {
            // With rate control layers the buffer's bitrate is its layer's; its other fields hold for all.
            const uint32_t layer = rc.rc_flags.bits.temporal_id;
            if (!rate->layers.empty() && (layer >= rate->layers.size())) {
                *error = "rate control: temporal_id " + std::to_string(layer) + " past the " + std::to_string(rate->layers.size()) +
                         " layers";
                return false;
            }
            uint64_t& maxBitrate = rate->layers.empty() ? rate->maxBitrate : rate->layers[layer].maxBitrate;
            uint64_t& averageBitrate = rate->layers.empty() ? rate->averageBitrate : rate->layers[layer].averageBitrate;
            if (rc.bits_per_second != 0) {
                maxBitrate = rc.bits_per_second;
                averageBitrate = rc.bits_per_second;
                if ((rate->mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) && (rc.target_percentage > 0) &&
                    (rc.target_percentage < 100)) {
                    averageBitrate = static_cast<uint64_t>(rc.bits_per_second) * rc.target_percentage / 100;
                }
            }
            if (rc.window_size != 0) {
                rate->virtualBufferSizeInMs = rc.window_size;
            }
            if ((rc.min_qp > MaxQpOf(config.profile)) || (rc.max_qp > MaxQpOf(config.profile))) {
                *error = "rate control: a QP bound past the codec's largest QP";
                return false;
            }
            if ((rc.min_qp != 0) && (rc.max_qp != 0) && (rc.min_qp > rc.max_qp)) {
                *error = "rate control: a minimum QP above the maximum";
                return false;
            }
            rate->useMinQp = (rc.min_qp != 0);
            rate->minQp = static_cast<int32_t>(rc.min_qp);
            rate->useMaxQp = (rc.max_qp != 0);
            rate->maxQp = static_cast<int32_t>(rc.max_qp);
            *reset = *reset || rc.rc_flags.bits.reset;
            rate->bitStuffing = !rc.rc_flags.bits.disable_bit_stuffing;
        } else if (VkVaMiscAs(buffer, VAEncMiscParameterTypeFrameRate, &fps)) {
            const uint32_t numerator = fps.framerate & 0xffff;
            const uint32_t denominator = (fps.framerate >> 16) & 0xffff;
            const uint32_t layer = fps.framerate_flags.bits.temporal_id;
            if (!rate->layers.empty() && (layer >= rate->layers.size())) {
                *error = "frame rate: temporal_id " + std::to_string(layer) + " past the " + std::to_string(rate->layers.size()) +
                         " layers";
                return false;
            }
            if (numerator != 0) {
                (rate->layers.empty() ? rate->frameRateNumerator : rate->layers[layer].frameRateNumerator) = numerator;
                (rate->layers.empty() ? rate->frameRateDenominator : rate->layers[layer].frameRateDenominator) =
                    (denominator != 0) ? denominator : 1;
            }
        } else if (VkVaMiscAs(buffer, VAEncMiscParameterTypeHRD, &hrd)) {
            hrdLast = hrd;
            hrdSeen = &hrdLast;
        } else if (VkVaMiscAs(buffer, VAEncMiscParameterTypeMaxFrameSize, &frameSize)) {
            // Bits to whole bytes, rounded down so a frame under the byte bound is under the bit bound; a
            // bound under one byte is one byte, 0 none.
            rate->maxFrameSize = (frameSize.max_frame_size == 0) ? 0 : std::max<uint32_t>(frameSize.max_frame_size / 8, 1);
        } else if (VkVaMiscAs(buffer, VAEncMiscParameterTypeQualityLevel, &quality)) {
            const uint32_t levels = config.qualityLevels;
            if ((quality.quality_level >= 1) && (quality.quality_level <= levels)) {
                // VA level 1 is the best; Vulkan's highest level is.
                rate->qualityLevel = levels - quality.quality_level;
            }
        }
    }
    // Per layer: every layer has a bitrate, a layer without a frame rate takes the stream's, and the
    // stream's bitrates are the layers' sums.
    if (!rate->layers.empty()) {
        rate->averageBitrate = 0;
        rate->maxBitrate = 0;
        for (size_t i = 0; i < rate->layers.size(); i++) {
            enc::EncodeRateControl::Layer& l = rate->layers[i];
            if (l.maxBitrate == 0) {
                *error = "rate control without a bitrate for temporal layer " + std::to_string(i);
                return false;
            }
            if (l.frameRateNumerator == 0) {
                l.frameRateNumerator = rate->frameRateNumerator;
                l.frameRateDenominator = rate->frameRateDenominator;
            }
            rate->averageBitrate += l.averageBitrate;
            rate->maxBitrate += l.maxBitrate;
        }
    }
    // Vulkan states the virtual buffer in milliseconds of the average bitrate
    // (VkVideoEncodeRateControlInfoKHR::virtualBufferSizeInMs), which a VBR stream's peak would shrink.
    if ((hrdSeen != nullptr) && (hrdSeen->buffer_size != 0) && (rate->averageBitrate != 0)) {
        rate->virtualBufferSizeInMs = MillisecondsOf(hrdSeen->buffer_size, rate->averageBitrate);
        rate->initialVirtualBufferSizeInMs =
            (hrdSeen->initial_buffer_fullness != 0) ? MillisecondsOf(hrdSeen->initial_buffer_fullness, rate->averageBitrate) : 0;
    }
    if (rate->mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) {
        rate->averageBitrate = 0;
        rate->maxBitrate = 0;
    } else if (rate->maxBitrate == 0) {
        *error = "rate control without a bitrate";
        return false;
    }
    return true;
}

void VkVaRateControlOf(const VkVaEncodeRate& rate, const VkVaEncodeRate& sent, bool sessionStarted, bool reset,
                       enc::EncodeRateControl* rc) {
    rc->mode = rate.mode;
    rc->averageBitrate = rate.averageBitrate;
    rc->maxBitrate = rate.maxBitrate;
    rc->frameRateNumerator = rate.frameRateNumerator;
    rc->frameRateDenominator = rate.frameRateDenominator;
    // Vulkan takes an initial occupancy below the buffer's size (VkVideoEncodeRateControlInfoKHR): a
    // buffer the client starts full starts one millisecond short of full.
    rc->virtualBufferSizeInMs = std::max<uint32_t>(rate.virtualBufferSizeInMs, 1);
    rc->initialVirtualBufferSizeInMs = std::min(rate.initialVirtualBufferSizeInMs, rc->virtualBufferSizeInMs - 1);
    rc->qualityLevel = rate.qualityLevel;
    rc->gopFrameCount = rate.gopFrameCount;
    rc->idrPeriod = rate.idrPeriod;
    rc->consecutiveBFrameCount = rate.consecutiveBFrameCount;
    rc->useMinQp = rate.useMinQp;
    rc->useMaxQp = rate.useMaxQp;
    rc->minQp = rate.minQp;
    rc->maxQp = rate.maxQp;
    rc->maxFrameSize = (rate.mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) ? rate.maxFrameSize : 0;
    // Filler keeps one stream's bitrate; with rate control layers no single bitrate holds for the stream.
    rc->fillerData = (rate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) && rate.bitStuffing && rate.layers.empty();
    rc->layers = rate.layers;
    rc->dyadicLayers = rate.dyadicLayers;
    rc->temporalLayers = rate.temporalLayers;
    rc->control = 0;
    if (!sessionStarted || reset) {
        rc->control = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR |
                      VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR;
    } else if (rate != sent) {
        rc->control = VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR;
    }
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
