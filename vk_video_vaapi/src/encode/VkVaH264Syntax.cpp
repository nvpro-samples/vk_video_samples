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

#include "VkVaH264Syntax.h"

#include "VkVaEncodeBits.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

using Reader = VkVaSyntaxReader;

bool Fail(std::string* error, const char* reason) {
    *error = reason;
    return false;
}

// hrd_parameters(): E.1.2.
void ParseHrd(Reader& r, StdVideoH264HrdParameters* hrd) {
    hrd->cpb_cnt_minus1 = static_cast<uint8_t>(r.UeMax(STD_VIDEO_H264_CPB_CNT_LIST_SIZE - 1));
    hrd->bit_rate_scale = static_cast<uint8_t>(r.U(4));
    hrd->cpb_size_scale = static_cast<uint8_t>(r.U(4));
    for (uint32_t i = 0; r.Ok() && (i <= hrd->cpb_cnt_minus1); i++) {
        hrd->bit_rate_value_minus1[i] = r.Ue();
        hrd->cpb_size_value_minus1[i] = r.Ue();
        hrd->cbr_flag[i] = static_cast<uint8_t>(r.U(1));
    }
    hrd->initial_cpb_removal_delay_length_minus1 = r.U(5);
    hrd->cpb_removal_delay_length_minus1 = r.U(5);
    hrd->dpb_output_delay_length_minus1 = r.U(5);
    hrd->time_offset_length = r.U(5);
}

// vui_parameters(): E.1.1. The VCL HRD is read past; the Std VUI carries the NAL HRD only.
void ParseVui(Reader& r, VkVaH264Sps* sps) {
    StdVideoH264SequenceParameterSetVui& vui = sps->vui;
    vui.flags.aspect_ratio_info_present_flag = r.U(1);
    if (vui.flags.aspect_ratio_info_present_flag) {
        vui.aspect_ratio_idc = static_cast<StdVideoH264AspectRatioIdc>(r.U(8));
        if (vui.aspect_ratio_idc == STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR) {
            vui.sar_width = static_cast<uint16_t>(r.U(16));
            vui.sar_height = static_cast<uint16_t>(r.U(16));
        }
    }
    vui.flags.overscan_info_present_flag = r.U(1);
    if (vui.flags.overscan_info_present_flag) {
        vui.flags.overscan_appropriate_flag = r.U(1);
    }
    vui.flags.video_signal_type_present_flag = r.U(1);
    // Unspecified until the syntax says otherwise (E.2.1).
    vui.video_format = 5;
    vui.colour_primaries = 2;
    vui.transfer_characteristics = 2;
    vui.matrix_coefficients = 2;
    if (vui.flags.video_signal_type_present_flag) {
        vui.video_format = static_cast<uint8_t>(r.U(3));
        vui.flags.video_full_range_flag = r.U(1);
        vui.flags.color_description_present_flag = r.U(1);
        if (vui.flags.color_description_present_flag) {
            vui.colour_primaries = static_cast<uint8_t>(r.U(8));
            vui.transfer_characteristics = static_cast<uint8_t>(r.U(8));
            vui.matrix_coefficients = static_cast<uint8_t>(r.U(8));
        }
    }
    vui.flags.chroma_loc_info_present_flag = r.U(1);
    if (vui.flags.chroma_loc_info_present_flag) {
        vui.chroma_sample_loc_type_top_field = static_cast<uint8_t>(r.UeMax(5));
        vui.chroma_sample_loc_type_bottom_field = static_cast<uint8_t>(r.UeMax(5));
    }
    vui.flags.timing_info_present_flag = r.U(1);
    if (vui.flags.timing_info_present_flag) {
        vui.num_units_in_tick = r.U(32);
        vui.time_scale = r.U(32);
        // E.2.1: both greater than 0.
        r.Require((vui.num_units_in_tick > 0) && (vui.time_scale > 0));
        vui.flags.fixed_frame_rate_flag = r.U(1);
    }
    vui.flags.nal_hrd_parameters_present_flag = r.U(1);
    if (vui.flags.nal_hrd_parameters_present_flag) {
        ParseHrd(r, &sps->hrd);
    }
    vui.flags.vcl_hrd_parameters_present_flag = r.U(1);
    if (vui.flags.vcl_hrd_parameters_present_flag) {
        StdVideoH264HrdParameters vcl = {};
        ParseHrd(r, &vcl);
    }
    if (vui.flags.nal_hrd_parameters_present_flag || vui.flags.vcl_hrd_parameters_present_flag) {
        sps->lowDelayHrd = r.F();
    }
    sps->picStructPresent = r.F();
    vui.flags.bitstream_restriction_flag = r.U(1);
    if (vui.flags.bitstream_restriction_flag) {
        sps->motionVectorsOverPicBoundaries = r.F();
        sps->maxBytesPerPicDenom = r.UeMax(16);
        sps->maxBitsPerMbDenom = r.UeMax(16);
        // Up to 16: older editions of H.264 allow it, Chromium writes it and FFmpeg reads it.
        sps->log2MaxMvLengthHorizontal = r.UeMax(16);
        sps->log2MaxMvLengthVertical = r.UeMax(16);
        vui.max_num_reorder_frames = static_cast<uint8_t>(r.UeMax(16));
        vui.max_dec_frame_buffering = static_cast<uint8_t>(r.UeMax(16));
    }
}

bool HasChromaInfo(uint32_t profileIdc) {
    switch (profileIdc) {
        case 100:
        case 110:
        case 122:
        case 244:
        case 44:
        case 83:
        case 86:
        case 118:
        case 128:
        case 138:
        case 139:
        case 134:
        case 135:
            return true;
        default:
            return false;
    }
}

// The Std level of level_idc (Table A-1). Level 1b, level_idc 9 or 11 with constraint_set3_flag in
// the Baseline and Main profiles, has no Std value.
StdVideoH264LevelIdc LevelOf(uint32_t level, const StdVideoH264SequenceParameterSet& s) {
    const bool level1b =
        (level == 9) ||
        ((level == 11) && s.flags.constraint_set3_flag &&
         ((s.profile_idc == STD_VIDEO_H264_PROFILE_IDC_BASELINE) || (s.profile_idc == STD_VIDEO_H264_PROFILE_IDC_MAIN)));
    if (level1b) {
        return STD_VIDEO_H264_LEVEL_IDC_INVALID;
    }
    static const struct {
        uint32_t idc;
        StdVideoH264LevelIdc level;
    } kLevels[] = {
        {10, STD_VIDEO_H264_LEVEL_IDC_1_0}, {11, STD_VIDEO_H264_LEVEL_IDC_1_1}, {12, STD_VIDEO_H264_LEVEL_IDC_1_2},
        {13, STD_VIDEO_H264_LEVEL_IDC_1_3}, {20, STD_VIDEO_H264_LEVEL_IDC_2_0}, {21, STD_VIDEO_H264_LEVEL_IDC_2_1},
        {22, STD_VIDEO_H264_LEVEL_IDC_2_2}, {30, STD_VIDEO_H264_LEVEL_IDC_3_0}, {31, STD_VIDEO_H264_LEVEL_IDC_3_1},
        {32, STD_VIDEO_H264_LEVEL_IDC_3_2}, {40, STD_VIDEO_H264_LEVEL_IDC_4_0}, {41, STD_VIDEO_H264_LEVEL_IDC_4_1},
        {42, STD_VIDEO_H264_LEVEL_IDC_4_2}, {50, STD_VIDEO_H264_LEVEL_IDC_5_0}, {51, STD_VIDEO_H264_LEVEL_IDC_5_1},
        {52, STD_VIDEO_H264_LEVEL_IDC_5_2}, {60, STD_VIDEO_H264_LEVEL_IDC_6_0}, {61, STD_VIDEO_H264_LEVEL_IDC_6_1},
        {62, STD_VIDEO_H264_LEVEL_IDC_6_2},
    };
    for (const auto& entry : kLevels) {
        if (entry.idc == level) {
            return entry.level;
        }
    }
    return STD_VIDEO_H264_LEVEL_IDC_INVALID;
}

}  // namespace

bool VkVaParseH264Sps(const uint8_t* rbsp, size_t size, VkVaH264Sps* out, std::string* error) {
    VkVaH264Sps sps;
    StdVideoH264SequenceParameterSet& s = sps.std;
    Reader r(rbsp, size);
    s.profile_idc = static_cast<StdVideoH264ProfileIdc>(r.U(8));
    s.flags.constraint_set0_flag = r.U(1);
    s.flags.constraint_set1_flag = r.U(1);
    s.flags.constraint_set2_flag = r.U(1);
    s.flags.constraint_set3_flag = r.U(1);
    s.flags.constraint_set4_flag = r.U(1);
    s.flags.constraint_set5_flag = r.U(1);
    r.U(2);  // reserved_zero_2bits
    const uint32_t level = r.U(8);
    s.seq_parameter_set_id = static_cast<uint8_t>(r.UeMax(31));
    s.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
    if (HasChromaInfo(s.profile_idc)) {
        s.chroma_format_idc = static_cast<StdVideoH264ChromaFormatIdc>(r.UeMax(3));
        if (s.chroma_format_idc == STD_VIDEO_H264_CHROMA_FORMAT_IDC_444) {
            s.flags.separate_colour_plane_flag = r.U(1);
        }
        s.bit_depth_luma_minus8 = static_cast<uint8_t>(r.UeMax(6));
        s.bit_depth_chroma_minus8 = static_cast<uint8_t>(r.UeMax(6));
        s.flags.qpprime_y_zero_transform_bypass_flag = r.U(1);
        s.flags.seq_scaling_matrix_present_flag = r.U(1);
        if (r.Ok() && s.flags.seq_scaling_matrix_present_flag) {
            return Fail(error, "SPS: scaling matrices are not encoded");
        }
    }
    s.log2_max_frame_num_minus4 = static_cast<uint8_t>(r.UeMax(12));
    s.pic_order_cnt_type = static_cast<StdVideoH264PocType>(r.UeMax(2));
    if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        s.log2_max_pic_order_cnt_lsb_minus4 = static_cast<uint8_t>(r.UeMax(12));
    } else if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1) {
        s.flags.delta_pic_order_always_zero_flag = r.U(1);
        s.offset_for_non_ref_pic = r.Se();
        s.offset_for_top_to_bottom_field = r.Se();
        s.num_ref_frames_in_pic_order_cnt_cycle = static_cast<uint8_t>(r.UeMax(255));
        for (uint32_t i = 0; r.Ok() && (i < s.num_ref_frames_in_pic_order_cnt_cycle); i++) {
            sps.offsetForRefFrame.push_back(r.Se());
        }
    }
    s.max_num_ref_frames = static_cast<uint8_t>(r.UeMax(16));
    s.flags.gaps_in_frame_num_value_allowed_flag = r.U(1);
    s.pic_width_in_mbs_minus1 = r.UeMax(1023);
    s.pic_height_in_map_units_minus1 = r.UeMax(1023);
    s.flags.frame_mbs_only_flag = r.U(1);
    if (!s.flags.frame_mbs_only_flag) {
        s.flags.mb_adaptive_frame_field_flag = r.U(1);
    }
    s.flags.direct_8x8_inference_flag = r.U(1);
    s.flags.frame_cropping_flag = r.U(1);
    if (s.flags.frame_cropping_flag) {
        s.frame_crop_left_offset = r.Ue();
        s.frame_crop_right_offset = r.Ue();
        s.frame_crop_top_offset = r.Ue();
        s.frame_crop_bottom_offset = r.Ue();
    }
    s.flags.vui_parameters_present_flag = r.U(1);
    if (s.flags.vui_parameters_present_flag) {
        ParseVui(r, &sps);
    }
    if (!r.Ok()) {
        return Fail(error, "SPS: the unit ends early or holds a value out of range");
    }
    if (!s.flags.frame_mbs_only_flag) {
        return Fail(error, "SPS: field and MBAFF coding are not encoded");
    }
    s.level_idc = LevelOf(level, s);
    if (s.level_idc == STD_VIDEO_H264_LEVEL_IDC_INVALID) {
        return Fail(error, "SPS: a level Vulkan cannot state (1b or an unknown level_idc)");
    }
    *out = std::move(sps);
    return true;
}

bool VkVaParseH264Pps(const uint8_t* rbsp, size_t size, VkVaH264Pps* out, std::string* error) {
    VkVaH264Pps pps;
    StdVideoH264PictureParameterSet& p = pps.std;
    Reader r(rbsp, size);
    p.pic_parameter_set_id = static_cast<uint8_t>(r.UeMax(255));
    p.seq_parameter_set_id = static_cast<uint8_t>(r.UeMax(31));
    p.flags.entropy_coding_mode_flag = r.U(1);
    p.flags.bottom_field_pic_order_in_frame_present_flag = r.U(1);
    pps.numSliceGroupsMinus1 = r.UeMax(7);
    if (r.Ok() && (pps.numSliceGroupsMinus1 > 0)) {
        return Fail(error, "PPS: slice groups (FMO) are not encoded");
    }
    p.num_ref_idx_l0_default_active_minus1 = static_cast<uint8_t>(r.UeMax(31));
    p.num_ref_idx_l1_default_active_minus1 = static_cast<uint8_t>(r.UeMax(31));
    p.flags.weighted_pred_flag = r.U(1);
    p.weighted_bipred_idc = static_cast<StdVideoH264WeightedBipredIdc>(r.U(2));
    p.pic_init_qp_minus26 = static_cast<int8_t>(r.SeRange(-26 - 48, 25));
    p.pic_init_qs_minus26 = static_cast<int8_t>(r.SeRange(-26, 25));
    p.chroma_qp_index_offset = static_cast<int8_t>(r.SeRange(-12, 12));
    p.flags.deblocking_filter_control_present_flag = r.U(1);
    p.flags.constrained_intra_pred_flag = r.U(1);
    p.flags.redundant_pic_cnt_present_flag = r.U(1);
    p.second_chroma_qp_index_offset = p.chroma_qp_index_offset;
    if (r.Ok() && r.MoreRbspData()) {
        p.flags.transform_8x8_mode_flag = r.U(1);
        p.flags.pic_scaling_matrix_present_flag = r.U(1);
        if (r.Ok() && p.flags.pic_scaling_matrix_present_flag) {
            return Fail(error, "PPS: scaling matrices are not encoded");
        }
        p.second_chroma_qp_index_offset = static_cast<int8_t>(r.SeRange(-12, 12));
    }
    if (!r.Ok()) {
        return Fail(error, "PPS: the unit ends early or holds a value out of range");
    }
    *out = pps;
    return true;
}

bool VkVaParseH264SliceHeader(const uint8_t* rbsp, size_t size, uint32_t nalRefIdc, uint32_t nalUnitType, const VkVaH264Sps& sps,
                              const VkVaH264Pps& pps, VkVaH264SliceHeader* out, std::string* error) {
    if ((nalUnitType != kVkVaH264NalSlice) && (nalUnitType != kVkVaH264NalIdr)) {
        return Fail(error, "slice: not a coded slice of a non-IDR or IDR picture");
    }
    const StdVideoH264SequenceParameterSet& s = sps.std;
    const StdVideoH264PictureParameterSet& p = pps.std;
    VkVaH264SliceHeader h;
    h.nalRefIdc = nalRefIdc;
    h.nalUnitType = nalUnitType;
    Reader r(rbsp, size);
    h.firstMbInSlice = r.Ue();
    h.sliceType = r.UeMax(9);
    h.ppsId = r.UeMax(255);
    if (s.flags.separate_colour_plane_flag) {
        r.U(2);  // colour_plane_id
    }
    h.frameNum = r.U(s.log2_max_frame_num_minus4 + 4);
    if (h.IsIdr()) {
        h.idrPicId = r.UeMax(65535);
    }
    if (s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        h.picOrderCntLsb = r.U(s.log2_max_pic_order_cnt_lsb_minus4 + 4);
        if (p.flags.bottom_field_pic_order_in_frame_present_flag) {
            h.deltaPicOrderCntBottom = r.Se();
        }
    }
    if ((s.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1) && !s.flags.delta_pic_order_always_zero_flag) {
        h.deltaPicOrderCnt[0] = r.Se();
        if (p.flags.bottom_field_pic_order_in_frame_present_flag) {
            h.deltaPicOrderCnt[1] = r.Se();
        }
    }
    if (p.flags.redundant_pic_cnt_present_flag) {
        r.Ue();  // redundant_pic_cnt
    }
    const uint32_t type = h.Type();
    if (type == STD_VIDEO_H264_SLICE_TYPE_B) {
        h.directSpatialMvPred = r.F();
    }
    h.numRefIdxActiveMinus1[0] = p.num_ref_idx_l0_default_active_minus1;
    h.numRefIdxActiveMinus1[1] = p.num_ref_idx_l1_default_active_minus1;
    if ((type == STD_VIDEO_H264_SLICE_TYPE_P) || (type == 3 /* SP */) || (type == STD_VIDEO_H264_SLICE_TYPE_B)) {
        h.numRefIdxActiveOverride = r.F();
        if (h.numRefIdxActiveOverride) {
            h.numRefIdxActiveMinus1[0] = r.UeMax(31);
            if (type == STD_VIDEO_H264_SLICE_TYPE_B) {
                h.numRefIdxActiveMinus1[1] = r.UeMax(31);
            }
        }
    }
    // ref_pic_list_modification(): 7.3.3.1.
    for (uint32_t list = 0; list < 2; list++) {
        if (((list == 0) && ((type == STD_VIDEO_H264_SLICE_TYPE_I) || (type == 4 /* SI */))) ||
            ((list == 1) && (type != STD_VIDEO_H264_SLICE_TYPE_B))) {
            continue;
        }
        h.modificationFlag[list] = r.F();
        while (r.Ok() && h.modificationFlag[list]) {
            StdVideoEncodeH264RefListModEntry entry = {};
            const uint32_t idc = r.UeMax(5);
            if (idc == 3) {
                break;
            }
            if ((idc > 3) || (h.modifications[list].size() > STD_VIDEO_H264_MAX_NUM_LIST_REF)) {
                return Fail(error, "slice: a list modification Vulkan cannot state (multiview, or too many operations)");
            }
            entry.modification_of_pic_nums_idc = static_cast<StdVideoH264ModificationOfPicNumsIdc>(idc);
            if (idc < 2) {
                entry.abs_diff_pic_num_minus1 = static_cast<uint16_t>(r.UeMax(65535));
            } else {
                entry.long_term_pic_num = static_cast<uint16_t>(r.UeMax(65535));
            }
            h.modifications[list].push_back(entry);
        }
    }
    if ((p.flags.weighted_pred_flag && ((type == STD_VIDEO_H264_SLICE_TYPE_P) || (type == 3))) ||
        ((p.weighted_bipred_idc == STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_EXPLICIT) && (type == STD_VIDEO_H264_SLICE_TYPE_B))) {
        // pred_weight_table(): the translator refuses explicit weighted prediction, so no value is
        // read past this point.
        h.weightTable = true;
        *out = h;
        return Fail(error, "slice: explicit weighted prediction is not encoded");
    }
    // dec_ref_pic_marking(): 7.3.3.3.
    if (nalRefIdc != 0) {
        if (h.IsIdr()) {
            h.noOutputOfPriorPics = r.F();
            h.longTermReference = r.F();
        } else {
            h.adaptiveMarking = r.F();
            while (r.Ok() && h.adaptiveMarking) {
                StdVideoEncodeH264RefPicMarkingEntry entry = {};
                const uint32_t operation = r.UeMax(6);
                if (operation == 0) {
                    break;
                }
                if (h.marking.size() >= 66) {
                    return Fail(error, "slice: more marking operations than a slice can hold");
                }
                entry.memory_management_control_operation = static_cast<StdVideoH264MemMgmtControlOp>(operation);
                if ((operation == 1) || (operation == 3)) {
                    entry.difference_of_pic_nums_minus1 = static_cast<uint16_t>(r.UeMax(65535));
                }
                if (operation == 2) {
                    entry.long_term_pic_num = static_cast<uint16_t>(r.UeMax(65535));
                }
                if ((operation == 3) || (operation == 6)) {
                    entry.long_term_frame_idx = static_cast<uint16_t>(r.UeMax(16));
                }
                if (operation == 4) {
                    entry.max_long_term_frame_idx_plus1 = static_cast<uint16_t>(r.UeMax(17));
                }
                h.marking.push_back(entry);
            }
        }
    }
    if (p.flags.entropy_coding_mode_flag && (type != STD_VIDEO_H264_SLICE_TYPE_I) && (type != 4)) {
        h.cabacInitIdc = r.UeMax(2);
    }
    h.sliceQpDelta = r.SeRange(-87, 77);
    if ((type == 3) || (type == 4)) {
        return Fail(error, "slice: SP and SI slices are not encoded");
    }
    if (p.flags.deblocking_filter_control_present_flag) {
        h.disableDeblockingFilterIdc = r.UeMax(2);
        if (h.disableDeblockingFilterIdc != 1) {
            h.sliceAlphaC0OffsetDiv2 = r.SeRange(-6, 6);
            h.sliceBetaOffsetDiv2 = r.SeRange(-6, 6);
        }
    }
    if (!r.Ok()) {
        return Fail(error, "slice: the header ends early or holds a value out of range");
    }
    h.bits = r.Position();
    *out = h;
    return true;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
