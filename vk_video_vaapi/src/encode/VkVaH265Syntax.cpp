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

#include "VkVaH265Syntax.h"

#include "VkVaEncodeBits.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

using Reader = VkVaSyntaxReader;

// The pictures one reference picture set lists: MaxDpbSize - 1 (A.4.2), what the Std arrays and
// their 16-bit flag masks hold.
constexpr uint32_t kMaxRpsPictures = STD_VIDEO_H265_MAX_DPB_SIZE - 1;

bool Fail(std::string* error, const char* reason) {
    *error = reason;
    return false;
}

uint32_t CeilLog2(uint32_t value) {
    uint32_t bits = 0;
    while ((1ull << bits) < value) {
        bits++;
    }
    return bits;
}

// profile_tier_level(1, maxNumSubLayersMinus1): 7.3.3. The sub-layers' profiles and levels are skipped:
// the Std structure holds the general ones only, and the implementation writes its own.
void ParseProfileTierLevel(Reader& r, uint32_t maxNumSubLayersMinus1, VkVaH265ProfileTierLevel* ptl) {
    ptl->profileSpace = r.U(2);
    ptl->std.flags.general_tier_flag = r.U(1);
    ptl->std.general_profile_idc = static_cast<StdVideoH265ProfileIdc>(r.U(5));
    ptl->compatibilityFlags = r.U(32);
    ptl->std.flags.general_progressive_source_flag = r.U(1);
    ptl->std.flags.general_interlaced_source_flag = r.U(1);
    ptl->std.flags.general_non_packed_constraint_flag = r.U(1);
    ptl->std.flags.general_frame_only_constraint_flag = r.U(1);
    // The 43 constraint bits of the profile and general_inbld_flag: the implementation writes its own.
    r.Skip(44);
    ptl->levelIdc = r.U(8);
    bool profilePresent[8] = {};
    bool levelPresent[8] = {};
    for (uint32_t i = 0; i < maxNumSubLayersMinus1; i++) {
        profilePresent[i] = r.F();
        levelPresent[i] = r.F();
    }
    if (maxNumSubLayersMinus1 > 0) {
        r.Skip(2 * (8 - maxNumSubLayersMinus1));  // reserved_zero_2bits
    }
    for (uint32_t i = 0; i < maxNumSubLayersMinus1; i++) {
        r.Skip(profilePresent[i] ? 88 : 0);  // sub_layer_profile_space .. sub_layer_inbld_flag
        r.Skip(levelPresent[i] ? 8 : 0);     // sub_layer_level_idc
    }
}

// The DPB sizes of each sub-layer (7.3.2.1, 7.3.2.2): coded from sub-layer 0 when the ordering info is
// present, else for the highest only, which then holds for every sub-layer (7.4.3.2.1).
void ParseSubLayerOrdering(Reader& r, bool present, uint32_t maxSubLayersMinus1, StdVideoH265DecPicBufMgr* dpb) {
    for (uint32_t i = present ? 0 : maxSubLayersMinus1; i <= maxSubLayersMinus1; i++) {
        dpb->max_dec_pic_buffering_minus1[i] = static_cast<uint8_t>(r.UeMax(STD_VIDEO_H265_MAX_DPB_SIZE - 1));
        dpb->max_num_reorder_pics[i] = static_cast<uint8_t>(r.UeMax(STD_VIDEO_H265_MAX_DPB_SIZE - 1));
        dpb->max_latency_increase_plus1[i] = r.Ue();
    }
    for (uint32_t i = 0; !present && (i < maxSubLayersMinus1); i++) {
        dpb->max_dec_pic_buffering_minus1[i] = dpb->max_dec_pic_buffering_minus1[maxSubLayersMinus1];
        dpb->max_num_reorder_pics[i] = dpb->max_num_reorder_pics[maxSubLayersMinus1];
        dpb->max_latency_increase_plus1[i] = dpb->max_latency_increase_plus1[maxSubLayersMinus1];
    }
}

// sub_layer_hrd_parameters(): E.2.3.
void ParseSubLayerHrd(Reader& r, uint32_t cpbCnt, bool subPic, StdVideoH265SubLayerHrdParameters* s) {
    *s = {};
    for (uint32_t i = 0; r.Ok() && (i <= cpbCnt); i++) {
        s->bit_rate_value_minus1[i] = r.Ue();
        s->cpb_size_value_minus1[i] = r.Ue();
        if (subPic) {
            s->cpb_size_du_value_minus1[i] = r.Ue();
            s->bit_rate_du_value_minus1[i] = r.Ue();
        }
        if (r.F()) {
            s->cbr_flag |= 1u << i;
        }
    }
}

// hrd_parameters(commonInfPresentFlag, maxNumSubLayersMinus1): E.2.2.
void ParseHrd(Reader& r, bool commonInf, uint32_t maxSubLayersMinus1, VkVaH265Hrd* hrd) {
    *hrd = VkVaH265Hrd();
    StdVideoH265HrdParameters& h = hrd->std;
    bool subPic = false;
    if (commonInf) {
        h.flags.nal_hrd_parameters_present_flag = r.U(1);
        h.flags.vcl_hrd_parameters_present_flag = r.U(1);
        if (h.flags.nal_hrd_parameters_present_flag || h.flags.vcl_hrd_parameters_present_flag) {
            h.flags.sub_pic_hrd_params_present_flag = r.U(1);
            subPic = h.flags.sub_pic_hrd_params_present_flag;
            if (subPic) {
                h.tick_divisor_minus2 = static_cast<uint8_t>(r.U(8));
                h.du_cpb_removal_delay_increment_length_minus1 = static_cast<uint8_t>(r.U(5));
                h.flags.sub_pic_cpb_params_in_pic_timing_sei_flag = r.U(1);
                h.dpb_output_delay_du_length_minus1 = static_cast<uint8_t>(r.U(5));
            }
            h.bit_rate_scale = static_cast<uint8_t>(r.U(4));
            h.cpb_size_scale = static_cast<uint8_t>(r.U(4));
            if (subPic) {
                h.cpb_size_du_scale = static_cast<uint8_t>(r.U(4));
            }
            h.initial_cpb_removal_delay_length_minus1 = static_cast<uint8_t>(r.U(5));
            h.au_cpb_removal_delay_length_minus1 = static_cast<uint8_t>(r.U(5));
            h.dpb_output_delay_length_minus1 = static_cast<uint8_t>(r.U(5));
        }
    }
    uint32_t fixedGeneral = 0;
    uint32_t fixedWithin = 0;
    uint32_t lowDelay = 0;
    for (uint32_t i = 0; r.Ok() && (i <= maxSubLayersMinus1); i++) {
        const bool general = r.F();
        // fixed_pic_rate_within_cvs_flag is 1 when fixed_pic_rate_general_flag is (E.3.2).
        const bool within = general ? true : r.F();
        bool low = false;
        if (within) {
            h.elemental_duration_in_tc_minus1[i] = static_cast<uint16_t>(r.UeMax(2047));
        } else {
            low = r.F();
        }
        uint32_t cpbCnt = 0;
        if (!low) {
            cpbCnt = r.UeMax(STD_VIDEO_H265_CPB_CNT_LIST_SIZE - 1);
        }
        h.cpb_cnt_minus1[i] = static_cast<uint8_t>(cpbCnt);
        fixedGeneral |= (general ? 1u : 0u) << i;
        fixedWithin |= (within ? 1u : 0u) << i;
        lowDelay |= (low ? 1u : 0u) << i;
        if (h.flags.nal_hrd_parameters_present_flag) {
            StdVideoH265SubLayerHrdParameters s;
            ParseSubLayerHrd(r, cpbCnt, subPic, &s);
            hrd->nal.push_back(s);
        }
        if (h.flags.vcl_hrd_parameters_present_flag) {
            StdVideoH265SubLayerHrdParameters s;
            ParseSubLayerHrd(r, cpbCnt, subPic, &s);
            hrd->vcl.push_back(s);
        }
    }
    h.flags.fixed_pic_rate_general_flag = fixedGeneral;
    h.flags.fixed_pic_rate_within_cvs_flag = fixedWithin;
    h.flags.low_delay_hrd_flag = lowDelay;
}

// st_ref_pic_set(stRpsIdx): 7.3.7, with the pictures it lists derived by 7.4.8. sets holds the SPS's
// sets, of which numSets are coded in it; a slice header's own set has the index numSets.
bool ParseRps(Reader& r, uint32_t stRpsIdx, uint32_t numSets, const std::vector<VkVaH265Rps>& sets, VkVaH265Rps* rps,
              std::string* error) {
    *rps = VkVaH265Rps();
    StdVideoH265ShortTermRefPicSet& c = rps->coded;
    const bool inter = (stRpsIdx != 0) ? r.F() : false;
    c.flags.inter_ref_pic_set_prediction_flag = inter ? 1 : 0;
    if (inter) {
        if (stRpsIdx == numSets) {
            c.delta_idx_minus1 = r.UeMax(stRpsIdx - 1);
        }
        c.flags.delta_rps_sign = r.U(1);
        c.abs_delta_rps_minus1 = static_cast<uint16_t>(r.UeMax(32767));
        if (!r.Ok()) {
            return Fail(error, "reference picture set: cut short or a value out of range");
        }
        const uint32_t refIdx = stRpsIdx - (c.delta_idx_minus1 + 1);
        if (refIdx >= sets.size()) {
            return Fail(error, "reference picture set: predicted from a set that is not coded");
        }
        const VkVaH265Rps& ref = sets[refIdx];
        const uint32_t n = ref.NumDeltaPocs();
        rps->usedByCurrPicFlag.assign(n + 1, false);
        rps->useDeltaFlag.assign(n + 1, true);
        for (uint32_t j = 0; r.Ok() && (j <= n); j++) {
            rps->usedByCurrPicFlag[j] = r.F();
            if (!rps->usedByCurrPicFlag[j]) {
                rps->useDeltaFlag[j] = r.F();
            }
            c.used_by_curr_pic_flag = static_cast<uint16_t>(c.used_by_curr_pic_flag | ((rps->usedByCurrPicFlag[j] ? 1u : 0u) << j));
            c.use_delta_flag = static_cast<uint16_t>(c.use_delta_flag | ((rps->useDeltaFlag[j] ? 1u : 0u) << j));
        }
        if (!r.Ok()) {
            return Fail(error, "reference picture set: cut short");
        }
        const int32_t deltaRps =
            (1 - 2 * static_cast<int32_t>(c.flags.delta_rps_sign)) * (static_cast<int32_t>(c.abs_delta_rps_minus1) + 1);
        const std::vector<bool>& used = rps->usedByCurrPicFlag;
        const std::vector<bool>& useDelta = rps->useDeltaFlag;
        // 7-61: the negative pictures, closest first.
        uint32_t i = 0;
        auto addS0 = [&](int32_t dPoc, bool usedFlag) {
            if (i < kMaxRpsPictures) {
                rps->deltaPocS0[i] = dPoc;
                rps->usedS0[i] = usedFlag;
            }
            i++;
        };
        for (int32_t j = static_cast<int32_t>(ref.numPositive) - 1; j >= 0; j--) {
            const int32_t dPoc = ref.deltaPocS1[j] + deltaRps;
            if ((dPoc < 0) && useDelta[ref.numNegative + j]) {
                addS0(dPoc, used[ref.numNegative + j]);
            }
        }
        if ((deltaRps < 0) && useDelta[n]) {
            addS0(deltaRps, used[n]);
        }
        for (uint32_t j = 0; j < ref.numNegative; j++) {
            const int32_t dPoc = ref.deltaPocS0[j] + deltaRps;
            if ((dPoc < 0) && useDelta[j]) {
                addS0(dPoc, used[j]);
            }
        }
        rps->numNegative = i;
        // 7-62: the positive pictures, closest first.
        i = 0;
        auto addS1 = [&](int32_t dPoc, bool usedFlag) {
            if (i < kMaxRpsPictures) {
                rps->deltaPocS1[i] = dPoc;
                rps->usedS1[i] = usedFlag;
            }
            i++;
        };
        for (int32_t j = static_cast<int32_t>(ref.numNegative) - 1; j >= 0; j--) {
            const int32_t dPoc = ref.deltaPocS0[j] + deltaRps;
            if ((dPoc > 0) && useDelta[j]) {
                addS1(dPoc, used[j]);
            }
        }
        if ((deltaRps > 0) && useDelta[n]) {
            addS1(deltaRps, used[n]);
        }
        for (uint32_t j = 0; j < ref.numPositive; j++) {
            const int32_t dPoc = ref.deltaPocS1[j] + deltaRps;
            if ((dPoc > 0) && useDelta[ref.numNegative + j]) {
                addS1(dPoc, used[ref.numNegative + j]);
            }
        }
        rps->numPositive = i;
        if (rps->NumDeltaPocs() > kMaxRpsPictures) {
            return Fail(error, "reference picture set: more pictures than a DPB holds");
        }
        return true;
    }
    const uint32_t numNegative = r.UeMax(kMaxRpsPictures);
    const uint32_t numPositive = r.UeMax(kMaxRpsPictures - (r.Ok() ? numNegative : 0));
    if (!r.Ok()) {
        return Fail(error, "reference picture set: more pictures than a DPB holds");
    }
    c.num_negative_pics = static_cast<uint8_t>(numNegative);
    c.num_positive_pics = static_cast<uint8_t>(numPositive);
    int32_t poc = 0;
    for (uint32_t i = 0; i < numNegative; i++) {
        c.delta_poc_s0_minus1[i] = static_cast<uint16_t>(r.UeMax(32767));
        const bool used = r.F();
        c.used_by_curr_pic_s0_flag = static_cast<uint16_t>(c.used_by_curr_pic_s0_flag | ((used ? 1u : 0u) << i));
        poc -= static_cast<int32_t>(c.delta_poc_s0_minus1[i]) + 1;
        rps->deltaPocS0[i] = poc;
        rps->usedS0[i] = used;
    }
    poc = 0;
    for (uint32_t i = 0; i < numPositive; i++) {
        c.delta_poc_s1_minus1[i] = static_cast<uint16_t>(r.UeMax(32767));
        const bool used = r.F();
        c.used_by_curr_pic_s1_flag = static_cast<uint16_t>(c.used_by_curr_pic_s1_flag | ((used ? 1u : 0u) << i));
        poc += static_cast<int32_t>(c.delta_poc_s1_minus1[i]) + 1;
        rps->deltaPocS1[i] = poc;
        rps->usedS1[i] = used;
    }
    rps->numNegative = numNegative;
    rps->numPositive = numPositive;
    if (!r.Ok()) {
        return Fail(error, "reference picture set: cut short or a value out of range");
    }
    return true;
}

// vui_parameters(): E.2.1, with the values E.3.1 infers for what is absent.
bool ParseVui(Reader& r, VkVaH265Sps* sps, std::string* error) {
    StdVideoH265SequenceParameterSetVui& vui = sps->vui;
    vui.video_format = 5;
    vui.colour_primaries = 2;
    vui.transfer_characteristics = 2;
    vui.matrix_coeffs = 2;
    vui.flags.motion_vectors_over_pic_boundaries_flag = 1;
    vui.max_bytes_per_pic_denom = 2;
    vui.max_bits_per_min_cu_denom = 1;
    vui.log2_max_mv_length_horizontal = 15;
    vui.log2_max_mv_length_vertical = 15;
    vui.flags.aspect_ratio_info_present_flag = r.U(1);
    if (vui.flags.aspect_ratio_info_present_flag) {
        vui.aspect_ratio_idc = static_cast<StdVideoH265AspectRatioIdc>(r.U(8));
        if (vui.aspect_ratio_idc == STD_VIDEO_H265_ASPECT_RATIO_IDC_EXTENDED_SAR) {
            vui.sar_width = static_cast<uint16_t>(r.U(16));
            vui.sar_height = static_cast<uint16_t>(r.U(16));
        }
    }
    vui.flags.overscan_info_present_flag = r.U(1);
    if (vui.flags.overscan_info_present_flag) {
        vui.flags.overscan_appropriate_flag = r.U(1);
    }
    vui.flags.video_signal_type_present_flag = r.U(1);
    if (vui.flags.video_signal_type_present_flag) {
        vui.video_format = static_cast<uint8_t>(r.U(3));
        vui.flags.video_full_range_flag = r.U(1);
        vui.flags.colour_description_present_flag = r.U(1);
        if (vui.flags.colour_description_present_flag) {
            vui.colour_primaries = static_cast<uint8_t>(r.U(8));
            vui.transfer_characteristics = static_cast<uint8_t>(r.U(8));
            vui.matrix_coeffs = static_cast<uint8_t>(r.U(8));
        }
    }
    vui.flags.chroma_loc_info_present_flag = r.U(1);
    if (vui.flags.chroma_loc_info_present_flag) {
        vui.chroma_sample_loc_type_top_field = static_cast<uint8_t>(r.UeMax(5));
        vui.chroma_sample_loc_type_bottom_field = static_cast<uint8_t>(r.UeMax(5));
    }
    vui.flags.neutral_chroma_indication_flag = r.U(1);
    vui.flags.field_seq_flag = r.U(1);
    vui.flags.frame_field_info_present_flag = r.U(1);
    vui.flags.default_display_window_flag = r.U(1);
    if (vui.flags.default_display_window_flag) {
        vui.def_disp_win_left_offset = static_cast<uint16_t>(r.UeMax(0xffff));
        vui.def_disp_win_right_offset = static_cast<uint16_t>(r.UeMax(0xffff));
        vui.def_disp_win_top_offset = static_cast<uint16_t>(r.UeMax(0xffff));
        vui.def_disp_win_bottom_offset = static_cast<uint16_t>(r.UeMax(0xffff));
    }
    vui.flags.vui_timing_info_present_flag = r.U(1);
    if (vui.flags.vui_timing_info_present_flag) {
        vui.vui_num_units_in_tick = r.U(32);
        vui.vui_time_scale = r.U(32);
        // E.3.1: both greater than 0.
        r.Require((vui.vui_num_units_in_tick > 0) && (vui.vui_time_scale > 0));
        vui.flags.vui_poc_proportional_to_timing_flag = r.U(1);
        if (vui.flags.vui_poc_proportional_to_timing_flag) {
            vui.vui_num_ticks_poc_diff_one_minus1 = r.Ue();
        }
        vui.flags.vui_hrd_parameters_present_flag = r.U(1);
        if (vui.flags.vui_hrd_parameters_present_flag) {
            ParseHrd(r, true, sps->std.sps_max_sub_layers_minus1, &sps->hrd);
        }
    }
    vui.flags.bitstream_restriction_flag = r.U(1);
    if (vui.flags.bitstream_restriction_flag) {
        vui.flags.tiles_fixed_structure_flag = r.U(1);
        vui.flags.motion_vectors_over_pic_boundaries_flag = r.U(1);
        vui.flags.restricted_ref_pic_lists_flag = r.U(1);
        vui.min_spatial_segmentation_idc = static_cast<uint16_t>(r.UeMax(4095));
        vui.max_bytes_per_pic_denom = static_cast<uint8_t>(r.UeMax(16));
        vui.max_bits_per_min_cu_denom = static_cast<uint8_t>(r.UeMax(16));
        // Up to 16, as FFmpeg reads it, for encoders that write the older H.264 limit here too.
        vui.log2_max_mv_length_horizontal = static_cast<uint8_t>(r.UeMax(16));
        vui.log2_max_mv_length_vertical = static_cast<uint8_t>(r.UeMax(16));
    }
    if (!r.Ok()) {
        return Fail(error, "SPS: the VUI is cut short or holds a value out of range");
    }
    if (vui.flags.field_seq_flag) {
        return Fail(error, "SPS: field coding is not encoded");
    }
    return true;
}

}  // namespace

uint32_t VkVaH265Rps::NumUsed() const {
    uint32_t used = 0;
    for (uint32_t i = 0; i < numNegative; i++) {
        used += usedS0[i] ? 1 : 0;
    }
    for (uint32_t i = 0; i < numPositive; i++) {
        used += usedS1[i] ? 1 : 0;
    }
    return used;
}

StdVideoH265ShortTermRefPicSet VkVaH265Rps::Explicit() const {
    StdVideoH265ShortTermRefPicSet s = {};
    s.num_negative_pics = static_cast<uint8_t>(numNegative);
    s.num_positive_pics = static_cast<uint8_t>(numPositive);
    int32_t previous = 0;
    for (uint32_t i = 0; i < numNegative; i++) {
        s.delta_poc_s0_minus1[i] = static_cast<uint16_t>(previous - deltaPocS0[i] - 1);
        previous = deltaPocS0[i];
        s.used_by_curr_pic_s0_flag = static_cast<uint16_t>(s.used_by_curr_pic_s0_flag | ((usedS0[i] ? 1u : 0u) << i));
    }
    previous = 0;
    for (uint32_t i = 0; i < numPositive; i++) {
        s.delta_poc_s1_minus1[i] = static_cast<uint16_t>(deltaPocS1[i] - previous - 1);
        previous = deltaPocS1[i];
        s.used_by_curr_pic_s1_flag = static_cast<uint16_t>(s.used_by_curr_pic_s1_flag | ((usedS1[i] ? 1u : 0u) << i));
    }
    return s;
}

uint32_t VkVaH265Sps::PicSizeInCtbs() const {
    const uint32_t ctb = 1u << CtbLog2();
    return ((std.pic_width_in_luma_samples + ctb - 1) / ctb) * ((std.pic_height_in_luma_samples + ctb - 1) / ctb);
}

bool VkVaH265LevelOf(uint32_t levelIdc, StdVideoH265LevelIdc* level) {
    static const struct {
        uint32_t idc;
        StdVideoH265LevelIdc level;
    } kLevels[] = {
        {30, STD_VIDEO_H265_LEVEL_IDC_1_0},  {60, STD_VIDEO_H265_LEVEL_IDC_2_0},  {63, STD_VIDEO_H265_LEVEL_IDC_2_1},
        {90, STD_VIDEO_H265_LEVEL_IDC_3_0},  {93, STD_VIDEO_H265_LEVEL_IDC_3_1},  {120, STD_VIDEO_H265_LEVEL_IDC_4_0},
        {123, STD_VIDEO_H265_LEVEL_IDC_4_1}, {150, STD_VIDEO_H265_LEVEL_IDC_5_0}, {153, STD_VIDEO_H265_LEVEL_IDC_5_1},
        {156, STD_VIDEO_H265_LEVEL_IDC_5_2}, {180, STD_VIDEO_H265_LEVEL_IDC_6_0}, {183, STD_VIDEO_H265_LEVEL_IDC_6_1},
        {186, STD_VIDEO_H265_LEVEL_IDC_6_2},
    };
    for (const auto& entry : kLevels) {
        if (entry.idc == levelIdc) {
            *level = entry.level;
            return true;
        }
    }
    return false;
}

bool VkVaParseH265Vps(const uint8_t* rbsp, size_t size, VkVaH265Vps* vps, std::string* error) {
    Reader r(rbsp, size);
    *vps = VkVaH265Vps();
    StdVideoH265VideoParameterSet& s = vps->std;
    s.vps_video_parameter_set_id = static_cast<uint8_t>(r.U(4));
    vps->baseLayerInternal = r.F();
    vps->baseLayerAvailable = r.F();
    vps->maxLayersMinus1 = r.U(6);
    s.vps_max_sub_layers_minus1 = static_cast<uint8_t>(r.U(3));
    s.flags.vps_temporal_id_nesting_flag = r.U(1);
    r.U(16);  // vps_reserved_0xffff_16bits
    if (!r.Ok()) {
        return Fail(error, "VPS: cut short");
    }
    if (vps->maxLayersMinus1 != 0) {
        return Fail(error, "VPS: more than one layer is not encoded");
    }
    if (s.vps_max_sub_layers_minus1 > 6) {
        return Fail(error, "VPS: vps_max_sub_layers_minus1 past 6");
    }
    ParseProfileTierLevel(r, s.vps_max_sub_layers_minus1, &vps->ptl);
    s.flags.vps_sub_layer_ordering_info_present_flag = r.U(1);
    ParseSubLayerOrdering(r, s.flags.vps_sub_layer_ordering_info_present_flag, s.vps_max_sub_layers_minus1, &vps->dpbMgr);
    vps->maxLayerId = r.U(6);
    vps->numLayerSetsMinus1 = r.UeMax(1023);
    for (uint32_t i = 1; r.Ok() && (i <= vps->numLayerSetsMinus1); i++) {
        r.Skip(vps->maxLayerId + 1);  // layer_id_included_flag[i][j]
    }
    s.flags.vps_timing_info_present_flag = r.U(1);
    if (s.flags.vps_timing_info_present_flag) {
        s.vps_num_units_in_tick = r.U(32);
        s.vps_time_scale = r.U(32);
        // 7.4.3.1: both greater than 0.
        r.Require((s.vps_num_units_in_tick > 0) && (s.vps_time_scale > 0));
        s.flags.vps_poc_proportional_to_timing_flag = r.U(1);
        if (s.flags.vps_poc_proportional_to_timing_flag) {
            s.vps_num_ticks_poc_diff_one_minus1 = r.Ue();
        }
        vps->numHrdParameters = r.UeMax(vps->numLayerSetsMinus1 + 1);
        for (uint32_t i = 0; r.Ok() && (i < vps->numHrdParameters); i++) {
            r.Ue();  // hrd_layer_set_idx[i]
            const bool common = (i == 0) ? true : r.F();
            VkVaH265Hrd hrd;
            ParseHrd(r, common, s.vps_max_sub_layers_minus1, &hrd);
            vps->hrd.push_back(std::move(hrd));
        }
    }
    r.U(1);  // vps_extension_flag: the extension data is not read
    if (!r.Ok()) {
        return Fail(error, "VPS: cut short or a value out of range");
    }
    if (!VkVaH265LevelOf(vps->ptl.levelIdc, &vps->ptl.std.general_level_idc)) {
        return Fail(error, "VPS: a general_level_idc Table A.8 does not list");
    }
    return true;
}

bool VkVaParseH265Sps(const uint8_t* rbsp, size_t size, VkVaH265Sps* sps, std::string* error) {
    Reader r(rbsp, size);
    *sps = VkVaH265Sps();
    StdVideoH265SequenceParameterSet& s = sps->std;
    s.sps_video_parameter_set_id = static_cast<uint8_t>(r.U(4));
    s.sps_max_sub_layers_minus1 = static_cast<uint8_t>(r.U(3));
    s.flags.sps_temporal_id_nesting_flag = r.U(1);
    if (!r.Ok()) {
        return Fail(error, "SPS: cut short");
    }
    if (s.sps_max_sub_layers_minus1 > 6) {
        return Fail(error, "SPS: sps_max_sub_layers_minus1 past 6");
    }
    ParseProfileTierLevel(r, s.sps_max_sub_layers_minus1, &sps->ptl);
    s.sps_seq_parameter_set_id = static_cast<uint8_t>(r.UeMax(15));
    s.chroma_format_idc = static_cast<StdVideoH265ChromaFormatIdc>(r.UeMax(3));
    if (s.chroma_format_idc == STD_VIDEO_H265_CHROMA_FORMAT_IDC_444) {
        s.flags.separate_colour_plane_flag = r.U(1);
    }
    s.pic_width_in_luma_samples = r.UeMax(16888);
    s.pic_height_in_luma_samples = r.UeMax(16888);
    s.flags.conformance_window_flag = r.U(1);
    if (s.flags.conformance_window_flag) {
        s.conf_win_left_offset = r.Ue();
        s.conf_win_right_offset = r.Ue();
        s.conf_win_top_offset = r.Ue();
        s.conf_win_bottom_offset = r.Ue();
    }
    s.bit_depth_luma_minus8 = static_cast<uint8_t>(r.UeMax(8));
    s.bit_depth_chroma_minus8 = static_cast<uint8_t>(r.UeMax(8));
    s.log2_max_pic_order_cnt_lsb_minus4 = static_cast<uint8_t>(r.UeMax(12));
    s.flags.sps_sub_layer_ordering_info_present_flag = r.U(1);
    ParseSubLayerOrdering(r, s.flags.sps_sub_layer_ordering_info_present_flag, s.sps_max_sub_layers_minus1, &sps->dpbMgr);
    s.log2_min_luma_coding_block_size_minus3 = static_cast<uint8_t>(r.UeMax(3));
    s.log2_diff_max_min_luma_coding_block_size = static_cast<uint8_t>(r.UeMax(3));
    s.log2_min_luma_transform_block_size_minus2 = static_cast<uint8_t>(r.UeMax(3));
    s.log2_diff_max_min_luma_transform_block_size = static_cast<uint8_t>(r.UeMax(3));
    s.max_transform_hierarchy_depth_inter = static_cast<uint8_t>(r.UeMax(4));
    s.max_transform_hierarchy_depth_intra = static_cast<uint8_t>(r.UeMax(4));
    s.flags.scaling_list_enabled_flag = r.U(1);
    if (!r.Ok()) {
        return Fail(error, "SPS: cut short or a value out of range");
    }
    if (s.flags.scaling_list_enabled_flag) {
        return Fail(error, "SPS: scaling lists are not encoded");
    }
    s.flags.amp_enabled_flag = r.U(1);
    s.flags.sample_adaptive_offset_enabled_flag = r.U(1);
    s.flags.pcm_enabled_flag = r.U(1);
    if (s.flags.pcm_enabled_flag) {
        return Fail(error, "SPS: PCM is not encoded");
    }
    s.num_short_term_ref_pic_sets = static_cast<uint8_t>(r.UeMax(STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS));
    if (!r.Ok()) {
        return Fail(error, "SPS: cut short or a value out of range");
    }
    for (uint32_t i = 0; i < s.num_short_term_ref_pic_sets; i++) {
        VkVaH265Rps rps;
        if (!ParseRps(r, i, s.num_short_term_ref_pic_sets, sps->rps, &rps, error)) {
            return false;
        }
        sps->rps.push_back(rps);
    }
    s.flags.long_term_ref_pics_present_flag = r.U(1);
    if (s.flags.long_term_ref_pics_present_flag) {
        s.num_long_term_ref_pics_sps = static_cast<uint8_t>(r.UeMax(STD_VIDEO_H265_MAX_LONG_TERM_REF_PICS_SPS));
        for (uint32_t i = 0; r.Ok() && (i < s.num_long_term_ref_pics_sps); i++) {
            sps->longTerm.lt_ref_pic_poc_lsb_sps[i] = r.U(s.log2_max_pic_order_cnt_lsb_minus4 + 4u);
            if (r.F()) {
                sps->longTerm.used_by_curr_pic_lt_sps_flag |= 1u << i;
            }
        }
    }
    s.flags.sps_temporal_mvp_enabled_flag = r.U(1);
    s.flags.strong_intra_smoothing_enabled_flag = r.U(1);
    s.flags.vui_parameters_present_flag = r.U(1);
    if (!r.Ok()) {
        return Fail(error, "SPS: cut short or a value out of range");
    }
    if (s.flags.vui_parameters_present_flag && !ParseVui(r, sps, error)) {
        return false;
    }
    s.flags.sps_extension_present_flag = r.U(1);
    if (s.flags.sps_extension_present_flag) {
        const uint32_t extensions = r.U(8);  // range, multilayer, 3D, screen content, 4 bits
        if (extensions & 0x7f) {
            return Fail(error, "SPS: the multilayer, 3D and screen content extensions are not encoded");
        }
        // sps_range_extension() (7.3.2.2.2): nine flags, each of which turns a coding tool on.
        if ((extensions & 0x80) && (r.U(9) != 0)) {
            return Fail(error, "SPS: the coding tools of the range extension are not encoded");
        }
    }
    if (!r.Ok()) {
        return Fail(error, "SPS: cut short or a value out of range");
    }
    const uint32_t minCb = 1u << (s.log2_min_luma_coding_block_size_minus3 + 3);
    if ((s.pic_width_in_luma_samples == 0) || (s.pic_height_in_luma_samples == 0) || (s.pic_width_in_luma_samples % minCb) ||
        (s.pic_height_in_luma_samples % minCb)) {
        return Fail(error, "SPS: the picture size is not a multiple of the minimum coding block");
    }
    if (sps->CtbLog2() > 6) {
        return Fail(error, "SPS: a coding tree block larger than 64");
    }
    if (!VkVaH265LevelOf(sps->ptl.levelIdc, &sps->ptl.std.general_level_idc)) {
        return Fail(error, "SPS: a general_level_idc Table A.8 does not list");
    }
    return true;
}

bool VkVaParseH265Pps(const uint8_t* rbsp, size_t size, VkVaH265Pps* pps, std::string* error) {
    Reader r(rbsp, size);
    *pps = VkVaH265Pps();
    StdVideoH265PictureParameterSet& p = pps->std;
    p.pps_pic_parameter_set_id = static_cast<uint8_t>(r.UeMax(63));
    p.pps_seq_parameter_set_id = static_cast<uint8_t>(r.UeMax(15));
    p.flags.dependent_slice_segments_enabled_flag = r.U(1);
    p.flags.output_flag_present_flag = r.U(1);
    p.num_extra_slice_header_bits = static_cast<uint8_t>(r.U(3));
    p.flags.sign_data_hiding_enabled_flag = r.U(1);
    p.flags.cabac_init_present_flag = r.U(1);
    p.num_ref_idx_l0_default_active_minus1 = static_cast<uint8_t>(r.UeMax(STD_VIDEO_H265_MAX_NUM_LIST_REF - 1));
    p.num_ref_idx_l1_default_active_minus1 = static_cast<uint8_t>(r.UeMax(STD_VIDEO_H265_MAX_NUM_LIST_REF - 1));
    p.init_qp_minus26 = static_cast<int8_t>(r.SeRange(-74, 25));
    p.flags.constrained_intra_pred_flag = r.U(1);
    p.flags.transform_skip_enabled_flag = r.U(1);
    p.flags.cu_qp_delta_enabled_flag = r.U(1);
    if (p.flags.cu_qp_delta_enabled_flag) {
        p.diff_cu_qp_delta_depth = static_cast<uint8_t>(r.UeMax(3));
    }
    p.pps_cb_qp_offset = static_cast<int8_t>(r.SeRange(-12, 12));
    p.pps_cr_qp_offset = static_cast<int8_t>(r.SeRange(-12, 12));
    p.flags.pps_slice_chroma_qp_offsets_present_flag = r.U(1);
    p.flags.weighted_pred_flag = r.U(1);
    p.flags.weighted_bipred_flag = r.U(1);
    p.flags.transquant_bypass_enabled_flag = r.U(1);
    p.flags.tiles_enabled_flag = r.U(1);
    p.flags.entropy_coding_sync_enabled_flag = r.U(1);
    if (!r.Ok()) {
        return Fail(error, "PPS: cut short or a value out of range");
    }
    if (p.num_extra_slice_header_bits != 0) {
        return Fail(error, "PPS: extra slice header bits are not encoded");
    }
    if (p.flags.weighted_pred_flag || p.flags.weighted_bipred_flag) {
        return Fail(error, "PPS: weighted prediction is not encoded");
    }
    if (p.flags.tiles_enabled_flag) {
        return Fail(error, "PPS: tiles are not encoded");
    }
    if (p.flags.entropy_coding_sync_enabled_flag) {
        return Fail(error, "PPS: wavefront parallel processing is not encoded");
    }
    p.flags.pps_loop_filter_across_slices_enabled_flag = r.U(1);
    p.flags.deblocking_filter_control_present_flag = r.U(1);
    if (p.flags.deblocking_filter_control_present_flag) {
        p.flags.deblocking_filter_override_enabled_flag = r.U(1);
        p.flags.pps_deblocking_filter_disabled_flag = r.U(1);
        if (!p.flags.pps_deblocking_filter_disabled_flag) {
            p.pps_beta_offset_div2 = static_cast<int8_t>(r.SeRange(-6, 6));
            p.pps_tc_offset_div2 = static_cast<int8_t>(r.SeRange(-6, 6));
        }
    }
    p.flags.pps_scaling_list_data_present_flag = r.U(1);
    if (p.flags.pps_scaling_list_data_present_flag) {
        return Fail(error, "PPS: scaling lists are not encoded");
    }
    p.flags.lists_modification_present_flag = r.U(1);
    p.log2_parallel_merge_level_minus2 = static_cast<uint8_t>(r.UeMax(4));
    p.flags.slice_segment_header_extension_present_flag = r.U(1);
    p.flags.pps_extension_present_flag = r.U(1);
    if (p.flags.pps_extension_present_flag) {
        const uint32_t extensions = r.U(8);  // range, multilayer, 3D, screen content, 4 bits
        if (extensions & 0x7f) {
            return Fail(error, "PPS: the multilayer, 3D and screen content extensions are not encoded");
        }
        if (extensions & 0x80) {
            // pps_range_extension() (7.3.2.3.2), whose values are all 0 when it turns no coding tool on.
            uint32_t tools = p.flags.transform_skip_enabled_flag ? r.Ue() : 0;  // log2_max_transform_skip_block_size_minus2
            tools |= r.U(2);  // cross_component_prediction_enabled_flag, chroma_qp_offset_list_enabled_flag
            if (tools == 0) {
                tools |= r.Ue();  // log2_sao_offset_scale_luma
                tools |= r.Ue();  // log2_sao_offset_scale_chroma
            }
            if (tools != 0) {
                return Fail(error, "PPS: the coding tools of the range extension are not encoded");
            }
        }
    }
    if (!r.Ok()) {
        return Fail(error, "PPS: cut short or a value out of range");
    }
    return true;
}

bool VkVaParseH265SliceHeader(const uint8_t* rbsp, size_t size, uint32_t nalUnitType, uint32_t temporalId, const VkVaH265Sps& sps,
                              const VkVaH265Pps& pps, VkVaH265SliceHeader* h, std::string* error) {
    const StdVideoH265SequenceParameterSet& s = sps.std;
    const StdVideoH265PictureParameterSet& p = pps.std;
    Reader r(rbsp, size);
    *h = VkVaH265SliceHeader();
    h->nalUnitType = nalUnitType;
    h->temporalId = temporalId;
    h->firstSliceSegmentInPic = r.F();
    if ((nalUnitType >= kVkVaH265NalBlaWLp) && (nalUnitType <= 23)) {
        h->noOutputOfPriorPics = r.F();
    }
    h->ppsId = r.UeMax(63);
    if (!h->firstSliceSegmentInPic) {
        if (p.flags.dependent_slice_segments_enabled_flag) {
            h->dependentSliceSegment = r.F();
        }
        h->sliceSegmentAddress = r.U(CeilLog2(sps.PicSizeInCtbs()));
    }
    if (!r.Ok()) {
        return Fail(error, "slice segment header: cut short");
    }
    if (h->dependentSliceSegment) {
        return Fail(error, "slice segment header: dependent slice segments are not encoded");
    }
    h->sliceType = r.UeMax(2);
    if (p.flags.output_flag_present_flag) {
        h->picOutput = r.F();
    }
    if (s.flags.separate_colour_plane_flag) {
        r.U(2);  // colour_plane_id
    }
    if (!h->IsIdr()) {
        h->picOrderCntLsb = r.U(s.log2_max_pic_order_cnt_lsb_minus4 + 4u);
        h->shortTermRefPicSetSps = r.F();
        if (!r.Ok()) {
            return Fail(error, "slice segment header: cut short");
        }
        if (!h->shortTermRefPicSetSps) {
            const size_t before = r.Position();
            if (!ParseRps(r, s.num_short_term_ref_pic_sets, s.num_short_term_ref_pic_sets, sps.rps, &h->rps, error)) {
                return false;
            }
            h->rpsBits = static_cast<uint32_t>(r.Position() - before);
        } else {
            if (s.num_short_term_ref_pic_sets == 0) {
                return Fail(error, "slice segment header: selects a reference picture set of an SPS that codes none");
            }
            if (s.num_short_term_ref_pic_sets > 1) {
                h->shortTermRefPicSetIdx = r.U(CeilLog2(s.num_short_term_ref_pic_sets));
            }
            if (h->shortTermRefPicSetIdx >= sps.rps.size()) {
                return Fail(error, "slice segment header: selects a reference picture set the SPS does not code");
            }
            h->rps = sps.rps[h->shortTermRefPicSetIdx];
        }
        if (s.flags.long_term_ref_pics_present_flag) {
            uint32_t numLongTermSps = 0;
            if (s.num_long_term_ref_pics_sps > 0) {
                numLongTermSps = r.UeMax(s.num_long_term_ref_pics_sps);
            }
            const uint32_t numLongTermPics = r.UeMax(STD_VIDEO_H265_MAX_LONG_TERM_PICS);
            if (r.Ok() && (numLongTermSps + numLongTermPics > 0)) {
                return Fail(error, "slice segment header: long-term reference pictures are not encoded");
            }
        }
        if (s.flags.sps_temporal_mvp_enabled_flag) {
            h->sliceTemporalMvpEnabled = r.F();
        }
    }
    if (s.flags.sample_adaptive_offset_enabled_flag) {
        h->saoLuma = r.F();
        const bool chromaArray =
            !s.flags.separate_colour_plane_flag && (s.chroma_format_idc != STD_VIDEO_H265_CHROMA_FORMAT_IDC_MONOCHROME);
        if (chromaArray) {
            h->saoChroma = r.F();
        }
    }
    h->numRefIdxActiveMinus1[0] = p.num_ref_idx_l0_default_active_minus1;
    h->numRefIdxActiveMinus1[1] = p.num_ref_idx_l1_default_active_minus1;
    const bool isB = (h->sliceType == STD_VIDEO_H265_SLICE_TYPE_B);
    const bool isP = (h->sliceType == STD_VIDEO_H265_SLICE_TYPE_P);
    if (isP || isB) {
        h->numRefIdxActiveOverride = r.F();
        if (h->numRefIdxActiveOverride) {
            h->numRefIdxActiveMinus1[0] = r.UeMax(STD_VIDEO_H265_MAX_NUM_LIST_REF - 1);
            if (isB) {
                h->numRefIdxActiveMinus1[1] = r.UeMax(STD_VIDEO_H265_MAX_NUM_LIST_REF - 1);
            }
        }
        const uint32_t numPicTotalCurr = h->NumPicTotalCurr();
        if (p.flags.lists_modification_present_flag && (numPicTotalCurr > 1)) {
            const uint32_t entryBits = CeilLog2(numPicTotalCurr);
            for (uint32_t x = 0; x < (isB ? 2u : 1u); x++) {
                h->modificationFlag[x] = r.F();
                if (h->modificationFlag[x]) {
                    for (uint32_t i = 0; r.Ok() && (i <= h->numRefIdxActiveMinus1[x]); i++) {
                        const uint32_t entry = r.U(entryBits);
                        if (entry >= numPicTotalCurr) {
                            return Fail(error, "slice segment header: a list_entry past NumPicTotalCurr");
                        }
                        h->listEntry[x].push_back(entry);
                    }
                }
            }
        }
        if (isB) {
            h->mvdL1Zero = r.F();
        }
        if (p.flags.cabac_init_present_flag) {
            h->cabacInit = r.F();
        }
        if (h->sliceTemporalMvpEnabled) {
            if (isB) {
                h->collocatedFromL0 = r.F();
            }
            if ((h->collocatedFromL0 && (h->numRefIdxActiveMinus1[0] > 0)) ||
                (!h->collocatedFromL0 && (h->numRefIdxActiveMinus1[1] > 0))) {
                h->collocatedRefIdx = r.UeMax(h->collocatedFromL0 ? h->numRefIdxActiveMinus1[0] : h->numRefIdxActiveMinus1[1]);
            }
        }
        h->fiveMinusMaxNumMergeCand = r.UeMax(4);
    }
    h->sliceQpDelta = r.Se();
    if (p.flags.pps_slice_chroma_qp_offsets_present_flag) {
        h->sliceCbQpOffset = r.SeRange(-12, 12);
        h->sliceCrQpOffset = r.SeRange(-12, 12);
    }
    if (p.flags.deblocking_filter_override_enabled_flag) {
        h->deblockingFilterOverride = r.F();
    }
    h->deblockingFilterDisabled = p.flags.pps_deblocking_filter_disabled_flag;
    h->betaOffsetDiv2 = p.pps_beta_offset_div2;
    h->tcOffsetDiv2 = p.pps_tc_offset_div2;
    if (h->deblockingFilterOverride) {
        h->deblockingFilterDisabled = r.F();
        if (!h->deblockingFilterDisabled) {
            h->betaOffsetDiv2 = r.SeRange(-6, 6);
            h->tcOffsetDiv2 = r.SeRange(-6, 6);
        }
    }
    h->loopFilterAcrossSlices = p.flags.pps_loop_filter_across_slices_enabled_flag;
    if (p.flags.pps_loop_filter_across_slices_enabled_flag && (h->saoLuma || h->saoChroma || !h->deblockingFilterDisabled)) {
        h->loopFilterAcrossSlices = r.F();
    }
    if (p.flags.slice_segment_header_extension_present_flag) {
        const uint32_t length = r.UeMax(256);
        r.Skip(static_cast<size_t>(length) * 8);
    }
    if (!r.Ok()) {
        return Fail(error, "slice segment header: cut short or a value out of range");
    }
    // byte_alignment(): a one bit, then zeros to the byte boundary. A packed header that ends where the
    // syntax elements do, with nothing or only zero padding after them, is complete too.
    if (r.BitsLeft() > 0) {
        if (r.U(1) == 1) {
            while (r.Ok() && (r.Position() % 8 != 0)) {
                if (r.U(1) != 0) {
                    return Fail(error, "slice segment header: byte_alignment() with a one after its first bit");
                }
            }
        } else {
            while (r.Ok() && (r.BitsLeft() > 0)) {
                if (r.U(1) != 0) {
                    return Fail(error, "slice segment header: data after the header that is not byte_alignment()");
                }
            }
        }
    }
    h->bits = r.Position();
    const int64_t qp = int64_t(26) + p.init_qp_minus26 + h->sliceQpDelta;
    const int32_t qpBdOffset = 6 * static_cast<int32_t>(s.bit_depth_luma_minus8);
    if ((qp < -qpBdOffset) || (qp > 51)) {
        return Fail(error, "slice segment header: SliceQpY out of range");
    }
    return true;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
