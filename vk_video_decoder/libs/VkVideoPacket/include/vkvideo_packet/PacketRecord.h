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
 * PacketRecord.h: recording what a producer hands a decode context, and replaying it.
 *
 * PacketRecorder sits between the packet parser (VkVideoPacketParser.h) and its player. It passes
 * every item and call through and keeps a record of it: the sequences, the parameter sets, every
 * decode packet with its Std structures and its bytes, the pictures the parser takes from the
 * player's pool and the ones it shows, and the bytes each Parse call consumed. It writes the record
 * file, the packet trace (PacketTrace.h), or both.
 *
 * The replay parser takes the packet parser's place: it reads a record and hands the player the same
 * items, with no bitstream parsing. Each Parse call replays the items the recorded call handed over
 * and reports the bytes it consumed, so the player's demuxing loop runs as it did when the stream
 * was recorded. Decoding the same stream directly and from its record gives the same
 * pictures; a regression then lies in the producer when only the direct decode changes, and in the
 * decoder when the replay changes too.
 *
 * The replay maps each recorded picture to a picture it takes from the player's pool, and holds it
 * until the record no longer uses it (as a target, a reference, an output or a displayed picture)
 * and no DPB slot holds it. A recorded picture index can therefore map to a different index.
 *
 * The record holds structures as the build that made it lays them out (PacketBlob.h): replay it
 * with the same build.
 */

#ifndef VKVIDEO_PACKET_RECORD_H_
#define VKVIDEO_PACKET_RECORD_H_

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "vkvideo_parser/VkVideoPacketParser.h"

namespace vk {
namespace video {
namespace packet {

enum class RecordKind : uint32_t {
    Header = 1,         // codec, version, alignments
    Sequence = 2,       // the parser's Sequence item: the format and the picture count, -1 for a refusal
    Configure = 3,      // IDecodeContext::Configure: the format, the result and the status
    ParameterSet = 4,   // a parameter set object, handed to the decoder or only named by a packet
    Picture = 5,        // a decode packet, before the player submits it
    PictureResult = 6,  // SubmitPicture's status and SubmitResult
    Reserve = 7,        // a picture the parser took from the player's pool
    Display = 8,        // a picture to show (the Output item)
    Release = 9,        // IDecodeContext::ReleaseSurface
    Flush = 10,         // IDecodeContext::Flush
    Parse = 11,         // the end of a Parse call
    End = 12,           // the parser's counters at the end
};

struct Record {
    RecordKind kind;
    std::vector<uint8_t> payload;
};

// Reads a whole record file. False, with a message, for a file that is not a record or is damaged.
bool ReadRecordFile(const char* path, std::vector<Record>& records, std::string& error);

class PacketRecorder;

struct PacketRecorderCreateInfo {
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    // The record file to write, or nullptr.
    const char* recordPath = nullptr;
    // The packet trace to write, or nullptr.
    const char* tracePath = nullptr;
    // An open stream for the packet trace in place of tracePath; the recorder does not close it.
    FILE* traceStream = nullptr;
    // The trace adds each blob's bytes.
    bool traceBlobs = false;
};

// Wraps the item handler a packet parser is created with. handler becomes the wrapper, which the
// parser is created with; recorder keeps it alive. The recorder writes its files as the items come
// and closes them when it and the recording parser are destroyed.
VkResult CreatePacketRecorder(const PacketRecorderCreateInfo& info, dec::IParserItemHandler*& handler,
                              VkSharedBaseObj<VkVideoRefCountBase>& recorder, std::string& error);
// Wraps a packet parser created with the handler CreatePacketRecorder() returned, so the record holds
// the bytes each Parse call consumed.
void WrapRecordedParser(const VkSharedBaseObj<VkVideoRefCountBase>& recorder, VkSharedBaseObj<dec::IPacketParser>& parser);

// Wraps the decode context the player calls, so the record holds its Configure, ReleaseSurface and
// Flush calls with their results: a replay compares its own Configure results with them.
void WrapRecordedContext(const VkSharedBaseObj<VkVideoRefCountBase>& recorder, VkSharedBaseObj<dec::IDecodeContext>& context);
// A packet parser that replays the record at path to the handler, which outlives it.
VkResult CreatePacketReplayParser(const char* path, VkVideoCodecOperationFlagBitsKHR codec, dec::IParserItemHandler* handler,
                                  VkSharedBaseObj<dec::IPacketParser>& parser, std::string& error);

// Writes the packet trace of a record, as the recorder writes it while recording. False, with a
// message, for a record that cannot be read.
bool WriteRecordTrace(const char* recordPath, FILE* out, bool blobs, std::string& error);

}  // namespace packet
}  // namespace video
}  // namespace vk

#endif  // VKVIDEO_PACKET_RECORD_H_
