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

#include "VkVaDecode.h"

#include "VkVaDecodeCodecs.h"

namespace vk {
namespace video {
namespace vaapi {

std::unique_ptr<VkVaDecodeTranslator> VkVaDecodeTranslator::Create(VAProfile profile) {
    switch (static_cast<int>(profile)) {
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
        case VkVaProfileH264High10:
        case VkVaProfileH264High422:
            return CreateH264Translator(profile);
        case VAProfileHEVCMain:
        case VAProfileHEVCMain10:
        case VAProfileHEVCMain12:
        case VAProfileHEVCMain422_10:
        case VAProfileHEVCMain422_12:
        case VAProfileHEVCMain444:
        case VAProfileHEVCMain444_10:
        case VAProfileHEVCMain444_12:
            return CreateH265Translator(profile);
        case VAProfileAV1Profile0:
            return CreateAV1Translator(profile);
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile2:
            return CreateVP9Translator(profile);
        default:
            return nullptr;
    }
}

const VkVaBufferView* VkVaFindBuffer(const std::vector<VkVaBufferView>& buffers, VABufferType type, size_t minimumSize) {
    for (const VkVaBufferView& buffer : buffers) {
        if ((buffer.type == type) && (buffer.elementSize >= minimumSize) && (buffer.numElements > 0) && (buffer.data != nullptr)) {
            return &buffer;
        }
    }
    return nullptr;
}

void VkVaFillPacketReferences(VkVaDecodeJob* job) {
    const VkVaReferenceState& state = job->references;
    vk::video::dec::DecodePacket& packet = job->packet;
    packet.referenceCount = std::min<uint32_t>(state.entryCount, vk::video::dec::MaxReferenceEntries);
    for (uint32_t i = 0; i < packet.referenceCount; i++) {
        packet.references[i] = state.entries[i];
    }
    memcpy(packet.names.h265StCurrBefore, state.h265StCurrBefore, sizeof(packet.names.h265StCurrBefore));
    memcpy(packet.names.h265StCurrAfter, state.h265StCurrAfter, sizeof(packet.names.h265StCurrAfter));
    memcpy(packet.names.h265LtCurr, state.h265LtCurr, sizeof(packet.names.h265LtCurr));
    memcpy(packet.names.referenceNameEntries, state.referenceNameEntries, sizeof(packet.names.referenceNameEntries));
}

bool VkVaAppendSlice(const VkVaBufferView& data, uint32_t offset, uint32_t size, uint32_t sliceDataFlag,
                     std::vector<uint8_t>* bytes, std::vector<uint32_t>* offsets) {
    if ((data.data == nullptr) || (static_cast<uint64_t>(offset) + size > data.size)) {
        return false;
    }
    const uint8_t* nal = data.data + offset;
    const bool first = (sliceDataFlag == VA_SLICE_DATA_FLAG_ALL) || (sliceDataFlag == VA_SLICE_DATA_FLAG_BEGIN);
    // A start code the application left in front of the NAL unit. No NAL unit header starts with
    // 00 00 01: an H.264 header byte is never zero with a following zero, an H.265 one never 00 00.
    if (first && (size >= 4) && (nal[0] == 0) && (nal[1] == 0) && (nal[2] == 0) && (nal[3] == 1)) {
        nal += 4;
        size -= 4;
    } else if (first && (size >= 3) && (nal[0] == 0) && (nal[1] == 0) && (nal[2] == 1)) {
        nal += 3;
        size -= 3;
    }
    if (first) {
        offsets->push_back(static_cast<uint32_t>(bytes->size()));
        bytes->push_back(0);
        bytes->push_back(0);
        bytes->push_back(1);
    }
    bytes->insert(bytes->end(), nal, nal + size);
    return true;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
