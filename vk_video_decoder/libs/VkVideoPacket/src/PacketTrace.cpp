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

#include "vkvideo_packet/PacketTrace.h"

#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <initializer_list>
#include <utility>
#include <vector>

#include "vkvideo_packet/PacketBlob.h"
#include "vkvideo_packet/PacketParameterSets.h"

namespace vk {
namespace video {
namespace packet {

void PictureNames::Write(dec::SurfaceId target, bool secondField) {
    if (target == dec::NoSurface) {
        return;
    }
    const auto found = m_pictures.find(target);
    if (secondField && (found != m_pictures.end())) {
        return;
    }
    m_pictures[target] = m_written++;
}

std::string PictureNames::Name(dec::SurfaceId surface) {
    if (surface == dec::NoSurface) {
        return "-";
    }
    const auto found = m_pictures.find(surface);
    if (found != m_pictures.end()) {
        return "P" + std::to_string(found->second);
    }
    auto unwritten = m_unwritten.find(surface);
    if (unwritten == m_unwritten.end()) {
        unwritten = m_unwritten.emplace(surface, static_cast<int64_t>(m_unwritten.size())).first;
    }
    return "U" + std::to_string(unwritten->second);
}

int64_t PictureNames::PictureNumber(dec::SurfaceId surface) const {
    const auto found = m_pictures.find(surface);
    return (found != m_pictures.end()) ? found->second : -1;
}

namespace {

// One trace line: a tag and key=value tokens.
class Line {
   public:
    explicit Line(const char* tag) : m_text(tag) {}

    Line& Num(const char* key, int64_t value) {
        Key(key);
        m_text += std::to_string(value);
        return *this;
    }
    Line& Hex(const char* key, uint64_t value) {
        char text[24];
        snprintf(text, sizeof(text), "0x%" PRIx64, value);
        Key(key);
        m_text += text;
        return *this;
    }
    Line& Crc(const char* key, uint32_t value) {
        char text[16];
        snprintf(text, sizeof(text), "%08x", value);
        Key(key);
        m_text += text;
        return *this;
    }
    Line& Str(const char* key, const std::string& value) {
        Key(key);
        m_text += value;
        return *this;
    }
    template <typename T>
    Line& Array(const char* key, const T* values, size_t count) {
        Key(key);
        m_text += '[';
        for (size_t i = 0; i < count; i++) {
            if (i != 0) {
                m_text += ',';
            }
            m_text += std::to_string(static_cast<int64_t>(values[i]));
        }
        m_text += ']';
        return *this;
    }
    Line& Names(const char* key, const std::vector<std::string>& names) {
        Key(key);
        m_text += '[';
        for (size_t i = 0; i < names.size(); i++) {
            if (i != 0) {
                m_text += ',';
            }
            m_text += names[i];
        }
        m_text += ']';
        return *this;
    }
    Line& Flags(const char* key, std::initializer_list<std::pair<const char*, uint32_t>> flags) {
        Key(key);
        bool any = false;
        for (const auto& flag : flags) {
            if (flag.second != 0) {
                if (any) {
                    m_text += '|';
                }
                m_text += flag.first;
                any = true;
            }
        }
        if (!any) {
            m_text += '-';
        }
        return *this;
    }
    const std::string& Text() const { return m_text; }

   private:
    void Key(const char* key) {
        m_text += ' ';
        m_text += key;
        m_text += '=';
    }
    std::string m_text;
};

const char* CodecName(VkVideoCodecOperationFlagBitsKHR codec) {
    switch (codec) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            return "h264";
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            return "h265";
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
            return "av1";
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
            return "vp9";
        default:
            return "none";
    }
}

std::string ExtentText(const VkExtent2D& extent) { return std::to_string(extent.width) + "x" + std::to_string(extent.height); }

void AddAv1ReferenceInfo(Line& line, const StdVideoDecodeAV1ReferenceInfo& info) {
    line.Num("frame_type", info.frame_type)
        .Num("order_hint", info.OrderHint)
        .Hex("sign_bias", info.RefFrameSignBias)
        .Array("saved", info.SavedOrderHints, STD_VIDEO_AV1_NUM_REF_FRAMES)
        .Flags("flags", {{"cdf", info.flags.disable_frame_end_update_cdf}, {"seg", info.flags.segmentation_enabled}});
}

// The entry's sort key in the canonical order: the picture, then the H.264 frame index and POCs,
// which tell apart the gap frames that have no picture.
struct EntryKey {
    int64_t picture;  // decode order; past every picture for an unwritten surface and for none
    std::string name;
    uint32_t frameIdx;
    int32_t poc0;
    int32_t poc1;
    bool operator<(const EntryKey& other) const {
        if (picture != other.picture) return picture < other.picture;
        if (name != other.name) return name < other.name;
        if (frameIdx != other.frameIdx) return frameIdx < other.frameIdx;
        if (poc0 != other.poc0) return poc0 < other.poc0;
        return poc1 < other.poc1;
    }
};

}  // namespace

PacketTraceWriter::PacketTraceWriter(FILE* out, VkVideoCodecOperationFlagBitsKHR codec, const PacketTraceOptions& options)
    : m_out(out), m_codec(codec), m_options(options) {
    Emit(Line("packet-trace").Num("version", 1).Str("codec", CodecName(codec)).Text());
}

void PacketTraceWriter::Emit(const std::string& line) {
    if (m_out == nullptr) {
        return;
    }
    fputs(line.c_str(), m_out);
    fputc('\n', m_out);
}

void PacketTraceWriter::BlobLine(const char* tag, const Blob& blob) {
    if (!m_options.blobs || blob.Empty()) {
        return;
    }
    std::string text = std::string("    blob name=") + tag + " bytes=";
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < blob.Size(); i++) {
        text += digits[blob.Data()[i] >> 4];
        text += digits[blob.Data()[i] & 15];
    }
    Emit(text);
}

void PacketTraceWriter::Sequence(const dec::DecodeFormat& format, int32_t result) {
    const bool reconfigureFormat =
        format.sequenceUpdate &&
        ((format.codec != m_accepted.codec) || (format.chromaSubsampling != m_accepted.chromaSubsampling) ||
         (format.lumaBitDepthMinus8 != m_accepted.lumaBitDepthMinus8) ||
         (format.chromaBitDepthMinus8 != m_accepted.chromaBitDepthMinus8) || (format.progressive != m_accepted.progressive));
    const bool reconfigureExtent = format.sequenceUpdate && ((format.codedExtent.width != m_accepted.codedExtent.width) ||
                                                             (format.codedExtent.height != m_accepted.codedExtent.height));
    const int32_t display[4] = {format.displayArea.offset.x, format.displayArea.offset.y,
                                format.displayArea.offset.x + static_cast<int32_t>(format.displayArea.extent.width),
                                format.displayArea.offset.y + static_cast<int32_t>(format.displayArea.extent.height)};
    Emit(Line("seq")
             .Str("codec", CodecName(format.codec))
             .Num("width", format.codedExtent.width)
             .Num("height", format.codedExtent.height)
             .Array("display", display, 4)
             .Num("chroma", format.chromaSubsampling)
             .Num("bitDepth", format.lumaBitDepthMinus8 + 8)
             .Num("profile", format.codecProfile)
             .Num("minDecodeSurfaces", format.minPictureCount)
             .Num("maxDpbSlots", format.dpbSlotCount)
             .Flags("flags", {{"update", format.sequenceUpdate ? 1u : 0u},
                              {"reconfigureFormat", reconfigureFormat ? 1u : 0u},
                              {"reconfigureExtent", reconfigureExtent ? 1u : 0u},
                              {"progressive", format.progressive ? 1u : 0u},
                              {"fields", format.interlaced ? 1u : 0u},
                              {"filmGrain", format.filmGrain ? 1u : 0u}})
             .Num("result", result)
             .Text());
    if (result > 0) {
        m_accepted = format;
    }
}

void PacketTraceWriter::Configure(const dec::DecodeFormat& format, const dec::ConfigureResult* result, VkResult status) {
    Line line("configure");
    line.Str("codec", CodecName(format.codec))
        .Num("profile", format.codecProfile)
        .Num("chroma", format.chromaSubsampling)
        .Hex("lumaBitDepth", format.lumaBitDepth)
        .Hex("chromaBitDepth", format.chromaBitDepth)
        .Str("coded", ExtentText(format.codedExtent))
        .Str("max", ExtentText(format.maxCodedExtent))
        .Num("minPictures", format.minPictureCount)
        .Num("dpbSlots", format.dpbSlotCount)
        .Flags("flags", {{"interlaced", format.interlaced ? 1u : 0u},
                         {"filmGrain", format.filmGrain ? 1u : 0u},
                         {"progressive", format.progressive ? 1u : 0u},
                         {"update", format.sequenceUpdate ? 1u : 0u}})
        .Num("status", status);
    if ((result != nullptr) && (status == VK_SUCCESS)) {
        line.Num("pictures", result->pictureCount)
            .Num("recreated", result->sessionRecreated ? 1 : 0)
            .Str("sessionMax", ExtentText(result->sessionMaxCodedExtent))
            .Num("sessionDpbSlots", result->sessionMaxDpbSlots);
    }
    Emit(line.Text());
}

void PacketTraceWriter::ParameterSet(uint32_t kind, int32_t vpsId, int32_t spsId, int32_t ppsId, uint32_t updateCount,
                                     uint32_t crc) {
    Emit(Line("params")
             .Str("kind", ParameterSetKindName(kind))
             .Num("vps", vpsId)
             .Num("sps", spsId)
             .Num("pps", ppsId)
             .Num("update", updateCount)
             .Crc("crc", crc)
             .Text());
}

void PacketTraceWriter::Picture(const dec::DecodePacket& packet, const uint8_t* bytes) {
    const dec::PacketPicture& picture = packet.picture;
    m_names.Write(picture.target, picture.flags.secondField != 0);
    // The output surface is a picture of its own, written by this packet.
    m_names.Write(picture.output, false);

    Emit(Line("pic")
             .Num("index", static_cast<int64_t>(m_pictures++))
             .Str("target", m_names.Name(picture.target))
             .Str("output", m_names.Name(picture.output))
             .Text());
    Emit(Line("  picture")
             .Flags("flags", {{"progressive", picture.flags.progressiveFrame},
                              {"field", picture.flags.fieldPic},
                              {"bottom", picture.flags.bottomField},
                              {"second", picture.flags.secondField},
                              {"topFirst", picture.flags.topFieldFirst},
                              {"unpaired", picture.flags.unpairedField},
                              {"repeat", picture.flags.repeatFirstField},
                              {"ref", picture.flags.refPic},
                              {"filmGrain", picture.flags.applyFilmGrain}})
             .Num("width", picture.displayWidth)
             .Num("height", picture.displayHeight)
             .Text());
    // Bookkeeping that is the producer's own: VA has no timestamps and no decode counter.
    Emit(
        Line("  book")
            .Num("decodePicCount", static_cast<int64_t>(picture.decodePicCount))
            .Num("ts", picture.timestamp)
            .Num("view", picture.viewId)
            .Flags("sync", {{"unpaired", picture.frameSyncInfo.unpairedField}, {"toFirst", picture.frameSyncInfo.syncToFirstField}})
            .Text());

    // The parameter sets and the codec picture information, by CRC.
    {
        Line params("  params");
        const dec::PacketParameterSets& sets = packet.parameterSets;
        const StdVideoPictureParametersSet* const all[] = {sets.pVps, sets.pSps, sets.pPps};
        const char* const keys[] = {"vps", "sps", "pps"};
        for (int i = 0; i < 3; i++) {
            Blob blob;
            if ((all[i] != nullptr) && CopyStdParameterSet(*all[i], blob)) {
                params.Crc(keys[i], blob.Crc());
            } else {
                params.Str(keys[i], "-");
            }
        }
        params.Num("inline", sets.inlineParameterSets ? 1 : 0);
        Emit(params.Text());
    }
    {
        Blob blob;
        std::string error;
        Line info("  info");
        if (packet.pCodecPictureInfo == nullptr) {
            // A producer that builds the reference state only, such as a VA translator's test.
            info.Str("std", "-");
        } else if (CopyCodecPictureInfo(packet.pCodecPictureInfo, blob, error)) {
            info.Num("bytes", static_cast<int64_t>(blob.Size())).Crc("crc", blob.Crc());
        } else {
            info.Str("error", "\"" + error + "\"");
        }
        Emit(info.Text());
        BlobLine("info", blob);
    }
    const void* const pInfo = packet.pCodecPictureInfo;
    switch (CodecOperationOf(pInfo)) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR: {
            const auto& vk = *static_cast<const VkVideoDecodeH264PictureInfoKHR*>(pInfo);
            const StdVideoDecodeH264PictureInfo& std = *vk.pStdPictureInfo;
            Emit(Line("  h264")
                     .Num("sps", std.seq_parameter_set_id)
                     .Num("pps", std.pic_parameter_set_id)
                     .Num("frame_num", std.frame_num)
                     .Num("idr_pic_id", std.idr_pic_id)
                     .Array("poc", std.PicOrderCnt, 2)
                     .Flags("flags", {{"field", std.flags.field_pic_flag},
                                      {"bottom", std.flags.bottom_field_flag},
                                      {"ref", std.flags.is_reference},
                                      {"intra", std.flags.is_intra},
                                      {"idr", std.flags.IdrPicFlag},
                                      {"pairs", std.flags.complementary_field_pair}})
                     .Array("slices", vk.pSliceOffsets, vk.sliceCount)
                     .Text());
            break;
        }
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR: {
            const auto& vk = *static_cast<const VkVideoDecodeH265PictureInfoKHR*>(pInfo);
            const StdVideoDecodeH265PictureInfo& std = *vk.pStdPictureInfo;
            Emit(Line("  h265")
                     .Num("vps", std.sps_video_parameter_set_id)
                     .Num("sps", std.pps_seq_parameter_set_id)
                     .Num("pps", std.pps_pic_parameter_set_id)
                     .Num("poc", std.PicOrderCntVal)
                     .Num("st_rps_bits", std.NumBitsForSTRefPicSetInSlice)
                     .Num("delta_pocs", std.NumDeltaPocsOfRefRpsIdx)
                     .Flags("flags", {{"irap", std.flags.IrapPicFlag},
                                      {"idr", std.flags.IdrPicFlag},
                                      {"isref", std.flags.IsReference},
                                      {"sps_rps", std.flags.short_term_ref_pic_set_sps_flag}})
                     .Array("segments", vk.pSliceSegmentOffsets, vk.sliceSegmentCount)
                     .Text());
            break;
        }
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR: {
            const auto& vk = *static_cast<const VkVideoDecodeAV1PictureInfoKHR*>(pInfo);
            const StdVideoDecodeAV1PictureInfo& std = *vk.pStdPictureInfo;
            Emit(Line("  av1")
                     .Num("frame_type", std.frame_type)
                     .Num("order_hint", std.OrderHint)
                     .Hex("refresh", std.refresh_frame_flags)
                     .Num("primary_ref", std.primary_ref_frame)
                     .Array("order_hints", std.OrderHints, STD_VIDEO_AV1_NUM_REF_FRAMES)
                     .Flags("flags", {{"error_resilient", std.flags.error_resilient_mode},
                                      {"intrabc", std.flags.allow_intrabc},
                                      {"grain", std.flags.apply_grain}})
                     .Num("tiles", vk.tileCount)
                     .Array("tile_offsets", vk.pTileOffsets, vk.tileCount)
                     .Array("tile_sizes", vk.pTileSizes, vk.tileCount)
                     .Text());
            break;
        }
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR: {
            const auto& vk = *static_cast<const VkVideoDecodeVP9PictureInfoKHR*>(pInfo);
            const StdVideoDecodeVP9PictureInfo& std = *vk.pStdPictureInfo;
            Emit(Line("  vp9")
                     .Num("profile", std.profile)
                     .Num("frame_type", std.frame_type)
                     .Hex("refresh", std.refresh_frame_flags)
                     .Flags("flags", {{"intra_only", std.flags.intra_only},
                                      {"show", std.flags.show_frame},
                                      {"error_resilient", std.flags.error_resilient_mode}})
                     .Num("uncompressed", vk.uncompressedHeaderOffset)
                     .Num("compressed", vk.compressedHeaderOffset)
                     .Num("tiles", vk.tilesOffset)
                     .Text());
            break;
        }
        default:
            break;
    }

    // The picture's own reference information: what its DPB slot records about it.
    {
        Line setup("  setup");
        switch (m_codec) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
                if (packet.setup.pStdReferenceInfo != nullptr) {
                    const auto& std = *static_cast<const StdVideoDecodeH264ReferenceInfo*>(packet.setup.pStdReferenceInfo);
                    setup.Num("frame_num", std.FrameNum)
                        .Array("poc", std.PicOrderCnt, 2)
                        .Flags("flags", {{"top", std.flags.top_field_flag},
                                         {"bottom", std.flags.bottom_field_flag},
                                         {"lt", std.flags.used_for_long_term_reference},
                                         {"nonexisting", std.flags.is_non_existing}});
                } else {
                    setup.Str("std", "-");
                }
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
                if (packet.setup.pStdReferenceInfo != nullptr) {
                    const auto& std = *static_cast<const StdVideoDecodeH265ReferenceInfo*>(packet.setup.pStdReferenceInfo);
                    setup.Num("poc", std.PicOrderCntVal)
                        .Flags("flags",
                               {{"lt", std.flags.used_for_long_term_reference}, {"unused", std.flags.unused_for_reference}});
                } else {
                    setup.Str("std", "-");
                }
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
                if (packet.setup.pStdReferenceInfo != nullptr) {
                    AddAv1ReferenceInfo(setup, *static_cast<const StdVideoDecodeAV1ReferenceInfo*>(packet.setup.pStdReferenceInfo));
                } else {
                    setup.Str("std", "-");
                }
                setup.Str("extent", ExtentText(packet.setup.codedExtent));
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
                setup.Str("extent", ExtentText(packet.setup.codedExtent));
                break;
            default:
                break;
        }
        Emit(setup.Text());
        // What later references to this picture inherit.
        const int64_t number = m_names.PictureNumber(packet.picture.target);
        m_setupExtent[number] = packet.setup.codedExtent;
        if ((m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) && (packet.setup.pStdReferenceInfo != nullptr)) {
            m_av1Setup[number] = *static_cast<const StdVideoDecodeAV1ReferenceInfo*>(packet.setup.pStdReferenceInfo);
        }
    }

    // The reference state, in the canonical order, and the names as picture names.
    const uint32_t count = std::min<uint32_t>(packet.referenceCount, dec::MaxReferenceEntries);
    std::vector<std::string> entryNames(count);
    std::vector<std::pair<EntryKey, uint32_t>> order;
    for (uint32_t i = 0; i < count; i++) {
        const dec::PacketReference& entry = packet.references[i];
        entryNames[i] = m_names.Name(entry.surface);
        int64_t number = m_names.PictureNumber(entry.surface);
        if (number < 0) {
            number = INT64_MAX;
        }
        order.push_back({{number, entryNames[i], entry.frameIdx, entry.picOrderCnt[0], entry.picOrderCnt[1]}, i});
    }
    std::stable_sort(
        order.begin(), order.end(),
        [](const std::pair<EntryKey, uint32_t>& a, const std::pair<EntryKey, uint32_t>& b) { return a.first < b.first; });
    const bool av1 = (m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    const bool namedFrames = av1 || (m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR);
    for (const auto& item : order) {
        const dec::PacketReference& entry = packet.references[item.second];
        // An AV1 or VP9 reference frame that holds no picture is nothing the decode reads.
        if (namedFrames && (entry.surface == dec::NoSurface)) {
            continue;
        }
        const int64_t number = m_names.PictureNumber(entry.surface);
        // The coded size the picture's packet set up stands for a zero size.
        VkExtent2D extent = entry.codedExtent;
        if ((extent.width == 0) && (extent.height == 0) && (m_setupExtent.count(number) != 0)) {
            extent = m_setupExtent[number];
        }
        Line ref("  ref");
        ref.Str("pic", entryNames[item.second])
            .Flags("flags", {{"lt", entry.flags & VVS_DPB_MAP_ENTRY_LONG_TERM_BIT},
                             {"nonexisting", entry.flags & VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT},
                             {"top", entry.flags & VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT},
                             {"bottom", entry.flags & VVS_DPB_MAP_ENTRY_BOTTOM_FIELD_BIT}});
        switch (m_codec) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
                ref.Num("frameIdx", entry.frameIdx).Array("poc", entry.picOrderCnt, 2);
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
                ref.Num("poc", entry.picOrderCnt[0]);
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
                // An inherited reference information is the one the picture's own packet set up.
                if (((entry.flags & VVS_DPB_MAP_ENTRY_INHERIT_BIT) == 0) && (entry.pAV1ReferenceInfo != nullptr)) {
                    AddAv1ReferenceInfo(ref, *entry.pAV1ReferenceInfo);
                } else if (m_av1Setup.count(number) != 0) {
                    AddAv1ReferenceInfo(ref, m_av1Setup[number]);
                } else {
                    ref.Str("std", "-");
                }
                ref.Str("extent", ExtentText(extent));
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
                ref.Str("extent", ExtentText(extent));
                break;
            default:
                break;
        }
        Emit(ref.Text());
    }

    auto listNames = [&](const uint8_t* list, size_t size) {
        std::vector<std::string> names;
        for (size_t i = 0; (i < size) && (list[i] != VVS_DPB_MAP_NO_ENTRY); i++) {
            names.push_back((list[i] < count) ? entryNames[list[i]] : "?" + std::to_string(list[i]));
        }
        return names;
    };
    if (m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        Emit(Line("  names")
                 .Names("before", listNames(packet.names.h265StCurrBefore, STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE))
                 .Names("after", listNames(packet.names.h265StCurrAfter, STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE))
                 .Names("lt", listNames(packet.names.h265LtCurr, STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE))
                 .Text());
    } else if ((m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ||
               (m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)) {
        const size_t size = (m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ? VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR
                                                                                     : VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR;
        std::vector<std::string> names;
        for (size_t i = 0; i < size; i++) {
            const int8_t entry = packet.names.referenceNameEntries[i];
            names.push_back(
                (entry < 0) ? "-" : ((static_cast<uint32_t>(entry) < count) ? entryNames[entry] : "?" + std::to_string(entry)));
        }
        Emit(Line("  names").Names("refs", names).Text());
    }

    // The bytes the decode reads.
    {
        Line bits("  bits");
        const dec::PacketBitstream& bitstream = packet.bitstream;
        bits.Num("size", static_cast<int64_t>(bitstream.size))
            .Num("firstSlice", bitstream.firstSliceIndex)
            .Num("slices", bitstream.sliceCount);
        VkDeviceSize available = bitstream.size;
        const uint8_t* data = bytes;
        if ((data == nullptr) && bitstream.buffer) {
            data = bitstream.buffer->GetReadOnlyDataPtr(bitstream.offset, available);
        }
        if ((data != nullptr) && (available >= bitstream.size)) {
            bits.Crc("crc", Crc32(data, static_cast<size_t>(bitstream.size)));
        } else {
            bits.Str("crc", "-");
        }
        Emit(bits.Text());
    }
}

void PacketTraceWriter::Result(const dec::SubmitResult* result, VkResult status) {
    Line line("  result");
    line.Num("status", status);
    if ((result != nullptr) && result->slotsMapped) {
        std::vector<std::string> released;
        for (uint32_t i = 0; i < result->releasedSurfaceCount; i++) {
            released.push_back(m_names.Name(result->releasedSurfaces[i]));
        }
        std::sort(released.begin(), released.end());
        line.Num("inSlot", result->targetInSlot ? 1 : 0).Names("released", released);
    }
    Emit(line.Text());
}

void PacketTraceWriter::Display(dec::SurfaceId surface, int64_t timestamp) {
    m_displayed++;
    Emit(Line("disp").Str("pic", m_names.Name(surface)).Num("ts", timestamp).Text());
}

void PacketTraceWriter::Release(dec::SurfaceId surface) { Emit(Line("release").Str("pic", m_names.Name(surface)).Text()); }

void PacketTraceWriter::Flush() { Emit("flush"); }

void PacketTraceWriter::End() {
    Emit(Line("eos").Num("pictures", static_cast<int64_t>(m_pictures)).Num("displayed", static_cast<int64_t>(m_displayed)).Text());
}

}  // namespace packet
}  // namespace video
}  // namespace vk
