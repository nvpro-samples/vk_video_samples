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

#include "VkVaTrace.h"

#include <cstring>

namespace vk {
namespace video {
namespace vaapi {

namespace {

constexpr uint32_t kHeaderSize = 16;
// A record larger than this is a damaged file: no VA buffer of one picture comes near it.
constexpr uint32_t kMaxPayload = 1u << 30;

class Encoder {
   public:
    void Word(uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            m_bytes.push_back(static_cast<uint8_t>(value >> shift));
        }
    }
    void Signed(int32_t value) { Word(static_cast<uint32_t>(value)); }
    void Bytes(const uint8_t* data, size_t size) {
        Word(static_cast<uint32_t>(size));
        m_bytes.insert(m_bytes.end(), data, data + size);
        while (m_bytes.size() % 4) {
            m_bytes.push_back(0);
        }
    }
    std::vector<uint8_t> Take() { return std::move(m_bytes); }

   private:
    std::vector<uint8_t> m_bytes;
};

class Decoder {
   public:
    explicit Decoder(const std::vector<uint8_t>& bytes) : m_bytes(bytes) {}

    bool Word(uint32_t* value) {
        if (m_bytes.size() - m_offset < 4) {
            return false;
        }
        *value = 0;
        for (int i = 0; i < 4; i++) {
            *value |= static_cast<uint32_t>(m_bytes[m_offset + i]) << (8 * i);
        }
        m_offset += 4;
        return true;
    }
    bool Signed(int32_t* value) {
        uint32_t word;
        if (!Word(&word)) {
            return false;
        }
        *value = static_cast<int32_t>(word);
        return true;
    }
    // A count of items of itemWords words each, checked against the bytes left.
    bool Count(uint32_t* count, uint32_t itemWords) {
        return Word(count) && static_cast<uint64_t>(*count) * itemWords * 4 <= m_bytes.size() - m_offset;
    }
    bool Bytes(std::vector<uint8_t>* out) {
        uint32_t size;
        if (!Word(&size) || size > m_bytes.size() - m_offset) {
            return false;
        }
        out->assign(m_bytes.begin() + m_offset, m_bytes.begin() + m_offset + size);
        m_offset += (size + 3) & ~3u;
        if (m_offset > m_bytes.size()) {
            return false;
        }
        return true;
    }
    bool AtEnd() const { return m_offset == m_bytes.size(); }

   private:
    const std::vector<uint8_t>& m_bytes;
    size_t m_offset = 0;
};

}  // namespace

std::vector<uint8_t> VkVaTraceEncode(const VkVaTraceRecord& r) {
    Encoder e;
    switch (r.kind) {
        case VkVaTraceKind::Config:
            e.Word(r.id);
            e.Signed(r.profile);
            e.Signed(r.entrypoint);
            e.Word(r.rtFormat);
            e.Word(static_cast<uint32_t>(r.attributes.size()));
            for (const auto& [type, value] : r.attributes) {
                e.Word(type);
                e.Word(value);
            }
            break;
        case VkVaTraceKind::Surfaces:
            e.Word(r.rtFormat);
            e.Word(r.fourcc);
            e.Word(r.width);
            e.Word(r.height);
            e.Word(static_cast<uint32_t>(r.ids.size()));
            for (uint32_t id : r.ids) {
                e.Word(id);
            }
            break;
        case VkVaTraceKind::Context:
            e.Word(r.id);
            e.Word(r.configId);
            e.Signed(r.profile);
            e.Signed(r.entrypoint);
            e.Word(r.width);
            e.Word(r.height);
            e.Signed(r.flags);
            e.Word(static_cast<uint32_t>(r.ids.size()));
            for (uint32_t id : r.ids) {
                e.Word(id);
            }
            break;
        case VkVaTraceKind::Picture:
            e.Word(r.id);
            e.Word(r.target);
            e.Word(r.pictureIndex);
            e.Word(static_cast<uint32_t>(r.buffers.size()));
            for (const VkVaTraceBuffer& b : r.buffers) {
                e.Word(b.id);
                e.Word(b.type);
                e.Word(b.elementSize);
                e.Word(b.numElements);
                e.Bytes(b.bytes.data(), b.bytes.size());
            }
            break;
        case VkVaTraceKind::DestroySurfaces:
            e.Word(static_cast<uint32_t>(r.ids.size()));
            for (uint32_t id : r.ids) {
                e.Word(id);
            }
            break;
        case VkVaTraceKind::DestroyContext:
            e.Word(r.id);
            break;
        case VkVaTraceKind::Comment:
            e.Bytes(reinterpret_cast<const uint8_t*>(r.text.data()), r.text.size());
            break;
        case VkVaTraceKind::CodedBuffer:
            e.Word(r.id);
            e.Word(r.contextId);
            e.Word(r.size);
            break;
        case VkVaTraceKind::Upload:
            e.Word(r.target);
            e.Word(r.fourcc);
            e.Word(r.width);
            e.Word(r.height);
            e.Word(static_cast<uint32_t>(r.hash));
            e.Word(static_cast<uint32_t>(r.hash >> 32));
            break;
    }
    return e.Take();
}

bool VkVaTraceDecode(VkVaTraceKind kind, const std::vector<uint8_t>& payload, VkVaTraceRecord* r, std::string* error) {
    *r = VkVaTraceRecord();
    r->kind = kind;
    Decoder d(payload);
    uint32_t count = 0;
    bool ok = true;
    switch (kind) {
        case VkVaTraceKind::Config:
            ok = d.Word(&r->id) && d.Signed(&r->profile) && d.Signed(&r->entrypoint) && d.Word(&r->rtFormat) && d.Count(&count, 2);
            for (uint32_t i = 0; ok && i < count; i++) {
                uint32_t type = 0, value = 0;
                ok = d.Word(&type) && d.Word(&value);
                r->attributes.emplace_back(type, value);
            }
            break;
        case VkVaTraceKind::Surfaces:
            ok = d.Word(&r->rtFormat) && d.Word(&r->fourcc) && d.Word(&r->width) && d.Word(&r->height) && d.Count(&count, 1);
            r->ids.resize(ok ? count : 0);
            for (uint32_t i = 0; ok && i < count; i++) {
                ok = d.Word(&r->ids[i]);
            }
            break;
        case VkVaTraceKind::Context:
            ok = d.Word(&r->id) && d.Word(&r->configId) && d.Signed(&r->profile) && d.Signed(&r->entrypoint) && d.Word(&r->width) &&
                 d.Word(&r->height) && d.Signed(&r->flags) && d.Count(&count, 1);
            r->ids.resize(ok ? count : 0);
            for (uint32_t i = 0; ok && i < count; i++) {
                ok = d.Word(&r->ids[i]);
            }
            break;
        case VkVaTraceKind::Picture:
            ok = d.Word(&r->id) && d.Word(&r->target) && d.Word(&r->pictureIndex) && d.Count(&count, 5);
            r->buffers.resize(ok ? count : 0);
            for (uint32_t i = 0; ok && i < count; i++) {
                VkVaTraceBuffer& b = r->buffers[i];
                ok = d.Word(&b.id) && d.Word(&b.type) && d.Word(&b.elementSize) && d.Word(&b.numElements) && d.Bytes(&b.bytes) &&
                     static_cast<uint64_t>(b.elementSize) * b.numElements == b.bytes.size();
            }
            break;
        case VkVaTraceKind::DestroySurfaces:
            ok = d.Count(&count, 1);
            r->ids.resize(ok ? count : 0);
            for (uint32_t i = 0; ok && i < count; i++) {
                ok = d.Word(&r->ids[i]);
            }
            break;
        case VkVaTraceKind::DestroyContext:
            ok = d.Word(&r->id);
            break;
        case VkVaTraceKind::Comment: {
            std::vector<uint8_t> text;
            ok = d.Bytes(&text);
            r->text.assign(text.begin(), text.end());
            break;
        }
        case VkVaTraceKind::CodedBuffer:
            ok = d.Word(&r->id) && d.Word(&r->contextId) && d.Word(&r->size);
            break;
        case VkVaTraceKind::Upload: {
            uint32_t low = 0, high = 0;
            ok = d.Word(&r->target) && d.Word(&r->fourcc) && d.Word(&r->width) && d.Word(&r->height) && d.Word(&low) &&
                 d.Word(&high);
            r->hash = (static_cast<uint64_t>(high) << 32) | low;
            break;
        }
        default:
            *error = "unknown record kind " + std::to_string(static_cast<uint32_t>(kind));
            return false;
    }
    if (!ok || !d.AtEnd()) {
        *error = "damaged record of kind " + std::to_string(static_cast<uint32_t>(kind));
        return false;
    }
    return true;
}

VkVaTraceWriter::~VkVaTraceWriter() {
    if (m_file) {
        fclose(m_file);
    }
}

bool VkVaTraceWriter::Open(const std::string& path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_file = fopen(path.c_str(), "wb");
    if (!m_file) {
        return false;
    }
    Encoder header;
    header.Word(kHeaderSize);
    header.Word(0);
    std::vector<uint8_t> words = header.Take();
    fwrite(kVkVaTraceMagic, 1, sizeof(kVkVaTraceMagic), m_file);
    fwrite(words.data(), 1, words.size(), m_file);
    fflush(m_file);
    return true;
}

void VkVaTraceWriter::Write(const VkVaTraceRecord& record) {
    const std::vector<uint8_t> payload = VkVaTraceEncode(record);
    Encoder head;
    head.Word(static_cast<uint32_t>(record.kind));
    head.Word(static_cast<uint32_t>(payload.size()));
    const std::vector<uint8_t> words = head.Take();

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_file) {
        return;
    }
    fwrite(words.data(), 1, words.size(), m_file);
    fwrite(payload.data(), 1, payload.size(), m_file);
    // A crash or an application that never terminates the display still leaves every record ended so far.
    fflush(m_file);
}

VkVaTraceReader::~VkVaTraceReader() {
    if (m_file) {
        fclose(m_file);
    }
}

bool VkVaTraceReader::Open(const std::string& path, std::string* error) {
    m_file = fopen(path.c_str(), "rb");
    if (!m_file) {
        *error = "cannot open " + path;
        return false;
    }
    uint8_t header[kHeaderSize];
    if (fread(header, 1, sizeof(header), m_file) != sizeof(header) ||
        memcmp(header, kVkVaTraceMagic, sizeof(kVkVaTraceMagic)) != 0) {
        *error = path + " is not a VA capture of this version";
        return false;
    }
    const uint32_t headerSize = header[8] | (header[9] << 8) | (header[10] << 16) | (static_cast<uint32_t>(header[11]) << 24);
    if (headerSize != kHeaderSize) {
        *error = path + " has a header of " + std::to_string(headerSize) + " bytes";
        return false;
    }
    return true;
}

bool VkVaTraceReader::Next(VkVaTraceRecord* record, std::string* error) {
    error->clear();
    uint8_t head[8];
    const size_t got = fread(head, 1, sizeof(head), m_file);
    if (got == 0) {
        return false;
    }
    if (got != sizeof(head)) {
        *error = "the file ends inside a record header";
        return false;
    }
    const uint32_t kind = head[0] | (head[1] << 8) | (head[2] << 16) | (static_cast<uint32_t>(head[3]) << 24);
    const uint32_t size = head[4] | (head[5] << 8) | (head[6] << 16) | (static_cast<uint32_t>(head[7]) << 24);
    if (size > kMaxPayload || size % 4) {
        *error = "a record of " + std::to_string(size) + " bytes";
        return false;
    }
    std::vector<uint8_t> payload(size);
    if (fread(payload.data(), 1, size, m_file) != size) {
        *error = "the file ends inside a record";
        return false;
    }
    return VkVaTraceDecode(static_cast<VkVaTraceKind>(kind), payload, record, error);
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
