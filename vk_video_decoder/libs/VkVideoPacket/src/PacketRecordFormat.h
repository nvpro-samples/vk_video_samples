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

// The record file's layout, shared by the recorder, the replay parser and the trace of a record.
//
// The file starts with kRecordMagic. Each record follows as a 32-bit kind, 32 zero bits, a 64-bit
// payload size and the payload. Structures are stored as the build lays them out.

#ifndef VKVIDEO_PACKET_RECORD_FORMAT_H_
#define VKVIDEO_PACKET_RECORD_FORMAT_H_

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <type_traits>
#include <vector>

#include "vkvideo_packet/PacketBlob.h"
#include "vkvideo_packet/PacketParameterSets.h"
#include "vkvideo_packet/PacketRecord.h"
#include "vkvideo_parser/VkVideoDecodeDevice.h"
#include "vkvideo_parser/VkVideoDecodePacket.h"

namespace vk {
namespace video {
namespace packet {

constexpr char kRecordMagic[8] = {'V', 'V', 'S', 'P', 'K', 'T', '0', '1'};
constexpr uint32_t kRecordVersion = 1;
constexpr uint32_t kNoParameterSet = ~0u;

// The Header record: a record replays only with a build that lays the structures out the same way.
struct HeaderPayload {
    uint32_t version;
    uint32_t codec;
    uint32_t sizeofPicture;
    uint32_t sizeofEntry;
    uint32_t sizeofFormat;
    uint32_t sizeofDecodeFormat;
    uint32_t sizeofPointer;
    uint32_t reserved;
};

HeaderPayload ThisBuildHeader(VkVideoCodecOperationFlagBitsKHR codec);

// The fixed part of a Picture record. The blobs of the codec picture information, the setup
// reference information and the reference entries follow, then the bytes.
struct PicturePayload {
    dec::PacketPicture picture;
    uint32_t vps;
    uint32_t sps;
    uint32_t pps;
    uint32_t inlineParameterSets;
    VkExtent2D setupExtent;
    uint32_t referenceCount;
    uint32_t firstSliceIndex;
    dec::PacketNames names;
    uint64_t bitstreamOffset;
    uint64_t bitstreamSize;
    uint32_t sliceCount;
    uint32_t reserved;
    uint64_t offsetAlignment;
    uint64_t sizeAlignment;
    // The bytes recorded: the buffer from 0 to the end of the decode's aligned range.
    uint64_t recordedBytes;
};

struct ParameterSetPayload {
    uint32_t id;
    uint32_t given;  // 1: handed to the decoder by UpdatePictureParameters; 0: only named by a packet
    ParameterSetIdentity identity;
    int32_t updateResult;
    uint32_t reserved;
};

struct ParsePayload {
    uint64_t call;
    uint64_t payloadSize;
    uint64_t parsedBytes;
    uint32_t flags;
    uint32_t partial;
    int32_t result;
    uint32_t reserved;
};

struct EndPayload {
    uint64_t refusedUnits;
    uint64_t unsupportedPictures;
};

class PayloadWriter {
   public:
    template <typename T>
    void Put(const T& value) {
        static_assert(std::is_trivially_copyable<T>::value, "payload values are copied as bytes");
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&value);
        m_bytes.insert(m_bytes.end(), bytes, bytes + sizeof(T));
    }
    void PutBytes(const uint8_t* data, size_t size) { m_bytes.insert(m_bytes.end(), data, data + size); }
    void PutBlob(const Blob& blob) { blob.Serialize(m_bytes); }
    std::vector<uint8_t>& Bytes() { return m_bytes; }

   private:
    std::vector<uint8_t> m_bytes;
};

class PayloadReader {
   public:
    explicit PayloadReader(const std::vector<uint8_t>& bytes) : m_bytes(bytes) {}
    template <typename T>
    bool Get(T& value) {
        if (m_bytes.size() - m_offset < sizeof(T)) {
            return false;
        }
        memcpy(&value, m_bytes.data() + m_offset, sizeof(T));
        m_offset += sizeof(T);
        return true;
    }
    bool GetBlob(Blob& blob) { return blob.Parse(m_bytes.data(), m_bytes.size(), &m_offset); }
    bool GetBytes(std::vector<uint8_t>& out, size_t size) {
        if (m_bytes.size() - m_offset < size) {
            return false;
        }
        out.assign(m_bytes.begin() + m_offset, m_bytes.begin() + m_offset + size);
        m_offset += size;
        return true;
    }

   private:
    const std::vector<uint8_t>& m_bytes;
    size_t m_offset = 0;
};

// A recorded picture, read back: its packet rebuilt over structures the object owns.
class RecordedPicture {
   public:
    // Reads a Picture record. False for a damaged one.
    bool Read(const std::vector<uint8_t>& payload);
    // Fills packet from the record: the parameter sets from sets (by recorded id), the surfaces as
    // recorded. The bitstream buffer is left empty; Bytes() holds the bytes from offset 0.
    bool Build(const std::map<uint32_t, VkSharedBaseObj<ReplayParameterSet>>& sets, dec::DecodePacket& packet);

    const PicturePayload& Header() const { return m_header; }
    const std::vector<uint8_t>& Bytes() const { return m_bytes; }

   private:
    PicturePayload m_header = {};
    Blob m_info;
    Blob m_setup;
    Blob m_entries;
    std::vector<uint8_t> m_bytes;
};

// Recreates a ParameterSet record's object. Returns its id, or kNoParameterSet for a damaged record.
uint32_t ReadParameterSet(const std::vector<uint8_t>& payload, ParameterSetPayload& header,
                          VkSharedBaseObj<ReplayParameterSet>& set);

}  // namespace packet
}  // namespace video
}  // namespace vk

#endif  // VKVIDEO_PACKET_RECORD_FORMAT_H_
