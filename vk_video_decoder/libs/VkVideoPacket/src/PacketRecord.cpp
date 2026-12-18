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

#include "vkvideo_packet/PacketRecord.h"

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>

#include "PacketRecordFormat.h"
#include "vkvideo_packet/PacketTrace.h"
#include "vkvideo_parser/PictureBufferBase.h"

namespace vk {
namespace video {
namespace packet {

HeaderPayload ThisBuildHeader(VkVideoCodecOperationFlagBitsKHR codec) {
    HeaderPayload header = {};
    header.version = kRecordVersion;
    header.codec = static_cast<uint32_t>(codec);
    header.sizeofPicture = sizeof(PicturePayload);
    header.sizeofEntry = sizeof(VvsDpbMapEntry);
    header.sizeofFormat = sizeof(dec::DecodeFormat);
    header.sizeofDecodeFormat = sizeof(dec::DecodeFormat);
    header.sizeofPointer = sizeof(void*);
    return header;
}

bool ReadRecordFile(const char* path, std::vector<Record>& records, std::string& error) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        error = std::string("cannot open ") + path;
        return false;
    }
    std::vector<uint8_t> data;
    uint8_t chunk[1 << 16];
    size_t got = 0;
    while ((got = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        data.insert(data.end(), chunk, chunk + got);
    }
    fclose(file);
    if ((data.size() < sizeof(kRecordMagic)) || (memcmp(data.data(), kRecordMagic, sizeof(kRecordMagic)) != 0)) {
        error = std::string(path) + " is not a packet record";
        return false;
    }
    size_t offset = sizeof(kRecordMagic);
    records.clear();
    while (offset < data.size()) {
        if (data.size() - offset < 16) {
            error = "truncated record header at byte " + std::to_string(offset);
            return false;
        }
        uint32_t kind = 0;
        uint64_t size = 0;
        memcpy(&kind, data.data() + offset, 4);
        memcpy(&size, data.data() + offset + 8, 8);
        offset += 16;
        if (size > data.size() - offset) {
            error = "truncated record at byte " + std::to_string(offset);
            return false;
        }
        records.push_back(
            {static_cast<RecordKind>(kind), std::vector<uint8_t>(data.begin() + offset, data.begin() + offset + size)});
        offset += size;
    }
    if (records.empty() || (records[0].kind != RecordKind::Header)) {
        error = "the record does not start with its header";
        return false;
    }
    HeaderPayload header = {};
    PayloadReader reader(records[0].payload);
    const HeaderPayload expected = ThisBuildHeader(VK_VIDEO_CODEC_OPERATION_NONE_KHR);
    if (!reader.Get(header) || (header.version != expected.version) || (header.sizeofPicture != expected.sizeofPicture) ||
        (header.sizeofEntry != expected.sizeofEntry) || (header.sizeofFormat != expected.sizeofFormat) ||
        (header.sizeofDecodeFormat != expected.sizeofDecodeFormat) || (header.sizeofPointer != expected.sizeofPointer)) {
        error = "the record was made by a build that lays its structures out differently";
        return false;
    }
    return true;
}

bool RecordedPicture::Read(const std::vector<uint8_t>& payload) {
    PayloadReader reader(payload);
    return reader.Get(m_header) && reader.GetBlob(m_info) && reader.GetBlob(m_setup) && reader.GetBlob(m_entries) &&
           (m_header.referenceCount <= dec::MaxReferenceEntries) && reader.GetBytes(m_bytes, m_header.recordedBytes);
}

bool RecordedPicture::Build(const std::map<uint32_t, VkSharedBaseObj<ReplayParameterSet>>& sets, dec::DecodePacket& packet) {
    m_info.Resolve();
    m_setup.Resolve();
    m_entries.Resolve();
    packet = dec::DecodePacket();
    packet.picture = m_header.picture;
    auto set = [&sets](uint32_t id) -> const StdVideoPictureParametersSet* {
        const auto found = sets.find(id);
        return (found != sets.end()) ? found->second.get() : nullptr;
    };
    packet.parameterSets.pVps = set(m_header.vps);
    packet.parameterSets.pSps = set(m_header.sps);
    packet.parameterSets.pPps = set(m_header.pps);
    packet.parameterSets.inlineParameterSets = (m_header.inlineParameterSets != 0);
    packet.pCodecPictureInfo = m_info.Root();
    packet.setup.pStdReferenceInfo = m_setup.Root();
    packet.setup.codedExtent = m_header.setupExtent;
    packet.referenceCount = m_header.referenceCount;
    if (m_header.referenceCount > 0) {
        if (m_entries.Root() == nullptr) {
            return false;
        }
        memcpy(packet.references, m_entries.Root(), sizeof(VvsDpbMapEntry) * m_header.referenceCount);
    }
    packet.names = m_header.names;
    packet.bitstream.offset = m_header.bitstreamOffset;
    packet.bitstream.size = m_header.bitstreamSize;
    packet.bitstream.firstSliceIndex = m_header.firstSliceIndex;
    packet.bitstream.sliceCount = m_header.sliceCount;
    return (packet.pCodecPictureInfo != nullptr) && (m_header.bitstreamOffset + m_header.bitstreamSize <= m_bytes.size());
}

uint32_t ReadParameterSet(const std::vector<uint8_t>& payload, ParameterSetPayload& header,
                          VkSharedBaseObj<ReplayParameterSet>& set) {
    PayloadReader reader(payload);
    Blob blob;
    if (!reader.Get(header) || !reader.GetBlob(blob)) {
        return kNoParameterSet;
    }
    set = std::make_shared<ReplayParameterSet>(header.identity, std::move(blob));
    return header.id;
}

namespace {

// What the two wrappers share: the files, the trace writer and the parameter sets seen so far.
class RecorderCore : public VkVideoRefCountBase {
   public:
    RecorderCore(const PacketRecorderCreateInfo& info) : m_codec(info.codec) {
        if (info.recordPath != nullptr) {
            m_record = fopen(info.recordPath, "wb");
        }
        FILE* traceOut = info.traceStream;
        if ((traceOut == nullptr) && (info.tracePath != nullptr)) {
            m_traceFile = fopen(info.tracePath, "w");
            traceOut = m_traceFile;
        }
        if (traceOut != nullptr) {
            PacketTraceOptions options;
            options.blobs = info.traceBlobs;
            m_trace = std::make_unique<PacketTraceWriter>(traceOut, info.codec, options);
        }
        if (m_record != nullptr) {
            fwrite(kRecordMagic, 1, sizeof(kRecordMagic), m_record);
            PayloadWriter header;
            header.Put(ThisBuildHeader(info.codec));
            Write(RecordKind::Header, header);
        }
    }

    ~RecorderCore() {
        if (m_trace) {
            m_trace->End();
        }
        m_trace.reset();
        if (m_record != nullptr) {
            fclose(m_record);
        }
        if (m_traceFile != nullptr) {
            fclose(m_traceFile);
        }
    }

    bool Opened(const PacketRecorderCreateInfo& info) const {
        return ((info.recordPath == nullptr) || (m_record != nullptr)) &&
               ((info.tracePath == nullptr) || (info.traceStream != nullptr) || (m_traceFile != nullptr));
    }

    void Write(RecordKind kind, PayloadWriter& payload) {
        if (m_record == nullptr) {
            return;
        }
        const uint32_t header[2] = {static_cast<uint32_t>(kind), 0};
        const uint64_t size = payload.Bytes().size();
        fwrite(header, 1, sizeof(header), m_record);
        fwrite(&size, 1, sizeof(size), m_record);
        fwrite(payload.Bytes().data(), 1, payload.Bytes().size(), m_record);
    }

    void Sequence(const dec::DecodeFormat& format, int32_t result) {
        PayloadWriter payload;
        payload.Put(format);
        payload.Put(result);
        Write(RecordKind::Sequence, payload);
        if (m_trace) {
            m_trace->Sequence(format, result);
        }
    }

    void Configure(const dec::DecodeFormat& format, const dec::ConfigureResult* result, VkResult status) {
        PayloadWriter payload;
        payload.Put(format);
        payload.Put((result != nullptr) ? *result : dec::ConfigureResult());
        payload.Put(static_cast<int32_t>(status));
        Write(RecordKind::Configure, payload);
        if (m_trace) {
            m_trace->Configure(format, result, status);
        }
    }

    // Records the parameter set object as the next id, handed to the decoder or only named.
    uint32_t ParameterSet(const StdVideoPictureParametersSet& set, bool given, int32_t updateResult) {
        Blob blob;
        if (!CopyStdParameterSet(set, blob)) {
            return kNoParameterSet;
        }
        ParameterSetPayload header = {};
        header.id = m_nextParameterSet++;
        header.given = given ? 1 : 0;
        header.identity = IdentityOf(set);
        header.updateResult = updateResult;
        PayloadWriter payload;
        payload.Put(header);
        payload.PutBlob(blob);
        Write(RecordKind::ParameterSet, payload);
        m_parameterSets[&set] = {header.id, blob.Crc(), header.identity.updateCount};
        if (given && m_trace) {
            m_trace->ParameterSet(header.identity.stdType, header.identity.vpsId, header.identity.spsId, header.identity.ppsId,
                                  header.identity.updateCount, blob.Crc());
        }
        return header.id;
    }

    // The recorded id of a parameter set a packet names: the one recorded for the object, or a new
    // one when the object holds something else by now.
    uint32_t NamedParameterSet(const StdVideoPictureParametersSet* set) {
        if (set == nullptr) {
            return kNoParameterSet;
        }
        const auto found = m_parameterSets.find(set);
        if (found != m_parameterSets.end()) {
            Blob blob;
            if (CopyStdParameterSet(*set, blob) && (blob.Crc() == found->second.crc) &&
                (set->GetUpdateSequenceCount() == found->second.updateCount)) {
                return found->second.id;
            }
        }
        return ParameterSet(*set, false, 0);
    }

    void Picture(const dec::DecodePacket& packet) {
        if (m_trace) {
            m_trace->Picture(packet);
        }
        if (m_record == nullptr) {
            return;
        }
        PicturePayload header = {};
        header.picture = packet.picture;
        header.picture.frameSyncInfo.pDebugInterface = nullptr;
        header.vps = NamedParameterSet(packet.parameterSets.pVps);
        header.sps = NamedParameterSet(packet.parameterSets.pSps);
        header.pps = NamedParameterSet(packet.parameterSets.pPps);
        header.inlineParameterSets = packet.parameterSets.inlineParameterSets ? 1 : 0;
        header.setupExtent = packet.setup.codedExtent;
        header.referenceCount = std::min<uint32_t>(packet.referenceCount, dec::MaxReferenceEntries);
        header.names = packet.names;
        header.bitstreamOffset = packet.bitstream.offset;
        header.bitstreamSize = packet.bitstream.size;
        header.firstSliceIndex = packet.bitstream.firstSliceIndex;
        header.sliceCount = packet.bitstream.sliceCount;

        Blob info;
        Blob setup;
        Blob entries;
        std::string error;
        if (!CopyCodecPictureInfo(packet.pCodecPictureInfo, info, error)) {
            fprintf(stderr, "packet recorder: picture not recorded: %s\n", error.c_str());
            return;
        }
        CopySetupReferenceInfo(CodecOperationOf(packet.pCodecPictureInfo), packet.setup.pStdReferenceInfo, setup);
        CopyReferenceEntries(packet.references, header.referenceCount, entries);

        // The bytes the decode reads, up to its range rounded to the size alignment, from offset 0.
        const uint8_t* data = nullptr;
        if (packet.bitstream.buffer) {
            header.offsetAlignment = packet.bitstream.buffer->GetOffsetAlignment();
            header.sizeAlignment = packet.bitstream.buffer->GetSizeAlignment();
            const VkDeviceSize alignment = std::max<VkDeviceSize>(header.sizeAlignment, 1);
            const VkDeviceSize end = packet.bitstream.offset + ((packet.bitstream.size + alignment - 1) / alignment) * alignment;
            VkDeviceSize available = 0;
            data = packet.bitstream.buffer->GetReadOnlyDataPtr(0, available);
            header.recordedBytes = std::min<VkDeviceSize>(end, (data != nullptr) ? available : 0);
        }
        PayloadWriter payload;
        payload.Put(header);
        payload.PutBlob(info);
        payload.PutBlob(setup);
        payload.PutBlob(entries);
        if (header.recordedBytes > 0) {
            payload.PutBytes(data, header.recordedBytes);
        }
        Write(RecordKind::Picture, payload);
    }

    void PictureResult(const dec::SubmitResult* result, VkResult status) {
        PayloadWriter payload;
        payload.Put(static_cast<int32_t>(status));
        payload.Put((result != nullptr) ? *result : dec::SubmitResult());
        Write(RecordKind::PictureResult, payload);
        if (m_trace) {
            m_trace->Result(result, status);
        }
    }

    void Reserve(int32_t picIdx) {
        PayloadWriter payload;
        payload.Put(picIdx);
        Write(RecordKind::Reserve, payload);
    }

    void Display(int32_t picIdx, const VulkanVideoDisplayPictureInfo* info, int32_t result) {
        PayloadWriter payload;
        payload.Put(picIdx);
        payload.Put((info != nullptr) ? *info : VulkanVideoDisplayPictureInfo());
        payload.Put(result);
        Write(RecordKind::Display, payload);
        if (m_trace) {
            m_trace->Display(static_cast<dec::SurfaceId>(picIdx), (info != nullptr) ? info->timestamp : 0);
        }
    }

    void Release(dec::SurfaceId surface, VkResult status) {
        PayloadWriter payload;
        payload.Put(surface);
        payload.Put(static_cast<int32_t>(status));
        Write(RecordKind::Release, payload);
        if (m_trace) {
            m_trace->Release(surface);
        }
    }

    void Flush(VkResult status) {
        PayloadWriter payload;
        payload.Put(static_cast<int32_t>(status));
        Write(RecordKind::Flush, payload);
        if (m_trace) {
            m_trace->Flush();
        }
    }

    void Parse(const VkParserSourceDataPacket* packet, bool partial, size_t parsedBytes, VkResult result) {
        ParsePayload parse = {};
        parse.call = m_parseCalls++;
        parse.payloadSize = (packet != nullptr) ? packet->payload_size : 0;
        parse.flags = (packet != nullptr) ? packet->flags : 0;
        parse.partial = partial ? 1 : 0;
        parse.parsedBytes = parsedBytes;
        parse.result = result;
        PayloadWriter payload;
        payload.Put(parse);
        Write(RecordKind::Parse, payload);
    }

    void End(uint64_t refused, uint64_t unsupported) {
        if (m_ended) {
            return;
        }
        m_ended = true;
        PayloadWriter payload;
        payload.Put(EndPayload{refused, unsupported});
        Write(RecordKind::End, payload);
    }

   private:
    struct KnownSet {
        uint32_t id;
        uint32_t crc;
        uint32_t updateCount;
    };
    VkVideoCodecOperationFlagBitsKHR m_codec;
    FILE* m_record = nullptr;
    FILE* m_traceFile = nullptr;
    std::unique_ptr<PacketTraceWriter> m_trace;
    std::map<const StdVideoPictureParametersSet*, KnownSet> m_parameterSets;
    uint32_t m_nextParameterSet = 0;
    uint64_t m_parseCalls = 0;
    bool m_ended = false;
};

// The player's side: every item and call of the parser passes through to the player's handler.
class RecordingItemHandler : public dec::IParserItemHandler {
   public:
    explicit RecordingItemHandler(RecorderCore& core, dec::IParserItemHandler* inner) : m_core(core), m_inner(inner) {}
    virtual ~RecordingItemHandler() {}

    VkResult HandleItem(const dec::ParserItem& item, dec::ParserItemResult* result) override {
        switch (item.type) {
            case dec::ParserItemType::Sequence: {
                const VkResult status = m_inner->HandleItem(item, result);
                const int32_t pictures =
                    ((status == VK_SUCCESS) && (result != nullptr)) ? static_cast<int32_t>(result->configure.pictureCount) : -1;
                m_core.Sequence(*item.pFormat, pictures);
                return status;
            }
            case dec::ParserItemType::ParameterSet: {
                const VkResult status = m_inner->HandleItem(item, result);
                if ((item.pParameterSet != nullptr) && *item.pParameterSet) {
                    m_core.ParameterSet(**item.pParameterSet, true, (status == VK_SUCCESS) ? 1 : 0);
                }
                return status;
            }
            case dec::ParserItemType::Picture: {
                m_core.Picture(*item.pPacket);
                const VkResult status = m_inner->HandleItem(item, result);
                m_core.PictureResult((result != nullptr) ? &result->submit : nullptr, status);
                return status;
            }
            case dec::ParserItemType::Output: {
                const VkResult status = m_inner->HandleItem(item, result);
                VulkanVideoDisplayPictureInfo info = {};
                info.timestamp = item.timestamp;
                m_core.Display(static_cast<int32_t>(item.surface), &info,
                               (status == VK_SUCCESS) ? static_cast<int32_t>(item.surface) : -1);
                return status;
            }
        }
        return m_inner->HandleItem(item, result);
    }

    vkPicBuffBase* AcquirePicture() override {
        vkPicBuffBase* picture = m_inner->AcquirePicture();
        m_core.Reserve((picture != nullptr) ? picture->m_picIdx : -1);
        return picture;
    }

    VkDeviceSize AcquireBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                        VkDeviceSize minBitstreamBufferSizeAlignment, const uint8_t* pInitializeBufferMemory,
                                        VkDeviceSize initializeBufferMemorySize,
                                        VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer) override {
        return m_inner->AcquireBitstreamBuffer(size, minBitstreamBufferOffsetAlignment, minBitstreamBufferSizeAlignment,
                                               pInitializeBufferMemory, initializeBufferMemorySize, bitstreamBuffer);
    }

   private:
    RecorderCore& m_core;
    dec::IParserItemHandler* m_inner;
};

// The recorder the caller keeps: the shared core and the handler wrapper the parser calls.
class Recorder : public VkVideoRefCountBase {
   public:
    Recorder(const PacketRecorderCreateInfo& info, dec::IParserItemHandler* inner)
        : core(std::make_shared<RecorderCore>(info)), handler(*core, inner) {}

    std::shared_ptr<RecorderCore> core;
    RecordingItemHandler handler;
};

// The decode context's side: the player's calls on its context pass through, and Configure,
// ReleaseSurface and Flush are recorded. The pictures are recorded at the parser's side.
class RecordingContext : public dec::IDecodeContext {
   public:
    RecordingContext(std::shared_ptr<RecorderCore> core, VkSharedBaseObj<dec::IDecodeContext> inner)
        : m_core(std::move(core)), m_inner(std::move(inner)) {}

    VkResult Configure(const dec::DecodeFormat& format, dec::ConfigureResult* pResult) override {
        dec::ConfigureResult result;
        const VkResult status = m_inner->Configure(format, &result);
        m_core->Configure(format, (status == VK_SUCCESS) ? &result : nullptr, status);
        if (pResult != nullptr) {
            *pResult = result;
        }
        return status;
    }
    VkResult SubmitPicture(const dec::DecodePacket& packet, dec::SubmitResult* pResult) override {
        return m_inner->SubmitPicture(packet, pResult);
    }
    VkResult ReleaseSurface(dec::SurfaceId id) override {
        const VkResult status = m_inner->ReleaseSurface(id);
        m_core->Release(id, status);
        return status;
    }
    VkResult Flush() override {
        const VkResult status = m_inner->Flush();
        m_core->Flush(status);
        return status;
    }

   private:
    std::shared_ptr<RecorderCore> m_core;
    VkSharedBaseObj<dec::IDecodeContext> m_inner;
};

class RecordingParser : public dec::IPacketParser {
   public:
    RecordingParser(std::shared_ptr<RecorderCore> core, VkSharedBaseObj<dec::IPacketParser> inner)
        : m_core(std::move(core)), m_inner(std::move(inner)) {}
    ~RecordingParser() override {
        if (m_inner) {
            m_core->End(m_inner->GetRefusedUnitCount(), m_inner->GetUnsupportedPictureCount());
            m_inner = nullptr;
        }
    }

    VkResult Parse(const VkParserSourceDataPacket* pPacket, size_t* pParsedBytes, bool doPartialParsing) override {
        size_t parsed = 0;
        const VkResult result = m_inner->Parse(pPacket, &parsed, doPartialParsing);
        m_core->Parse(pPacket, doPartialParsing, parsed, result);
        if (pParsedBytes != nullptr) {
            *pParsedBytes = parsed;
        }
        return result;
    }

    uint64_t GetRefusedUnitCount() const override { return m_inner ? m_inner->GetRefusedUnitCount() : 0; }
    uint64_t GetUnsupportedPictureCount() const override { return m_inner ? m_inner->GetUnsupportedPictureCount() : 0; }

   private:
    std::shared_ptr<RecorderCore> m_core;
    VkSharedBaseObj<dec::IPacketParser> m_inner;
};

}  // namespace

VkResult CreatePacketRecorder(const PacketRecorderCreateInfo& info, dec::IParserItemHandler*& handler,
                              VkSharedBaseObj<VkVideoRefCountBase>& recorder, std::string& error) {
    auto wrapped = std::make_shared<Recorder>(info, handler);
    if (!wrapped->core->Opened(info)) {
        error = "cannot write the packet record or trace";
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    handler = &wrapped->handler;
    recorder = wrapped;
    return VK_SUCCESS;
}

void WrapRecordedParser(const VkSharedBaseObj<VkVideoRefCountBase>& recorder, VkSharedBaseObj<dec::IPacketParser>& parser) {
    if (!recorder || !parser) {
        return;
    }
    // CreatePacketRecorder() hands out a Recorder as the recorder.
    parser = std::make_shared<RecordingParser>(std::static_pointer_cast<Recorder>(recorder)->core, parser);
}

void WrapRecordedContext(const VkSharedBaseObj<VkVideoRefCountBase>& recorder, VkSharedBaseObj<dec::IDecodeContext>& context) {
    if (!recorder || !context) {
        return;
    }
    context = std::make_shared<RecordingContext>(std::static_pointer_cast<Recorder>(recorder)->core, context);
}

bool WriteRecordTrace(const char* recordPath, FILE* out, bool blobs, std::string& error) {
    std::vector<Record> records;
    if (!ReadRecordFile(recordPath, records, error)) {
        return false;
    }
    HeaderPayload header = {};
    PayloadReader(records[0].payload).Get(header);
    PacketTraceOptions options;
    options.blobs = blobs;
    PacketTraceWriter trace(out, static_cast<VkVideoCodecOperationFlagBitsKHR>(header.codec), options);
    std::map<uint32_t, VkSharedBaseObj<ReplayParameterSet>> sets;
    for (size_t i = 1; i < records.size(); i++) {
        const Record& record = records[i];
        PayloadReader reader(record.payload);
        bool ok = true;
        switch (record.kind) {
            case RecordKind::Sequence: {
                dec::DecodeFormat format;
                int32_t result = 0;
                ok = reader.Get(format) && reader.Get(result);
                if (ok) {
                    trace.Sequence(format, result);
                }
                break;
            }
            case RecordKind::Configure: {
                dec::DecodeFormat format;
                dec::ConfigureResult result;
                int32_t status = 0;
                ok = reader.Get(format) && reader.Get(result) && reader.Get(status);
                if (ok) {
                    trace.Configure(format, &result, static_cast<VkResult>(status));
                }
                break;
            }
            case RecordKind::ParameterSet: {
                ParameterSetPayload set = {};
                VkSharedBaseObj<ReplayParameterSet> object;
                ok = (ReadParameterSet(record.payload, set, object) != kNoParameterSet);
                if (ok) {
                    sets[set.id] = object;
                    if (set.given != 0) {
                        Blob blob;
                        CopyStdParameterSet(*object, blob);
                        trace.ParameterSet(set.identity.stdType, set.identity.vpsId, set.identity.spsId, set.identity.ppsId,
                                           set.identity.updateCount, blob.Crc());
                    }
                }
                break;
            }
            case RecordKind::Picture: {
                RecordedPicture picture;
                dec::DecodePacket packet;
                ok = picture.Read(record.payload) && picture.Build(sets, packet);
                if (ok) {
                    trace.Picture(packet, picture.Bytes().data() + packet.bitstream.offset);
                }
                break;
            }
            case RecordKind::PictureResult: {
                int32_t status = 0;
                dec::SubmitResult result;
                ok = reader.Get(status) && reader.Get(result);
                if (ok) {
                    trace.Result(&result, static_cast<VkResult>(status));
                }
                break;
            }
            case RecordKind::Display: {
                int32_t picIdx = 0;
                VulkanVideoDisplayPictureInfo info = {};
                ok = reader.Get(picIdx) && reader.Get(info);
                if (ok) {
                    trace.Display(static_cast<dec::SurfaceId>(picIdx), info.timestamp);
                }
                break;
            }
            case RecordKind::Release: {
                dec::SurfaceId surface = 0;
                ok = reader.Get(surface);
                if (ok) {
                    trace.Release(surface);
                }
                break;
            }
            case RecordKind::Flush:
                trace.Flush();
                break;
            default:
                break;
        }
        if (!ok) {
            error = "damaged record " + std::to_string(i) + " of kind " + std::to_string(static_cast<uint32_t>(record.kind));
            return false;
        }
    }
    trace.End();
    return true;
}

}  // namespace packet
}  // namespace video
}  // namespace vk
