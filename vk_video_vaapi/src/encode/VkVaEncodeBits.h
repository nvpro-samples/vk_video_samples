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
 * VkVaEncodeBits.h: reading the syntax of an application's packed headers, and writing small units.
 *
 * VkVaRbspReader reads a NAL unit's payload after its emulation prevention bytes are removed (H.264
 * 7.4.1, H.265 7.4.2), or an AV1 OBU's payload as it is. Every read checks the end: a header cut
 * short is an error, never a value. VkVaBitWriter writes the bits of a header the driver builds.
 */

#ifndef VK_VA_ENCODE_BITS_H_
#define VK_VA_ENCODE_BITS_H_

#if VA_API_SUPPORT

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

// The RBSP of a NAL unit: its bytes without the emulation prevention bytes.
inline std::vector<uint8_t> VkVaRbspOf(const uint8_t* nal, size_t size) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(size);
    size_t zeros = 0;
    for (size_t i = 0; i < size; i++) {
        if ((zeros >= 2) && (nal[i] == 0x03)) {
            zeros = 0;
            continue;
        }
        zeros = (nal[i] == 0) ? zeros + 1 : 0;
        rbsp.push_back(nal[i]);
    }
    return rbsp;
}

// A NAL unit's bytes with emulation prevention bytes inserted where three bytes would otherwise form
// a start code or an emulated one (00 00 0x, x < 4).
inline std::vector<uint8_t> VkVaEscapeRbsp(const uint8_t* rbsp, size_t size) {
    std::vector<uint8_t> nal;
    nal.reserve(size + size / 64 + 1);
    size_t zeros = 0;
    for (size_t i = 0; i < size; i++) {
        if ((zeros >= 2) && (rbsp[i] <= 0x03)) {
            nal.push_back(0x03);
            zeros = 0;
        }
        zeros = (rbsp[i] == 0) ? zeros + 1 : 0;
        nal.push_back(rbsp[i]);
    }
    return nal;
}

class VkVaRbspReader {
   public:
    VkVaRbspReader(const uint8_t* data, size_t size) : m_data(data), m_bits(size * 8) {}

    bool Read(uint32_t count, uint32_t* value) {
        *value = 0;
        if ((count > 32) || (m_position + count > m_bits)) {
            return false;
        }
        for (uint32_t i = 0; i < count; i++, m_position++) {
            *value = (*value << 1) | ((m_data[m_position >> 3] >> (7 - (m_position & 7))) & 1u);
        }
        return true;
    }

    bool Flag(bool* flag) {
        uint32_t bit = 0;
        const bool ok = Read(1, &bit);
        *flag = (bit != 0);
        return ok;
    }

    // ue(v): H.264 9.1, H.265 9.2.
    bool Ue(uint32_t* value) {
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
    bool Se(int32_t* value) {
        uint32_t code = 0;
        if (!Ue(&code)) {
            return false;
        }
        *value = (code & 1u) ? static_cast<int32_t>((code >> 1) + 1) : -static_cast<int32_t>(code >> 1);
        return true;
    }

    bool Skip(size_t count) {
        if (m_position + count > m_bits) {
            return false;
        }
        m_position += count;
        return true;
    }

    // more_rbsp_data(): H.264 7.2, H.265 7.2. Data remains before the rbsp_stop_one_bit, the last 1 bit
    // of the payload.
    bool MoreRbspData() const {
        size_t last = m_bits;
        while ((last > 0) && !((m_data[(last - 1) >> 3] >> (7 - ((last - 1) & 7))) & 1u)) {
            last--;
        }
        return (last > 0) && (m_position < last - 1);
    }

    size_t Position() const { return m_position; }
    size_t BitsLeft() const { return m_bits - m_position; }

   private:
    const uint8_t* m_data;
    size_t m_bits;
    size_t m_position = 0;
};

// A syntax reader that remembers the first failure, so a parser reads on and checks once. A value
// past a bound the syntax states is a failure, as a read past the end is.
class VkVaSyntaxReader {
   public:
    VkVaSyntaxReader(const uint8_t* data, size_t size) : m_bits(data, size) {}

    uint32_t U(uint32_t count) {
        uint32_t value = 0;
        m_ok = m_ok && m_bits.Read(count, &value);
        return value;
    }
    bool F() { return U(1) != 0; }
    uint32_t Ue() {
        uint32_t value = 0;
        m_ok = m_ok && m_bits.Ue(&value);
        return value;
    }
    int32_t Se() {
        int32_t value = 0;
        m_ok = m_ok && m_bits.Se(&value);
        return value;
    }
    // A value past its bound fails the unit and reads as 0: the unit is refused, and no caller holds a value
    // its type cannot (an enum's range).
    uint32_t UeMax(uint32_t max) {
        const uint32_t value = Ue();
        const bool in = value <= max;
        m_ok = m_ok && in;
        return in ? value : 0;
    }
    int32_t SeRange(int32_t min, int32_t max) {
        const int32_t value = Se();
        const bool in = (value >= min) && (value <= max);
        m_ok = m_ok && in;
        return in ? value : 0;
    }
    bool Skip(size_t count) {
        m_ok = m_ok && m_bits.Skip(count);
        return m_ok;
    }
    // A condition the syntax states on values already read, such as a field that must not be zero.
    void Require(bool condition) { m_ok = m_ok && condition; }
    bool MoreRbspData() const { return m_bits.MoreRbspData(); }
    bool Ok() const { return m_ok; }
    size_t Position() const { return m_bits.Position(); }
    size_t BitsLeft() const { return m_bits.BitsLeft(); }

   private:
    VkVaRbspReader m_bits;
    bool m_ok = true;
};

class VkVaBitWriter {
   public:
    void Write(uint32_t count, uint32_t value) {
        for (uint32_t i = count; i > 0; i--) {
            Bit((value >> (i - 1)) & 1u);
        }
    }
    void Bit(uint32_t bit) {
        if ((m_bits & 7) == 0) {
            m_bytes.push_back(0);
        }
        m_bytes.back() |= static_cast<uint8_t>((bit & 1u) << (7 - (m_bits & 7)));
        m_bits++;
    }
    void Ue(uint32_t value) {
        const uint64_t code = static_cast<uint64_t>(value) + 1;
        uint32_t length = 0;
        while ((code >> (length + 1)) != 0) {
            length++;
        }
        Write(length, 0);
        for (uint32_t i = length + 1; i > 0; i--) {
            Bit(static_cast<uint32_t>((code >> (i - 1)) & 1u));
        }
    }
    void Se(int32_t value) {
        Ue((value > 0) ? static_cast<uint32_t>(2 * value - 1) : static_cast<uint32_t>(-2 * static_cast<int64_t>(value)));
    }
    // rbsp_trailing_bits(): a 1, then zeros to the byte boundary.
    void TrailingBits() {
        Bit(1);
        while (m_bits & 7) {
            Bit(0);
        }
    }
    size_t BitCount() const { return m_bits; }
    const std::vector<uint8_t>& Bytes() const { return m_bytes; }

   private:
    std::vector<uint8_t> m_bytes;
    size_t m_bits = 0;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_BITS_H_
