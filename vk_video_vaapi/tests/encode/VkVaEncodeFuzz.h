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
 * VkVaEncodeFuzz.h: the input of the encode translators' fuzz targets, and its seeds from captures.
 *
 * An input is one encode context of one codec: its configuration and its pictures, each the input
 * surface and the buffers of a vaEndPicture, in call order. Every field is little endian.
 *
 *   header, 8 bytes:
 *     profile    the configuration's VA profile, as an index into the codec's profiles (modulo their count)
 *     flags      bit 0: VAEntrypointEncSliceLP; bit 1: a 10-bit RT format, for a profile that has 8 and
 *                10 bits; bits 2-3: the rate control, 0 CQP, 1 CBR, 2 VBR, 3 CQP; bit 4: a device with
 *                quantization delta maps and intra refresh as the RTX 5080 has them (VkVaEncodeConfig's
 *                device fields), where clear is one with neither
 *     packed     VAConfigAttribEncPackedHeaders, the low five bits
 *     levels     VAConfigAttribEncQualityRange, 1 to 8 (0 is 1)
 *     width      16 bits, the context's width (0 is 16)
 *     height     16 bits, the context's height (0 is 16)
 *   then records to the end:
 *     op         bit 0 clear: a picture; set: the application destroyed a surface
 *     surface    32 bits: the picture's input surface, or the destroyed one
 *     a picture then has:
 *     count      the number of buffers, at most 64
 *     each buffer: type (32 bits, a VABufferType), element size (32 bits, at most 1 MiB), element count
 *                (16 bits), then the bytes; an input that ends inside a buffer gives the buffer the elements
 *                that are there.
 *
 * A capture's encode context becomes a seed: its configuration, its pictures and the surfaces the
 * application destroyed, in the capture's order.
 */

#ifndef VK_VA_ENCODE_FUZZ_H_
#define VK_VA_ENCODE_FUZZ_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include <cstdint>
#include <vector>

#include "VkVaEncodeCaps.h"
#include "VkVaEncodeCapture.h"
#include "VkVaEncodeInput.h"
#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

struct VkVaFuzzRecord {
    bool destroy = false;  // the application destroyed surface
    uint32_t surface = 0;
    std::vector<VkVaTraceBuffer> buffers;
};

struct VkVaFuzzInput {
    VkVaEncodeConfig config;
    std::vector<VkVaFuzzRecord> records;
};

// The VA profiles of a codec, in the order the header's profile index names them.
inline const std::vector<VAProfile>& VkVaFuzzProfiles(VkVaCaptureCodec codec) {
    static const std::vector<VAProfile> h264 = {
        VAProfileH264ConstrainedBaseline, VAProfileH264Main, VAProfileH264High, VkVaProfileH264High10, VkVaProfileH264High422,
        VkVaProfileH264High444Predictive};
    static const std::vector<VAProfile> h265 = {VAProfileHEVCMain, VAProfileHEVCMain10, VAProfileHEVCMain422_10,
                                                VAProfileHEVCMain444, VAProfileHEVCMain444_10};
    static const std::vector<VAProfile> av1 = {VAProfileAV1Profile0};
    return (codec == VkVaCaptureCodec::H264) ? h264 : (codec == VkVaCaptureCodec::H265) ? h265 : av1;
}

// The RT format a profile encodes at 10 bits (deep) or at 8 bits; the one it has for a profile of one depth.
inline uint32_t VkVaFuzzRtFormat(VAProfile profile, bool deep) {
    uint32_t rtFormat = 0;
    for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
        VkVaEncodeProfile encodeProfile;
        const bool wanted = (video.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) == deep;
        if (VkVaEncodeProfileOf(profile, VAEntrypointEncSlice, video.rtFormat, &encodeProfile) && (wanted || (rtFormat == 0))) {
            rtFormat = video.rtFormat;
        }
    }
    return rtFormat;
}

namespace fuzz_detail {

class Reader {
   public:
    Reader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}
    size_t Left() const { return m_size - m_offset; }
    bool U8(uint32_t* v) {
        if (Left() < 1) {
            return false;
        }
        *v = m_data[m_offset++];
        return true;
    }
    bool U16(uint32_t* v) {
        if (Left() < 2) {
            return false;
        }
        *v = m_data[m_offset] | (m_data[m_offset + 1] << 8);
        m_offset += 2;
        return true;
    }
    bool U32(uint32_t* v) {
        if (Left() < 4) {
            return false;
        }
        *v = m_data[m_offset] | (m_data[m_offset + 1] << 8) | (m_data[m_offset + 2] << 16) |
             (static_cast<uint32_t>(m_data[m_offset + 3]) << 24);
        m_offset += 4;
        return true;
    }
    const uint8_t* Take(size_t n) {
        const uint8_t* p = m_data + m_offset;
        m_offset += n;
        return p;
    }

   private:
    const uint8_t* m_data;
    size_t m_size;
    size_t m_offset = 0;
};

inline void Put8(std::vector<uint8_t>& out, uint32_t v) { out.push_back(static_cast<uint8_t>(v)); }
inline void Put16(std::vector<uint8_t>& out, uint32_t v) {
    Put8(out, v);
    Put8(out, v >> 8);
}
inline void Put32(std::vector<uint8_t>& out, uint32_t v) {
    Put16(out, v);
    Put16(out, v >> 16);
}

}  // namespace fuzz_detail

constexpr uint32_t kVkVaFuzzMaxBuffers = 64;
constexpr uint32_t kVkVaFuzzMaxElementSize = 1u << 20;

// The input of a fuzz target of codec; false for an input too short for its header.
inline bool VkVaFuzzDecode(const uint8_t* data, size_t size, VkVaCaptureCodec codec, VkVaFuzzInput* input) {
    fuzz_detail::Reader r(data, size);
    uint32_t profile = 0, flags = 0, packed = 0, levels = 0, width = 0, height = 0;
    if (!r.U8(&profile) || !r.U8(&flags) || !r.U8(&packed) || !r.U8(&levels) || !r.U16(&width) || !r.U16(&height)) {
        return false;
    }
    const std::vector<VAProfile>& profiles = VkVaFuzzProfiles(codec);
    VkVaEncodeConfig& config = input->config;
    config.profile = profiles[profile % profiles.size()];
    config.entrypoint = (flags & 1) ? VAEntrypointEncSliceLP : VAEntrypointEncSlice;
    config.rtFormat = VkVaFuzzRtFormat(config.profile, (flags & 2) != 0);
    const uint32_t rc = (flags >> 2) & 3;
    config.rateControl = (rc == 1) ? VA_RC_CBR : (rc == 2) ? VA_RC_VBR : VA_RC_CQP;
    config.packedHeaders = packed & 0x1f;
    config.qualityLevels = (levels == 0) ? 1 : ((levels > 8) ? 8 : levels);
    config.width = (width == 0) ? 16 : width;
    config.height = (height == 0) ? 16 : height;
    const bool maps = (flags & 0x10) != 0;
    config.deltaMap = maps;
    config.maxIntraRefreshCycle = maps ? 64 : 0;
    config.intraRefreshRowHeight = !maps ? 0 : (codec == VkVaCaptureCodec::H265) ? 32 : (codec == VkVaCaptureCodec::AV1) ? 64 : 16;
    input->records.clear();
    uint32_t op = 0;
    while (r.U8(&op)) {
        VkVaFuzzRecord record;
        record.destroy = (op & 1) != 0;
        if (!r.U32(&record.surface)) {
            break;
        }
        if (!record.destroy) {
            uint32_t count = 0;
            if (!r.U8(&count)) {
                break;
            }
            count = (count > kVkVaFuzzMaxBuffers) ? kVkVaFuzzMaxBuffers : count;
            for (uint32_t i = 0; i < count; i++) {
                VkVaTraceBuffer buffer;
                uint32_t elements = 0;
                if (!r.U32(&buffer.type) || !r.U32(&buffer.elementSize) || !r.U16(&elements)) {
                    break;
                }
                if ((buffer.elementSize == 0) || (buffer.elementSize > kVkVaFuzzMaxElementSize)) {
                    buffer.elementSize = 1;
                    elements = 0;
                }
                const size_t available = r.Left() / buffer.elementSize;
                buffer.numElements = static_cast<uint32_t>((elements < available) ? elements : available);
                const size_t bytes = static_cast<size_t>(buffer.elementSize) * buffer.numElements;
                const uint8_t* p = r.Take(bytes);
                buffer.bytes.assign(p, p + bytes);
                record.buffers.push_back(std::move(buffer));
            }
        }
        input->records.push_back(std::move(record));
    }
    return true;
}

// The fuzz input of an encode configuration and its records: the inverse of VkVaFuzzDecode for the
// configurations it can name.
inline std::vector<uint8_t> VkVaFuzzEncode(const VkVaFuzzInput& input, VkVaCaptureCodec codec) {
    using namespace fuzz_detail;
    std::vector<uint8_t> out;
    const std::vector<VAProfile>& profiles = VkVaFuzzProfiles(codec);
    uint32_t profile = 0;
    for (uint32_t i = 0; i < profiles.size(); i++) {
        if (profiles[i] == input.config.profile) {
            profile = i;
        }
    }
    const uint32_t rc = (input.config.rateControl == VA_RC_CBR) ? 1 : (input.config.rateControl == VA_RC_VBR) ? 2 : 0;
    const VkVaVideoFormat* const video = VkVaFindVideoFormat(input.config.rtFormat);
    const bool deep = (video != nullptr) && (video->bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR);
    Put8(out, profile);
    Put8(out, ((input.config.entrypoint == VAEntrypointEncSliceLP) ? 1 : 0) | (deep ? 2 : 0) | (rc << 2) |
                  (input.config.deltaMap ? 0x10 : 0));
    Put8(out, input.config.packedHeaders);
    Put8(out, input.config.qualityLevels);
    Put16(out, input.config.width);
    Put16(out, input.config.height);
    for (const VkVaFuzzRecord& record : input.records) {
        Put8(out, record.destroy ? 1 : 0);
        Put32(out, record.surface);
        if (record.destroy) {
            continue;
        }
        const size_t count = (record.buffers.size() > kVkVaFuzzMaxBuffers) ? kVkVaFuzzMaxBuffers : record.buffers.size();
        Put8(out, static_cast<uint32_t>(count));
        for (size_t i = 0; i < count; i++) {
            const VkVaTraceBuffer& buffer = record.buffers[i];
            Put32(out, buffer.type);
            Put32(out, buffer.elementSize);
            Put16(out, buffer.numElements);
            out.insert(out.end(), buffer.bytes.begin(), buffer.bytes.end());
        }
    }
    return out;
}

// The encode input of a picture record; its buffers point into the record.
inline VkVaEncodeInput VkVaFuzzEncodeInputOf(const VkVaFuzzRecord& record) {
    VkVaEncodeInput in;
    in.input = record.surface;
    for (const VkVaTraceBuffer& b : record.buffers) {
        VkVaEncodeBuffer buffer;
        buffer.type = b.type;
        buffer.elementSize = b.elementSize;
        buffer.numElements = b.numElements;
        buffer.data = b.bytes.data();
        in.buffers.push_back(buffer);
    }
    return in;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_FUZZ_H_
