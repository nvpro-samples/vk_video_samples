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
 * VkVideoEncodeRangeExtensions.h: the profile an H.265 format range extensions stream names.
 *
 * general_profile_idc 4 stands for all the format range extensions profiles. Nine constraint flags of
 * profile_tier_level() tell which one a stream conforms to (H.265 7.3.3, Table A.2), and decoders choose by them. With
 * all nine 0 a stream names none of the profiles, and a hardware decoder refuses it. StdVideoH265ProfileTierLevel has no
 * members for the flags, so an implementation that codes parameter sets from it has nothing to code. The encode context
 * writes the flags into the implementation's parameter sets.
 */

#ifndef VK_VIDEO_ENCODE_RANGE_EXTENSIONS_H_
#define VK_VIDEO_ENCODE_RANGE_EXTENSIONS_H_

#include <vk_video/vulkan_video_codec_h265std.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vk {
namespace video {
namespace enc {

// The nine flags of a sequence, from general_max_12bit_constraint_flag in bit 8 to general_lower_bit_rate_constraint_flag
// in bit 0, in the order the syntax codes them: those of the first profile of Main 12, Main 4:2:2 10, Main 4:2:2 12,
// Main 4:4:4, Main 4:4:4 10 and Main 4:4:4 12 that has the sequence's chroma format and bit depths. 0 for a sequence of
// another general_profile_idc, and for one none of the six has.
inline uint32_t RangeExtensionsFlags(const StdVideoH265SequenceParameterSet& sps, StdVideoH265ProfileIdc profile) {
    const uint32_t depth =
        8u + ((sps.bit_depth_luma_minus8 > sps.bit_depth_chroma_minus8) ? sps.bit_depth_luma_minus8 : sps.bit_depth_chroma_minus8);
    if ((profile != STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS) || (depth > 12)) {
        return 0;
    }
    // max_12bit, max_10bit, max_8bit, max_422chroma, max_420chroma, max_monochrome, intra, one_picture_only,
    // lower_bit_rate.
    switch (sps.chroma_format_idc) {
        case STD_VIDEO_H265_CHROMA_FORMAT_IDC_420:
            return 0b100110001;
        case STD_VIDEO_H265_CHROMA_FORMAT_IDC_422:
            return (depth <= 10) ? 0b110100001 : 0b100100001;
        case STD_VIDEO_H265_CHROMA_FORMAT_IDC_444:
            return (depth == 8) ? 0b111000001 : (depth <= 10) ? 0b110000001 : 0b100000001;
        default:
            return 0;
    }
}

// Parameter sets in the byte stream format (H.265 Annex B) with flags (RangeExtensionsFlags) in each VPS and SPS of
// general_profile_idc 4 that has all nine 0. Every other unit stays as it is.
inline std::vector<uint8_t> WithRangeExtensionsFlags(const std::vector<uint8_t>& sets, uint32_t flags) {
    // The next start code, 00 00 01, from a position on, or the end.
    const auto startCode = [&sets](size_t from) {
        for (size_t i = from; i + 3 <= sets.size(); i++) {
            if ((sets[i] == 0) && (sets[i + 1] == 0) && (sets[i + 2] == 1)) {
                return i;
            }
        }
        return sets.size();
    };
    const auto at = [&sets](size_t position) { return sets.begin() + static_cast<std::ptrdiff_t>(position); };
    size_t begin = startCode(0);
    std::vector<uint8_t> out(sets.begin(), at(begin));
    while (begin < sets.size()) {
        const size_t end = startCode(begin + 3);
        // The unit ends before the zero bytes that precede the next start code.
        size_t last = end;
        while ((last > begin + 3) && (sets[last - 1] == 0)) {
            last--;
        }
        // Its bytes without the emulation prevention bytes (7.4.2).
        std::vector<uint8_t> unit;
        uint32_t zeros = 0;
        for (size_t i = begin + 3; i < last; i++) {
            if ((zeros >= 2) && (sets[i] == 3)) {
                zeros = 0;
                continue;
            }
            zeros = (sets[i] == 0) ? zeros + 1 : 0;
            unit.push_back(sets[i]);
        }
        // profile_tier_level() follows the two bytes of the NAL unit header and four bytes of a VPS or one of an SPS.
        // The flags are the last four bits of its sixth byte and the first five of its seventh.
        constexpr uint32_t vps = 32;
        constexpr uint32_t sps = 33;
        const uint32_t type = unit.empty() ? 0u : (unit[0] >> 1) & 0x3fu;
        const size_t profile = (type == vps) ? 6 : 3;
        if (((type == vps) || (type == sps)) && (unit.size() > profile + 6) &&
            ((unit[profile] & 0x1f) == STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS) && ((unit[profile + 5] & 0x0f) == 0) &&
            ((unit[profile + 6] & 0xf8) == 0)) {
            unit[profile + 5] = static_cast<uint8_t>(unit[profile + 5] | (flags >> 5));
            unit[profile + 6] = static_cast<uint8_t>(unit[profile + 6] | ((flags & 0x1f) << 3));
            out.insert(out.end(), {0, 0, 1});
            zeros = 0;
            for (const uint8_t byte : unit) {
                if ((zeros >= 2) && (byte <= 3)) {
                    out.push_back(3);
                    zeros = 0;
                }
                zeros = (byte == 0) ? zeros + 1 : 0;
                out.push_back(byte);
            }
            out.insert(out.end(), at(last), at(end));
        } else {
            out.insert(out.end(), at(begin), at(end));
        }
        begin = end;
    }
    return out;
}

}  // namespace enc
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_ENCODE_RANGE_EXTENSIONS_H_
