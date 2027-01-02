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
 * VkVaHeaderBits.h: the bits of an H.264 or H.265 slice header, for the reference-state builders.
 *
 * VA leaves a few values of a picture's reference state in the slice header only: the H.265
 * RefPicSetLtCurr order, and the H.264 LongTermFrameIdx a picture's dec_ref_pic_marking() assigns.
 * The builders read them from the NAL unit in the slice data buffer.
 */

#ifndef VK_VA_HEADER_BITS_H_
#define VK_VA_HEADER_BITS_H_

#if VA_API_SUPPORT

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

// The bits of a slice header, read after its emulation prevention bytes are removed.
class VkVaHeaderBits {
   public:
    VkVaHeaderBits(const uint8_t* nal, size_t size) {
        // H.264 7.4.1, H.265 7.4.2: a 0x03 that follows two zero bytes is an emulation prevention byte.
        size_t zeros = 0;
        for (size_t i = 0; (i < size) && (m_bytes.size() < kMaxHeaderBytes); i++) {
            if ((zeros >= 2) && (nal[i] == 0x03)) {
                zeros = 0;
                continue;
            }
            zeros = (nal[i] == 0) ? zeros + 1 : 0;
            m_bytes.push_back(nal[i]);
        }
    }

    bool Read(uint32_t count, uint32_t* value) {
        *value = 0;
        if ((count > 32) || (m_position + count > m_bytes.size() * 8)) {
            return false;
        }
        for (uint32_t i = 0; i < count; i++, m_position++) {
            *value = (*value << 1) | ((m_bytes[m_position >> 3] >> (7 - (m_position & 7))) & 1u);
        }
        return true;
    }

    // The bits read so far.
    size_t Position() const { return m_position; }

    bool Skip(size_t count) {
        if (m_position + count > m_bytes.size() * 8) {
            return false;
        }
        m_position += count;
        return true;
    }

    // ue(v): H.264 9.1, H.265 9.2.
    bool ReadUe(uint32_t* value) {
        uint32_t zeros = 0;
        uint32_t bit = 0;
        while (Read(1, &bit) && !bit) {
            if (++zeros > 31) {
                return false;
            }
        }
        uint32_t suffix = 0;
        if (!bit || !Read(zeros, &suffix)) {
            return false;
        }
        *value = static_cast<uint32_t>((1ull << zeros) - 1 + suffix);
        return true;
    }

    // se(v): H.264 9.1.1, H.265 9.2.2.
    bool ReadSe(int32_t* value) {
        uint32_t code = 0;
        if (!ReadUe(&code)) {
            return false;
        }
        *value = (code & 1u) ? static_cast<int32_t>((code >> 1) + 1) : -static_cast<int32_t>(code >> 1);
        return true;
    }

   private:
    // A header ends long before this: an H.265 header up to its long-term entries holds at most a
    // short-term set of 16 pictures, an H.264 header up to dec_ref_pic_marking() at most two weight
    // tables of 32 entries.
    static constexpr size_t kMaxHeaderBytes = 1024;
    std::vector<uint8_t> m_bytes;
    size_t m_position = 0;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_HEADER_BITS_H_
