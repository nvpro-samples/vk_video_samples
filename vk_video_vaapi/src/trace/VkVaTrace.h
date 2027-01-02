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
 * VkVaTrace.h: the capture format of the VA driver, and its reader.
 *
 * With VULKAN_VA_CAPTURE_DIR set, the driver writes what an application tells it into one file per
 * display: configurations, surfaces, contexts and, for every picture, the target and the bytes of
 * each buffer in call order. The device-free tests replay these files into the translators.
 *
 * Layout: the 8-byte magic "VKVATRC" + version byte, a 32-bit header size, a 32-bit reserved
 * field, then records. A record is a 32-bit kind, a 32-bit payload size and the payload, which is a
 * sequence of little-endian 32-bit words; byte strings are padded with zeros to a word.
 *
 *   Config           id, profile, entrypoint, rtFormat, n, n x (type, value)
 *   Surfaces         rtFormat, fourcc, width, height, n, n x id
 *   Context          id, configId, profile, entrypoint, width, height, flags, n, n x render target
 *   Picture          contextId, target, picture index, n,
 *                    n x (buffer id, type, element size, element count, byte size, bytes)
 *   DestroySurfaces  n, n x id
 *   DestroyContext   id
 *   Comment          byte size, bytes
 *   CodedBuffer      id, context, byte size: an encode's coded buffer (VAEncCodedBufferType)
 *   Upload           surface, fourcc, width, height, hash low, hash high: a picture the application
 *                    wrote into a surface (vaPutImage), as the VkVaTraceHash64 of its planes
 *
 * VA structures are captured as the application's bytes. Their layout is the libva ABI, stable
 * across libva 2.x.
 */

#ifndef VK_VA_TRACE_H_
#define VK_VA_TRACE_H_

#if VA_API_SUPPORT

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

constexpr char kVkVaTraceMagic[8] = {'V', 'K', 'V', 'A', 'T', 'R', 'C', 1};

enum class VkVaTraceKind : uint32_t {
    Config = 1,
    Surfaces = 2,
    Context = 3,
    Picture = 4,
    DestroySurfaces = 5,
    DestroyContext = 6,
    Comment = 7,
    CodedBuffer = 8,
    Upload = 9,
};

struct VkVaTraceBuffer {
    uint32_t id = 0;
    uint32_t type = 0;  // VABufferType
    uint32_t elementSize = 0;
    uint32_t numElements = 0;
    std::vector<uint8_t> bytes;  // elementSize * numElements
};

// One record. Only the members of its kind are set.
struct VkVaTraceRecord {
    VkVaTraceKind kind = VkVaTraceKind::Comment;
    uint32_t id = 0;                                        // Config, Context, DestroyContext, CodedBuffer; a Picture's context
    uint32_t configId = 0;                                  // Context
    uint32_t contextId = 0;                                 // CodedBuffer
    uint32_t size = 0;                                      // CodedBuffer: bytes
    int32_t profile = 0;                                    // Config, Context: VAProfile
    int32_t entrypoint = 0;                                 // Config, Context: VAEntrypoint
    uint32_t rtFormat = 0;                                  // Config, Surfaces
    uint32_t fourcc = 0;                                    // Surfaces, Upload
    uint32_t width = 0;                                     // Surfaces, Context, Upload
    uint32_t height = 0;                                    // Surfaces, Context, Upload
    int32_t flags = 0;                                      // Context
    std::vector<uint32_t> ids;                              // Surfaces, DestroySurfaces; the render targets of a Context
    std::vector<std::pair<uint32_t, uint32_t>> attributes;  // Config: (VAConfigAttribType, value)
    uint32_t target = 0;                                    // Picture; the surface of an Upload
    uint32_t pictureIndex = 0;                              // Picture: its order in its context
    uint64_t hash = 0;                                      // Upload: VkVaTraceHash64 of the planes
    std::vector<VkVaTraceBuffer> buffers;                   // Picture
    std::string text;                                       // Comment
};

// Writes one capture file. Every call is thread-safe and writes one whole record.
class VkVaTraceWriter {
   public:
    VkVaTraceWriter() = default;
    ~VkVaTraceWriter();
    VkVaTraceWriter(const VkVaTraceWriter&) = delete;
    VkVaTraceWriter& operator=(const VkVaTraceWriter&) = delete;

    // Creates the file and writes the header; false when it cannot be created.
    bool Open(const std::string& path);
    bool IsOpen() const { return m_file != nullptr; }

    void Write(const VkVaTraceRecord& record);

   private:
    std::mutex m_mutex;
    FILE* m_file = nullptr;
};

// Reads a capture file record by record.
class VkVaTraceReader {
   public:
    VkVaTraceReader() = default;
    ~VkVaTraceReader();
    VkVaTraceReader(const VkVaTraceReader&) = delete;
    VkVaTraceReader& operator=(const VkVaTraceReader&) = delete;

    bool Open(const std::string& path, std::string* error);

    // The next record. false at the end of the file, with error empty, or on a damaged file.
    bool Next(VkVaTraceRecord* record, std::string* error);

   private:
    FILE* m_file = nullptr;
};

// FNV-1a, 64 bits, continued from hash: the hash of an Upload record is that of each plane's rows in
// turn, luma then chroma, each row without its pitch padding. Start with kVkVaTraceHashSeed.
constexpr uint64_t kVkVaTraceHashSeed = 0xcbf29ce484222325ull;
inline uint64_t VkVaTraceHash64(uint64_t hash, const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; i++) {
        hash = (hash ^ data[i]) * 0x100000001b3ull;
    }
    return hash;
}

// The payload of a record, and its parse; exposed for the tests of the format itself.
std::vector<uint8_t> VkVaTraceEncode(const VkVaTraceRecord& record);
bool VkVaTraceDecode(VkVaTraceKind kind, const std::vector<uint8_t>& payload, VkVaTraceRecord* record, std::string* error);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_TRACE_H_
