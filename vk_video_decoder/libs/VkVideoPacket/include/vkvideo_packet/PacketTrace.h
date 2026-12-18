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
 * PacketTrace.h: the packet trace, a canonical text of what a producer hands a decode context.
 *
 * One line per event, "tag key=value ...", picture lines indented under their "pic" line. Two
 * producers of the same stream, the parser and a VA-API translator, give the same trace when they
 * hand the decode context the same packets: the trace holds no address, no surface id and no slot.
 *
 * Pictures are named, not surfaces. PictureNames is the one place that turns surface ids into
 * names: a picture is "P<n>", n being the decode order of the packet that wrote it (the second
 * field of a pair keeps its first field's name); a surface no packet wrote is "U<k>", k in the
 * order such surfaces first appear; no surface is "-". A producer's surface pool, its reuse of
 * surfaces and the numbering of its ids therefore do not show in the trace.
 *
 * The reference state is printed in a canonical order, sorted by name, and the reference names
 * (H.265 RefPicSet lists, AV1 and VP9 names) as picture names, so the order in which a producer
 * lists its references does not show either. What a producer may give either way is printed as the
 * value the decode uses: an AV1 reference that inherits its reference information, or an AV1 or VP9
 * reference with a zero coded size, shows the information and size its picture's own packet set
 * up; an AV1 or VP9 reference frame that holds no picture is not printed.
 *
 * Std structures that are not printed field by field are printed as the CRC32 of their deep copy
 * (PacketBlob.h); --blobs adds their bytes in hex.
 *
 * The line tags: "packet-trace" (header), "seq" (the parser's Sequence item), "configure"
 * (IDecodeContext::Configure), "params" (a parameter set handed to the decoder), "pic" with
 * "  picture", "  book", "  info", "  setup", "  ref", "  names", "  bits", "  result"; "disp" (a
 * picture queued for display), "release" (IDecodeContext::ReleaseSurface), "flush", "eos".
 */

#ifndef VKVIDEO_PACKET_TRACE_H_
#define VKVIDEO_PACKET_TRACE_H_

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>

#include "vkvideo_packet/PacketBlob.h"
#include "vkvideo_parser/VkVideoDecodeDevice.h"
#include "vkvideo_parser/VkVideoDecodePacket.h"

namespace vk {
namespace video {
namespace packet {

class PictureNames {
   public:
    // A packet writes target: it gets the next picture name, unless it is the second field of the
    // picture the surface holds.
    void Write(dec::SurfaceId target, bool secondField);
    std::string Name(dec::SurfaceId surface);
    // The decode order number of the picture the surface holds, or -1 for one no packet wrote.
    int64_t PictureNumber(dec::SurfaceId surface) const;

   private:
    std::map<dec::SurfaceId, int64_t> m_pictures;  // surface -> decode order of the packet that wrote it
    std::map<dec::SurfaceId, int64_t> m_unwritten;
    int64_t m_written = 0;
};

struct PacketTraceOptions {
    // Adds the hex bytes of every blob a line reports by CRC.
    bool blobs = false;
};

class PacketTraceWriter {
   public:
    PacketTraceWriter(FILE* out, VkVideoCodecOperationFlagBitsKHR codec, const PacketTraceOptions& options = {});

    // The parser's Sequence item, and what the player answered: the picture count, -1 for a refusal.
    // A sequence that updates the last accepted one shows whether it changes its format or its
    // coded extent.
    void Sequence(const dec::DecodeFormat& format, int32_t result);
    void Configure(const dec::DecodeFormat& format, const dec::ConfigureResult* result, VkResult status);
    // A parameter set handed to the player (the ParameterSet item).
    void ParameterSet(uint32_t kind, int32_t vpsId, int32_t spsId, int32_t ppsId, uint32_t updateCount, uint32_t crc);
    // A picture, before SubmitPicture; the result after it. bytes, when given, are the packet's
    // bytes in place of its bitstream buffer's.
    void Picture(const dec::DecodePacket& packet, const uint8_t* bytes = nullptr);
    void Result(const dec::SubmitResult* result, VkResult status);
    void Display(dec::SurfaceId surface, int64_t timestamp);
    void Release(dec::SurfaceId surface);
    void Flush();
    void End();

   private:
    void Emit(const std::string& line);
    void BlobLine(const char* tag, const Blob& blob);

    FILE* m_out;
    VkVideoCodecOperationFlagBitsKHR m_codec;
    PacketTraceOptions m_options;
    PictureNames m_names;
    // Per picture number: the AV1 reference information and the coded size its packet set up.
    std::map<int64_t, StdVideoDecodeAV1ReferenceInfo> m_av1Setup;
    std::map<int64_t, VkExtent2D> m_setupExtent;
    uint64_t m_pictures = 0;
    uint64_t m_displayed = 0;
    // The last sequence the player accepted.
    dec::DecodeFormat m_accepted;
};

}  // namespace packet
}  // namespace video
}  // namespace vk

#endif  // VKVIDEO_PACKET_TRACE_H_
