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
 * vkva-encode-replay <capture> [--trace T] [--packet-trace P] [--header-stream S]: a VA encode
 * capture through the encode translator, device-free.
 *
 *   --trace          the encode packets as canonical text, one block per picture, surfaces named S<n>
 *                    in the order they first appear
 *   --packet-trace   each packet's reference state as a decode packet trace (vkvideo_packet/PacketTrace.h):
 *                    the target, its setup reference information and the reference entries. The parser
 *                    writes the same trace for the header-only stream (vk-video-adapter-trace
 *                    --packet-trace), so packet_equivalence.py compares the two
 *   --header-stream  the header-only stream: the client's packed units in access unit order, as the
 *                    translators place them (VkVaUnitPrecedesSlices), each packed slice header
 *                    completed with a placeholder body (one bits to the byte boundary, as CABAC's
 *                    alignment, a data byte 0xff, then 0x80), as an Annex B stream a parser reads as a
 *                    decoder would
 *   --lists          each picture's final reference lists as order counts relative to the picture's own,
 *                    "pic <n> l0=[..] l1=[..]", the form vkva-decode-lists writes for a decoder's lists
 *   --slots          the slot mapper's encode entry (vkvideo_dpb/vvs_dpb_map.h) over each context's
 *                    packets: per picture the setup slot, the entries' slots and the released pictures;
 *                    a refusal, a picture that changes slot, an entry in the setup slot or a slot count
 *                    past the recorded RTX 5080's fails the picture
 *   --syntax         each picture's SPS, PPS and slice headers as the packet holds them, one line each,
 *                    under the H.264 syntax element names FFmpeg's trace_headers prints; an element the
 *                    syntax repeats lists its values in bitstream order, loop terminators included
 *   --context        only the encode context with this VA id (decimal or 0x hex): a client with
 *                    several sessions in one capture, such as Chromium's concurrent encoders, gets one
 *                    header-only stream per session
 *
 * vkva-encode-replay --parse-stream <stream> --codec h264|h265|av1 runs the encode parsers over a coded stream
 * instead, such as a conformance stream: every SPS, PPS and VPS, and every slice header against the parameter sets
 * it names (H.264 and H.265, Annex B), or every sequence and frame header (av1: OBUs with their sizes, bare or in
 * IVF; av1annexb: AV1's Annex B, length-prefixed temporal units, frame units and OBUs), keeping the eight reference
 * frames as the frames' refresh flags update them. It prints how many units
 * parsed and each refusal's reason with its count. Exit status 0 unless the stream cannot be read; refusals are
 * the parsers' answers to syntax the driver does not encode.
 *
 * H.264 and H.265: the codec of the capture's first encode context; contexts of another codec are
 * skipped. Exit status 0 when every picture of those contexts translates; the reason for each refusal
 * goes to stderr.
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_h264.h>
#include <vk_video/vulkan_video_codec_h264std_decode.h>
#include <vk_video/vulkan_video_codec_av1std_decode.h>
#include <vk_video/vulkan_video_codec_h265std_decode.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkVaEncodeBits.h"
#include "VkVaEncodeCapture.h"
#include "VkVaEncodeInput.h"
#include "VkVaH264Encode.h"
#include "VkVaAV1Encode.h"
#include "VkVaH265Encode.h"
#include "VkVaRecordedProbes.h"
#include "VkVaTrace.h"
#include "vkvideo_dpb/vvs_dpb_map.h"
#include "vkvideo_packet/PacketTrace.h"

using namespace vk::video::vaapi;
namespace enc = vk::video::enc;

namespace {

class SlotCheck;

struct Context : VkVaCaptureEncoder {
    std::unique_ptr<SlotCheck> slots;
};

// Input surfaces and picture keys named by first appearance, S<n> and P<n>, so a trace does not
// depend on a driver's id numbering. A picture key has the high bit set (VkVaPictureKey).
class SurfaceNames {
   public:
    std::string Name(uint32_t id) {
        const bool picture = (id & 0x80000000u) && (id != enc::NoPicture);
        std::map<uint32_t, std::string>& names = picture ? m_pictures : m_surfaces;
        auto it = names.find(id);
        if (it == names.end()) {
            it = names.emplace(id, (picture ? "P" : "S") + std::to_string(names.size())).first;
        }
        return it->second;
    }

   private:
    std::map<uint32_t, std::string> m_surfaces;
    std::map<uint32_t, std::string> m_pictures;
};

const char* PictureTypeName(StdVideoH264PictureType type) {
    switch (type) {
        case STD_VIDEO_H264_PICTURE_TYPE_IDR:
            return "IDR";
        case STD_VIDEO_H264_PICTURE_TYPE_I:
            return "I";
        case STD_VIDEO_H264_PICTURE_TYPE_P:
            return "P";
        case STD_VIDEO_H264_PICTURE_TYPE_B:
            return "B";
        default:
            return "?";
    }
}

std::string List(const uint8_t* entries, uint32_t count) {
    std::string text = "[";
    for (uint32_t i = 0; i < count; i++) {
        text += (i ? "," : "") + ((entries[i] == enc::NoEntry) ? std::string("-") : std::to_string(entries[i]));
    }
    return text + "]";
}

// The packet's rate control, the units around the implementation's output and the translator's
// notes: the end of each picture's block.
enum class UnitKind { H264, H265, AV1 };

void WriteRateAndUnits(FILE* out, const enc::EncodePacket& p, const std::vector<std::string>& notes, UnitKind kind) {
    const enc::EncodeRateControl& rc = p.rateControl;
    fprintf(out, "  rc control=%s%s%s mode=%u avg=%llu max=%llu fps=%u/%u vbv=%u/%u ql=%u gop=%u idr=%u b=%u qp=%s%d:%s%d%s\n",
            (rc.control & VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR) ? "reset," : "",
            (rc.control & VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR) ? "rc," : "",
            (rc.control & VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR) ? "ql" : "-", rc.mode,
            static_cast<unsigned long long>(rc.averageBitrate), static_cast<unsigned long long>(rc.maxBitrate),
            rc.frameRateNumerator, rc.frameRateDenominator, rc.virtualBufferSizeInMs, rc.initialVirtualBufferSizeInMs,
            rc.qualityLevel, rc.gopFrameCount, rc.idrPeriod, rc.consecutiveBFrameCount, rc.useMinQp ? "" : "~", rc.minQp,
            rc.useMaxQp ? "" : "~", rc.maxQp, rc.fillerData ? " filler" : "");
    for (const auto* units : {&p.prefix, &p.suffix}) {
        fprintf(out, "  %s", (units == &p.prefix) ? "prefix" : "suffix");
        for (const enc::EncodeUnit& u : *units) {
            if (u.kind == enc::EncodeUnit::Kind::ParameterSets) {
                if (kind == UnitKind::AV1) {
                    fprintf(out, " sets(sequence)");
                } else if (kind == UnitKind::H265) {
                    fprintf(out, " sets(%s%s%s)", u.writeVps ? "vps," : "", u.writeSps ? "sps," : "", u.writePps ? "pps" : "");
                } else {
                    fprintf(out, " sets(%s%s)", u.writeSps ? "sps" : "", u.writePps ? ",pps" : "");
                }
            } else {
                if (kind == UnitKind::AV1) {
                    fprintf(out, " obu%u(%zu)", u.bytes.empty() ? 0u : ((u.bytes[0] >> 3) & 0xfu), u.bytes.size());
                    continue;
                }
                const size_t header = ((u.bytes.size() > 3) && (u.bytes[2] == 0)) ? 4 : 3;
                const uint32_t type = (u.bytes.size() > header) ? ((kind == UnitKind::H265) ? ((u.bytes[header] >> 1) & 0x3fu)
                                                                                            : (u.bytes[header] & 0x1fu))
                                                                : 0u;
                fprintf(out, " nal%u(%zu)", type, u.bytes.size());
            }
        }
        fprintf(out, "\n");
    }
    for (const std::string& note : notes) {
        fprintf(out, "  note %s\n", note.c_str());
    }
}

void WriteTrace(FILE* out, uint32_t index, const enc::EncodePacket& p, SurfaceNames& names, const std::vector<std::string>& notes) {
    const enc::EncodePictureH264& h = p.h264;
    fprintf(out, "pic index=%u input=%s target=%s type=%s ref=%u frame_num=%u poc=%d idr_pic_id=%u\n", index,
            names.Name(p.input).c_str(), names.Name(p.setup).c_str(), PictureTypeName(h.info.primary_pic_type),
            h.info.flags.is_reference, h.info.frame_num, h.info.PicOrderCnt, h.info.idr_pic_id);
    fprintf(out, "  format profile=%u depth=%s extent=%ux%u slots=%u refs=%u tuning=%u\n", p.format.stdProfile,
            (p.format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) ? "10" : "8", p.format.codedExtent.width,
            p.format.codedExtent.height, p.format.dpbSlotCount, p.format.maxActiveReferences, p.format.tuningMode);
    const StdVideoH264SequenceParameterSet& sps = p.parameterSets->h264.sps;
    const StdVideoH264PictureParameterSet& pps = p.parameterSets->h264.pps;
    fprintf(
        out,
        "  params identity=%016llx sps=%u pps=%u level=%u refs=%u poc_type=%u frame_num_bits=%u poc_lsb_bits=%u cabac=%u t8x8=%u "
        "init_qp=%d cqp_offsets=%d,%d deblock_ctrl=%u vui=%u\n",
        static_cast<unsigned long long>(p.parameterSets->identity), sps.seq_parameter_set_id, pps.pic_parameter_set_id,
        sps.level_idc, sps.max_num_ref_frames, sps.pic_order_cnt_type, sps.log2_max_frame_num_minus4 + 4,
        sps.log2_max_pic_order_cnt_lsb_minus4 + 4, pps.flags.entropy_coding_mode_flag, pps.flags.transform_8x8_mode_flag,
        26 + pps.pic_init_qp_minus26, pps.chroma_qp_index_offset, pps.second_chroma_qp_index_offset,
        pps.flags.deblocking_filter_control_present_flag, sps.flags.vui_parameters_present_flag);
    fprintf(out, "  lists l0=%s l1=%s", List(h.lists.RefPicList0, h.lists.num_ref_idx_l0_active_minus1 + 1u).c_str(),
            (h.info.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_B)
                ? List(h.lists.RefPicList1, h.lists.num_ref_idx_l1_active_minus1 + 1u).c_str()
                : "[]");
    for (uint32_t x = 0; x < 2; x++) {
        if (!h.modifications[x].empty()) {
            fprintf(out, " mod%u=", x);
            for (const StdVideoEncodeH264RefListModEntry& m : h.modifications[x]) {
                fprintf(out, "%u:%u ", m.modification_of_pic_nums_idc,
                        (m.modification_of_pic_nums_idc == STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_LONG_TERM)
                            ? m.long_term_pic_num
                            : m.abs_diff_pic_num_minus1);
            }
        }
    }
    if (h.info.flags.adaptive_ref_pic_marking_mode_flag) {
        fprintf(out, " mmco=");
        for (const StdVideoEncodeH264RefPicMarkingEntry& m : h.marking) {
            fprintf(out, "%u:%u:%u:%u:%u ", m.memory_management_control_operation, m.difference_of_pic_nums_minus1,
                    m.long_term_pic_num, m.long_term_frame_idx, m.max_long_term_frame_idx_plus1);
        }
    }
    fprintf(out, "\n");
    for (size_t i = 0; i < h.slices.size(); i++) {
        const StdVideoEncodeH264SliceHeader& s = h.slices[i];
        fprintf(out, "  slice first_mb=%u type=%u qp=%d qp_delta=%d override=%u direct_spatial=%u cabac_init=%u deblock=%u:%d:%d\n",
                s.first_mb_in_slice, s.slice_type, h.constantQp[i], s.slice_qp_delta, s.flags.num_ref_idx_active_override_flag,
                s.flags.direct_spatial_mv_pred_flag, s.cabac_init_idc, s.disable_deblocking_filter_idc,
                s.slice_alpha_c0_offset_div2, s.slice_beta_offset_div2);
    }
    for (uint32_t i = 0; i < p.referenceCount; i++) {
        const StdVideoEncodeH264ReferenceInfo& r = p.references[i].info.h264;
        fprintf(out, "  ref entry=%u surface=%s frame_num=%u poc=%d lt=%u lt_idx=%u type=%s\n", i,
                names.Name(p.references[i].picture).c_str(), r.FrameNum, r.PicOrderCnt, r.flags.used_for_long_term_reference,
                r.long_term_frame_idx, PictureTypeName(r.primary_pic_type));
    }
    fprintf(out, "  setup frame_num=%u poc=%d lt=%u lt_idx=%u\n", h.setup.FrameNum, h.setup.PicOrderCnt,
            h.setup.flags.used_for_long_term_reference, h.setup.long_term_frame_idx);
    WriteRateAndUnits(out, p, notes, UnitKind::H264);
}

// The packet's reference state as a decode packet, for the parser's packet trace format.
void WritePacketTrace(vk::video::packet::PacketTraceWriter& trace, const enc::EncodePacket& p) {
    vk::video::dec::DecodePacket packet;
    packet.picture.target = p.setup;
    packet.picture.flags.refPic = p.h264.info.flags.is_reference;
    StdVideoDecodeH264ReferenceInfo setup = {};
    setup.FrameNum = static_cast<uint16_t>(p.h264.setup.FrameNum);
    setup.PicOrderCnt[0] = p.h264.setup.PicOrderCnt;
    setup.PicOrderCnt[1] = p.h264.setup.PicOrderCnt;
    setup.flags.used_for_long_term_reference = p.h264.setup.flags.used_for_long_term_reference;
    packet.setup.pStdReferenceInfo = &setup;
    packet.referenceCount = p.referenceCount;
    for (uint32_t i = 0; i < p.referenceCount; i++) {
        const StdVideoEncodeH264ReferenceInfo& r = p.references[i].info.h264;
        VvsDpbMapEntry& entry = packet.references[i];
        entry = {};
        entry.surface = p.references[i].picture;
        entry.flags = r.flags.used_for_long_term_reference ? VVS_DPB_MAP_ENTRY_LONG_TERM_BIT : 0;
        entry.frameIdx = r.flags.used_for_long_term_reference ? r.long_term_frame_idx : r.FrameNum;
        entry.picOrderCnt[0] = r.PicOrderCnt;
        entry.picOrderCnt[1] = r.PicOrderCnt;
    }
    trace.Picture(packet);
}

// The final reference lists as order counts relative to the picture's.
void WriteLists(FILE* out, uint32_t index, const enc::EncodePacket& p) {
    const enc::EncodePictureH264& h = p.h264;
    fprintf(out, "pic %u", index);
    const uint32_t listCount = (h.info.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_B)   ? 2
                               : (h.info.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_P) ? 1
                                                                                            : 0;
    for (uint32_t x = 0; x < 2; x++) {
        const uint8_t* list = x ? h.lists.RefPicList1 : h.lists.RefPicList0;
        const uint32_t count =
            (x < listCount) ? (x ? h.lists.num_ref_idx_l1_active_minus1 : h.lists.num_ref_idx_l0_active_minus1) + 1u : 0u;
        fprintf(out, " l%u=[", x);
        for (uint32_t i = 0; i < count; i++) {
            if (list[i] == enc::NoEntry) {
                fprintf(out, "%s-", i ? "," : "");
            } else {
                const StdVideoEncodeH264ReferenceInfo& r = p.references[list[i]].info.h264;
                fprintf(out, "%s%d%s", i ? "," : "", r.PicOrderCnt - h.info.PicOrderCnt,
                        r.flags.used_for_long_term_reference ? "L" : "");
            }
        }
        fprintf(out, "]");
    }
    fprintf(out, "\n");
}

// level_idc of a Std level (Table A-1).
uint32_t LevelIdc(StdVideoH264LevelIdc level) {
    static const uint32_t kIdc[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
    return (static_cast<uint32_t>(level) < sizeof(kIdc) / sizeof(kIdc[0])) ? kIdc[level] : 0;
}

// The packet's parameter sets and slice headers under the syntax element names of the H.264
// specification, as FFmpeg's trace_headers prints them.
void WriteSyntax(FILE* out, const enc::EncodePacket& p) {
    const enc::EncodeParameterSetsH264& sets = p.parameterSets->h264;
    const StdVideoH264SequenceParameterSet& s = sets.sps;
    fprintf(out,
            "sps profile_idc=%u constraint_set0_flag=%u constraint_set1_flag=%u constraint_set2_flag=%u constraint_set3_flag=%u "
            "constraint_set4_flag=%u constraint_set5_flag=%u level_idc=%u seq_parameter_set_id=%u",
            s.profile_idc, s.flags.constraint_set0_flag, s.flags.constraint_set1_flag, s.flags.constraint_set2_flag,
            s.flags.constraint_set3_flag, s.flags.constraint_set4_flag, s.flags.constraint_set5_flag, LevelIdc(s.level_idc),
            s.seq_parameter_set_id);
    if ((s.profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH) || (s.profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH_10) ||
        (s.profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH_422) ||
        (s.profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE)) {
        fprintf(out,
                " chroma_format_idc=%u bit_depth_luma_minus8=%u bit_depth_chroma_minus8=%u qpprime_y_zero_transform_bypass_flag=%u",
                s.chroma_format_idc, s.bit_depth_luma_minus8, s.bit_depth_chroma_minus8,
                s.flags.qpprime_y_zero_transform_bypass_flag);
    }
    fprintf(out, " log2_max_frame_num_minus4=%u pic_order_cnt_type=%u", s.log2_max_frame_num_minus4, s.pic_order_cnt_type);
    if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        fprintf(out, " log2_max_pic_order_cnt_lsb_minus4=%u", s.log2_max_pic_order_cnt_lsb_minus4);
    }
    fprintf(out,
            " max_num_ref_frames=%u gaps_in_frame_num_allowed_flag=%u pic_width_in_mbs_minus1=%u pic_height_in_map_units_minus1=%u "
            "frame_mbs_only_flag=%u direct_8x8_inference_flag=%u frame_cropping_flag=%u",
            s.max_num_ref_frames, s.flags.gaps_in_frame_num_value_allowed_flag, s.pic_width_in_mbs_minus1,
            s.pic_height_in_map_units_minus1, s.flags.frame_mbs_only_flag, s.flags.direct_8x8_inference_flag,
            s.flags.frame_cropping_flag);
    if (s.flags.frame_cropping_flag) {
        fprintf(out, " frame_crop_left_offset=%u frame_crop_right_offset=%u frame_crop_top_offset=%u frame_crop_bottom_offset=%u",
                s.frame_crop_left_offset, s.frame_crop_right_offset, s.frame_crop_top_offset, s.frame_crop_bottom_offset);
    }
    fprintf(out, " vui_parameters_present_flag=%u", s.flags.vui_parameters_present_flag);
    if (s.flags.vui_parameters_present_flag) {
        const StdVideoH264SequenceParameterSetVui& v = sets.vui;
        fprintf(out, " aspect_ratio_info_present_flag=%u", v.flags.aspect_ratio_info_present_flag);
        if (v.flags.aspect_ratio_info_present_flag) {
            fprintf(out, " aspect_ratio_idc=%u", v.aspect_ratio_idc);
            if (v.aspect_ratio_idc == STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR) {
                fprintf(out, " sar_width=%u sar_height=%u", v.sar_width, v.sar_height);
            }
        }
        fprintf(out, " overscan_info_present_flag=%u video_signal_type_present_flag=%u", v.flags.overscan_info_present_flag,
                v.flags.video_signal_type_present_flag);
        if (v.flags.video_signal_type_present_flag) {
            fprintf(out, " video_format=%u video_full_range_flag=%u colour_description_present_flag=%u", v.video_format,
                    v.flags.video_full_range_flag, v.flags.color_description_present_flag);
            if (v.flags.color_description_present_flag) {
                fprintf(out, " colour_primaries=%u transfer_characteristics=%u matrix_coefficients=%u", v.colour_primaries,
                        v.transfer_characteristics, v.matrix_coefficients);
            }
        }
        fprintf(out, " chroma_loc_info_present_flag=%u timing_info_present_flag=%u", v.flags.chroma_loc_info_present_flag,
                v.flags.timing_info_present_flag);
        if (v.flags.timing_info_present_flag) {
            fprintf(out, " num_units_in_tick=%u time_scale=%u fixed_frame_rate_flag=%u", v.num_units_in_tick, v.time_scale,
                    v.flags.fixed_frame_rate_flag);
        }
        fprintf(out, " nal_hrd_parameters_present_flag=%u vcl_hrd_parameters_present_flag=%u bitstream_restriction_flag=%u",
                v.flags.nal_hrd_parameters_present_flag, v.flags.vcl_hrd_parameters_present_flag,
                v.flags.bitstream_restriction_flag);
        if (v.flags.nal_hrd_parameters_present_flag && !v.flags.vcl_hrd_parameters_present_flag) {
            const StdVideoH264HrdParameters& h = sets.hrd;
            fprintf(out,
                    " cpb_cnt_minus1=%u bit_rate_scale=%u cpb_size_scale=%u bit_rate_value_minus1=%u cpb_size_value_minus1=%u "
                    "cbr_flag=%u",
                    h.cpb_cnt_minus1, h.bit_rate_scale, h.cpb_size_scale, h.bit_rate_value_minus1[0], h.cpb_size_value_minus1[0],
                    h.cbr_flag[0]);
        }
        if (v.flags.bitstream_restriction_flag) {
            fprintf(out, " max_num_reorder_frames=%u max_dec_frame_buffering=%u", v.max_num_reorder_frames,
                    v.max_dec_frame_buffering);
        }
    }
    fprintf(out, "\n");
    const StdVideoH264PictureParameterSet& pp = sets.pps;
    fprintf(out,
            "pps pic_parameter_set_id=%u seq_parameter_set_id=%u entropy_coding_mode_flag=%u "
            "bottom_field_pic_order_in_frame_present_flag=%u "
            "num_ref_idx_l0_default_active_minus1=%u num_ref_idx_l1_default_active_minus1=%u weighted_pred_flag=%u "
            "weighted_bipred_idc=%u "
            "pic_init_qp_minus26=%d pic_init_qs_minus26=%d chroma_qp_index_offset=%d deblocking_filter_control_present_flag=%u "
            "constrained_intra_pred_flag=%u redundant_pic_cnt_present_flag=%u\n",
            pp.pic_parameter_set_id, pp.seq_parameter_set_id, pp.flags.entropy_coding_mode_flag,
            pp.flags.bottom_field_pic_order_in_frame_present_flag, pp.num_ref_idx_l0_default_active_minus1,
            pp.num_ref_idx_l1_default_active_minus1, pp.flags.weighted_pred_flag, pp.weighted_bipred_idc, pp.pic_init_qp_minus26,
            pp.pic_init_qs_minus26, pp.chroma_qp_index_offset, pp.flags.deblocking_filter_control_present_flag,
            pp.flags.constrained_intra_pred_flag, pp.flags.redundant_pic_cnt_present_flag);
    const enc::EncodePictureH264& h = p.h264;
    const uint32_t maxLsb = 1u << (s.log2_max_pic_order_cnt_lsb_minus4 + 4);
    for (const StdVideoEncodeH264SliceHeader& sl : h.slices) {
        const uint32_t type = sl.slice_type;
        fprintf(out, "slice first_mb_in_slice=%u slice_type=%u pic_parameter_set_id=%u frame_num=%u", sl.first_mb_in_slice, type,
                h.info.pic_parameter_set_id, h.info.frame_num);
        if (h.info.flags.IdrPicFlag) {
            fprintf(out, " idr_pic_id=%u", h.info.idr_pic_id);
        }
        if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
            fprintf(out, " pic_order_cnt_lsb=%u", static_cast<uint32_t>(h.info.PicOrderCnt) & (maxLsb - 1));
        }
        if (type == STD_VIDEO_H264_SLICE_TYPE_B) {
            fprintf(out, " direct_spatial_mv_pred_flag=%u", sl.flags.direct_spatial_mv_pred_flag);
        }
        if ((type == STD_VIDEO_H264_SLICE_TYPE_P) || (type == STD_VIDEO_H264_SLICE_TYPE_B)) {
            fprintf(out, " num_ref_idx_active_override_flag=%u", sl.flags.num_ref_idx_active_override_flag);
            if (sl.flags.num_ref_idx_active_override_flag) {
                fprintf(out, " num_ref_idx_l0_active_minus1=%u", h.lists.num_ref_idx_l0_active_minus1);
                if (type == STD_VIDEO_H264_SLICE_TYPE_B) {
                    fprintf(out, " num_ref_idx_l1_active_minus1=%u", h.lists.num_ref_idx_l1_active_minus1);
                }
            }
            // Repeated elements, in bitstream order with the loops' closing values.
            std::string idc, absDiff, longTermPicNum;
            for (uint32_t x = 0; x < ((type == STD_VIDEO_H264_SLICE_TYPE_B) ? 2u : 1u); x++) {
                const bool flag =
                    x ? h.lists.flags.ref_pic_list_modification_flag_l1 : h.lists.flags.ref_pic_list_modification_flag_l0;
                fprintf(out, " ref_pic_list_modification_flag_l%u=%u", x, flag ? 1u : 0u);
                if (!flag) {
                    continue;
                }
                for (const StdVideoEncodeH264RefListModEntry& m : h.modifications[x]) {
                    idc += (idc.empty() ? "" : ",") + std::to_string(m.modification_of_pic_nums_idc);
                    if (m.modification_of_pic_nums_idc == STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_LONG_TERM) {
                        longTermPicNum += (longTermPicNum.empty() ? "" : ",") + std::to_string(m.long_term_pic_num);
                    } else {
                        absDiff += (absDiff.empty() ? "" : ",") + std::to_string(m.abs_diff_pic_num_minus1);
                    }
                }
                idc += (idc.empty() ? "" : ",") + std::string("3");
            }
            if (!idc.empty()) {
                fprintf(out, " modification_of_pic_nums_idc=%s", idc.c_str());
            }
            if (!absDiff.empty()) {
                fprintf(out, " abs_diff_pic_num_minus1=%s", absDiff.c_str());
            }
            if (!longTermPicNum.empty()) {
                fprintf(out, " long_term_pic_num=%s", longTermPicNum.c_str());
            }
        }
        if (h.info.flags.is_reference) {
            if (h.info.flags.IdrPicFlag) {
                fprintf(out, " no_output_of_prior_pics_flag=%u long_term_reference_flag=%u",
                        h.info.flags.no_output_of_prior_pics_flag, h.info.flags.long_term_reference_flag);
            } else {
                fprintf(out, " adaptive_ref_pic_marking_mode_flag=%u", h.info.flags.adaptive_ref_pic_marking_mode_flag);
                if (h.info.flags.adaptive_ref_pic_marking_mode_flag) {
                    std::string ops, diffs, ltIdx, maxIdx, ltPicNum;
                    for (const StdVideoEncodeH264RefPicMarkingEntry& m : h.marking) {
                        const uint32_t op = m.memory_management_control_operation;
                        ops += std::to_string(op) + ",";
                        if ((op == 1) || (op == 3)) {
                            diffs += (diffs.empty() ? "" : ",") + std::to_string(m.difference_of_pic_nums_minus1);
                        }
                        if (op == 2) {
                            ltPicNum += (ltPicNum.empty() ? "" : ",") + std::to_string(m.long_term_pic_num);
                        }
                        if ((op == 3) || (op == 6)) {
                            ltIdx += (ltIdx.empty() ? "" : ",") + std::to_string(m.long_term_frame_idx);
                        }
                        if (op == 4) {
                            maxIdx += (maxIdx.empty() ? "" : ",") + std::to_string(m.max_long_term_frame_idx_plus1);
                        }
                    }
                    fprintf(out, " memory_management_control_operation=%s0", ops.c_str());
                    if (!diffs.empty()) {
                        fprintf(out, " difference_of_pic_nums_minus1=%s", diffs.c_str());
                    }
                    if (!ltPicNum.empty()) {
                        fprintf(out, " mmco_long_term_pic_num=%s", ltPicNum.c_str());
                    }
                    if (!ltIdx.empty()) {
                        fprintf(out, " long_term_frame_idx=%s", ltIdx.c_str());
                    }
                    if (!maxIdx.empty()) {
                        fprintf(out, " max_long_term_frame_idx_plus1=%s", maxIdx.c_str());
                    }
                }
            }
        }
        if (pp.flags.entropy_coding_mode_flag && (type != STD_VIDEO_H264_SLICE_TYPE_I)) {
            fprintf(out, " cabac_init_idc=%u", sl.cabac_init_idc);
        }
        fprintf(out, " slice_qp_delta=%d", sl.slice_qp_delta);
        if (pp.flags.deblocking_filter_control_present_flag) {
            fprintf(out, " disable_deblocking_filter_idc=%u", sl.disable_deblocking_filter_idc);
            if (sl.disable_deblocking_filter_idc != 1) {
                fprintf(out, " slice_alpha_c0_offset_div2=%d slice_beta_offset_div2=%d", sl.slice_alpha_c0_offset_div2,
                        sl.slice_beta_offset_div2);
            }
        }
        fprintf(out, "\n");
    }
}

// The order of a picture's units in its access unit, as the translators place them: the non-VCL units
// VkVaUnitPrecedesSlices puts before the slices, the slices, then the other non-VCL units.
std::vector<size_t> AccessUnitOrder(const std::vector<VkVaPackedUnit>& units, VkVaUnitSyntax syntax, bool (*isVcl)(uint32_t)) {
    size_t splice = units.size();
    for (size_t i = 0; i < units.size(); i++) {
        if (isVcl(units[i].nalUnitType)) {
            splice = i;
            break;
        }
    }
    std::vector<size_t> order;
    for (int pass = 0; pass < 3; pass++) {
        for (size_t i = 0; i < units.size(); i++) {
            const int place = isVcl(units[i].nalUnitType)                                       ? 1
                              : VkVaUnitPrecedesSlices(syntax, units[i].nalUnitType, i, splice) ? 0
                                                                                                : 2;
            if (place == pass) {
                order.push_back(i);
            }
        }
    }
    return order;
}

bool IsH264Slice(uint32_t type) { return (type == kVkVaH264NalSlice) || (type == kVkVaH264NalIdr); }

// The packed units of a picture as a header-only stream: every unit as the client wrote it, in access
// unit order, each slice header completed with a body parsers do not decode: one bits to the byte
// boundary (CABAC's cabac_alignment_one_bit), a data byte, then a byte of rbsp_slice_trailing_bits().
// A parser that requires slice data after the header (FFmpeg's CBS checks more_rbsp_data()) then
// reads every slice of the picture.
void WriteHeaderStream(FILE* out, const std::vector<VkVaPackedUnit>& units) {
    static const uint8_t kStartCode[] = {0, 0, 0, 1};
    for (size_t index : AccessUnitOrder(units, VkVaUnitSyntax::H264, IsH264Slice)) {
        const VkVaPackedUnit& unit = units[index];
        const bool slice = IsH264Slice(unit.nalUnitType);
        if (!slice) {
            if (unit.hasEmulationBytes) {
                fwrite(unit.bytes.data(), 1, unit.bytes.size(), out);
            } else {
                const size_t payload = unit.headerOffset + 1;
                fwrite(kStartCode, 1, sizeof(kStartCode), out);
                fwrite(unit.bytes.data() + unit.headerOffset, 1, 1, out);
                const std::vector<uint8_t> escaped = VkVaEscapeRbsp(unit.bytes.data() + payload, unit.bytes.size() - payload);
                fwrite(escaped.data(), 1, escaped.size(), out);
            }
            continue;
        }
        const size_t payload = unit.headerOffset + 1;
        const std::vector<uint8_t> rbsp = unit.hasEmulationBytes
                                              ? VkVaRbspOf(unit.bytes.data() + payload, unit.bytes.size() - payload)
                                              : std::vector<uint8_t>(unit.bytes.begin() + payload, unit.bytes.end());
        const size_t headerBits = unit.headerBits - 8;
        VkVaRbspReader reader(rbsp.data(), rbsp.size());
        VkVaBitWriter writer;
        for (size_t i = 0; i < headerBits; i++) {
            uint32_t bit = 0;
            if (!reader.Read(1, &bit)) {
                break;
            }
            writer.Bit(bit);
        }
        while (writer.BitCount() & 7) {
            writer.Bit(1);
        }
        writer.Write(8, 0xff);
        writer.Write(8, 0x80);
        const std::vector<uint8_t> escaped = VkVaEscapeRbsp(writer.Bytes().data(), writer.Bytes().size());
        fwrite(kStartCode, 1, sizeof(kStartCode), out);
        fwrite(unit.bytes.data() + unit.headerOffset, 1, 1, out);
        fwrite(escaped.data(), 1, escaped.size(), out);
    }
}

// ---- H.265 ----

const char* PictureTypeName265(StdVideoH265PictureType type) {
    switch (type) {
        case STD_VIDEO_H265_PICTURE_TYPE_IDR:
            return "IDR";
        case STD_VIDEO_H265_PICTURE_TYPE_I:
            return "I";
        case STD_VIDEO_H265_PICTURE_TYPE_P:
            return "P";
        case STD_VIDEO_H265_PICTURE_TYPE_B:
            return "B";
        default:
            return "?";
    }
}

// The short-term reference picture set the picture uses, in explicit form.
const StdVideoH265ShortTermRefPicSet* PictureRps(const enc::EncodePacket& p) {
    const enc::EncodePictureH265& h = p.h265;
    if (h.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_IDR) {
        return nullptr;
    }
    if (h.info.flags.short_term_ref_pic_set_sps_flag) {
        const std::vector<StdVideoH265ShortTermRefPicSet>& sets = p.parameterSets->h265.shortTermRefPicSets;
        return (h.info.short_term_ref_pic_set_idx < sets.size()) ? &sets[h.info.short_term_ref_pic_set_idx] : nullptr;
    }
    return &h.shortTermRefPicSet;
}

// The picture's RefPicSetStCurrBefore, RefPicSetStCurrAfter and RefPicSetStFoll as order counts.
void RpsPocs(const enc::EncodePacket& p, std::vector<int32_t>* before, std::vector<int32_t>* after, std::vector<int32_t>* foll) {
    const StdVideoH265ShortTermRefPicSet* rps = PictureRps(p);
    if (rps == nullptr) {
        return;
    }
    int32_t poc = p.h265.info.PicOrderCntVal;
    for (uint32_t i = 0; i < rps->num_negative_pics; i++) {
        poc -= rps->delta_poc_s0_minus1[i] + 1;
        ((rps->used_by_curr_pic_s0_flag >> i) & 1u ? before : foll)->push_back(poc);
    }
    poc = p.h265.info.PicOrderCntVal;
    for (uint32_t i = 0; i < rps->num_positive_pics; i++) {
        poc += rps->delta_poc_s1_minus1[i] + 1;
        ((rps->used_by_curr_pic_s1_flag >> i) & 1u ? after : foll)->push_back(poc);
    }
}

std::string Pocs(const std::vector<int32_t>& pocs) {
    std::string text = "[";
    for (size_t i = 0; i < pocs.size(); i++) {
        text += (i ? "," : "") + std::to_string(pocs[i]);
    }
    return text + "]";
}

void WriteTraceH265(FILE* out, uint32_t index, const enc::EncodePacket& p, SurfaceNames& names,
                    const std::vector<std::string>& notes) {
    const enc::EncodePictureH265& h = p.h265;
    fprintf(out, "pic index=%u input=%s target=%s type=%s nal=%u ref=%u poc=%d\n", index, names.Name(p.input).c_str(),
            names.Name(p.setup).c_str(), PictureTypeName265(h.info.pic_type), h.nalUnitType, h.info.flags.is_reference,
            h.info.PicOrderCntVal);
    fprintf(out, "  format profile=%u depth=%s extent=%ux%u slots=%u refs=%u tuning=%u\n", p.format.stdProfile,
            (p.format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) ? "10" : "8", p.format.codedExtent.width,
            p.format.codedExtent.height, p.format.dpbSlotCount, p.format.maxActiveReferences, p.format.tuningMode);
    const enc::EncodeParameterSetsH265& sets = p.parameterSets->h265;
    const StdVideoH265SequenceParameterSet& sps = sets.sps;
    const StdVideoH265PictureParameterSet& pps = sets.pps;
    fprintf(out,
            "  params identity=%016llx vps=%u sps=%u pps=%u level=%u dpb=%u reorder=%u poc_lsb_bits=%u cb=%u..%u tb=%u..%u amp=%u "
            "sao=%u tmvp=%u sis=%u rps_sets=%zu init_qp=%d cu_qp_delta=%u:%u cqp_offsets=%d,%d sdh=%u lists_mod=%u deblock=%u:%u "
            "vui=%u\n",
            static_cast<unsigned long long>(p.parameterSets->identity), sets.vps.vps_video_parameter_set_id,
            sps.sps_seq_parameter_set_id, pps.pps_pic_parameter_set_id, sets.spsProfileTierLevel.general_level_idc,
            sets.spsDecPicBufMgr.max_dec_pic_buffering_minus1[0] + 1u, sets.spsDecPicBufMgr.max_num_reorder_pics[0],
            sps.log2_max_pic_order_cnt_lsb_minus4 + 4u, 8u << sps.log2_min_luma_coding_block_size_minus3,
            8u << (sps.log2_min_luma_coding_block_size_minus3 + sps.log2_diff_max_min_luma_coding_block_size),
            4u << sps.log2_min_luma_transform_block_size_minus2,
            4u << (sps.log2_min_luma_transform_block_size_minus2 + sps.log2_diff_max_min_luma_transform_block_size),
            sps.flags.amp_enabled_flag, sps.flags.sample_adaptive_offset_enabled_flag, sps.flags.sps_temporal_mvp_enabled_flag,
            sps.flags.strong_intra_smoothing_enabled_flag, sets.shortTermRefPicSets.size(), 26 + pps.init_qp_minus26,
            pps.flags.cu_qp_delta_enabled_flag, pps.diff_cu_qp_delta_depth, pps.pps_cb_qp_offset, pps.pps_cr_qp_offset,
            pps.flags.sign_data_hiding_enabled_flag, pps.flags.lists_modification_present_flag,
            pps.flags.deblocking_filter_override_enabled_flag, pps.flags.pps_deblocking_filter_disabled_flag,
            sps.flags.vui_parameters_present_flag);
    std::vector<int32_t> before, after, foll;
    RpsPocs(p, &before, &after, &foll);
    fprintf(out, "  rps sps=%u idx=%u before=%s after=%s foll=%s\n", h.info.flags.short_term_ref_pic_set_sps_flag,
            h.info.short_term_ref_pic_set_idx, Pocs(before).c_str(), Pocs(after).c_str(), Pocs(foll).c_str());
    const bool isB = (h.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_B);
    const bool isP = (h.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_P);
    fprintf(out, "  lists l0=%s l1=%s",
            (isP || isB) ? List(h.lists.RefPicList0, h.lists.num_ref_idx_l0_active_minus1 + 1u).c_str() : "[]",
            isB ? List(h.lists.RefPicList1, h.lists.num_ref_idx_l1_active_minus1 + 1u).c_str() : "[]");
    if (h.lists.flags.ref_pic_list_modification_flag_l0) {
        fprintf(out, " entry0=%s", List(h.lists.list_entry_l0, h.lists.num_ref_idx_l0_active_minus1 + 1u).c_str());
    }
    if (h.lists.flags.ref_pic_list_modification_flag_l1) {
        fprintf(out, " entry1=%s", List(h.lists.list_entry_l1, h.lists.num_ref_idx_l1_active_minus1 + 1u).c_str());
    }
    fprintf(out, "\n");
    for (size_t i = 0; i < h.slices.size(); i++) {
        const StdVideoEncodeH265SliceSegmentHeader& s = h.slices[i];
        fprintf(
            out,
            "  slice address=%u type=%u qp=%d qp_delta=%d cqp=%d,%d override=%u merge=%u sao=%u%u deblock=%u:%u:%d:%d lf_across=%u "
            "col=%u:%u cabac_init=%u mvd_l1_zero=%u\n",
            s.slice_segment_address, s.slice_type, h.constantQp[i], s.slice_qp_delta, s.slice_cb_qp_offset, s.slice_cr_qp_offset,
            s.flags.num_ref_idx_active_override_flag, s.MaxNumMergeCand, s.flags.slice_sao_luma_flag, s.flags.slice_sao_chroma_flag,
            s.flags.deblocking_filter_override_flag, s.flags.slice_deblocking_filter_disabled_flag, s.slice_beta_offset_div2,
            s.slice_tc_offset_div2, s.flags.slice_loop_filter_across_slices_enabled_flag, s.flags.collocated_from_l0_flag,
            s.collocated_ref_idx, s.flags.cabac_init_flag, s.flags.mvd_l1_zero_flag);
    }
    for (uint32_t i = 0; i < p.referenceCount; i++) {
        const StdVideoEncodeH265ReferenceInfo& r = p.references[i].info.h265;
        fprintf(out, "  ref entry=%u surface=%s poc=%d type=%s\n", i, names.Name(p.references[i].picture).c_str(), r.PicOrderCntVal,
                PictureTypeName265(r.pic_type));
    }
    fprintf(out, "  setup poc=%d type=%s\n", h.setup.PicOrderCntVal, PictureTypeName265(h.setup.pic_type));
    WriteRateAndUnits(out, p, notes, UnitKind::H265);
}

// The packet's reference state as a decode packet, for the parser's packet trace format: the
// RefPicSet lists name the entries whose order counts the picture's set lists as used.
void WritePacketTraceH265(vk::video::packet::PacketTraceWriter& trace, const enc::EncodePacket& p) {
    vk::video::dec::DecodePacket packet;
    packet.picture.target = p.setup;
    packet.picture.flags.refPic = p.h265.info.flags.is_reference;
    StdVideoDecodeH265ReferenceInfo setup = {};
    setup.PicOrderCntVal = p.h265.setup.PicOrderCntVal;
    packet.setup.pStdReferenceInfo = &setup;
    packet.referenceCount = p.referenceCount;
    for (uint32_t i = 0; i < p.referenceCount; i++) {
        VvsDpbMapEntry& entry = packet.references[i];
        entry = {};
        entry.surface = p.references[i].picture;
        entry.picOrderCnt[0] = p.references[i].info.h265.PicOrderCntVal;
    }
    std::vector<int32_t> before, after, foll;
    RpsPocs(p, &before, &after, &foll);
    auto entryOf = [&](int32_t poc) -> uint8_t {
        for (uint32_t i = 0; i < p.referenceCount; i++) {
            if (p.references[i].info.h265.PicOrderCntVal == poc) {
                return static_cast<uint8_t>(i);
            }
        }
        return VVS_DPB_MAP_NO_ENTRY;
    };
    for (size_t i = 0; i < before.size() && i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
        packet.names.h265StCurrBefore[i] = entryOf(before[i]);
    }
    for (size_t i = 0; i < after.size() && i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
        packet.names.h265StCurrAfter[i] = entryOf(after[i]);
    }
    trace.Picture(packet);
}

void WriteListsH265(FILE* out, uint32_t index, const enc::EncodePacket& p) {
    const enc::EncodePictureH265& h = p.h265;
    fprintf(out, "pic %u", index);
    const uint32_t listCount = (h.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_B)   ? 2
                               : (h.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_P) ? 1
                                                                                    : 0;
    for (uint32_t x = 0; x < 2; x++) {
        const uint8_t* list = x ? h.lists.RefPicList1 : h.lists.RefPicList0;
        const uint32_t count =
            (x < listCount) ? (x ? h.lists.num_ref_idx_l1_active_minus1 : h.lists.num_ref_idx_l0_active_minus1) + 1u : 0u;
        fprintf(out, " l%u=[", x);
        for (uint32_t i = 0; i < count; i++) {
            if (list[i] == enc::NoEntry) {
                fprintf(out, "%s-", i ? "," : "");
            } else {
                fprintf(out, "%s%d", i ? "," : "", p.references[list[i]].info.h265.PicOrderCntVal - h.info.PicOrderCntVal);
            }
        }
        fprintf(out, "]");
    }
    fprintf(out, "\n");
}

// general_level_idc of a Std level (Table A.8): 30 times the level.
uint32_t LevelIdc265(StdVideoH265LevelIdc level) {
    static const uint32_t kIdc[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    return (static_cast<uint32_t>(level) < sizeof(kIdc) / sizeof(kIdc[0])) ? kIdc[level] : 0;
}

void WriteProfileTierLevel(FILE* out, const StdVideoH265ProfileTierLevel& ptl) {
    fprintf(out,
            " general_tier_flag=%u general_profile_idc=%u general_progressive_source_flag=%u general_interlaced_source_flag=%u "
            "general_non_packed_constraint_flag=%u general_frame_only_constraint_flag=%u general_level_idc=%u",
            ptl.flags.general_tier_flag, ptl.general_profile_idc, ptl.flags.general_progressive_source_flag,
            ptl.flags.general_interlaced_source_flag, ptl.flags.general_non_packed_constraint_flag,
            ptl.flags.general_frame_only_constraint_flag, LevelIdc265(ptl.general_level_idc));
}

// The packet's parameter sets and slice segment headers under the syntax element names of the H.265
// specification, as FFmpeg's trace_headers prints them. Short-term reference picture sets coded in the
// SPS are left out: the packet holds them in explicit form.
void WriteSyntaxH265(FILE* out, const enc::EncodePacket& p) {
    const enc::EncodeParameterSetsH265& sets = p.parameterSets->h265;
    const StdVideoH265VideoParameterSet& v = sets.vps;
    fprintf(out, "vps vps_video_parameter_set_id=%u vps_max_sub_layers_minus1=%u vps_temporal_id_nesting_flag=%u",
            v.vps_video_parameter_set_id, v.vps_max_sub_layers_minus1, v.flags.vps_temporal_id_nesting_flag);
    WriteProfileTierLevel(out, sets.vpsProfileTierLevel);
    fprintf(out,
            " vps_sub_layer_ordering_info_present_flag=%u vps_max_dec_pic_buffering_minus1=%u vps_max_num_reorder_pics=%u "
            "vps_max_latency_increase_plus1=%u vps_timing_info_present_flag=%u",
            v.flags.vps_sub_layer_ordering_info_present_flag, sets.vpsDecPicBufMgr.max_dec_pic_buffering_minus1[0],
            sets.vpsDecPicBufMgr.max_num_reorder_pics[0], sets.vpsDecPicBufMgr.max_latency_increase_plus1[0],
            v.flags.vps_timing_info_present_flag);
    if (v.flags.vps_timing_info_present_flag) {
        fprintf(out, " vps_num_units_in_tick=%u vps_time_scale=%u vps_poc_proportional_to_timing_flag=%u", v.vps_num_units_in_tick,
                v.vps_time_scale, v.flags.vps_poc_proportional_to_timing_flag);
        if (v.flags.vps_poc_proportional_to_timing_flag) {
            fprintf(out, " vps_num_ticks_poc_diff_one_minus1=%u", v.vps_num_ticks_poc_diff_one_minus1);
        }
    }
    fprintf(out, "\n");

    const StdVideoH265SequenceParameterSet& s = sets.sps;
    fprintf(out, "sps sps_video_parameter_set_id=%u sps_max_sub_layers_minus1=%u sps_temporal_id_nesting_flag=%u",
            s.sps_video_parameter_set_id, s.sps_max_sub_layers_minus1, s.flags.sps_temporal_id_nesting_flag);
    WriteProfileTierLevel(out, sets.spsProfileTierLevel);
    fprintf(out, " sps_seq_parameter_set_id=%u chroma_format_idc=%u", s.sps_seq_parameter_set_id, s.chroma_format_idc);
    if (s.chroma_format_idc == STD_VIDEO_H265_CHROMA_FORMAT_IDC_444) {
        fprintf(out, " separate_colour_plane_flag=%u", s.flags.separate_colour_plane_flag);
    }
    fprintf(out, " pic_width_in_luma_samples=%u pic_height_in_luma_samples=%u conformance_window_flag=%u",
            s.pic_width_in_luma_samples, s.pic_height_in_luma_samples, s.flags.conformance_window_flag);
    if (s.flags.conformance_window_flag) {
        fprintf(out, " conf_win_left_offset=%u conf_win_right_offset=%u conf_win_top_offset=%u conf_win_bottom_offset=%u",
                s.conf_win_left_offset, s.conf_win_right_offset, s.conf_win_top_offset, s.conf_win_bottom_offset);
    }
    fprintf(
        out,
        " bit_depth_luma_minus8=%u bit_depth_chroma_minus8=%u log2_max_pic_order_cnt_lsb_minus4=%u "
        "sps_sub_layer_ordering_info_present_flag=%u sps_max_dec_pic_buffering_minus1=%u sps_max_num_reorder_pics=%u "
        "sps_max_latency_increase_plus1=%u log2_min_luma_coding_block_size_minus3=%u log2_diff_max_min_luma_coding_block_size=%u "
        "log2_min_luma_transform_block_size_minus2=%u log2_diff_max_min_luma_transform_block_size=%u "
        "max_transform_hierarchy_depth_inter=%u max_transform_hierarchy_depth_intra=%u scaling_list_enabled_flag=%u "
        "amp_enabled_flag=%u sample_adaptive_offset_enabled_flag=%u pcm_enabled_flag=%u num_short_term_ref_pic_sets=%u "
        "long_term_ref_pics_present_flag=%u sps_temporal_mvp_enabled_flag=%u strong_intra_smoothing_enabled_flag=%u "
        "vui_parameters_present_flag=%u",
        s.bit_depth_luma_minus8, s.bit_depth_chroma_minus8, s.log2_max_pic_order_cnt_lsb_minus4,
        s.flags.sps_sub_layer_ordering_info_present_flag, sets.spsDecPicBufMgr.max_dec_pic_buffering_minus1[0],
        sets.spsDecPicBufMgr.max_num_reorder_pics[0], sets.spsDecPicBufMgr.max_latency_increase_plus1[0],
        s.log2_min_luma_coding_block_size_minus3, s.log2_diff_max_min_luma_coding_block_size,
        s.log2_min_luma_transform_block_size_minus2, s.log2_diff_max_min_luma_transform_block_size,
        s.max_transform_hierarchy_depth_inter, s.max_transform_hierarchy_depth_intra, s.flags.scaling_list_enabled_flag,
        s.flags.amp_enabled_flag, s.flags.sample_adaptive_offset_enabled_flag, s.flags.pcm_enabled_flag,
        s.num_short_term_ref_pic_sets, s.flags.long_term_ref_pics_present_flag, s.flags.sps_temporal_mvp_enabled_flag,
        s.flags.strong_intra_smoothing_enabled_flag, s.flags.vui_parameters_present_flag);
    if (s.flags.long_term_ref_pics_present_flag) {
        fprintf(out, " num_long_term_ref_pics_sps=%u", s.num_long_term_ref_pics_sps);
    }
    if (s.flags.vui_parameters_present_flag) {
        const StdVideoH265SequenceParameterSetVui& u = sets.vui;
        fprintf(out, " aspect_ratio_info_present_flag=%u", u.flags.aspect_ratio_info_present_flag);
        if (u.flags.aspect_ratio_info_present_flag) {
            fprintf(out, " aspect_ratio_idc=%u", u.aspect_ratio_idc);
            if (u.aspect_ratio_idc == STD_VIDEO_H265_ASPECT_RATIO_IDC_EXTENDED_SAR) {
                fprintf(out, " sar_width=%u sar_height=%u", u.sar_width, u.sar_height);
            }
        }
        fprintf(out, " overscan_info_present_flag=%u", u.flags.overscan_info_present_flag);
        if (u.flags.overscan_info_present_flag) {
            fprintf(out, " overscan_appropriate_flag=%u", u.flags.overscan_appropriate_flag);
        }
        fprintf(out, " video_signal_type_present_flag=%u", u.flags.video_signal_type_present_flag);
        if (u.flags.video_signal_type_present_flag) {
            fprintf(out, " video_format=%u video_full_range_flag=%u colour_description_present_flag=%u", u.video_format,
                    u.flags.video_full_range_flag, u.flags.colour_description_present_flag);
            if (u.flags.colour_description_present_flag) {
                fprintf(out, " colour_primaries=%u transfer_characteristics=%u matrix_coefficients=%u", u.colour_primaries,
                        u.transfer_characteristics, u.matrix_coeffs);
            }
        }
        fprintf(out, " chroma_loc_info_present_flag=%u", u.flags.chroma_loc_info_present_flag);
        if (u.flags.chroma_loc_info_present_flag) {
            fprintf(out, " chroma_sample_loc_type_top_field=%u chroma_sample_loc_type_bottom_field=%u",
                    u.chroma_sample_loc_type_top_field, u.chroma_sample_loc_type_bottom_field);
        }
        fprintf(
            out,
            " neutral_chroma_indication_flag=%u field_seq_flag=%u frame_field_info_present_flag=%u default_display_window_flag=%u",
            u.flags.neutral_chroma_indication_flag, u.flags.field_seq_flag, u.flags.frame_field_info_present_flag,
            u.flags.default_display_window_flag);
        if (u.flags.default_display_window_flag) {
            fprintf(out,
                    " def_disp_win_left_offset=%u def_disp_win_right_offset=%u def_disp_win_top_offset=%u "
                    "def_disp_win_bottom_offset=%u",
                    u.def_disp_win_left_offset, u.def_disp_win_right_offset, u.def_disp_win_top_offset,
                    u.def_disp_win_bottom_offset);
        }
        fprintf(out, " vui_timing_info_present_flag=%u", u.flags.vui_timing_info_present_flag);
        if (u.flags.vui_timing_info_present_flag) {
            fprintf(out, " vui_num_units_in_tick=%u vui_time_scale=%u vui_poc_proportional_to_timing_flag=%u",
                    u.vui_num_units_in_tick, u.vui_time_scale, u.flags.vui_poc_proportional_to_timing_flag);
            if (u.flags.vui_poc_proportional_to_timing_flag) {
                fprintf(out, " vui_num_ticks_poc_diff_one_minus1=%u", u.vui_num_ticks_poc_diff_one_minus1);
            }
            fprintf(out, " vui_hrd_parameters_present_flag=%u", u.flags.vui_hrd_parameters_present_flag);
        }
        fprintf(out, " bitstream_restriction_flag=%u", u.flags.bitstream_restriction_flag);
        if (u.flags.bitstream_restriction_flag) {
            fprintf(out,
                    " tiles_fixed_structure_flag=%u motion_vectors_over_pic_boundaries_flag=%u restricted_ref_pic_lists_flag=%u "
                    "min_spatial_segmentation_idc=%u max_bytes_per_pic_denom=%u max_bits_per_min_cu_denom=%u "
                    "log2_max_mv_length_horizontal=%u log2_max_mv_length_vertical=%u",
                    u.flags.tiles_fixed_structure_flag, u.flags.motion_vectors_over_pic_boundaries_flag,
                    u.flags.restricted_ref_pic_lists_flag, u.min_spatial_segmentation_idc, u.max_bytes_per_pic_denom,
                    u.max_bits_per_min_cu_denom, u.log2_max_mv_length_horizontal, u.log2_max_mv_length_vertical);
        }
    }
    fprintf(out, " sps_extension_present_flag=%u\n", s.flags.sps_extension_present_flag);

    const StdVideoH265PictureParameterSet& pp = sets.pps;
    fprintf(
        out,
        "pps pps_pic_parameter_set_id=%u pps_seq_parameter_set_id=%u dependent_slice_segments_enabled_flag=%u "
        "output_flag_present_flag=%u num_extra_slice_header_bits=%u sign_data_hiding_enabled_flag=%u cabac_init_present_flag=%u "
        "num_ref_idx_l0_default_active_minus1=%u num_ref_idx_l1_default_active_minus1=%u init_qp_minus26=%d "
        "constrained_intra_pred_flag=%u transform_skip_enabled_flag=%u cu_qp_delta_enabled_flag=%u",
        pp.pps_pic_parameter_set_id, pp.pps_seq_parameter_set_id, pp.flags.dependent_slice_segments_enabled_flag,
        pp.flags.output_flag_present_flag, pp.num_extra_slice_header_bits, pp.flags.sign_data_hiding_enabled_flag,
        pp.flags.cabac_init_present_flag, pp.num_ref_idx_l0_default_active_minus1, pp.num_ref_idx_l1_default_active_minus1,
        pp.init_qp_minus26, pp.flags.constrained_intra_pred_flag, pp.flags.transform_skip_enabled_flag,
        pp.flags.cu_qp_delta_enabled_flag);
    if (pp.flags.cu_qp_delta_enabled_flag) {
        fprintf(out, " diff_cu_qp_delta_depth=%u", pp.diff_cu_qp_delta_depth);
    }
    fprintf(out,
            " pps_cb_qp_offset=%d pps_cr_qp_offset=%d pps_slice_chroma_qp_offsets_present_flag=%u weighted_pred_flag=%u "
            "weighted_bipred_flag=%u transquant_bypass_enabled_flag=%u tiles_enabled_flag=%u entropy_coding_sync_enabled_flag=%u "
            "pps_loop_filter_across_slices_enabled_flag=%u deblocking_filter_control_present_flag=%u",
            pp.pps_cb_qp_offset, pp.pps_cr_qp_offset, pp.flags.pps_slice_chroma_qp_offsets_present_flag,
            pp.flags.weighted_pred_flag, pp.flags.weighted_bipred_flag, pp.flags.transquant_bypass_enabled_flag,
            pp.flags.tiles_enabled_flag, pp.flags.entropy_coding_sync_enabled_flag,
            pp.flags.pps_loop_filter_across_slices_enabled_flag, pp.flags.deblocking_filter_control_present_flag);
    if (pp.flags.deblocking_filter_control_present_flag) {
        fprintf(out, " deblocking_filter_override_enabled_flag=%u pps_deblocking_filter_disabled_flag=%u",
                pp.flags.deblocking_filter_override_enabled_flag, pp.flags.pps_deblocking_filter_disabled_flag);
        if (!pp.flags.pps_deblocking_filter_disabled_flag) {
            fprintf(out, " pps_beta_offset_div2=%d pps_tc_offset_div2=%d", pp.pps_beta_offset_div2, pp.pps_tc_offset_div2);
        }
    }
    fprintf(out,
            " pps_scaling_list_data_present_flag=%u lists_modification_present_flag=%u log2_parallel_merge_level_minus2=%u "
            "slice_segment_header_extension_present_flag=%u pps_extension_present_flag=%u\n",
            pp.flags.pps_scaling_list_data_present_flag, pp.flags.lists_modification_present_flag,
            pp.log2_parallel_merge_level_minus2, pp.flags.slice_segment_header_extension_present_flag,
            pp.flags.pps_extension_present_flag);

    const enc::EncodePictureH265& h = p.h265;
    const bool idr = (h.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_IDR);
    const uint32_t maxLsb = 1u << (s.log2_max_pic_order_cnt_lsb_minus4 + 4);
    const StdVideoH265ShortTermRefPicSet* rps = PictureRps(p);
    uint32_t numPicTotalCurr = 0;
    if (rps != nullptr) {
        for (uint32_t i = 0; i < rps->num_negative_pics; i++) {
            numPicTotalCurr += (rps->used_by_curr_pic_s0_flag >> i) & 1u;
        }
        for (uint32_t i = 0; i < rps->num_positive_pics; i++) {
            numPicTotalCurr += (rps->used_by_curr_pic_s1_flag >> i) & 1u;
        }
    }
    for (const StdVideoEncodeH265SliceSegmentHeader& sl : h.slices) {
        fprintf(out, "slice first_slice_segment_in_pic_flag=%u", sl.flags.first_slice_segment_in_pic_flag);
        if (h.info.flags.IrapPicFlag) {
            fprintf(out, " no_output_of_prior_pics_flag=%u", h.info.flags.no_output_of_prior_pics_flag);
        }
        fprintf(out, " slice_pic_parameter_set_id=%u", h.info.pps_pic_parameter_set_id);
        if (!sl.flags.first_slice_segment_in_pic_flag) {
            if (pp.flags.dependent_slice_segments_enabled_flag) {
                fprintf(out, " dependent_slice_segment_flag=%u", sl.flags.dependent_slice_segment_flag);
            }
            fprintf(out, " slice_segment_address=%u", sl.slice_segment_address);
        }
        fprintf(out, " slice_type=%u", sl.slice_type);
        if (pp.flags.output_flag_present_flag) {
            fprintf(out, " pic_output_flag=%u", h.info.flags.pic_output_flag);
        }
        if (!idr) {
            fprintf(out, " slice_pic_order_cnt_lsb=%u short_term_ref_pic_set_sps_flag=%u",
                    static_cast<uint32_t>(h.info.PicOrderCntVal) & (maxLsb - 1), h.info.flags.short_term_ref_pic_set_sps_flag);
            if (!h.info.flags.short_term_ref_pic_set_sps_flag) {
                const StdVideoH265ShortTermRefPicSet& r = h.shortTermRefPicSet;
                fprintf(out, " num_negative_pics=%u num_positive_pics=%u", r.num_negative_pics, r.num_positive_pics);
                for (uint32_t x = 0; x < 2; x++) {
                    const uint32_t count = x ? r.num_positive_pics : r.num_negative_pics;
                    if (count == 0) {
                        continue;
                    }
                    std::string deltas, used;
                    for (uint32_t i = 0; i < count; i++) {
                        deltas += (i ? "," : "") + std::to_string(x ? r.delta_poc_s1_minus1[i] : r.delta_poc_s0_minus1[i]);
                        used += (i ? "," : "") +
                                std::to_string(((x ? r.used_by_curr_pic_s1_flag : r.used_by_curr_pic_s0_flag) >> i) & 1u);
                    }
                    fprintf(out, " delta_poc_s%u_minus1=%s used_by_curr_pic_s%u_flag=%s", x, deltas.c_str(), x, used.c_str());
                }
            } else if (s.num_short_term_ref_pic_sets > 1) {
                fprintf(out, " short_term_ref_pic_set_idx=%u", h.info.short_term_ref_pic_set_idx);
            }
            if (s.flags.sps_temporal_mvp_enabled_flag) {
                fprintf(out, " slice_temporal_mvp_enabled_flag=%u", h.info.flags.slice_temporal_mvp_enabled_flag);
            }
        }
        if (s.flags.sample_adaptive_offset_enabled_flag) {
            fprintf(out, " slice_sao_luma_flag=%u slice_sao_chroma_flag=%u", sl.flags.slice_sao_luma_flag,
                    sl.flags.slice_sao_chroma_flag);
        }
        const bool isB = (sl.slice_type == STD_VIDEO_H265_SLICE_TYPE_B);
        if (isB || (sl.slice_type == STD_VIDEO_H265_SLICE_TYPE_P)) {
            fprintf(out, " num_ref_idx_active_override_flag=%u", sl.flags.num_ref_idx_active_override_flag);
            if (sl.flags.num_ref_idx_active_override_flag) {
                fprintf(out, " num_ref_idx_l0_active_minus1=%u", h.lists.num_ref_idx_l0_active_minus1);
                if (isB) {
                    fprintf(out, " num_ref_idx_l1_active_minus1=%u", h.lists.num_ref_idx_l1_active_minus1);
                }
            }
            if (pp.flags.lists_modification_present_flag && (numPicTotalCurr > 1)) {
                for (uint32_t x = 0; x < (isB ? 2u : 1u); x++) {
                    const bool flag =
                        x ? h.lists.flags.ref_pic_list_modification_flag_l1 : h.lists.flags.ref_pic_list_modification_flag_l0;
                    fprintf(out, " ref_pic_list_modification_flag_l%u=%u", x, flag ? 1u : 0u);
                    if (flag) {
                        const uint32_t count =
                            (x ? h.lists.num_ref_idx_l1_active_minus1 : h.lists.num_ref_idx_l0_active_minus1) + 1u;
                        std::string entries;
                        for (uint32_t i = 0; i < count; i++) {
                            entries += (i ? "," : "") + std::to_string(x ? h.lists.list_entry_l1[i] : h.lists.list_entry_l0[i]);
                        }
                        fprintf(out, " list_entry_l%u=%s", x, entries.c_str());
                    }
                }
            }
            if (isB) {
                fprintf(out, " mvd_l1_zero_flag=%u", sl.flags.mvd_l1_zero_flag);
            }
            if (pp.flags.cabac_init_present_flag) {
                fprintf(out, " cabac_init_flag=%u", sl.flags.cabac_init_flag);
            }
            if (h.info.flags.slice_temporal_mvp_enabled_flag) {
                if (isB) {
                    fprintf(out, " collocated_from_l0_flag=%u", sl.flags.collocated_from_l0_flag);
                }
                const uint32_t active =
                    sl.flags.collocated_from_l0_flag ? h.lists.num_ref_idx_l0_active_minus1 : h.lists.num_ref_idx_l1_active_minus1;
                if (active > 0) {
                    fprintf(out, " collocated_ref_idx=%u", sl.collocated_ref_idx);
                }
            }
            fprintf(out, " five_minus_max_num_merge_cand=%u", 5u - sl.MaxNumMergeCand);
        }
        fprintf(out, " slice_qp_delta=%d", sl.slice_qp_delta);
        if (pp.flags.pps_slice_chroma_qp_offsets_present_flag) {
            fprintf(out, " slice_cb_qp_offset=%d slice_cr_qp_offset=%d", sl.slice_cb_qp_offset, sl.slice_cr_qp_offset);
        }
        if (pp.flags.deblocking_filter_override_enabled_flag) {
            fprintf(out, " deblocking_filter_override_flag=%u", sl.flags.deblocking_filter_override_flag);
        }
        if (sl.flags.deblocking_filter_override_flag) {
            fprintf(out, " slice_deblocking_filter_disabled_flag=%u", sl.flags.slice_deblocking_filter_disabled_flag);
            if (!sl.flags.slice_deblocking_filter_disabled_flag) {
                fprintf(out, " slice_beta_offset_div2=%d slice_tc_offset_div2=%d", sl.slice_beta_offset_div2,
                        sl.slice_tc_offset_div2);
            }
        }
        if (pp.flags.pps_loop_filter_across_slices_enabled_flag &&
            (sl.flags.slice_sao_luma_flag || sl.flags.slice_sao_chroma_flag || !sl.flags.slice_deblocking_filter_disabled_flag)) {
            fprintf(out, " slice_loop_filter_across_slices_enabled_flag=%u", sl.flags.slice_loop_filter_across_slices_enabled_flag);
        }
        fprintf(out, "\n");
    }
}

// The packed units of an H.265 picture as a header-only stream: every unit as the client wrote it,
// in access unit order, each slice segment header completed with byte_alignment() when the client's
// ends before it, a data byte, then a byte of rbsp_slice_segment_trailing_bits().
void WriteHeaderStreamH265(FILE* out, const std::vector<VkVaPackedUnit>& units) {
    static const uint8_t kStartCode[] = {0, 0, 0, 1};
    for (size_t index : AccessUnitOrder(units, VkVaUnitSyntax::H265, VkVaH265IsVcl)) {
        const VkVaPackedUnit& unit = units[index];
        const size_t payload = unit.headerOffset + 2;
        if (unit.nalUnitType >= 32) {
            if (unit.hasEmulationBytes) {
                fwrite(unit.bytes.data(), 1, unit.bytes.size(), out);
            } else {
                fwrite(kStartCode, 1, sizeof(kStartCode), out);
                fwrite(unit.bytes.data() + unit.headerOffset, 1, 2, out);
                const std::vector<uint8_t> escaped = VkVaEscapeRbsp(unit.bytes.data() + payload, unit.bytes.size() - payload);
                fwrite(escaped.data(), 1, escaped.size(), out);
            }
            continue;
        }
        const std::vector<uint8_t> rbsp = unit.hasEmulationBytes
                                              ? VkVaRbspOf(unit.bytes.data() + payload, unit.bytes.size() - payload)
                                              : std::vector<uint8_t>(unit.bytes.begin() + payload, unit.bytes.end());
        const size_t headerBits = unit.headerBits - 16;
        VkVaRbspReader reader(rbsp.data(), rbsp.size());
        VkVaBitWriter writer;
        for (size_t i = 0; i < headerBits; i++) {
            uint32_t bit = 0;
            if (!reader.Read(1, &bit)) {
                break;
            }
            writer.Bit(bit);
        }
        if (writer.BitCount() & 7) {
            writer.Bit(1);
            while (writer.BitCount() & 7) {
                writer.Bit(0);
            }
        }
        writer.Write(8, 0xff);
        writer.Write(8, 0x80);
        const std::vector<uint8_t> escaped = VkVaEscapeRbsp(writer.Bytes().data(), writer.Bytes().size());
        fwrite(kStartCode, 1, sizeof(kStartCode), out);
        fwrite(unit.bytes.data() + unit.headerOffset, 1, 2, out);
        fwrite(escaped.data(), 1, escaped.size(), out);
    }
}

// ---- AV1 ----

const char* FrameTypeName(uint32_t type) {
    static const char* const kNames[] = {"KEY", "INTER", "INTRA_ONLY", "SWITCH"};
    return (type < 4) ? kNames[type] : "?";
}

const char* PredictionModeName(VkVideoEncodeAV1PredictionModeKHR mode) {
    switch (mode) {
        case VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR:
            return "intra";
        case VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR:
            return "single";
        case VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_UNIDIRECTIONAL_COMPOUND_KHR:
            return "unidirectional";
        case VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR:
            return "bidirectional";
        default:
            return "?";
    }
}

bool IsIntraAV1(const enc::EncodePictureAV1& a) {
    return (a.info.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) || (a.info.frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY);
}

void WriteTraceAV1(FILE* out, uint32_t index, const enc::EncodePacket& p, SurfaceNames& names,
                   const std::vector<std::string>& notes) {
    const enc::EncodePictureAV1& a = p.av1;
    const StdVideoEncodeAV1PictureInfo& info = a.info;
    fprintf(out, "pic index=%u input=%s target=%s type=%s show=%u showable=%u order_hint=%u refresh=0x%02x primary=%u\n", index,
            names.Name(p.input).c_str(), names.Name(p.setup).c_str(), FrameTypeName(info.frame_type), info.flags.show_frame,
            info.flags.showable_frame, info.order_hint, info.refresh_frame_flags, info.primary_ref_frame);
    fprintf(out, "  format profile=%u depth=%s extent=%ux%u frame=%ux%u slots=%u refs=%u tuning=%u\n", p.format.stdProfile,
            (p.format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) ? "10" : "8", p.format.codedExtent.width,
            p.format.codedExtent.height, a.frameExtent.width, a.frameExtent.height, p.format.dpbSlotCount,
            p.format.maxActiveReferences, p.format.tuningMode);
    const enc::EncodeParameterSetsAV1& sets = p.parameterSets->av1;
    const StdVideoAV1SequenceHeader& s = sets.sequenceHeader;
    fprintf(
        out,
        "  params identity=%016llx profile=%u level=%u tier=%u order_hint_bits=%u sb128=%u cdef=%u lr=%u superres=%u depth=%u\n",
        static_cast<unsigned long long>(p.parameterSets->identity), s.seq_profile, sets.operatingPoint.seq_level_idx,
        sets.operatingPoint.seq_tier, s.flags.enable_order_hint ? s.order_hint_bits_minus_1 + 1u : 0u,
        s.flags.use_128x128_superblock, s.flags.enable_cdef, s.flags.enable_restoration, s.flags.enable_superres,
        sets.colorConfig.BitDepth);
    fprintf(out, "  frames");
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        fprintf(out, " %s", (a.referenceFrames[i] == enc::NoEntry) ? "-" : std::to_string(a.referenceFrames[i]).c_str());
    }
    fprintf(out, " names");
    for (uint32_t j = 0; j < STD_VIDEO_AV1_REFS_PER_FRAME; j++) {
        fprintf(out, " %d:%s", info.ref_frame_idx[j],
                (a.referenceNames[j] == enc::NoEntry) ? "-" : std::to_string(a.referenceNames[j]).c_str());
    }
    fprintf(out, " mode=%s group=%u\n", PredictionModeName(a.predictionMode), a.rateControlGroup);
    fprintf(out, "  tiles %ux%u uniform=%u groups=%zu q=%u cqi=%u lf=%u,%u,%u,%u cdef=%u:%u tx=%u skip=%u seg=%u errres=%u\n",
            a.tileInfo.TileCols, a.tileInfo.TileRows, a.tileInfo.flags.uniform_tile_spacing_flag, a.tileGroups.size(),
            a.quantization.base_q_idx, a.constantQIndex, a.loopFilter.loop_filter_level[0], a.loopFilter.loop_filter_level[1],
            a.loopFilter.loop_filter_level[2], a.loopFilter.loop_filter_level[3], a.cdef.cdef_damping_minus_3, a.cdef.cdef_bits,
            info.TxMode, info.flags.skip_mode_present, info.flags.segmentation_enabled, info.flags.error_resilient_mode);
    for (uint32_t i = 0; i < p.referenceCount; i++) {
        const StdVideoEncodeAV1ReferenceInfo& r = p.references[i].info.av1;
        fprintf(out, "  ref entry=%u surface=%s type=%s order_hint=%u\n", i, names.Name(p.references[i].picture).c_str(),
                FrameTypeName(r.frame_type), r.OrderHint);
    }
    fprintf(out, "  setup type=%s order_hint=%u\n", FrameTypeName(a.setup.frame_type), a.setup.OrderHint);
    WriteRateAndUnits(out, p, notes, UnitKind::AV1);
}

// The packet's reference state as a decode packet: the eight reference frames as entries, each
// reference information the one its own packet set up, the names as ref_frame_idx selects them.
void WritePacketTraceAV1(vk::video::packet::PacketTraceWriter& trace, const enc::EncodePacket& p) {
    const enc::EncodePictureAV1& a = p.av1;
    const StdVideoEncodeAV1PictureInfo& info = a.info;
    const StdVideoAV1SequenceHeader& s = p.parameterSets->av1.sequenceHeader;
    vk::video::dec::DecodePacket packet;
    packet.picture.target = p.setup;
    StdVideoDecodeAV1ReferenceInfo setup = {};
    setup.flags.disable_frame_end_update_cdf = info.flags.disable_frame_end_update_cdf;
    setup.flags.segmentation_enabled = info.flags.segmentation_enabled;
    setup.frame_type = static_cast<uint8_t>(info.frame_type);
    setup.OrderHint = info.order_hint;
    const bool intra = IsIntraAV1(a);
    const uint32_t bits = s.flags.enable_order_hint ? s.order_hint_bits_minus_1 + 1u : 0u;
    for (uint32_t j = 0; !intra && (j < STD_VIDEO_AV1_REFS_PER_FRAME); j++) {
        const uint32_t name = STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + j;
        const uint32_t hint = info.ref_order_hint[info.ref_frame_idx[j]];
        setup.SavedOrderHints[name] = static_cast<uint8_t>(hint);
        if (bits) {
            const int32_t diff = static_cast<int32_t>(hint) - static_cast<int32_t>(info.order_hint);
            const int32_t m = 1 << (bits - 1);
            if (((diff & (m - 1)) - (diff & m)) > 0) {
                setup.RefFrameSignBias = static_cast<uint8_t>(setup.RefFrameSignBias | (1u << name));
            }
        }
        packet.names.referenceNameEntries[j] = static_cast<int8_t>(info.ref_frame_idx[j]);
    }
    packet.setup.pStdReferenceInfo = &setup;
    packet.setup.codedExtent = a.frameExtent;
    packet.referenceCount = STD_VIDEO_AV1_NUM_REF_FRAMES;
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        VvsDpbMapEntry& entry = packet.references[i];
        entry = {};
        entry.surface =
            (a.referenceFrames[i] == enc::NoEntry) ? VVS_DPB_MAP_NO_SURFACE : p.references[a.referenceFrames[i]].picture;
        entry.flags = VVS_DPB_MAP_ENTRY_INHERIT_BIT;
    }
    trace.Picture(packet);
}

// The order hints of the frames the reference names select, "pic <n> names=[..]", empty for an intra
// frame: the form vkva-decode-lists writes for a decoder's AV1 frames.
void WriteListsAV1(FILE* out, uint32_t index, const enc::EncodePacket& p) {
    const StdVideoEncodeAV1PictureInfo& info = p.av1.info;
    fprintf(out, "pic %u names=[", index);
    for (uint32_t j = 0; !IsIntraAV1(p.av1) && (j < STD_VIDEO_AV1_REFS_PER_FRAME); j++) {
        fprintf(out, "%s%u", j ? "," : "", info.ref_order_hint[info.ref_frame_idx[j]]);
    }
    fprintf(out, "]\n");
}

// The packet's sequence header and frame header under the syntax element names of the AV1
// specification, as FFmpeg's trace_headers prints them. Elements whose presence depends on what the
// packet does not keep (skip_mode_present, the segmentation and loop restoration details) are left out.
void WriteSyntaxAV1(FILE* out, const enc::EncodePacket& p) {
    const enc::EncodeParameterSetsAV1& sets = p.parameterSets->av1;
    const StdVideoAV1SequenceHeader& s = sets.sequenceHeader;
    const StdVideoAV1ColorConfig& c = sets.colorConfig;
    const bool chooseSct = (s.seq_force_screen_content_tools == STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS);
    fprintf(out,
            "sequence seq_profile=%u still_picture=%u reduced_still_picture_header=%u timing_info_present_flag=%u "
            "initial_display_delay_present_flag=%u operating_points_cnt_minus_1=0 operating_point_idc=%u seq_level_idx=%u",
            s.seq_profile, s.flags.still_picture, s.flags.reduced_still_picture_header, s.flags.timing_info_present_flag,
            s.flags.initial_display_delay_present_flag, sets.operatingPoint.operating_point_idc, sets.operatingPoint.seq_level_idx);
    if (sets.operatingPoint.seq_level_idx > 7) {
        fprintf(out, " seq_tier=%u", sets.operatingPoint.seq_tier);
    }
    fprintf(out,
            " frame_width_bits_minus_1=%u frame_height_bits_minus_1=%u max_frame_width_minus_1=%u max_frame_height_minus_1=%u "
            "frame_id_numbers_present_flag=%u use_128x128_superblock=%u enable_filter_intra=%u enable_intra_edge_filter=%u "
            "enable_interintra_compound=%u enable_masked_compound=%u enable_warped_motion=%u enable_dual_filter=%u "
            "enable_order_hint=%u",
            s.frame_width_bits_minus_1, s.frame_height_bits_minus_1, s.max_frame_width_minus_1, s.max_frame_height_minus_1,
            s.flags.frame_id_numbers_present_flag, s.flags.use_128x128_superblock, s.flags.enable_filter_intra,
            s.flags.enable_intra_edge_filter, s.flags.enable_interintra_compound, s.flags.enable_masked_compound,
            s.flags.enable_warped_motion, s.flags.enable_dual_filter, s.flags.enable_order_hint);
    if (s.flags.enable_order_hint) {
        fprintf(out, " enable_jnt_comp=%u enable_ref_frame_mvs=%u", s.flags.enable_jnt_comp, s.flags.enable_ref_frame_mvs);
    }
    fprintf(out, " seq_choose_screen_content_tools=%u", chooseSct ? 1u : 0u);
    if (!chooseSct) {
        fprintf(out, " seq_force_screen_content_tools=%u", s.seq_force_screen_content_tools);
    }
    if (s.flags.enable_order_hint) {
        fprintf(out, " order_hint_bits_minus_1=%u", s.order_hint_bits_minus_1);
    }
    fprintf(out, " enable_superres=%u enable_cdef=%u enable_restoration=%u high_bitdepth=%u", s.flags.enable_superres,
            s.flags.enable_cdef, s.flags.enable_restoration, (c.BitDepth > 8) ? 1u : 0u);
    if (s.seq_profile != STD_VIDEO_AV1_PROFILE_HIGH) {
        fprintf(out, " mono_chrome=%u", c.flags.mono_chrome);
    }
    fprintf(out, " color_description_present_flag=%u", c.flags.color_description_present_flag);
    if (c.flags.color_description_present_flag) {
        fprintf(out, " color_primaries=%u transfer_characteristics=%u matrix_coefficients=%u", c.color_primaries,
                c.transfer_characteristics, c.matrix_coefficients);
    }
    fprintf(out, " color_range=%u", c.flags.color_range);
    if (c.subsampling_x && c.subsampling_y && !c.flags.mono_chrome) {
        fprintf(out, " chroma_sample_position=%u", c.chroma_sample_position);
    }
    fprintf(out, " separate_uv_delta_q=%u film_grain_params_present=%u\n", c.flags.separate_uv_delta_q,
            s.flags.film_grain_params_present);

    const enc::EncodePictureAV1& a = p.av1;
    const StdVideoEncodeAV1PictureInfo& f = a.info;
    const bool intra = IsIntraAV1(a);
    const bool shownKey = (f.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) && f.flags.show_frame;
    fprintf(out, "frame show_existing_frame=0 frame_type=%u show_frame=%u", f.frame_type, f.flags.show_frame);
    if (!f.flags.show_frame) {
        fprintf(out, " showable_frame=%u", f.flags.showable_frame);
    }
    if (!shownKey) {
        fprintf(out, " error_resilient_mode=%u", f.flags.error_resilient_mode);
    }
    fprintf(out, " disable_cdf_update=%u", f.flags.disable_cdf_update);
    if (chooseSct) {
        fprintf(out, " allow_screen_content_tools=%u", f.flags.allow_screen_content_tools);
    }
    fprintf(out, " frame_size_override_flag=%u", f.flags.frame_size_override_flag);
    if (s.flags.enable_order_hint) {
        fprintf(out, " order_hint=%u", f.order_hint);
    }
    if (!intra && !f.flags.error_resilient_mode) {
        fprintf(out, " primary_ref_frame=%u", f.primary_ref_frame);
    }
    if (!shownKey) {
        fprintf(out, " refresh_frame_flags=%u", f.refresh_frame_flags);
    }
    if (intra) {
        if (f.flags.frame_size_override_flag) {
            fprintf(out, " frame_width_minus_1=%u frame_height_minus_1=%u", a.frameExtent.width - 1, a.frameExtent.height - 1);
        }
        fprintf(out, " render_and_frame_size_different=%u", f.flags.render_and_frame_size_different);
    } else {
        if (s.flags.enable_order_hint) {
            fprintf(out, " frame_refs_short_signaling=0");
        }
        std::string idx;
        for (uint32_t j = 0; j < STD_VIDEO_AV1_REFS_PER_FRAME; j++) {
            idx += (j ? "," : "") + std::to_string(f.ref_frame_idx[j]);
        }
        fprintf(out, " ref_frame_idx=%s", idx.c_str());
        if (!f.flags.frame_size_override_flag || f.flags.error_resilient_mode) {
            fprintf(out, " render_and_frame_size_different=%u", f.flags.render_and_frame_size_different);
        }
        if (!f.flags.force_integer_mv) {
            fprintf(out, " allow_high_precision_mv=%u", f.flags.allow_high_precision_mv);
        }
        fprintf(out, " is_filter_switchable=%u", f.flags.is_filter_switchable);
        if (!f.flags.is_filter_switchable) {
            fprintf(out, " interpolation_filter=%u", f.interpolation_filter);
        }
        fprintf(out, " is_motion_mode_switchable=%u", f.flags.is_motion_mode_switchable);
        if (!f.flags.error_resilient_mode && s.flags.enable_ref_frame_mvs) {
            fprintf(out, " use_ref_frame_mvs=%u", f.flags.use_ref_frame_mvs);
        }
    }
    if (!f.flags.disable_cdf_update) {
        fprintf(out, " disable_frame_end_update_cdf=%u", f.flags.disable_frame_end_update_cdf);
    }
    fprintf(out, " uniform_tile_spacing_flag=%u", a.tileInfo.flags.uniform_tile_spacing_flag);
    fprintf(out, " base_q_idx=%u using_qmatrix=%u segmentation_enabled=%u", a.quantization.base_q_idx,
            a.quantization.flags.using_qmatrix, f.flags.segmentation_enabled);
    if (a.quantization.base_q_idx > 0) {
        fprintf(out, " delta_q_present=%u", f.flags.delta_q_present);
    }
    const StdVideoAV1LoopFilter& lf = a.loopFilter;
    fprintf(out, " loop_filter_level=%u,%u", lf.loop_filter_level[0], lf.loop_filter_level[1]);
    if (lf.loop_filter_level[0] || lf.loop_filter_level[1]) {
        fprintf(out, ",%u,%u", lf.loop_filter_level[2], lf.loop_filter_level[3]);
    }
    fprintf(out, " loop_filter_sharpness=%u loop_filter_delta_enabled=%u", lf.loop_filter_sharpness,
            lf.flags.loop_filter_delta_enabled);
    if (s.flags.enable_cdef) {
        std::string ypri, ysec, uvpri, uvsec;
        for (uint32_t i = 0; i < (1u << a.cdef.cdef_bits); i++) {
            ypri += (i ? "," : "") + std::to_string(a.cdef.cdef_y_pri_strength[i]);
            ysec += (i ? "," : "") + std::to_string(a.cdef.cdef_y_sec_strength[i]);
            uvpri += (i ? "," : "") + std::to_string(a.cdef.cdef_uv_pri_strength[i]);
            uvsec += (i ? "," : "") + std::to_string(a.cdef.cdef_uv_sec_strength[i]);
        }
        fprintf(out,
                " cdef_damping_minus_3=%u cdef_bits=%u cdef_y_pri_strength=%s cdef_y_sec_strength=%s cdef_uv_pri_strength=%s "
                "cdef_uv_sec_strength=%s",
                a.cdef.cdef_damping_minus_3, a.cdef.cdef_bits, ypri.c_str(), ysec.c_str(), uvpri.c_str(), uvsec.c_str());
    }
    fprintf(out, " tx_mode=%u", f.TxMode);
    if (!intra) {
        fprintf(out, " reference_select=%u",
                (a.predictionMode >= VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_UNIDIRECTIONAL_COMPOUND_KHR) ? 1u : 0u);
    }
    fprintf(out, " reduced_tx_set=%u", f.flags.reduced_tx_set);
    if (!intra) {
        fprintf(out, " is_global=0,0,0,0,0,0,0");
    }
    fprintf(out, "\n");
}

void WriteLeb128(std::vector<uint8_t>& out, size_t value) {
    do {
        uint8_t byte = value & 0x7f;
        value >>= 7;
        if (value) {
            byte |= 0x80;
        }
        out.push_back(byte);
    } while (value);
}

// A tile group's payload with one placeholder byte of tile data per tile: no tile start and end, the
// sizes of all tiles but the last in TileSizeBytes (5.11.1).
std::vector<uint8_t> TileGroupPayload(const enc::EncodePictureAV1& a) {
    const uint32_t numTiles = static_cast<uint32_t>(a.tileInfo.TileCols) * a.tileInfo.TileRows;
    std::vector<uint8_t> payload;
    if (numTiles > 1) {
        payload.push_back(0x00);  // tile_start_and_end_present_flag 0, then byte_alignment()
    }
    const uint32_t sizeBytes = a.tileInfo.tile_size_bytes_minus_1 + 1u;
    for (uint32_t t = 0; t < numTiles; t++) {
        if (t + 1 < numTiles) {
            for (uint32_t b = 0; b < sizeBytes; b++) {
                payload.push_back(0x00);  // tile_size_minus_1 0: one byte
            }
        }
        payload.push_back(0x00);
    }
    return payload;
}

// The frame as a temporal unit of the header-only stream: a temporal delimiter, the client's OBUs
// with each header-only frame completed by a placeholder tile group, as an IVF frame.
void WriteHeaderStreamAV1(FILE* out, const std::vector<VkVaPackedUnit>& units, const enc::EncodePacket& p, uint32_t index) {
    std::vector<uint8_t> tu = {0x12, 0x00};  // OBU_TEMPORAL_DELIMITER with an empty payload
    bool frameWritten = false;
    for (const VkVaPackedUnit& unit : units) {
        if (unit.nalUnitType == kVkVaAV1ObuTemporalDelimiter) {
            continue;
        }
        const size_t offset = unit.payloadOffset;
        const size_t size = unit.bytes.size() - offset;
        const bool frameHeader = (unit.nalUnitType == kVkVaAV1ObuFrameHeader) || (unit.nalUnitType == kVkVaAV1ObuFrame);
        if (!frameHeader || frameWritten) {
            tu.insert(tu.end(), unit.bytes.begin(), unit.bytes.end());
            continue;
        }
        const std::vector<uint8_t> tiles = TileGroupPayload(p.av1);
        if (unit.nalUnitType == kVkVaAV1ObuFrame) {
            // A header-only OBU_FRAME: the header, byte-aligned, then the tile group, under one size.
            tu.push_back(static_cast<uint8_t>((kVkVaAV1ObuFrame << 3) | 0x2));
            WriteLeb128(tu, size + tiles.size());
            tu.insert(tu.end(), unit.bytes.begin() + offset, unit.bytes.begin() + offset + size);
        } else {
            tu.insert(tu.end(), unit.bytes.begin(), unit.bytes.end());
            tu.push_back(static_cast<uint8_t>((kVkVaAV1ObuTileGroup << 3) | 0x2));
            WriteLeb128(tu, tiles.size());
        }
        tu.insert(tu.end(), tiles.begin(), tiles.end());
        frameWritten = true;
    }
    if (index == 0) {
        uint8_t header[32] = {'D', 'K', 'I', 'F', 0, 0, 32, 0, 'A', 'V', '0', '1'};
        const uint32_t width = p.format.codedExtent.width;
        const uint32_t height = p.format.codedExtent.height;
        header[12] = width & 0xff;
        header[13] = (width >> 8) & 0xff;
        header[14] = height & 0xff;
        header[15] = (height >> 8) & 0xff;
        header[16] = 30;  // time base 1/30
        header[20] = 1;
        fwrite(header, 1, sizeof(header), out);
    }
    uint8_t frame[12] = {};
    const uint32_t size = static_cast<uint32_t>(tu.size());
    for (uint32_t b = 0; b < 4; b++) {
        frame[b] = static_cast<uint8_t>(size >> (8 * b));
        frame[4 + b] = static_cast<uint8_t>(index >> (8 * b));
    }
    fwrite(frame, 1, sizeof(frame), out);
    fwrite(tu.data(), 1, tu.size(), out);
}

// ---- The slot mapper's encode entry ----

// Each context's packets through the slot mapper's encode entry, as the encode context maps them:
// per picture its setup slot, each entry's slot and the keys the picture released, and the
// invariants the encode context relies on. Writes "pic <n> setup=<slot> entries=[..] released=[..]",
// pictures named P<n> by setup order.
class SlotCheck {
   public:
    ~SlotCheck() {
        if (m_map) {
            vvsDpbMapDestroy(m_map, nullptr);
        }
    }

    // The slots the device has for the codec: the recorded RTX 5080's.
    static uint32_t DeviceSlots(const enc::EncodePacket& p) {
        const VkVaEncodeProbe probe = VkVaRtx5080EncodeProbe(p.codec, p.format.stdProfile, p.format.bitDepth, p.format.tuningMode);
        return probe.capabilities.maxDpbSlots;
    }

    // false, with the reason in *error, when the mapper refuses the picture or an invariant breaks.
    bool Map(FILE* out, uint32_t index, const enc::EncodePacket& p, std::string* error) {
        const uint32_t slots = std::min<uint32_t>(p.format.dpbSlotCount, VVS_DPB_MAX_SLOTS);
        if (p.format.dpbSlotCount > DeviceSlots(p)) {
            *error = "the format needs " + std::to_string(p.format.dpbSlotCount) + " slots, the device has " +
                     std::to_string(DeviceSlots(p));
            return false;
        }
        if (!m_map) {
            VvsDpbMapCreateInfo createInfo = {};
            createInfo.codecOperation = p.codec;
            createInfo.maxSlots = VVS_DPB_MAX_SLOTS;
            if (vvsDpbMapCreate(&createInfo, nullptr, &m_map) != VK_SUCCESS) {
                *error = "vvsDpbMapCreate refused the encode operation";
                return false;
            }
        }
        if (slots != m_slots) {
            uint32_t configured = 0;
            if (vvsDpbMapConfigure(m_map, slots, VK_TRUE, &configured) != VK_SUCCESS) {
                *error = "vvsDpbMapConfigure refused " + std::to_string(slots) + " slots";
                return false;
            }
            m_slots = slots;
        }
        std::vector<VvsDpbMapEntry> entries(p.referenceCount);
        for (uint32_t i = 0; i < p.referenceCount; i++) {
            entries[i] = {};
            entries[i].surface = p.references[i].picture;
            if ((p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) &&
                p.references[i].info.h264.flags.used_for_long_term_reference) {
                entries[i].flags = VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
            }
        }
        VvsDpbMapEncodeInfo info = {};
        info.setupSurface = p.setup;
        info.entryCount = p.referenceCount;
        info.pEntries = entries.data();
        VvsDpbMapEncodeResult result = {};
        const VkResult status = vvsDpbMapEncodePicture(m_map, &info, &result);
        if (status != VK_SUCCESS) {
            *error = "vvsDpbMapEncodePicture: VkResult " + std::to_string(status);
            return false;
        }
        std::string released;
        for (uint32_t i = 0; i < result.releasedSurfaceCount; i++) {
            released += (i ? "," : "") + Name(result.releasedSurfaces[i]);
            m_slotOf.erase(result.releasedSurfaces[i]);
        }
        if ((result.setupSlotIndex < 0) || (result.setupSlotIndex >= static_cast<int32_t>(m_slots))) {
            *error = "the setup slot " + std::to_string(result.setupSlotIndex) + " is out of range";
            return false;
        }
        std::string slotsText;
        std::vector<bool> taken(VVS_DPB_MAX_SLOTS, false);
        taken[result.setupSlotIndex] = true;
        for (uint32_t i = 0; i < p.referenceCount; i++) {
            const int32_t slot = result.entrySlotIndices[i];
            slotsText += (i ? "," : "") + std::to_string(slot);
            if ((slot < 0) || (slot >= static_cast<int32_t>(m_slots)) || taken[slot]) {
                *error = "entry " + std::to_string(i) + " has slot " + std::to_string(slot) + ", out of range or taken";
                return false;
            }
            taken[slot] = true;
            const auto previous = m_slotOf.find(p.references[i].picture);
            if ((previous == m_slotOf.end()) || (previous->second != slot)) {
                *error = "entry " + std::to_string(i) + " is not in the slot its picture was set up in";
                return false;
            }
        }
        m_slotOf[p.setup] = result.setupSlotIndex;
        fprintf(out, "pic %u setup=%s:%d entries=[%s] released=[%s]\n", index, Name(p.setup).c_str(), result.setupSlotIndex,
                slotsText.c_str(), released.c_str());
        return true;
    }

   private:
    std::string Name(uint32_t key) {
        auto it = m_names.find(key);
        if (it == m_names.end()) {
            it = m_names.emplace(key, "P" + std::to_string(m_names.size())).first;
        }
        return it->second;
    }

    VvsDpbMap m_map = nullptr;
    uint32_t m_slots = 0;
    std::map<uint32_t, int32_t> m_slotOf;
    std::map<uint32_t, std::string> m_names;
};

}  // namespace

// ---- --parse-stream ----

std::vector<uint8_t> ReadFile(const char* path) {
    std::vector<uint8_t> data;
    FILE* f = fopen(path, "rb");
    if (f == nullptr) {
        return data;
    }
    uint8_t chunk[1 << 16];
    size_t n = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        data.insert(data.end(), chunk, chunk + n);
    }
    fclose(f);
    return data;
}

struct ParseCounts {
    uint32_t parsed = 0;
    uint32_t units = 0;
    bool verbose = getenv("VKVA_PARSE_VERBOSE") != nullptr;  // each refusal with its unit's index
    std::map<std::string, uint32_t> refused;
    void Count(bool ok, const char* unit, const std::string& error) {
        if (ok) {
            parsed++;
        } else {
            refused[std::string(unit) + ": " + error]++;
            if (verbose) {
                printf("  unit %u: %s: %s\n", units, unit, error.c_str());
            }
        }
        units++;
    }
};

// The NAL units of an Annex B stream: payload offsets after each start code, and their ends.
std::vector<std::pair<size_t, size_t>> AnnexBUnits(const std::vector<uint8_t>& d) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 2 < d.size(); i++) {
        if ((d[i] == 0) && (d[i + 1] == 0) && (d[i + 2] == 1)) {
            starts.push_back(i + 3);
            i += 2;
        }
    }
    std::vector<std::pair<size_t, size_t>> units;
    for (size_t k = 0; k < starts.size(); k++) {
        size_t end = (k + 1 < starts.size()) ? starts[k + 1] - 3 : d.size();
        while ((end > starts[k]) && (d[end - 1] == 0)) {
            end--;  // trailing_zero_8bits and the zero_byte of the next start code
        }
        units.emplace_back(starts[k], end);
    }
    return units;
}

void ParseH264Stream(const std::vector<uint8_t>& d, ParseCounts* c) {
    std::map<uint32_t, VkVaH264Sps> spss;
    std::map<uint32_t, VkVaH264Pps> ppss;
    for (const auto& [begin, end] : AnnexBUnits(d)) {
        if (end <= begin) {
            continue;
        }
        const uint32_t type = d[begin] & 0x1f;
        const uint32_t refIdc = (d[begin] >> 5) & 0x3;
        const std::vector<uint8_t> rbsp = VkVaRbspOf(d.data() + begin + 1, end - begin - 1);
        std::string error;
        if (type == kVkVaH264NalSps) {
            VkVaH264Sps sps;
            const bool ok = VkVaParseH264Sps(rbsp.data(), rbsp.size(), &sps, &error);
            c->Count(ok, "sps", error);
            if (ok) {
                spss[sps.std.seq_parameter_set_id] = sps;
            }
        } else if (type == kVkVaH264NalPps) {
            VkVaH264Pps pps;
            const bool ok = VkVaParseH264Pps(rbsp.data(), rbsp.size(), &pps, &error);
            c->Count(ok, "pps", error);
            if (ok) {
                ppss[pps.std.pic_parameter_set_id] = pps;
            }
        } else if ((type == kVkVaH264NalSlice) || (type == kVkVaH264NalIdr)) {
            // pic_parameter_set_id follows first_mb_in_slice and slice_type.
            VkVaRbspReader peek(rbsp.data(), rbsp.size());
            uint32_t value = 0;
            peek.Ue(&value);
            peek.Ue(&value);
            uint32_t ppsId = 0;
            peek.Ue(&ppsId);
            const auto pps = ppss.find(ppsId);
            if ((pps == ppss.end()) || (spss.find(pps->second.std.seq_parameter_set_id) == spss.end())) {
                continue;
            }
            VkVaH264SliceHeader header;
            const bool ok = VkVaParseH264SliceHeader(rbsp.data(), rbsp.size(), refIdc, type,
                                                     spss[pps->second.std.seq_parameter_set_id], pps->second, &header, &error);
            c->Count(ok, "slice", error);
        }
    }
}

void ParseH265Stream(const std::vector<uint8_t>& d, ParseCounts* c) {
    std::map<uint32_t, VkVaH265Sps> spss;
    std::map<uint32_t, VkVaH265Pps> ppss;
    for (const auto& [begin, end] : AnnexBUnits(d)) {
        if (end <= begin + 1) {
            continue;
        }
        const uint32_t type = (d[begin] >> 1) & 0x3f;
        const uint32_t layer = ((d[begin] & 1u) << 5) | (d[begin + 1] >> 3);
        const uint32_t temporalId = (d[begin + 1] & 0x7) ? (d[begin + 1] & 0x7) - 1u : 0u;
        if (layer != 0) {
            continue;  // the base layer only, as the driver encodes
        }
        const std::vector<uint8_t> rbsp = VkVaRbspOf(d.data() + begin + 2, end - begin - 2);
        std::string error;
        if (type == kVkVaH265NalVps) {
            VkVaH265Vps vps;
            c->Count(VkVaParseH265Vps(rbsp.data(), rbsp.size(), &vps, &error), "vps", error);
        } else if (type == kVkVaH265NalSps) {
            VkVaH265Sps sps;
            const bool ok = VkVaParseH265Sps(rbsp.data(), rbsp.size(), &sps, &error);
            c->Count(ok, "sps", error);
            if (ok) {
                spss[sps.std.sps_seq_parameter_set_id] = sps;
            }
        } else if (type == kVkVaH265NalPps) {
            VkVaH265Pps pps;
            const bool ok = VkVaParseH265Pps(rbsp.data(), rbsp.size(), &pps, &error);
            c->Count(ok, "pps", error);
            if (ok) {
                ppss[pps.std.pps_pic_parameter_set_id] = pps;
            }
        } else if (VkVaH265IsVcl(type)) {
            // slice_pic_parameter_set_id follows first_slice_segment_in_pic_flag and, for an IRAP picture,
            // no_output_of_prior_pics_flag.
            VkVaRbspReader peek(rbsp.data(), rbsp.size());
            uint32_t bit = 0;
            peek.Read(1, &bit);
            if ((type >= kVkVaH265NalBlaWLp) && (type <= 23)) {
                peek.Read(1, &bit);
            }
            uint32_t ppsId = 0;
            peek.Ue(&ppsId);
            const auto pps = ppss.find(ppsId);
            if ((pps == ppss.end()) || (spss.find(pps->second.std.pps_seq_parameter_set_id) == spss.end())) {
                continue;
            }
            VkVaH265SliceHeader header;
            const bool ok = VkVaParseH265SliceHeader(rbsp.data(), rbsp.size(), type, temporalId,
                                                     spss[pps->second.std.pps_seq_parameter_set_id], pps->second, &header, &error);
            c->Count(ok, "slice", error);
        }
    }
}

bool ReadLeb128At(const std::vector<uint8_t>& d, size_t end, size_t* at, uint64_t* value) {
    *value = 0;
    for (uint32_t i = 0; i < 8; i++) {
        if (*at >= end) {
            return false;
        }
        const uint8_t byte = d[(*at)++];
        *value |= static_cast<uint64_t>(byte & 0x7f) << (7 * i);
        if (!(byte & 0x80)) {
            return true;
        }
    }
    return false;
}

// One AV1 stream's OBUs in order: [begin, end) of each OBU, its header included. Annex B (B.2): temporal units,
// frame units and OBUs, each behind its length; otherwise OBUs with obu_size (5.2), bare or as IVF frames.
bool AV1Obus(const std::vector<uint8_t>& d, bool annexB, std::vector<std::pair<size_t, size_t>>* obus) {
    if (annexB) {
        for (size_t at = 0; at < d.size();) {
            uint64_t tuSize = 0;
            if (!ReadLeb128At(d, d.size(), &at, &tuSize) || (tuSize > d.size() - at)) {
                return false;
            }
            const size_t tuEnd = at + static_cast<size_t>(tuSize);
            while (at < tuEnd) {
                uint64_t fuSize = 0;
                if (!ReadLeb128At(d, tuEnd, &at, &fuSize) || (fuSize > tuEnd - at)) {
                    return false;
                }
                const size_t fuEnd = at + static_cast<size_t>(fuSize);
                while (at < fuEnd) {
                    uint64_t obuLength = 0;
                    if (!ReadLeb128At(d, fuEnd, &at, &obuLength) || (obuLength > fuEnd - at) || (obuLength == 0)) {
                        return false;
                    }
                    obus->emplace_back(at, at + static_cast<size_t>(obuLength));
                    at += static_cast<size_t>(obuLength);
                }
            }
        }
        return true;
    }
    std::vector<std::pair<size_t, size_t>> chunks;
    if ((d.size() >= 32) && (memcmp(d.data(), "DKIF", 4) == 0)) {
        const size_t header = d[6] | (d[7] << 8);
        for (size_t at = header; at + 12 <= d.size();) {
            const size_t size = d[at] | (d[at + 1] << 8) | (d[at + 2] << 16) | (static_cast<size_t>(d[at + 3]) << 24);
            if (at + 12 + size > d.size()) {
                break;
            }
            chunks.emplace_back(at + 12, at + 12 + size);
            at += 12 + size;
        }
    } else {
        chunks.emplace_back(0, d.size());
    }
    for (const auto& [begin, end] : chunks) {
        for (size_t at = begin; at < end;) {
            const uint8_t header = d[at];
            if (!((header >> 1) & 1u)) {
                return false;  // the low-overhead format sizes every OBU
            }
            size_t offset = at + 1 + (((header >> 2) & 1u) ? 1 : 0);
            uint64_t payload = 0;
            if ((offset > end) || !VkVaReadObuSize(d.data(), end, (header >> 3) & 0xf, &offset, &payload) ||
                (payload > end - offset)) {
                return false;
            }
            obus->emplace_back(at, offset + static_cast<size_t>(payload));
            at = offset + static_cast<size_t>(payload);
        }
    }
    return true;
}

void ParseAV1Stream(const std::vector<uint8_t>& d, bool annexB, ParseCounts* c) {
    std::vector<std::pair<size_t, size_t>> obus;
    if (!AV1Obus(d, annexB, &obus)) {
        c->Count(false, "stream", "framing the reader does not follow");
    }
    VkVaAV1SequenceHeader sequence;
    bool haveSequence = false;
    VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES];
    {
        for (const auto& [at, end] : obus) {
            const uint8_t header = d[at];
            const uint32_t type = (header >> 3) & 0xf;
            const bool extension = (header >> 2) & 1u;
            size_t offset = at + 1 + (extension ? 1 : 0);
            uint64_t payload = end - std::min(offset, end);
            if ((header >> 1) & 1u) {
                if ((offset > end) || !VkVaReadObuSize(d.data(), end, type, &offset, &payload) || (payload > end - offset)) {
                    c->Count(false, "obu", "an OBU size past the end of its unit");
                    continue;
                }
            }
            const uint8_t* p = d.data() + offset;
            std::string error;
            if (type == kVkVaAV1ObuSequenceHeader) {
                VkVaAV1SequenceHeader parsed;
                const bool ok = VkVaParseAV1SequenceHeader(p, payload, &parsed, &error);
                c->Count(ok, "sequence header", error);
                if (ok) {
                    sequence = parsed;
                    haveSequence = true;
                }
            } else if (((type == kVkVaAV1ObuFrameHeader) || (type == kVkVaAV1ObuFrame)) && haveSequence) {
                VkVaAV1FrameHeader frame;
                const bool ok = VkVaParseAV1FrameHeader(p, payload, sequence, refs, &frame, &error);
                c->Count(ok, "frame header", error);
                if (ok) {
                    uint32_t refresh = frame.refreshFrameFlags;
                    VkVaAV1RefFrame shown;
                    if (frame.showExistingFrame) {
                        shown = refs[frame.frameToShowMapIdx & 7];
                        refresh = (shown.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) ? 0xff : 0;
                    } else {
                        shown.valid = true;
                        shown.frameType = frame.frameType;
                        shown.orderHint = frame.orderHint;
                        shown.upscaledWidth = frame.frameWidth;
                        shown.frameWidth = frame.frameWidth;
                        shown.frameHeight = frame.frameHeight;
                        shown.renderWidth = frame.renderWidth;
                        shown.renderHeight = frame.renderHeight;
                    }
                    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
                        if (refresh & (1u << i)) {
                            refs[i] = shown;
                        }
                    }
                }
            }
        }
    }
}

int ParseStream(const char* path, const std::string& codec) {
    const std::vector<uint8_t> data = ReadFile(path);
    if (data.empty()) {
        fprintf(stderr, "%s: cannot read\n", path);
        return 2;
    }
    ParseCounts counts;
    if (codec == "h264") {
        ParseH264Stream(data, &counts);
    } else if (codec == "h265") {
        ParseH265Stream(data, &counts);
    } else if ((codec == "av1") || (codec == "av1annexb")) {
        ParseAV1Stream(data, codec == "av1annexb", &counts);
    } else {
        fprintf(stderr, "--codec h264, h265, av1 or av1annexb\n");
        return 2;
    }
    uint32_t refused = 0;
    for (const auto& [reason, n] : counts.refused) {
        refused += n;
    }
    printf("%s: %u parsed, %u refused\n", path, counts.parsed, refused);
    for (const auto& [reason, n] : counts.refused) {
        printf("  %u x %s\n", n, reason.c_str());
    }
    return 0;
}

int main(int argc, char** argv) {
    if ((argc == 5) && (strcmp(argv[1], "--parse-stream") == 0) && (strcmp(argv[3], "--codec") == 0)) {
        return ParseStream(argv[2], argv[4]);
    }
    const char* input = nullptr;
    const char* tracePath = nullptr;
    const char* packetPath = nullptr;
    const char* streamPath = nullptr;
    const char* listsPath = nullptr;
    const char* syntaxPath = nullptr;
    const char* slotsPath = nullptr;
    bool oneContext = false;
    uint32_t contextId = 0;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--trace") == 0) && (i + 1 < argc)) {
            tracePath = argv[++i];
        } else if ((strcmp(argv[i], "--packet-trace") == 0) && (i + 1 < argc)) {
            packetPath = argv[++i];
        } else if ((strcmp(argv[i], "--header-stream") == 0) && (i + 1 < argc)) {
            streamPath = argv[++i];
        } else if ((strcmp(argv[i], "--lists") == 0) && (i + 1 < argc)) {
            listsPath = argv[++i];
        } else if ((strcmp(argv[i], "--syntax") == 0) && (i + 1 < argc)) {
            syntaxPath = argv[++i];
        } else if ((strcmp(argv[i], "--slots") == 0) && (i + 1 < argc)) {
            slotsPath = argv[++i];
        } else if ((strcmp(argv[i], "--context") == 0) && (i + 1 < argc)) {
            oneContext = true;
            contextId = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        } else {
            input = argv[i];
        }
    }
    if (input == nullptr) {
        fprintf(stderr,
                "usage: %s <capture.vkvatrace> [--trace T] [--packet-trace P] [--header-stream S] [--lists L] [--syntax X]\n"
                "       [--slots M] [--context ID]\n",
                argv[0]);
        return 2;
    }
    VkVaTraceReader reader;
    std::string error;
    if (!reader.Open(input, &error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    FILE* trace = tracePath ? fopen(tracePath, "w") : nullptr;
    FILE* packets = packetPath ? fopen(packetPath, "w") : nullptr;
    FILE* stream = streamPath ? fopen(streamPath, "wb") : nullptr;
    FILE* lists = listsPath ? fopen(listsPath, "w") : nullptr;
    FILE* syntax = syntaxPath ? fopen(syntaxPath, "w") : nullptr;
    FILE* slotTrace = slotsPath ? fopen(slotsPath, "w") : nullptr;
    if ((tracePath && !trace) || (packetPath && !packets) || (streamPath && !stream) || (listsPath && !lists) ||
        (syntaxPath && !syntax) || (slotsPath && !slotTrace)) {
        fprintf(stderr, "cannot write an output\n");
        return 1;
    }
    // The codec of the first encode context; the outputs are written for it.
    using Codec = VkVaCaptureCodec;
    Codec codec = Codec::Unset;
    std::unique_ptr<vk::video::packet::PacketTraceWriter> packetTrace;
    std::map<uint32_t, VkVaTraceRecord> configs;
    std::map<uint32_t, Context> contexts;
    SurfaceNames names;
    uint32_t pictures = 0;
    int failures = 0;
    VkVaTraceRecord r;
    while (reader.Next(&r, &error)) {
        switch (r.kind) {
            case VkVaTraceKind::Config:
                configs[r.id] = r;
                break;
            case VkVaTraceKind::Context: {
                const Codec contextCodec = VkVaCaptureCodecOf(r.profile, r.entrypoint);
                if ((contextCodec == Codec::Unset) || (oneContext && (r.id != contextId))) {
                    break;
                }
                if (codec == Codec::Unset) {
                    codec = contextCodec;
                    const VkVideoCodecOperationFlagBitsKHR operation =
                        (codec == Codec::H265)  ? VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR
                        : (codec == Codec::AV1) ? VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR
                                                : VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
                    if (packets) {
                        packetTrace = std::make_unique<vk::video::packet::PacketTraceWriter>(packets, operation);
                    }
                    if (trace) {
                        fprintf(trace, "encode-trace version=1 codec=%s\n",
                                (codec == Codec::H265)  ? "h265"
                                : (codec == Codec::AV1) ? "av1"
                                                        : "h264");
                    }
                } else if (contextCodec != codec) {
                    fprintf(stderr, "context 0x%x: a second codec, skipped\n", r.id);
                    break;
                }
                Context context;
                VkVaCaptureEncoderOf(r, configs, &context);
                contexts[r.id] = std::move(context);
                break;
            }
            case VkVaTraceKind::DestroyContext:
                contexts.erase(r.id);
                break;
            case VkVaTraceKind::DestroySurfaces:
                for (auto& [id, context] : contexts) {
                    for (uint32_t surface : r.ids) {
                        context.Forget(surface);
                    }
                }
                break;
            case VkVaTraceKind::Picture: {
                auto it = contexts.find(r.id);
                if (it == contexts.end()) {
                    break;
                }
                const VkVaEncodeInput in = VkVaCaptureInputOf(r);
                enc::EncodePacket packet;
                std::string reason;
                const VAStatus status = it->second.Translate(in, &packet, &reason);
                if (status != VA_STATUS_SUCCESS) {
                    fprintf(stderr, "picture %u: %s\n", r.pictureIndex, reason.c_str());
                    failures++;
                    break;
                }
                const bool h265 = (codec == Codec::H265);
                const bool av1 = (codec == Codec::AV1);
                if (trace) {
                    if (av1) {
                        WriteTraceAV1(trace, pictures, packet, names, it->second.Notes());
                    } else if (h265) {
                        WriteTraceH265(trace, pictures, packet, names, it->second.Notes());
                    } else {
                        WriteTrace(trace, pictures, packet, names, it->second.Notes());
                    }
                }
                if (packetTrace) {
                    if (av1) {
                        WritePacketTraceAV1(*packetTrace, packet);
                    } else if (h265) {
                        WritePacketTraceH265(*packetTrace, packet);
                    } else {
                        WritePacketTrace(*packetTrace, packet);
                    }
                }
                if (lists) {
                    if (av1) {
                        WriteListsAV1(lists, pictures, packet);
                    } else if (h265) {
                        WriteListsH265(lists, pictures, packet);
                    } else {
                        WriteLists(lists, pictures, packet);
                    }
                }
                if (syntax) {
                    if (av1) {
                        WriteSyntaxAV1(syntax, packet);
                    } else if (h265) {
                        WriteSyntaxH265(syntax, packet);
                    } else {
                        WriteSyntax(syntax, packet);
                    }
                }
                if (slotTrace) {
                    if (!it->second.slots) {
                        it->second.slots = std::make_unique<SlotCheck>();
                    }
                    std::string slotError;
                    if (!it->second.slots->Map(slotTrace, pictures, packet, &slotError)) {
                        fprintf(stderr, "picture %u: slots: %s\n", r.pictureIndex, slotError.c_str());
                        fprintf(slotTrace, "pic %u error %s\n", pictures, slotError.c_str());
                        failures++;
                    }
                }
                if (stream) {
                    std::vector<VkVaPackedUnit> units;
                    const VkVaUnitSyntax unitSyntax = av1    ? VkVaUnitSyntax::AV1
                                                      : h265 ? VkVaUnitSyntax::H265
                                                             : VkVaUnitSyntax::H264;
                    if (VkVaCollectPackedUnits(in, unitSyntax, &units, &reason)) {
                        if (av1) {
                            WriteHeaderStreamAV1(stream, units, packet, pictures);
                        } else if (h265) {
                            WriteHeaderStreamH265(stream, units);
                        } else {
                            WriteHeaderStream(stream, units);
                        }
                    }
                }
                pictures++;
                break;
            }
            default:
                break;
        }
    }
    if (packetTrace) {
        packetTrace->End();
    }
    for (FILE* f : {trace, packets, stream, lists, syntax, slotTrace}) {
        if (f) {
            fclose(f);
        }
    }
    if (!error.empty()) {
        fprintf(stderr, "%s: %s\n", input, error.c_str());
        return 1;
    }
    fprintf(stderr, "%u pictures, %d refused\n", pictures, failures);
    return (failures || (pictures == 0)) ? 1 : 0;
}

#endif  // VA_API_SUPPORT
