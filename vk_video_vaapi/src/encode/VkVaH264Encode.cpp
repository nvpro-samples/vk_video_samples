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

#include "VkVaH264Encode.h"
#include "VkVaEncodeValidate.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>

#include "VkVaEncodeBits.h"
#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

// MaxDpbFrames' largest value (A.3.1): max_num_ref_frames never exceeds it.
constexpr uint32_t kMaxDpbFrames = 16;

bool Fail(std::string* error, const std::string& reason) {
    *error = reason;
    return false;
}

uint32_t MaxFrameNum(const VkVaH264Sps& sps) { return 1u << (sps.std.log2_max_frame_num_minus4 + 4); }

// FrameNumWrap of a short-term frame for the current frame_num (8.2.4.1); for frames PicNum equals it.
int32_t FrameNumWrap(const VkVaH264DpbPicture& picture, uint32_t frameNum, uint32_t maxFrameNum) {
    return (picture.frameNum > frameNum) ? static_cast<int32_t>(picture.frameNum) - static_cast<int32_t>(maxFrameNum)
                                         : static_cast<int32_t>(picture.frameNum);
}

}  // namespace

// ---- The decoder model ----

void VkVaH264DecoderModel::Reset() { *this = VkVaH264DecoderModel(); }

bool VkVaH264DecoderModel::OrderCounts(const VkVaH264Sps& sps, const VkVaH264SliceHeader& h, int32_t* top, int32_t* bottom,
                                       std::string* error) const {
    const StdVideoH264SequenceParameterSet& s = sps.std;
    if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        // 8.2.1.1.
        const int32_t maxLsb = 1 << (s.log2_max_pic_order_cnt_lsb_minus4 + 4);
        const int32_t prevMsb = h.IsIdr() ? 0 : m_prevPocMsb;
        const int32_t prevLsb = h.IsIdr() ? 0 : m_prevPocLsb;
        const int32_t lsb = static_cast<int32_t>(h.picOrderCntLsb);
        int32_t msb = prevMsb;
        if ((lsb < prevLsb) && ((prevLsb - lsb) >= (maxLsb / 2))) {
            msb = prevMsb + maxLsb;
        } else if ((lsb > prevLsb) && ((lsb - prevLsb) > (maxLsb / 2))) {
            msb = prevMsb - maxLsb;
        }
        *top = msb + lsb;
        *bottom = *top + h.deltaPicOrderCntBottom;
        return true;
    }
    if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_2) {
        // 8.2.1.3.
        const uint32_t prevOffset = m_prevMmco5 ? 0 : m_prevFrameNumOffset;
        uint32_t offset = prevOffset;
        if (h.IsIdr()) {
            offset = 0;
        } else if (m_prevFrameNum > h.frameNum) {
            offset = prevOffset + MaxFrameNum(sps);
        }
        int32_t count = 0;
        if (!h.IsIdr()) {
            count = 2 * static_cast<int32_t>(offset + h.frameNum) - ((h.nalRefIdc == 0) ? 1 : 0);
        }
        *top = count;
        *bottom = count;
        return true;
    }
    return Fail(error, "picture order count type 1 is not encoded");
}

bool VkVaH264DecoderModel::Lists(const VkVaH264Sps& sps, const VkVaH264SliceHeader& h, int32_t currPoc,
                                 std::vector<uint8_t> lists[2], std::string* error) const {
    const uint32_t maxFrameNum = MaxFrameNum(sps);
    const uint32_t type = h.Type();
    lists[0].clear();
    lists[1].clear();
    if ((type != STD_VIDEO_H264_SLICE_TYPE_P) && (type != STD_VIDEO_H264_SLICE_TYPE_B)) {
        return true;
    }
    std::vector<uint8_t> shortTerm;
    std::vector<uint8_t> longTerm;
    for (size_t i = 0; i < m_dpb.size(); i++) {
        (m_dpb[i].longTerm ? longTerm : shortTerm).push_back(static_cast<uint8_t>(i));
    }
    std::sort(longTerm.begin(), longTerm.end(),
              [this](uint8_t a, uint8_t b) { return m_dpb[a].longTermFrameIdx < m_dpb[b].longTermFrameIdx; });
    std::vector<uint8_t> init[2];
    if (type == STD_VIDEO_H264_SLICE_TYPE_P) {
        // 8.2.4.2.1: descending PicNum, then ascending LongTermPicNum.
        std::sort(shortTerm.begin(), shortTerm.end(), [&](uint8_t a, uint8_t b) {
            return FrameNumWrap(m_dpb[a], h.frameNum, maxFrameNum) > FrameNumWrap(m_dpb[b], h.frameNum, maxFrameNum);
        });
        init[0] = shortTerm;
        init[0].insert(init[0].end(), longTerm.begin(), longTerm.end());
    } else {
        // 8.2.4.2.3: by POC, the past descending and the future ascending, then long-term.
        std::vector<uint8_t> before;
        std::vector<uint8_t> after;
        for (uint8_t i : shortTerm) {
            (m_dpb[i].Poc() < currPoc ? before : after).push_back(i);
        }
        std::sort(before.begin(), before.end(), [this](uint8_t a, uint8_t b) { return m_dpb[a].Poc() > m_dpb[b].Poc(); });
        std::sort(after.begin(), after.end(), [this](uint8_t a, uint8_t b) { return m_dpb[a].Poc() < m_dpb[b].Poc(); });
        init[0] = before;
        init[0].insert(init[0].end(), after.begin(), after.end());
        init[0].insert(init[0].end(), longTerm.begin(), longTerm.end());
        init[1] = after;
        init[1].insert(init[1].end(), before.begin(), before.end());
        init[1].insert(init[1].end(), longTerm.begin(), longTerm.end());
        if ((init[1].size() > 1) && (init[1] == init[0])) {
            std::swap(init[1][0], init[1][1]);
        }
    }
    const uint32_t listCount = (type == STD_VIDEO_H264_SLICE_TYPE_B) ? 2 : 1;
    for (uint32_t x = 0; x < listCount; x++) {
        const uint32_t n = h.numRefIdxActiveMinus1[x] + 1;
        // The initial list at the active count, then one entry longer while it is modified (8.2.4.3).
        std::vector<uint8_t> list = init[x];
        list.resize(n, enc::NoEntry);
        list.push_back(enc::NoEntry);
        uint32_t refIdx = 0;
        int32_t picNumPred = static_cast<int32_t>(h.frameNum);
        for (const StdVideoEncodeH264RefListModEntry& op : h.modifications[x]) {
            if (refIdx >= n) {
                return Fail(error, "list modification: more operations than the list's active entries");
            }
            uint8_t picture = enc::NoEntry;
            if (op.modification_of_pic_nums_idc == STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_LONG_TERM) {
                for (uint8_t i : longTerm) {
                    if (m_dpb[i].longTermFrameIdx == op.long_term_pic_num) {
                        picture = i;
                    }
                }
            } else {
                // 8.2.4.3.1.
                const int32_t delta = static_cast<int32_t>(op.abs_diff_pic_num_minus1) + 1;
                int32_t noWrap = 0;
                if (op.modification_of_pic_nums_idc == STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_SHORT_TERM_SUBTRACT) {
                    noWrap = picNumPred - delta;
                    if (noWrap < 0) {
                        noWrap += static_cast<int32_t>(maxFrameNum);
                    }
                } else {
                    noWrap = picNumPred + delta;
                    if (noWrap >= static_cast<int32_t>(maxFrameNum)) {
                        noWrap -= static_cast<int32_t>(maxFrameNum);
                    }
                }
                picNumPred = noWrap;
                const int32_t picNum =
                    (noWrap > static_cast<int32_t>(h.frameNum)) ? noWrap - static_cast<int32_t>(maxFrameNum) : noWrap;
                for (uint8_t i : shortTerm) {
                    if (FrameNumWrap(m_dpb[i], h.frameNum, maxFrameNum) == picNum) {
                        picture = i;
                    }
                }
            }
            if (picture == enc::NoEntry) {
                return Fail(error, "list modification names a picture the DPB does not hold");
            }
            for (uint32_t c = n; c > refIdx; c--) {
                list[c] = list[c - 1];
            }
            list[refIdx++] = picture;
            uint32_t next = refIdx;
            for (uint32_t c = refIdx; c <= n; c++) {
                if (list[c] != picture) {
                    list[next++] = list[c];
                }
            }
        }
        list.resize(n);
        lists[x] = list;
    }
    return true;
}

bool VkVaH264DecoderModel::Finish(const VkVaH264Sps& sps, const VkVaH264SliceHeader& h, uint32_t key, uint32_t surface, int32_t top,
                                  int32_t bottom, StdVideoH264PictureType type, VkVaH264DpbPicture* marked, std::string* error) {
    const StdVideoH264SequenceParameterSet& s = sps.std;
    const uint32_t maxFrameNum = MaxFrameNum(sps);
    // The reference frames the DPB holds with the current picture: max_num_ref_frames, at most what a
    // packet carries.
    const size_t maxFrames = std::min<size_t>(std::max<size_t>(s.max_num_ref_frames, 1), enc::MaxReferenceEntries);
    bool mmco5 = false;
    bool currentLongTerm = false;
    uint32_t currentIdx = 0;
    std::vector<VkVaH264DpbPicture> dpb = m_dpb;
    int32_t maxLongTermFrameIdx = m_maxLongTermFrameIdx;
    auto eraseIf = [&dpb](auto predicate) { dpb.erase(std::remove_if(dpb.begin(), dpb.end(), predicate), dpb.end()); };

    if (h.nalRefIdc != 0) {
        if (h.IsIdr()) {
            // 8.2.5.1.
            dpb.clear();
            maxLongTermFrameIdx = h.longTermReference ? 0 : -1;
            currentLongTerm = h.longTermReference;
        } else if (h.adaptiveMarking) {
            // 8.2.5.4.
            const int32_t currPicNum = static_cast<int32_t>(h.frameNum);
            for (const StdVideoEncodeH264RefPicMarkingEntry& op : h.marking) {
                const int32_t picNumX = currPicNum - (static_cast<int32_t>(op.difference_of_pic_nums_minus1) + 1);
                auto isShortX = [&](const VkVaH264DpbPicture& p) {
                    return !p.longTerm && (FrameNumWrap(p, h.frameNum, maxFrameNum) == picNumX);
                };
                switch (op.memory_management_control_operation) {
                    case STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_UNMARK_SHORT_TERM:
                        if (std::none_of(dpb.begin(), dpb.end(), isShortX)) {
                            return Fail(error, "MMCO 1 names no short-term picture");
                        }
                        eraseIf(isShortX);
                        break;
                    case STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_UNMARK_LONG_TERM:
                        eraseIf([&](const VkVaH264DpbPicture& p) {
                            return p.longTerm && (p.longTermFrameIdx == op.long_term_pic_num);
                        });
                        break;
                    case STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_MARK_LONG_TERM: {
                        if (static_cast<int32_t>(op.long_term_frame_idx) > maxLongTermFrameIdx) {
                            return Fail(error, "MMCO 3 uses a long-term index above MaxLongTermFrameIdx");
                        }
                        auto it = std::find_if(dpb.begin(), dpb.end(), isShortX);
                        if (it == dpb.end()) {
                            return Fail(error, "MMCO 3 names no short-term picture");
                        }
                        const uint32_t marked = it->key;
                        eraseIf([&](const VkVaH264DpbPicture& p) {
                            return p.longTerm && (p.longTermFrameIdx == op.long_term_frame_idx) && (p.key != marked);
                        });
                        for (VkVaH264DpbPicture& p : dpb) {
                            if (p.key == marked) {
                                p.longTerm = true;
                                p.longTermFrameIdx = op.long_term_frame_idx;
                            }
                        }
                        break;
                    }
                    case STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_SET_MAX_LONG_TERM_INDEX:
                        maxLongTermFrameIdx = static_cast<int32_t>(op.max_long_term_frame_idx_plus1) - 1;
                        eraseIf([&](const VkVaH264DpbPicture& p) {
                            return p.longTerm && (static_cast<int32_t>(p.longTermFrameIdx) > maxLongTermFrameIdx);
                        });
                        break;
                    case STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_UNMARK_ALL:
                        dpb.clear();
                        maxLongTermFrameIdx = -1;
                        mmco5 = true;
                        break;
                    case STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_MARK_CURRENT_AS_LONG_TERM:
                        if (static_cast<int32_t>(op.long_term_frame_idx) > maxLongTermFrameIdx) {
                            return Fail(error, "MMCO 6 uses a long-term index above MaxLongTermFrameIdx");
                        }
                        eraseIf([&](const VkVaH264DpbPicture& p) {
                            return p.longTerm && (p.longTermFrameIdx == op.long_term_frame_idx);
                        });
                        currentLongTerm = true;
                        currentIdx = op.long_term_frame_idx;
                        break;
                    default:
                        return Fail(error, "an unknown memory management control operation");
                }
            }
        } else {
            // 8.2.5.3: the sliding window.
            const size_t shortTerm = std::count_if(dpb.begin(), dpb.end(), [](const VkVaH264DpbPicture& p) { return !p.longTerm; });
            if ((dpb.size() == maxFrames) && (shortTerm > 0)) {
                auto oldest = dpb.end();
                for (auto it = dpb.begin(); it != dpb.end(); ++it) {
                    if (!it->longTerm && ((oldest == dpb.end()) || (FrameNumWrap(*it, h.frameNum, maxFrameNum) <
                                                                    FrameNumWrap(*oldest, h.frameNum, maxFrameNum)))) {
                        oldest = it;
                    }
                }
                dpb.erase(oldest);
            }
        }
        if (dpb.size() >= maxFrames) {
            return Fail(error, "the marking keeps more reference frames than max_num_ref_frames");
        }
    }

    // The picture's own order counts after MMCO 5 (8.2.1): its smaller field order count becomes 0.
    if (mmco5) {
        const int32_t temp = std::min(top, bottom);
        top -= temp;
        bottom -= temp;
    }
    VkVaH264DpbPicture current;
    current.key = key;
    current.surface = surface;
    current.frameNum = mmco5 ? 0 : h.frameNum;
    current.topPoc = top;
    current.bottomPoc = bottom;
    current.longTerm = currentLongTerm;
    current.longTermFrameIdx = currentIdx;
    current.type = type;
    current.temporalId = h.temporalId;
    if (h.nalRefIdc != 0) {
        dpb.push_back(current);
    }

    // The history the next picture's order counts start from.
    if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        if (h.nalRefIdc != 0) {
            if (mmco5) {
                m_prevPocMsb = 0;
                m_prevPocLsb = top;
            } else {
                // TopFieldOrderCnt = PicOrderCntMsb + pic_order_cnt_lsb (8-4).
                const int32_t lsb = static_cast<int32_t>(h.picOrderCntLsb);
                m_prevPocMsb = top - lsb;
                m_prevPocLsb = lsb;
            }
        }
    } else {
        const uint32_t prevOffset = m_prevMmco5 ? 0 : m_prevFrameNumOffset;
        uint32_t offset = prevOffset;
        if (h.IsIdr()) {
            offset = 0;
        } else if (m_prevFrameNum > h.frameNum) {
            offset = prevOffset + maxFrameNum;
        }
        m_prevFrameNumOffset = offset;
    }
    m_prevFrameNum = mmco5 ? 0 : h.frameNum;
    m_prevMmco5 = mmco5;
    m_dpb = std::move(dpb);
    m_maxLongTermFrameIdx = maxLongTermFrameIdx;
    *marked = current;
    return true;
}

bool VkVaH264DecoderModel::ReleaseSurface(uint32_t surface) {
    bool released = false;
    for (VkVaH264DpbPicture& p : m_dpb) {
        if (p.surface == surface) {
            p.surface = VA_INVALID_SURFACE;
            released = true;
        }
    }
    return released;
}

// ---- The translator ----

VkVaH264EncodeTranslator::VkVaH264EncodeTranslator(const VkVaEncodeConfig& config)
    : m_config(config), m_rate(VkVaInitialRate(config)) {}

void VkVaH264EncodeTranslator::Forget(VASurfaceID surface) { m_model.ReleaseSurface(surface); }

namespace {

// The SPS of a client that packs none: VA's sequence parameters (7.4.2.1.1), at the VA profile.
VkVaH264Sps SpsFromVa(const VAEncSequenceParameterBufferH264& seq, VAProfile profile) {
    VkVaH264Sps sps;
    StdVideoH264SequenceParameterSet& s = sps.std;
    // As an integer: the profiles of VkVaVideoFormat.h may be no enumerators of the headers' VAProfile.
    switch (static_cast<int>(profile)) {
        case VAProfileH264ConstrainedBaseline:
            s.profile_idc = STD_VIDEO_H264_PROFILE_IDC_BASELINE;
            s.flags.constraint_set0_flag = 1;
            s.flags.constraint_set1_flag = 1;
            break;
        case VAProfileH264Main:
            s.profile_idc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
            s.flags.constraint_set1_flag = 1;
            break;
        case VkVaProfileH264High10:
            s.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH_10;
            break;
        case VkVaProfileH264High422:
            s.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH_422;
            break;
        case VkVaProfileH264High444Predictive:
            s.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE;
            break;
        default:
            s.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
            break;
    }
    s.level_idc = STD_VIDEO_H264_LEVEL_IDC_4_1;
    static const struct {
        uint32_t idc;
        StdVideoH264LevelIdc level;
    } kLevels[] = {{10, STD_VIDEO_H264_LEVEL_IDC_1_0}, {11, STD_VIDEO_H264_LEVEL_IDC_1_1}, {12, STD_VIDEO_H264_LEVEL_IDC_1_2},
                   {13, STD_VIDEO_H264_LEVEL_IDC_1_3}, {20, STD_VIDEO_H264_LEVEL_IDC_2_0}, {21, STD_VIDEO_H264_LEVEL_IDC_2_1},
                   {22, STD_VIDEO_H264_LEVEL_IDC_2_2}, {30, STD_VIDEO_H264_LEVEL_IDC_3_0}, {31, STD_VIDEO_H264_LEVEL_IDC_3_1},
                   {32, STD_VIDEO_H264_LEVEL_IDC_3_2}, {40, STD_VIDEO_H264_LEVEL_IDC_4_0}, {41, STD_VIDEO_H264_LEVEL_IDC_4_1},
                   {42, STD_VIDEO_H264_LEVEL_IDC_4_2}, {50, STD_VIDEO_H264_LEVEL_IDC_5_0}, {51, STD_VIDEO_H264_LEVEL_IDC_5_1},
                   {52, STD_VIDEO_H264_LEVEL_IDC_5_2}, {60, STD_VIDEO_H264_LEVEL_IDC_6_0}, {61, STD_VIDEO_H264_LEVEL_IDC_6_1},
                   {62, STD_VIDEO_H264_LEVEL_IDC_6_2}};
    for (const auto& entry : kLevels) {
        if (entry.idc == seq.level_idc) {
            s.level_idc = entry.level;
        }
    }
    s.seq_parameter_set_id = seq.seq_parameter_set_id;
    s.chroma_format_idc = static_cast<StdVideoH264ChromaFormatIdc>(seq.seq_fields.bits.chroma_format_idc);
    s.bit_depth_luma_minus8 = seq.bit_depth_luma_minus8;
    s.bit_depth_chroma_minus8 = seq.bit_depth_chroma_minus8;
    s.log2_max_frame_num_minus4 = static_cast<uint8_t>(seq.seq_fields.bits.log2_max_frame_num_minus4);
    s.pic_order_cnt_type = static_cast<StdVideoH264PocType>(seq.seq_fields.bits.pic_order_cnt_type);
    s.log2_max_pic_order_cnt_lsb_minus4 = static_cast<uint8_t>(seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4);
    s.flags.delta_pic_order_always_zero_flag = seq.seq_fields.bits.delta_pic_order_always_zero_flag;
    s.max_num_ref_frames = static_cast<uint8_t>(seq.max_num_ref_frames);
    s.pic_width_in_mbs_minus1 = seq.picture_width_in_mbs - 1u;
    s.pic_height_in_map_units_minus1 = seq.picture_height_in_mbs - 1u;
    s.flags.frame_mbs_only_flag = seq.seq_fields.bits.frame_mbs_only_flag;
    s.flags.direct_8x8_inference_flag = seq.seq_fields.bits.direct_8x8_inference_flag;
    s.flags.frame_cropping_flag = seq.frame_cropping_flag ? 1 : 0;
    s.frame_crop_left_offset = seq.frame_crop_left_offset;
    s.frame_crop_right_offset = seq.frame_crop_right_offset;
    s.frame_crop_top_offset = seq.frame_crop_top_offset;
    s.frame_crop_bottom_offset = seq.frame_crop_bottom_offset;
    s.flags.vui_parameters_present_flag = seq.vui_parameters_present_flag ? 1 : 0;
    if (s.flags.vui_parameters_present_flag) {
        StdVideoH264SequenceParameterSetVui& vui = sps.vui;
        vui.flags.aspect_ratio_info_present_flag = seq.vui_fields.bits.aspect_ratio_info_present_flag;
        vui.aspect_ratio_idc = static_cast<StdVideoH264AspectRatioIdc>(seq.aspect_ratio_idc);
        vui.sar_width = static_cast<uint16_t>(seq.sar_width);
        vui.sar_height = static_cast<uint16_t>(seq.sar_height);
        vui.flags.timing_info_present_flag = seq.vui_fields.bits.timing_info_present_flag;
        vui.num_units_in_tick = seq.num_units_in_tick;
        vui.time_scale = seq.time_scale;
        vui.flags.fixed_frame_rate_flag = seq.vui_fields.bits.fixed_frame_rate_flag;
        vui.flags.bitstream_restriction_flag = seq.vui_fields.bits.bitstream_restriction_flag;
        vui.video_format = 5;
        vui.colour_primaries = 2;
        vui.transfer_characteristics = 2;
        vui.matrix_coefficients = 2;
        vui.max_dec_frame_buffering = static_cast<uint8_t>(seq.max_num_ref_frames);
    }
    return sps;
}

// The PPS of a client that packs none: VA's picture parameters.
VkVaH264Pps PpsFromVa(const VAEncPictureParameterBufferH264& pic) {
    VkVaH264Pps pps;
    StdVideoH264PictureParameterSet& p = pps.std;
    p.pic_parameter_set_id = pic.pic_parameter_set_id;
    p.seq_parameter_set_id = pic.seq_parameter_set_id;
    p.num_ref_idx_l0_default_active_minus1 = pic.num_ref_idx_l0_active_minus1;
    p.num_ref_idx_l1_default_active_minus1 = pic.num_ref_idx_l1_active_minus1;
    p.pic_init_qp_minus26 = static_cast<int8_t>(static_cast<int32_t>(pic.pic_init_qp) - 26);
    p.chroma_qp_index_offset = pic.chroma_qp_index_offset;
    p.second_chroma_qp_index_offset = pic.second_chroma_qp_index_offset;
    p.flags.entropy_coding_mode_flag = pic.pic_fields.bits.entropy_coding_mode_flag;
    p.flags.weighted_pred_flag = pic.pic_fields.bits.weighted_pred_flag;
    p.weighted_bipred_idc = static_cast<StdVideoH264WeightedBipredIdc>(pic.pic_fields.bits.weighted_bipred_idc);
    p.flags.constrained_intra_pred_flag = pic.pic_fields.bits.constrained_intra_pred_flag;
    p.flags.transform_8x8_mode_flag = pic.pic_fields.bits.transform_8x8_mode_flag;
    p.flags.deblocking_filter_control_present_flag = pic.pic_fields.bits.deblocking_filter_control_present_flag;
    p.flags.redundant_pic_cnt_present_flag = pic.pic_fields.bits.redundant_pic_cnt_present_flag;
    p.flags.bottom_field_pic_order_in_frame_present_flag = pic.pic_fields.bits.pic_order_present_flag;
    p.flags.pic_scaling_matrix_present_flag = pic.pic_fields.bits.pic_scaling_matrix_present_flag;
    return pps;
}

// The slice header of a client that packs none: VA's slice parameters. Its marking is the sliding
// window, its lists the initial ones.
VkVaH264SliceHeader SliceFromVa(const VAEncSliceParameterBufferH264& slice, const VAEncPictureParameterBufferH264& pic) {
    VkVaH264SliceHeader h;
    h.nalRefIdc = pic.pic_fields.bits.reference_pic_flag ? 1 : 0;
    h.nalUnitType = pic.pic_fields.bits.idr_pic_flag ? kVkVaH264NalIdr : kVkVaH264NalSlice;
    h.firstMbInSlice = slice.macroblock_address;
    h.sliceType = slice.slice_type;
    h.ppsId = slice.pic_parameter_set_id;
    h.frameNum = pic.frame_num;
    h.idrPicId = slice.idr_pic_id;
    h.picOrderCntLsb = slice.pic_order_cnt_lsb;
    h.deltaPicOrderCntBottom = slice.delta_pic_order_cnt_bottom;
    h.deltaPicOrderCnt[0] = slice.delta_pic_order_cnt[0];
    h.deltaPicOrderCnt[1] = slice.delta_pic_order_cnt[1];
    h.directSpatialMvPred = slice.direct_spatial_mv_pred_flag != 0;
    h.numRefIdxActiveOverride = slice.num_ref_idx_active_override_flag != 0;
    h.numRefIdxActiveMinus1[0] = h.numRefIdxActiveOverride ? slice.num_ref_idx_l0_active_minus1 : pic.num_ref_idx_l0_active_minus1;
    h.numRefIdxActiveMinus1[1] = h.numRefIdxActiveOverride ? slice.num_ref_idx_l1_active_minus1 : pic.num_ref_idx_l1_active_minus1;
    h.longTermReference = (pic.CurrPic.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) != 0;
    h.cabacInitIdc = slice.cabac_init_idc;
    h.sliceQpDelta = slice.slice_qp_delta;
    h.disableDeblockingFilterIdc = slice.disable_deblocking_filter_idc;
    h.sliceAlphaC0OffsetDiv2 = slice.slice_alpha_c0_offset_div2;
    h.sliceBetaOffsetDiv2 = slice.slice_beta_offset_div2;
    return h;
}

StdVideoH264PictureType PictureTypeOf(const VkVaH264SliceHeader& h) {
    if (h.IsIdr()) {
        return STD_VIDEO_H264_PICTURE_TYPE_IDR;
    }
    switch (h.Type()) {
        case STD_VIDEO_H264_SLICE_TYPE_P:
            return STD_VIDEO_H264_PICTURE_TYPE_P;
        case STD_VIDEO_H264_SLICE_TYPE_B:
            return STD_VIDEO_H264_PICTURE_TYPE_B;
        default:
            return STD_VIDEO_H264_PICTURE_TYPE_I;
    }
}

}  // namespace

VAStatus VkVaH264EncodeTranslator::Translate(const VkVaEncodeInput& input, enc::EncodePacket* packet, std::string* error) {
    m_notes.clear();
    auto refuse = [error](const std::string& reason) {
        *error = reason;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    };

    // The parameter buffers, in call order.
    VAEncSequenceParameterBufferH264 sequence = m_sequence;
    bool haveSequence = m_haveSequence;
    VAEncPictureParameterBufferH264 picture = {};
    bool havePicture = false;
    std::vector<VAEncSliceParameterBufferH264> vaSlices;
    std::vector<const VkVaEncodeBuffer*> misc;
    VkVaEncodeRate rate = m_rate;
    bool resetRequested = false;
    for (const VkVaEncodeBuffer& buffer : input.buffers) {
        switch (buffer.type) {
            case VAEncSequenceParameterBufferType:
                if (!buffer.As(&sequence)) {
                    return refuse("sequence parameters: the buffer is too short");
                }
                haveSequence = true;
                break;
            case VAEncPictureParameterBufferType:
                if (!buffer.As(&picture)) {
                    return refuse("picture parameters: the buffer is too short");
                }
                havePicture = true;
                break;
            case VAEncSliceParameterBufferType:
                for (uint32_t i = 0; i < buffer.numElements; i++) {
                    VAEncSliceParameterBufferH264 slice = {};
                    if (buffer.elementSize < sizeof(slice)) {
                        return refuse("slice parameters: the buffer is too short");
                    }
                    memcpy(&slice, buffer.data + static_cast<size_t>(i) * buffer.elementSize, sizeof(slice));
                    vaSlices.push_back(slice);
                }
                break;
            case VAEncMiscParameterBufferType:
                misc.push_back(&buffer);
                break;
            default:
                break;
        }
    }
    if (!havePicture) {
        return refuse("no picture parameters");
    }
    if (vaSlices.empty()) {
        return refuse("no slice parameters");
    }
    // The sequence's rate fields, then the misc parameters, which refine them in call order.
    if (haveSequence) {
        VkVaApplySequenceRate(sequence.intra_period, sequence.intra_idr_period, sequence.ip_period, sequence.bits_per_second,
                              &rate);
    }
    // The temporal layers: a structure, sent with a coded sequence's first picture, holds until the next.
    // It sets the rate control layers the misc parameters fill.
    VkVaTemporalLayers layers = m_layers;
    bool layersSent = false;
    if (!VkVaReadTemporalLayers(input, m_config.maxTemporalLayers, &layers, &layersSent, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VkVaSetRateLayers(m_config, layers, &rate);
    if (!VkVaApplyMiscRate(m_config, misc, &rate, &resetRequested, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const uint64_t sinceIdr = picture.pic_fields.bits.idr_pic_flag ? 0 : m_sinceIdr + 1;
    // The packed units: parameter sets update copies of the tables, slice headers are read with them.
    std::vector<VkVaPackedUnit> units;
    if (!VkVaCollectPackedUnits(input, VkVaUnitSyntax::H264, &units, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    std::map<uint32_t, VkVaH264Sps> spsTable = m_sps;
    std::map<uint32_t, VkVaH264Pps> ppsTable = m_pps;
    std::vector<size_t> sliceUnits;
    int32_t prefixTemporalId = -1;  // the client's prefix NAL unit's temporal_id, -1 for none
    for (size_t i = 0; i < units.size(); i++) {
        const VkVaPackedUnit& unit = units[i];
        if (unit.nalUnitType == kVkVaH264NalSps) {
            const std::vector<uint8_t> rbsp = VkVaUnitRbsp(unit, 1);
            VkVaH264Sps sps;
            if (!VkVaParseH264Sps(rbsp.data(), rbsp.size(), &sps, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            sps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, rbsp.data(), rbsp.size());
            spsTable[sps.std.seq_parameter_set_id] = std::move(sps);
        } else if (unit.nalUnitType == kVkVaH264NalPps) {
            const std::vector<uint8_t> rbsp = VkVaUnitRbsp(unit, 1);
            VkVaH264Pps pps;
            if (!VkVaParseH264Pps(rbsp.data(), rbsp.size(), &pps, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            pps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, rbsp.data(), rbsp.size());
            ppsTable[pps.std.pic_parameter_set_id] = pps;
        } else if ((unit.nalUnitType == kVkVaH264NalSlice) || (unit.nalUnitType == kVkVaH264NalIdr)) {
            sliceUnits.push_back(i);
        } else if (unit.nalUnitType == kVkVaH264NalPrefix) {
            // nal_unit_header_svc_extension() (G.7.3.1.1): the picture's temporal_id. Spatial and quality
            // layers (dependency_id, quality_id) and MVC's extension are not encoded.
            const uint8_t* ext = unit.bytes.data() + unit.headerOffset + 1;
            if (unit.bytes.size() < unit.headerOffset + 4) {
                return refuse("a prefix NAL unit cut short");
            }
            if (((ext[0] & 0x80) == 0) || ((ext[1] & 0x7f) != 0)) {
                return refuse("a prefix NAL unit of a spatial or quality layer, or of MVC: only temporal layers are encoded");
            }
            prefixTemporalId = static_cast<int32_t>(ext[2] >> 5);
        }
    }
    // A client that packs no parameter sets gets them from VA's buffers: the SPS at each IDR, the PPS
    // with every picture. A client that packs an SPS but never a PPS gets VA's PPS.
    if (!(m_config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE)) {
        if (picture.pic_fields.bits.idr_pic_flag) {
            if (!haveSequence) {
                return refuse("an IDR picture without sequence parameters, and no packed SPS");
            }
            if (sequence.max_num_ref_frames > kMaxDpbFrames) {
                return refuse("sequence parameters: max_num_ref_frames above 16 (MaxDpbFrames, A.3.1)");
            }
            VkVaH264Sps sps = SpsFromVa(sequence, m_config.profile);
            sps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, &sequence, sizeof(sequence));
            spsTable[sequence.seq_parameter_set_id] = std::move(sps);
        }
        VkVaH264Pps pps = PpsFromVa(picture);
        VAEncPictureParameterBufferH264 ppsFields = picture;
        memset(&ppsFields.CurrPic, 0, sizeof(ppsFields.CurrPic));
        memset(ppsFields.ReferenceFrames, 0, sizeof(ppsFields.ReferenceFrames));
        ppsFields.coded_buf = 0;
        ppsFields.frame_num = 0;
        ppsFields.last_picture = 0;
        ppsFields.pic_fields.bits.idr_pic_flag = 0;
        ppsFields.pic_fields.bits.reference_pic_flag = 0;
        pps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, &ppsFields, sizeof(ppsFields));
        ppsTable[picture.pic_parameter_set_id] = pps;
    } else if (ppsTable.find(picture.pic_parameter_set_id) == ppsTable.end()) {
        VkVaH264Pps pps = PpsFromVa(picture);
        pps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, &pps.std, sizeof(pps.std) - sizeof(void*));
        ppsTable[picture.pic_parameter_set_id] = pps;
        m_notes.push_back("no packed PPS: the PPS comes from the picture parameters");
    }

    // Either branch above leaves the picture's PPS in the table.
    const VkVaH264Pps& pps = ppsTable.at(picture.pic_parameter_set_id);
    const auto spsIt = spsTable.find(pps.std.seq_parameter_set_id);
    if (spsIt == spsTable.end()) {
        return refuse("the PPS's SPS was never given");
    }
    const VkVaH264Sps& sps = spsIt->second;
    const VkVaVideoFormat* const video = VkVaFindVideoFormat(m_config.rtFormat);
    if ((video == nullptr) ||
        !VkVaIsSpsFormat(*video, sps.std.chroma_format_idc, sps.std.bit_depth_luma_minus8, sps.std.bit_depth_chroma_minus8)) {
        return refuse("the SPS's chroma format or bit depth is not the configuration's");
    }
    if (sps.std.flags.separate_colour_plane_flag) {
        return refuse("separate colour planes are not encoded");
    }
    if (pps.std.flags.redundant_pic_cnt_present_flag) {
        return refuse("redundant pictures are not encoded");
    }

    // The slice headers: the client's packed ones, else VA's slice parameters.
    std::vector<VkVaH264SliceHeader> headers;
    if (!sliceUnits.empty()) {
        if (sliceUnits.size() != vaSlices.size()) {
            return refuse("the packed slice headers and the slice parameters differ in number");
        }
        for (size_t index : sliceUnits) {
            const VkVaPackedUnit& unit = units[index];
            const std::vector<uint8_t> rbsp = VkVaUnitRbsp(unit, 1);
            VkVaH264SliceHeader header;
            if (!VkVaParseH264SliceHeader(rbsp.data(), rbsp.size(), unit.nalRefIdc, unit.nalUnitType, sps, pps, &header, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            headers.push_back(std::move(header));
        }
    } else {
        for (const VAEncSliceParameterBufferH264& slice : vaSlices) {
            headers.push_back(SliceFromVa(slice, picture));
            if (pps.std.flags.weighted_pred_flag || (pps.std.weighted_bipred_idc == STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_EXPLICIT)) {
                return refuse("explicit weighted prediction is not encoded");
            }
        }
    }
    // The picture's temporal layer: the client's prefix NAL unit's, else the layer structure's; 0 for an
    // IDR picture (G.7.4.1.1) and below the layers the device codes.
    const uint32_t temporalId = (prefixTemporalId >= 0) ? static_cast<uint32_t>(prefixTemporalId) : layers.LayerOf(sinceIdr);
    if (temporalId >= m_config.maxTemporalLayers) {
        return refuse("a picture of temporal layer " + std::to_string(temporalId) + "; the device codes " +
                      std::to_string(m_config.maxTemporalLayers));
    }
    if ((prefixTemporalId >= 0) && (layers.count > 1) && (temporalId != layers.LayerOf(sinceIdr))) {
        m_notes.push_back("the prefix NAL unit's temporal_id differs from the layer structure's");
    }
    for (VkVaH264SliceHeader& h : headers) {
        h.temporalId = temporalId;
    }
    const VkVaH264SliceHeader& first = headers.front();
    if (first.IsIdr() && (temporalId != 0)) {
        return refuse("an IDR picture in temporal layer " + std::to_string(temporalId));
    }
    for (const VkVaH264SliceHeader& h : headers) {
        if ((h.Type() != first.Type()) || (h.frameNum != first.frameNum) || (h.nalRefIdc != 0) != (first.nalRefIdc != 0) ||
            (h.nalUnitType != first.nalUnitType) || (h.ppsId != first.ppsId)) {
            return refuse("the slices of one picture differ in type, frame_num, reference or PPS");
        }
        if ((h.numRefIdxActiveMinus1[0] != first.numRefIdxActiveMinus1[0]) ||
            (h.numRefIdxActiveMinus1[1] != first.numRefIdxActiveMinus1[1]) ||
            (h.modifications[0].size() != first.modifications[0].size()) ||
            (h.modifications[1].size() != first.modifications[1].size())) {
            return refuse("the slices of one picture have different reference lists: Vulkan takes one list per picture");
        }
    }
    if (first.ppsId != picture.pic_parameter_set_id) {
        return refuse("the slice header and the picture parameters name different PPS ids");
    }
    if (first.IsIdr() != (picture.pic_fields.bits.idr_pic_flag != 0)) {
        return refuse("the slice header and the picture parameters disagree on IDR");
    }
    if (first.IsIdr() && first.longTermReference) {
        return refuse("an IDR picture marked long-term is not encoded");
    }
    if (first.deltaPicOrderCntBottom != 0) {
        return refuse("a frame whose fields have different order counts is not encoded");
    }
    if (first.marking.size() > 8) {
        return refuse("more than 8 memory management control operations in a slice");
    }
    if ((first.modifications[0].size() > 8) || (first.modifications[1].size() > 8)) {
        return refuse("more than 8 list modification operations in a list");
    }
    // 7.4.3: num_ref_idx_l0_active_minus1 and num_ref_idx_l1_active_minus1 of a frame are at most 31, the
    // Std lists' 32 entries; VA's parameters hold up to 255.
    if ((first.numRefIdxActiveMinus1[0] > 31) || (first.numRefIdxActiveMinus1[1] > 31)) {
        return refuse("more than 32 active references in a list");
    }

    // The decoder model, on a copy until the picture is accepted.
    VkVaH264DecoderModel model = m_model;
    if (first.IsIdr()) {
        model.Reset();
    }
    const VASurfaceID setupSurface = picture.CurrPic.picture_id;
    const uint32_t setupKey = VkVaPictureKey(m_pictureCount);
    if (model.ReleaseSurface(setupSurface)) {
        m_notes.push_back("the reconstructed surface held a picture that is still a reference: VA no longer names it");
    }
    int32_t top = 0;
    int32_t bottom = 0;
    if (!model.OrderCounts(sps, first, &top, &bottom, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    std::vector<uint8_t> lists[2];
    if (!model.Lists(sps, first, top, lists, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // A temporal layer predicts from its own and lower layers only, so that the layers below form a stream.
    for (uint32_t x = 0; x < 2; x++) {
        for (uint8_t entry : lists[x]) {
            // Lists pads missing references with NoEntry until list modification fills them.
            if (entry >= model.Dpb().size()) {
                return refuse("an active reference is missing from the DPB");
            }
            if (model.Dpb()[entry].temporalId > temporalId) {
                return refuse("a reference of temporal layer " + std::to_string(model.Dpb()[entry].temporalId) +
                              " in the lists of a picture of layer " + std::to_string(temporalId));
            }
        }
    }
    const std::vector<VkVaH264DpbPicture> dpb = model.Dpb();
    // Packed headers specify list modifications. Keep their first-entry cross-check. Without
    // packed headers we emit the initial lists, so every surface VA names in an active position
    // of every slice must agree with the one list pair Vulkan takes for the picture.
    const size_t slicesToCheck = sliceUnits.empty() ? vaSlices.size() : 1;
    for (size_t s = 0; s < slicesToCheck; s++) {
        for (uint32_t x = 0; x < 2; x++) {
            const VAPictureH264* refs = x ? vaSlices[s].RefPicList1 : vaSlices[s].RefPicList0;
            const size_t count = sliceUnits.empty() ? lists[x].size() : std::min<size_t>(lists[x].size(), 1);
            for (size_t i = 0; i < count; i++) {
                if ((refs[i].picture_id == VA_INVALID_SURFACE) || (refs[i].flags & VA_PICTURE_H264_INVALID)) {
                    continue;
                }
                if (dpb[lists[x][i]].surface != refs[i].picture_id) {
                    return refuse("RefPicList" + std::to_string(x) + "[" + std::to_string(i) + "] of slice " + std::to_string(s) +
                                  " differs from the reference list built by the slice header");
                }
            }
        }
    }
    // The slice headers' marking decides the DPB, and the packet references only the pictures it keeps. A
    // reference VA lists that the marking dropped is not read: a note, not a refusal.
    for (const VAPictureH264& ref : picture.ReferenceFrames) {
        if ((ref.picture_id == VA_INVALID_SURFACE) || (ref.flags & VA_PICTURE_H264_INVALID)) {
            continue;
        }
        if (std::none_of(dpb.begin(), dpb.end(), [&](const VkVaH264DpbPicture& p) { return p.surface == ref.picture_id; })) {
            char note[128];
            snprintf(note, sizeof(note), "ReferenceFrames lists surface %#x, which the slice headers' marking does not keep",
                     ref.picture_id);
            m_notes.push_back(note);
        }
    }
    if (picture.CurrPic.TopFieldOrderCnt != top) {
        char note[160];
        snprintf(note, sizeof(note), "CurrPic.TopFieldOrderCnt %d, the slice header's picture order count %d",
                 picture.CurrPic.TopFieldOrderCnt, top);
        m_notes.push_back(note);
    }

    // The packet.
    enc::EncodePacket out;
    out.codec = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    out.input = input.input;
    out.setup = setupKey;
    out.format.codec = out.codec;
    out.format.stdProfile = sps.std.profile_idc;
    out.format.chromaSubsampling = video->chroma;
    out.format.bitDepth = video->bitDepth;
    out.format.tuningMode = (m_config.entrypoint == VAEntrypointEncSliceLP) ? VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR
                                                                            : VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR;
    out.format.codedExtent = {(sps.std.pic_width_in_mbs_minus1 + 1) * 16, (sps.std.pic_height_in_map_units_minus1 + 1) * 16};
    out.format.dpbSlotCount = std::max<uint32_t>(sps.std.max_num_ref_frames, 1) + 1;
    out.format.maxActiveReferences = std::max<uint32_t>(sps.std.max_num_ref_frames, 1);

    // Parameter sets: shared while they do not change.
    // Their identity is that of the bytes they were parsed from.
    uint64_t identity = VkVaEncodeHash(kVkVaEncodeHashSeed, &sps.sourceHash, sizeof(sps.sourceHash));
    identity = VkVaEncodeHash(identity, &pps.sourceHash, sizeof(pps.sourceHash));
    std::shared_ptr<const enc::EncodeParameterSets> parameterSets = m_parameterSets;
    if (!parameterSets || (parameterSets->identity != identity)) {
        auto sets = std::make_shared<enc::EncodeParameterSets>();
        sets->codec = out.codec;
        sets->identity = identity;
        sets->h264.sps = sps.std;
        sets->h264.sps.pOffsetForRefFrame = nullptr;
        sets->h264.sps.pScalingLists = nullptr;
        sets->h264.sps.pSequenceParameterSetVui = nullptr;
        sets->h264.vui = sps.vui;
        sets->h264.vui.pHrdParameters = nullptr;
        sets->h264.hrd = sps.hrd;
        sets->h264.offsetForRefFrame = sps.offsetForRefFrame;
        sets->h264.pps = pps.std;
        sets->h264.pps.pScalingLists = nullptr;
        // The tools of a profile (A.2): the 8x8 transform is High's and the profiles' above it, CABAC is not
        // Baseline's. A client that turns one on outside its profile has the implementation code its picture
        // without it, so the stream keeps the profile the client chose.
        if (((sps.std.profile_idc == STD_VIDEO_H264_PROFILE_IDC_BASELINE) ||
             (sps.std.profile_idc == STD_VIDEO_H264_PROFILE_IDC_MAIN)) &&
            sets->h264.pps.flags.transform_8x8_mode_flag) {
            sets->h264.pps.flags.transform_8x8_mode_flag = 0;
            m_notes.push_back("the PPS's transform_8x8_mode_flag is cleared: the 8x8 transform is the High profile's");
        }
        if ((sps.std.profile_idc == STD_VIDEO_H264_PROFILE_IDC_BASELINE) && sets->h264.pps.flags.entropy_coding_mode_flag) {
            sets->h264.pps.flags.entropy_coding_mode_flag = 0;
            m_notes.push_back("the PPS's entropy_coding_mode_flag is cleared: CABAC is not the Baseline profile's");
        }
        // The implementation writes the PPS and the slices, so the stream is CAVLC in both.
        if (!m_config.h264Cabac && sets->h264.pps.flags.entropy_coding_mode_flag) {
            sets->h264.pps.flags.entropy_coding_mode_flag = 0;
            m_notes.push_back("the PPS's entropy_coding_mode_flag is cleared: the device codes this chroma format with CAVLC");
        }
        parameterSets = sets;
    }
    out.parameterSets = parameterSets;

    // The reference state, with each picture's reference information: Finish keeps the DPB within
    // MaxReferenceEntries.
    out.referenceCount = static_cast<uint32_t>(dpb.size());
    for (size_t i = 0; i < dpb.size(); i++) {
        enc::EncodeReference& ref = out.references[i];
        ref.picture = dpb[i].key;
        StdVideoEncodeH264ReferenceInfo& info = ref.info.h264;
        info = {};
        info.flags.used_for_long_term_reference = dpb[i].longTerm ? 1 : 0;
        info.primary_pic_type = dpb[i].type;
        info.FrameNum = dpb[i].frameNum;
        info.PicOrderCnt = dpb[i].Poc();
        info.long_term_pic_num = static_cast<uint16_t>(dpb[i].longTerm ? dpb[i].longTermFrameIdx : 0);
        info.long_term_frame_idx = static_cast<uint16_t>(dpb[i].longTerm ? dpb[i].longTermFrameIdx : 0);
        info.temporal_id = static_cast<uint8_t>(dpb[i].temporalId);
    }

    // The picture.
    const StdVideoH264PictureType pictureType = PictureTypeOf(first);
    enc::EncodePictureH264& h264 = out.h264;
    h264.info.flags.IdrPicFlag = first.IsIdr() ? 1 : 0;
    h264.info.flags.is_reference = (first.nalRefIdc != 0) ? 1 : 0;
    h264.info.flags.no_output_of_prior_pics_flag = first.noOutputOfPriorPics ? 1 : 0;
    h264.info.flags.long_term_reference_flag = first.longTermReference ? 1 : 0;
    h264.info.flags.adaptive_ref_pic_marking_mode_flag = first.adaptiveMarking ? 1 : 0;
    h264.info.seq_parameter_set_id = sps.std.seq_parameter_set_id;
    h264.info.pic_parameter_set_id = pps.std.pic_parameter_set_id;
    h264.info.idr_pic_id = static_cast<uint16_t>(first.idrPicId);
    h264.info.primary_pic_type = pictureType;
    h264.info.frame_num = first.frameNum;
    h264.info.PicOrderCnt = top;
    h264.info.temporal_id = static_cast<uint8_t>(temporalId);
    h264.lists.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(first.numRefIdxActiveMinus1[0]);
    h264.lists.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(first.numRefIdxActiveMinus1[1]);
    memset(h264.lists.RefPicList0, enc::NoEntry, sizeof(h264.lists.RefPicList0));
    memset(h264.lists.RefPicList1, enc::NoEntry, sizeof(h264.lists.RefPicList1));
    for (size_t i = 0; (i < lists[0].size()) && (i < STD_VIDEO_H264_MAX_NUM_LIST_REF); i++) {
        h264.lists.RefPicList0[i] = lists[0][i];
    }
    for (size_t i = 0; (i < lists[1].size()) && (i < STD_VIDEO_H264_MAX_NUM_LIST_REF); i++) {
        h264.lists.RefPicList1[i] = lists[1][i];
    }
    h264.lists.flags.ref_pic_list_modification_flag_l0 = first.modificationFlag[0] ? 1 : 0;
    h264.lists.flags.ref_pic_list_modification_flag_l1 = first.modificationFlag[1] ? 1 : 0;
    h264.modifications[0] = first.modifications[0];
    h264.modifications[1] = first.modifications[1];
    h264.marking = first.marking;
    h264.lists.refList0ModOpCount = static_cast<uint8_t>(first.modifications[0].size());
    h264.lists.refList1ModOpCount = static_cast<uint8_t>(first.modifications[1].size());
    h264.lists.refPicMarkingOpCount = static_cast<uint8_t>(first.marking.size());
    for (const VkVaH264SliceHeader& h : headers) {
        StdVideoEncodeH264SliceHeader slice = {};
        slice.flags.direct_spatial_mv_pred_flag = h.directSpatialMvPred ? 1 : 0;
        slice.flags.num_ref_idx_active_override_flag = h.numRefIdxActiveOverride ? 1 : 0;
        slice.first_mb_in_slice = h.firstMbInSlice;
        slice.slice_type = static_cast<StdVideoH264SliceType>(h.Type());
        slice.slice_alpha_c0_offset_div2 = static_cast<int8_t>(h.sliceAlphaC0OffsetDiv2);
        slice.slice_beta_offset_div2 = static_cast<int8_t>(h.sliceBetaOffsetDiv2);
        slice.slice_qp_delta = static_cast<int8_t>(h.sliceQpDelta);
        slice.cabac_init_idc = static_cast<StdVideoH264CabacInitIdc>(h.cabacInitIdc);
        slice.disable_deblocking_filter_idc = static_cast<StdVideoH264DisableDeblockingFilterIdc>(h.disableDeblockingFilterIdc);
        h264.slices.push_back(slice);
        const int32_t qp = 26 + pps.std.pic_init_qp_minus26 + h.sliceQpDelta;
        h264.constantQp.push_back((rate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) ? qp : 0);
    }

    // The quantization deltas the picture's ROI and delta QP per block buffers ask for.
    std::string mapError;
    if (!VkVaReadDeltaMap(input, m_config, out.format.codedExtent, &out.deltaMap, &mapError)) {
        return refuse(mapError);
    }
    // Rolling intra refresh of a P picture, per picture partition: the picture is coded in one slice per
    // refresh region (VUID 10846), the slices splitting its macroblock rows evenly, and the region
    // intra_insertion_location falls in is an I slice (10847). The implementation writes the slice headers
    // and chooses the slices' rows, so the client's slices give way to the cycle's. A picture of the cycle
    // predicts from one reference at most (10838).
    VkVaIntraRefreshRequest refresh;
    if (!VkVaReadIntraRefresh(input, &refresh, &mapError)) {
        return refuse(mapError);
    }
    if (refresh.rows && (pictureType == STD_VIDEO_H264_PICTURE_TYPE_P)) {
        const uint32_t widthMbs = sps.std.pic_width_in_mbs_minus1 + 1u;
        const uint32_t heightMbs = sps.std.pic_height_in_map_units_minus1 + 1u;
        const uint32_t cropUnitY = (sps.std.chroma_format_idc == STD_VIDEO_H264_CHROMA_FORMAT_IDC_420) ? 2u : 1u;
        const uint32_t cropped = sps.std.flags.frame_cropping_flag ? cropUnitY * sps.std.frame_crop_bottom_offset : 0u;
        const uint32_t height = (16u * heightMbs > cropped) ? 16u * heightMbs - cropped : 16u * heightMbs;
        enc::EncodeIntraRefresh cycle;
        if (!VkVaRefreshCycle(refresh, m_config, height, heightMbs, &cycle, &mapError)) {
            return refuse(mapError);
        }
        if (first.numRefIdxActiveMinus1[0] != 0) {
            return refuse("rolling intra refresh with more than one active reference");
        }
        const StdVideoEncodeH264SliceHeader base = h264.slices.front();
        const int32_t baseQp = h264.constantQp.front();
        const int32_t minQp = -6 * static_cast<int32_t>(sps.std.bit_depth_luma_minus8);
        const bool constantQp = rate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        const uint32_t partitions = VkVaRefreshPartitions(m_config, cycle);
        if (partitions != 0) {
            h264.slices.clear();
            h264.constantQp.clear();
        }
        for (uint32_t k = 0; k < partitions; k++) {
            StdVideoEncodeH264SliceHeader slice = base;
            slice.first_mb_in_slice = (k * heightMbs / cycle.cycleDuration) * widthMbs;
            const bool refreshed = (k == cycle.index);
            if (refreshed) {
                slice.slice_type = STD_VIDEO_H264_SLICE_TYPE_I;
                slice.flags.num_ref_idx_active_override_flag = 0;
            }
            h264.slices.push_back(slice);
            h264.constantQp.push_back(constantQp ? std::clamp(baseQp + (refreshed ? refresh.qpDelta : 0), minQp, 51) : 0);
        }
        out.intraRefresh = cycle;
    }

    // The model after the picture: its marking decides the picture's own reference information.
    VkVaH264DpbPicture marked;
    if (!model.Finish(sps, first, setupKey, setupSurface, top, bottom, pictureType, &marked, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    h264.setup.flags.used_for_long_term_reference = marked.longTerm ? 1 : 0;
    h264.setup.primary_pic_type = pictureType;
    h264.setup.FrameNum = marked.frameNum;
    h264.setup.PicOrderCnt = marked.Poc();
    h264.setup.long_term_pic_num = static_cast<uint16_t>(marked.longTerm ? marked.longTermFrameIdx : 0);
    h264.setup.long_term_frame_idx = static_cast<uint16_t>(marked.longTerm ? marked.longTermFrameIdx : 0);
    h264.setup.temporal_id = static_cast<uint8_t>(marked.temporalId);

    // Rate control: the first picture resets the session's state; a change is sent with its quality.
    VkVaRateControlOf(rate, m_rateSent, m_sessionStarted, resetRequested && first.IsIdr(), &out.rateControl);

    // The client's units around the implementation's output, each before or after the slices as its
    // type allows (VkVaUnitPrecedesSlices). Its SPS and PPS, which always go before them, are replaced
    // by the implementation's, in the place of the first of them.
    const size_t splice = sliceUnits.empty() ? units.size() : sliceUnits.front();
    size_t setsIndex = SIZE_MAX;  // the ParameterSets unit's index in out.prefix
    for (size_t i = 0; i < units.size(); i++) {
        const VkVaPackedUnit& unit = units[i];
        if ((unit.nalUnitType == kVkVaH264NalSlice) || (unit.nalUnitType == kVkVaH264NalIdr)) {
            continue;
        }
        if ((unit.nalUnitType == kVkVaH264NalSps) || (unit.nalUnitType == kVkVaH264NalPps)) {
            if (setsIndex == SIZE_MAX) {
                setsIndex = out.prefix.size();
                enc::EncodeUnit sets;
                sets.kind = enc::EncodeUnit::Kind::ParameterSets;
                out.prefix.push_back(sets);
            }
            enc::EncodeUnit& sets = out.prefix[setsIndex];
            (unit.nalUnitType == kVkVaH264NalSps ? sets.writeSps : sets.writePps) = true;
            continue;
        }
        std::vector<enc::EncodeUnit>& list =
            VkVaUnitPrecedesSlices(VkVaUnitSyntax::H264, unit.nalUnitType, i, splice) ? out.prefix : out.suffix;
        enc::EncodeUnit bytes;
        bytes.bytes = VkVaStreamBytes(unit, 1);
        list.push_back(std::move(bytes));
    }
    if (!(m_config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE) && first.IsIdr()) {
        enc::EncodeUnit sets;
        sets.kind = enc::EncodeUnit::Kind::ParameterSets;
        sets.writeSps = true;
        sets.writePps = true;
        out.prefix.insert(out.prefix.begin(), sets);
    }
    if (picture.last_picture & H264_LAST_PICTURE_EOSEQ) {
        enc::EncodeUnit end;
        end.bytes = {0, 0, 0, 1, kVkVaH264NalEndOfSequence};
        out.suffix.push_back(end);
    }
    if (picture.last_picture & H264_LAST_PICTURE_EOSTREAM) {
        enc::EncodeUnit end;
        end.bytes = {0, 0, 0, 1, kVkVaH264NalEndOfStream};
        out.suffix.push_back(end);
    }

    // Every value of the packet in its range, or the picture is refused before the state moves on.
    std::string outOfRange;
    if (!VkVaValidatePacket(m_config, out, &outOfRange)) {
        return refuse("a value out of its range: " + outOfRange);
    }

    // Accepted: the state moves on.
    m_sps = std::move(spsTable);
    m_pps = std::move(ppsTable);
    m_model = std::move(model);
    m_layers = layers;
    m_sinceIdr = sinceIdr;
    m_pictureCount++;
    m_parameterSets = parameterSets;
    m_sequence = sequence;
    m_haveSequence = haveSequence;
    m_rate = rate;
    m_rateSent = rate;
    m_sessionStarted = true;
    *packet = std::move(out);
    return VA_STATUS_SUCCESS;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
