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
 * PacketBlob.h: a deep copy of the Vulkan and Std structures of a decode packet, as one block of
 * bytes with a list of the pointers inside it.
 *
 * A blob holds a root structure and every structure, array and pNext element the root reaches, in
 * one byte vector. Each pointer of the copy is recorded as a fixup: the offset of the pointer and
 * the offset of what it points at. Resolve() writes the vector's own addresses into those
 * pointers, so the copy can stand in for the original; Serialize() and Parse() carry the blob
 * through a file. The bytes are those of the build that made the blob: a recording replays with
 * the same build, not across builds or machines.
 *
 * The copies are canonical (PacketStdCanonical.h): each structure is copied member by member into
 * zeroed bytes, so the producer's padding, unused flag bits and reserved fields do not reach the
 * blob. Crc() is the CRC32 of the bytes with every pointer zeroed: the same values give the same
 * CRC wherever they lie in memory and whatever the build.
 */

#ifndef VKVIDEO_PACKET_BLOB_H_
#define VKVIDEO_PACKET_BLOB_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "vulkan/vulkan.h"

namespace vk {
namespace video {
namespace packet {

uint32_t Crc32(const uint8_t* data, size_t size, uint32_t crc = 0);

class Blob {
   public:
    static constexpr size_t kNone = ~size_t(0);

    bool Empty() const { return m_data.empty(); }
    size_t Size() const { return m_data.size(); }
    const uint8_t* Data() const { return m_data.data(); }

    // Appends size bytes at the given alignment and returns their offset.
    size_t Append(const void* source, size_t size, size_t alignment);
    // Appends size zero bytes at the given alignment and returns their offset.
    size_t Reserve(size_t size, size_t alignment);
    // The bytes at offset at. Valid until the blob grows.
    uint8_t* Mutable(size_t at) { return m_data.data() + at; }
    // Records that the pointer at offset slot points at offset target.
    void AddFixup(size_t slot, size_t target) { m_fixups.push_back({slot, target}); }

    // Makes an aligned copy of the bytes whose pointers hold the addresses of that copy. The blob
    // must not grow afterwards.
    void Resolve();
    // The root structure of the resolved copy, or nullptr before Resolve() and for an empty blob.
    const void* Root() const { return m_resolved.empty() ? nullptr : m_resolved.data(); }

    uint32_t Crc() const;

    void Serialize(std::vector<uint8_t>& out) const;
    // Reads a blob that Serialize() wrote at data[*offset], advancing *offset. False for a damaged
    // or truncated blob.
    bool Parse(const uint8_t* data, size_t size, size_t* offset);

   private:
    struct Fixup {
        uint64_t slot;
        uint64_t target;
    };
    std::vector<uint8_t> m_data;
    std::vector<Fixup> m_fixups;
    // The resolved copy, in 8-byte units so that it is aligned for every structure it holds.
    std::vector<uint64_t> m_resolved;
};

// Deep copies. Each returns false, with a message in error, for a structure it cannot copy: a pNext
// element of a type it does not know.

// VkVideoDecode{H264,H265,AV1,VP9}PictureInfoKHR, its Std picture information and its sub-structures,
// its slice, segment or tile offsets, and the inline parameter sets of its pNext chain.
bool CopyCodecPictureInfo(const void* pCodecPictureInfo, Blob& blob, std::string& error);
// StdVideoDecode{H264,H265,AV1}ReferenceInfo of the codec, or nothing for VP9.
bool CopySetupReferenceInfo(VkVideoCodecOperationFlagBitsKHR codec, const void* pStdReferenceInfo, Blob& blob);
// The packet's reference entries, with the AV1 reference information they point at.
bool CopyReferenceEntries(const void* pEntries, uint32_t count, Blob& blob);

// A parameter set of the given StdVideoPictureParametersSet::StdType.
enum class ParameterSetKind : uint32_t { H264Sps = 0, H264Pps, H265Vps, H265Sps, H265Pps, Av1SequenceHeader };
bool CopyParameterSet(ParameterSetKind kind, const void* pStd, Blob& blob);

// The codec operation of a VkVideoDecode*PictureInfoKHR, or VK_VIDEO_CODEC_OPERATION_NONE_KHR.
VkVideoCodecOperationFlagBitsKHR CodecOperationOf(const void* pCodecPictureInfo);

}  // namespace packet
}  // namespace video
}  // namespace vk

#endif  // VKVIDEO_PACKET_BLOB_H_
