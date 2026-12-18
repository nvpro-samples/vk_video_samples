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

// The replay parser: it hands the player the items a record holds, one recorded Parse call at a time.
// See PacketRecord.h.

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>

#include "PacketRecordFormat.h"
#include "vkvideo_packet/PacketRecord.h"
#include "vkvideo_parser/PictureBufferBase.h"

namespace vk {
namespace video {
namespace packet {

namespace {

// A recorded picture: one picture of the player's pool, from the Reserve record that took it to the
// next Reserve record of the same index.
struct Instance {
    int32_t recordedIndex = -1;
    size_t lastUse = 0;  // the last record that names it
    vkPicBuffBase* live = nullptr;
    bool inSlot = false;
    bool released = false;
};

class ReplayParser : public dec::IPacketParser {
   public:
    explicit ReplayParser(dec::IParserItemHandler* handler) : m_handler(handler) {}

    ~ReplayParser() override { Deinitialize(); }

    bool Load(const char* path, VkVideoCodecOperationFlagBitsKHR codec, std::string& error) {
        if (!ReadRecordFile(path, m_records, error)) {
            return false;
        }
        HeaderPayload header = {};
        PayloadReader(m_records[0].payload).Get(header);
        if (header.codec != static_cast<uint32_t>(codec)) {
            error = "the record is of another codec";
            return false;
        }
        return Plan(error);
    }

    VkResult Parse(const VkParserSourceDataPacket* pPacket, size_t* pParsedBytes, bool doPartialParsing) override {
        // The events of the recorded call this one stands for, up to its Parse record.
        while (m_next < m_records.size()) {
            const size_t index = m_next++;
            if (m_records[index].kind == RecordKind::Parse) {
                ParsePayload parse = {};
                PayloadReader(m_records[index].payload).Get(parse);
                const uint64_t payloadSize = (pPacket != nullptr) ? pPacket->payload_size : 0;
                if ((parse.payloadSize != payloadSize) || ((parse.partial != 0) != doPartialParsing)) {
                    Mismatch(index, "Parse input: recorded " + std::to_string(parse.payloadSize) + " bytes, given " +
                                        std::to_string(payloadSize));
                }
                if (pParsedBytes != nullptr) {
                    *pParsedBytes = std::min<uint64_t>(parse.parsedBytes, payloadSize);
                }
                return static_cast<VkResult>(parse.result);
            }
            Replay(index);
            ReleaseUnused(index);
        }
        // The record is over: the stream is consumed.
        if (pParsedBytes != nullptr) {
            *pParsedBytes = (pPacket != nullptr) ? pPacket->payload_size : 0;
        }
        return VK_SUCCESS;
    }

    uint64_t GetRefusedUnitCount() const override { return m_end.refusedUnits; }
    uint64_t GetUnsupportedPictureCount() const override { return m_end.unsupportedPictures; }

   private:
    void Deinitialize() {
        for (Instance& instance : m_instances) {
            Drop(instance);
        }
        m_sets.clear();
        if (m_mismatches > 0) {
            fprintf(stderr, "packet replay: %u calls did not go as recorded\n", m_mismatches);
        }
        m_mismatches = 0;
    }

    // Finds every recorded picture's instance and the last record that names it.
    bool Plan(std::string& error) {
        std::map<int32_t, size_t> current;  // recorded index -> instance
        auto use = [&](uint32_t surface, size_t record) {
            const auto found = current.find(static_cast<int32_t>(surface));
            if ((surface != dec::NoSurface) && (found != current.end())) {
                m_instances[found->second].lastUse = record;
            }
        };
        for (size_t i = 1; i < m_records.size(); i++) {
            const Record& record = m_records[i];
            PayloadReader reader(record.payload);
            switch (record.kind) {
                case RecordKind::Reserve: {
                    int32_t picIdx = -1;
                    reader.Get(picIdx);
                    if (picIdx >= 0) {
                        current[picIdx] = m_instances.size();
                        Instance instance;
                        instance.recordedIndex = picIdx;
                        instance.lastUse = i;
                        m_instances.push_back(instance);
                    }
                    m_instanceOfReserve[i] = (picIdx >= 0) ? current[picIdx] : SIZE_MAX;
                    break;
                }
                case RecordKind::Picture: {
                    RecordedPicture picture;
                    if (!picture.Read(record.payload)) {
                        error = "damaged picture record " + std::to_string(i);
                        return false;
                    }
                    const PicturePayload& header = picture.Header();
                    use(header.picture.target, i);
                    use(header.picture.output, i);
                    dec::DecodePacket packet;
                    if (!picture.Build({}, packet)) {
                        error = "damaged picture record " + std::to_string(i);
                        return false;
                    }
                    for (uint32_t r = 0; r < packet.referenceCount; r++) {
                        use(packet.references[r].surface, i);
                    }
                    break;
                }
                case RecordKind::Display: {
                    int32_t picIdx = -1;
                    reader.Get(picIdx);
                    use(static_cast<uint32_t>(picIdx), i);
                    break;
                }
                case RecordKind::Release: {
                    dec::SurfaceId surface = dec::NoSurface;
                    reader.Get(surface);
                    use(surface, i);
                    break;
                }
                case RecordKind::End:
                    reader.Get(m_end);
                    break;
                default:
                    break;
            }
            // The surfaces each record names map through the instance current when it is replayed.
            m_current.push_back(current);
        }
        return true;
    }

    // The live surface for a recorded one, as of record index.
    dec::SurfaceId Live(dec::SurfaceId recorded, size_t index) {
        if (recorded == dec::NoSurface) {
            return dec::NoSurface;
        }
        const auto& current = m_current[index - 1];
        const auto found = current.find(static_cast<int32_t>(recorded));
        if ((found == current.end()) || (m_instances[found->second].live == nullptr)) {
            Mismatch(index, "picture " + std::to_string(recorded) + " is not held");
            return dec::NoSurface;
        }
        return static_cast<dec::SurfaceId>(m_instances[found->second].live->m_picIdx);
    }

    Instance* InstanceOfLive(dec::SurfaceId live) {
        for (Instance& instance : m_instances) {
            if ((instance.live != nullptr) && (static_cast<dec::SurfaceId>(instance.live->m_picIdx) == live)) {
                return &instance;
            }
        }
        return nullptr;
    }

    void Mismatch(size_t index, const std::string& what) {
        if (m_mismatches++ < 20) {
            fprintf(stderr, "packet replay: record %zu: %s\n", index, what.c_str());
        }
    }

    void Replay(size_t index) {
        const Record& record = m_records[index];
        PayloadReader reader(record.payload);
        switch (record.kind) {
            case RecordKind::Sequence: {
                dec::DecodeFormat format;
                int32_t recorded = 0;
                reader.Get(format);
                reader.Get(recorded);
                dec::ParserItem item;
                item.type = dec::ParserItemType::Sequence;
                item.pFormat = &format;
                dec::ParserItemResult itemResult;
                const int32_t result = (m_handler->HandleItem(item, &itemResult) == VK_SUCCESS)
                                           ? static_cast<int32_t>(itemResult.configure.pictureCount)
                                           : -1;
                if (result != recorded) {
                    Mismatch(index,
                             "the sequence's answer is " + std::to_string(result) + ", recorded " + std::to_string(recorded));
                }
                // The decode context's Configure call that answered the recorded sequence, when the
                // player's context was recorded: the replayed one must report the same session. The
                // picture count is the player's answer, which can differ from its context's and is
                // compared above.
                if (m_hasRecordedConfigure && (result >= 0) && (m_recordedConfigureStatus == VK_SUCCESS)) {
                    const dec::ConfigureResult& want = m_recordedConfigure;
                    const dec::ConfigureResult& got = itemResult.configure;
                    if ((got.sessionRecreated != want.sessionRecreated) || (got.sessionMaxDpbSlots != want.sessionMaxDpbSlots) ||
                        (got.sessionMaxCodedExtent.width != want.sessionMaxCodedExtent.width) ||
                        (got.sessionMaxCodedExtent.height != want.sessionMaxCodedExtent.height)) {
                        Mismatch(index, "the decode context configured another session than recorded");
                    }
                }
                m_hasRecordedConfigure = false;
                // A new sequence, not an update, starts with every DPB slot free.
                if (!format.sequenceUpdate) {
                    for (Instance& instance : m_instances) {
                        instance.inSlot = false;
                    }
                }
                break;
            }
            case RecordKind::Configure: {
                // Recorded inside the player's handling of the Sequence record that follows it.
                dec::DecodeFormat format;
                int32_t status = 0;
                reader.Get(format);
                reader.Get(m_recordedConfigure);
                reader.Get(status);
                m_recordedConfigureStatus = status;
                m_hasRecordedConfigure = true;
                break;
            }
            case RecordKind::ParameterSet: {
                ParameterSetPayload header = {};
                VkSharedBaseObj<ReplayParameterSet> set;
                if (ReadParameterSet(record.payload, header, set) == kNoParameterSet) {
                    Mismatch(index, "damaged parameter set");
                    break;
                }
                m_sets[header.id] = set;
                if (header.given != 0) {
                    VkSharedBaseObj<StdVideoPictureParametersSet> object(set);
                    dec::ParserItem item;
                    item.type = dec::ParserItemType::ParameterSet;
                    item.pParameterSet = &object;
                    item.pParameterSetClient = &set->client;
                    dec::ParserItemResult itemResult;
                    const bool result = (m_handler->HandleItem(item, &itemResult) == VK_SUCCESS);
                    if ((result ? 1 : 0) != header.updateResult) {
                        Mismatch(index, "the parameter set's answer is " + std::to_string(result));
                    }
                }
                break;
            }
            case RecordKind::Reserve: {
                const size_t instance = m_instanceOfReserve[index];
                if (instance == SIZE_MAX) {
                    break;
                }
                m_instances[instance].live = m_handler->AcquirePicture();
                if (m_instances[instance].live == nullptr) {
                    Mismatch(index, "the player's pool has no free picture");
                }
                break;
            }
            case RecordKind::Picture:
                ReplayPicture(index);
                break;
            case RecordKind::PictureResult: {
                int32_t recordedStatus = 0;
                reader.Get(recordedStatus);
                if (recordedStatus != m_lastStatus) {
                    Mismatch(index, "the picture's answer is " + std::to_string(m_lastStatus) + ", recorded " +
                                        std::to_string(recordedStatus));
                }
                break;
            }
            case RecordKind::Display: {
                int32_t picIdx = -1;
                VulkanVideoDisplayPictureInfo info = {};
                reader.Get(picIdx);
                reader.Get(info);
                const dec::SurfaceId live = Live(static_cast<dec::SurfaceId>(picIdx), index);
                if (live != dec::NoSurface) {
                    dec::ParserItem item;
                    item.type = dec::ParserItemType::Output;
                    item.surface = live;
                    item.timestamp = info.timestamp;
                    dec::ParserItemResult itemResult;
                    m_handler->HandleItem(item, &itemResult);
                }
                break;
            }
            default:
                break;
        }
    }

    void ReplayPicture(size_t index) {
        RecordedPicture picture;
        dec::DecodePacket packet;
        if (!picture.Read(m_records[index].payload) || !picture.Build(m_sets, packet)) {
            Mismatch(index, "damaged picture");
            m_lastStatus = VK_ERROR_INITIALIZATION_FAILED;
            return;
        }
        packet.picture.target = Live(packet.picture.target, index);
        packet.picture.output = Live(packet.picture.output, index);
        for (uint32_t r = 0; r < packet.referenceCount; r++) {
            packet.references[r].surface = Live(packet.references[r].surface, index);
        }
        // The bytes, in a buffer of the decoder's, at the recorded offset.
        const PicturePayload& header = picture.Header();
        VkSharedBaseObj<VulkanBitstreamBuffer> buffer;
        const VkDeviceSize size =
            m_handler->AcquireBitstreamBuffer(picture.Bytes().size(), header.offsetAlignment, header.sizeAlignment,
                                              picture.Bytes().data(), picture.Bytes().size(), buffer);
        if (!buffer || (size < picture.Bytes().size())) {
            Mismatch(index, "no bitstream buffer");
            m_lastStatus = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            return;
        }
        packet.bitstream.buffer = buffer;

        dec::ParserItem item;
        item.type = dec::ParserItemType::Picture;
        item.pPacket = &packet;
        dec::ParserItemResult itemResult;
        m_lastStatus = m_handler->HandleItem(item, &itemResult);
        const dec::SubmitResult& result = itemResult.submit;
        if (result.slotsMapped) {
            for (uint32_t i = 0; i < result.releasedSurfaceCount; i++) {
                Instance* instance = InstanceOfLive(result.releasedSurfaces[i]);
                if (instance != nullptr) {
                    instance->inSlot = false;
                }
            }
            if (result.targetInSlot) {
                Instance* instance = InstanceOfLive(packet.picture.target);
                if (instance != nullptr) {
                    instance->inSlot = true;
                }
            }
        }
    }

    void Drop(Instance& instance) {
        if ((instance.live != nullptr) && !instance.released) {
            instance.live->Release();
        }
        instance.live = nullptr;
        instance.released = true;
    }

    // Gives back the pictures no record after index names and no slot holds.
    void ReleaseUnused(size_t index) {
        for (Instance& instance : m_instances) {
            if ((instance.live != nullptr) && !instance.released && !instance.inSlot && (instance.lastUse <= index)) {
                Drop(instance);
            }
        }
    }

    dec::IParserItemHandler* m_handler;
    std::vector<Record> m_records;
    std::vector<std::map<int32_t, size_t>> m_current;  // per record from 1: recorded index -> instance
    std::map<size_t, size_t> m_instanceOfReserve;      // Reserve record -> instance
    std::vector<Instance> m_instances;
    std::map<uint32_t, VkSharedBaseObj<ReplayParameterSet>> m_sets;
    EndPayload m_end = {};
    size_t m_next = 1;
    int32_t m_lastStatus = VK_SUCCESS;
    // The last Configure record not yet matched with its sequence.
    bool m_hasRecordedConfigure = false;
    dec::ConfigureResult m_recordedConfigure;
    int32_t m_recordedConfigureStatus = VK_SUCCESS;
    uint32_t m_mismatches = 0;
};

}  // namespace

VkResult CreatePacketReplayParser(const char* path, VkVideoCodecOperationFlagBitsKHR codec, dec::IParserItemHandler* handler,
                                  VkSharedBaseObj<dec::IPacketParser>& parser, std::string& error) {
    if (handler == nullptr) {
        error = "no item handler";
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto replay = std::make_shared<ReplayParser>(handler);
    if (!replay->Load(path, codec, error)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    parser = replay;
    return VK_SUCCESS;
}

}  // namespace packet
}  // namespace video
}  // namespace vk
