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
 * VkVideoEncodeFiller.h: filler data that keeps a constant bit rate.
 *
 * Under a constant bit rate the coded picture buffer of the hypothetical reference decoder (H.264 Annex C,
 * H.265 Annex C) fills at the bitrate and loses each picture's bits when the picture is removed; with
 * cbr_flag 1 it must never overflow. An encoder that codes a picture smaller than the bits arriving
 * before the next removal leaves the buffer to overflow unless filler follows the picture: a filler data
 * NAL unit in H.264 and H.265, a padding OBU in AV1. Vulkan has no control for it, so the encode context
 * appends it (EncodeRateControl::fillerData). Every implementation's rate control reaches the bitrate
 * only on content that needs the bits: a still picture codes in a fraction of them.
 */

#ifndef VK_VIDEO_ENCODE_FILLER_H_
#define VK_VIDEO_ENCODE_FILLER_H_

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace enc {

// The size of the smallest filler unit of codec: an H.264 filler data NAL unit (a four-byte start code,
// the NAL unit header, rbsp_trailing_bits()), the H.265 one (its two-byte header), an AV1 padding OBU
// (its header and a one-byte obu_size).
inline uint32_t MinFillerBytes(VkVideoCodecOperationFlagBitsKHR codec) {
    switch (codec) {
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
            return 7;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR:
            return 2;
        default:
            return 6;
    }
}

// A filler unit of codec of size bytes, at least MinFillerBytes(codec); an AV1 padding OBU is one byte
// longer where no payload length gives size exactly (a longer obu_size field). The H.264 and H.265 units
// are filler_data_rbsp(): 0xff bytes and rbsp_trailing_bits() (7.3.2.7, 7.3.2.8), TemporalId 0; the AV1
// unit is padding_obu() with an obu_size: padding bytes 0, then trailing_bits(), which every OBU of a
// nonzero obu_size but tile groups and frames ends with (5.3.1, 5.7).
inline std::vector<uint8_t> FillerUnit(VkVideoCodecOperationFlagBitsKHR codec, uint32_t size) {
    size = std::max(size, MinFillerBytes(codec));
    std::vector<uint8_t> unit;
    unit.reserve(size + 1);
    if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        const auto obuBytes = [](uint32_t payload) {
            uint32_t bytes = 1 + payload;  // the OBU header and the padding
            do {
                bytes++;  // a byte of obu_size
                payload >>= 7;
            } while (payload);
            return bytes;
        };
        uint32_t payload = size - 2;
        while ((payload > 0) && (obuBytes(payload) > size)) {
            payload--;
        }
        if (obuBytes(payload) < size) {
            payload++;
        }
        unit.push_back(static_cast<uint8_t>((15u << 3) | 0x2));  // OBU_PADDING, obu_has_size_field
        uint32_t value = payload;
        do {
            const uint8_t byte = value & 0x7f;
            value >>= 7;
            unit.push_back(static_cast<uint8_t>(byte | (value ? 0x80 : 0)));
        } while (value);
        if (payload > 0) {
            unit.insert(unit.end(), payload - 1, 0);
            unit.push_back(0x80);  // trailing_one_bit, then trailing_zero_bits
        }
        return unit;
    }
    const bool h265 = (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR);
    unit = {0, 0, 0, 1};
    if (h265) {
        unit.push_back(38u << 1);  // FD_NUT
        unit.push_back(1);         // nuh_temporal_id_plus1
    } else {
        unit.push_back(12);  // nal_ref_idc 0, filler data
    }
    unit.insert(unit.end(), size - MinFillerBytes(codec), 0xff);
    unit.push_back(0x80);
    return unit;
}

// The coded picture buffer of a constant bit rate stream, in coding order: After() takes each picture's
// size and returns the filler bytes that must follow it. The buffer holds virtualBufferSizeInMs of the
// bitrate, starts initialVirtualBufferSizeInMs full, and starts again at a rate control reset or when
// the rate control stops asking for filler. One frame interval of bits arrives per shown picture: an AV1
// frame that is not shown leaves the buffer with the shown frame of its temporal unit.
class CbrFiller {
   public:
    // The filler that follows a picture of pictureBytes (every unit of its access unit) coded under rate,
    // at most maxFiller bytes: less leaves the buffer to overflow by the rest, none below the smallest unit.
    // A picture that is not shown gets none; its bits leave with the next shown picture.
    uint32_t After(VkVideoCodecOperationFlagBitsKHR codec, const EncodeRateControl& rate, uint64_t pictureBytes,
                   uint64_t maxFiller = UINT32_MAX, bool shown = true) {
        const bool cbr = rate.fillerData && (rate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) &&
                         (rate.averageBitrate != 0) && (rate.frameRateNumerator != 0) && (rate.frameRateDenominator != 0) &&
                         (rate.virtualBufferSizeInMs != 0);
        if (!cbr) {
            m_started = false;
            m_hiddenBytes = 0;
            return 0;
        }
        if (!shown) {
            m_hiddenBytes += pictureBytes;
            return 0;
        }
        pictureBytes += m_hiddenBytes;
        m_hiddenBytes = 0;
        const double bitrate = static_cast<double>(rate.averageBitrate);
        const double arrival = bitrate * rate.frameRateDenominator / rate.frameRateNumerator;
        const double size = bitrate * rate.virtualBufferSizeInMs / 1000.0;
        if (!m_started || (rate.control & VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR)) {
            // The bits in the buffer when the first picture is removed.
            m_fullness = std::min(bitrate * rate.initialVirtualBufferSizeInMs / 1000.0, size);
            m_started = true;
        } else {
            m_fullness = std::min(m_fullness + arrival, size);
        }
        // The picture leaves; a buffer that holds too few bits for it underflows, and the decoder waits.
        m_fullness = std::max(m_fullness - 8.0 * static_cast<double>(pictureBytes), 0.0);
        const double excess = m_fullness + arrival - size;
        if (excess <= 0) {
            return 0;
        }
        uint64_t filler = std::max<uint64_t>(static_cast<uint64_t>(std::ceil(excess / 8.0)), MinFillerBytes(codec));
        filler = std::min<uint64_t>(filler, maxFiller);
        if (filler < MinFillerBytes(codec)) {
            return 0;
        }
        m_fullness = std::max(m_fullness - 8.0 * static_cast<double>(filler), 0.0);
        return static_cast<uint32_t>(filler);
    }

    void Reset() {
        m_started = false;
        m_hiddenBytes = 0;
    }

   private:
    bool m_started = false;
    double m_fullness = 0;       // bits in the buffer after the last removal
    uint64_t m_hiddenBytes = 0;  // pictures not shown since the last shown one
};

}  // namespace enc
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_ENCODE_FILLER_H_
