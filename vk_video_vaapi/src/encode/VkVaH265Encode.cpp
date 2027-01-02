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

#include "VkVaH265Encode.h"
#include "VkVaEncodeCaps.h"
#include "VkVaEncodeValidate.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>

#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

bool Fail(std::string* error, const std::string& reason) {
    *error = reason;
    return false;
}

bool Valid(const VAPictureHEVC& picture) {
    return (picture.picture_id != VA_INVALID_SURFACE) && !(picture.flags & VA_PICTURE_HEVC_INVALID);
}

bool IsBla(uint32_t type) { return (type >= kVkVaH265NalBlaWLp) && (type <= kVkVaH265NalBlaNLp); }

}  // namespace

// ---- The decoder model ----

bool VkVaH265DecoderModel::NoRaslOutputFlag(const VkVaH265SliceHeader& h) const {
    return h.IsIrap() && (h.IsIdr() || IsBla(h.nalUnitType) || m_noRaslOutput);
}

int32_t VkVaH265DecoderModel::OrderCount(const VkVaH265Sps& sps, const VkVaH265SliceHeader& h) const {
    const int32_t maxLsb = static_cast<int32_t>(sps.MaxPocLsb());
    const int32_t lsb = static_cast<int32_t>(h.picOrderCntLsb);
    int32_t msb = 0;
    if (!NoRaslOutputFlag(h)) {
        const int32_t prevLsb = m_prevTid0Poc & (maxLsb - 1);
        const int32_t prevMsb = m_prevTid0Poc - prevLsb;
        if ((lsb < prevLsb) && ((prevLsb - lsb) >= (maxLsb / 2))) {
            msb = prevMsb + maxLsb;
        } else if ((lsb > prevLsb) && ((lsb - prevLsb) > (maxLsb / 2))) {
            msb = prevMsb - maxLsb;
        } else {
            msb = prevMsb;
        }
    }
    return msb + lsb;
}

bool VkVaH265DecoderModel::ApplyRps(const VkVaH265SliceHeader& h, int32_t poc, VkVaH265RefSets* sets,
                                    std::vector<std::string>* notes, std::string* error) {
    *sets = VkVaH265RefSets();
    if (NoRaslOutputFlag(h)) {
        // 8.3.2: an IRAP picture with NoRaslOutputFlag 1 leaves no reference picture.
        m_dpb.clear();
    }
    if (h.IsIdr()) {
        return true;
    }
    const VkVaH265Rps& rps = h.rps;
    std::vector<bool> keep(m_dpb.size(), false);
    auto find = [&](int32_t wanted) -> int {
        for (size_t i = 0; i < m_dpb.size(); i++) {
            if (m_dpb[i].poc == wanted) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    std::vector<int> before, after, foll;
    for (uint32_t i = 0; i < rps.numNegative + rps.numPositive; i++) {
        const bool negative = (i < rps.numNegative);
        const uint32_t k = negative ? i : i - rps.numNegative;
        const int32_t wanted = poc + (negative ? rps.deltaPocS0[k] : rps.deltaPocS1[k]);
        const bool used = negative ? rps.usedS0[k] : rps.usedS1[k];
        const int index = find(wanted);
        if (index < 0) {
            if (used) {
                char reason[128];
                snprintf(reason, sizeof(reason), "the reference picture set names order count %d, which the DPB does not hold",
                         wanted);
                return Fail(error, reason);
            }
            char note[128];
            snprintf(note, sizeof(note), "the reference picture set keeps order count %d, which the DPB does not hold", wanted);
            notes->push_back(note);
            continue;
        }
        if (used && VkVaH265IsSubLayerNonReference(m_dpb[index].nalUnitType)) {
            return Fail(error, "the reference picture set uses a sub-layer non-reference picture");
        }
        keep[index] = true;
        (used ? (negative ? before : after) : foll).push_back(index);
    }
    if (h.IsIrap() && (!before.empty() || !after.empty())) {
        return Fail(error, "an IRAP picture whose reference picture set uses a picture");
    }
    // The pictures the set does not list leave the DPB; the sets follow the survivors' new indices.
    std::vector<int> remap(m_dpb.size(), -1);
    std::vector<VkVaH265DpbPicture> kept;
    for (size_t i = 0; i < m_dpb.size(); i++) {
        if (keep[i]) {
            remap[i] = static_cast<int>(kept.size());
            kept.push_back(m_dpb[i]);
        }
    }
    m_dpb = std::move(kept);
    for (int index : before) {
        sets->stCurrBefore.push_back(static_cast<uint8_t>(remap[index]));
    }
    for (int index : after) {
        sets->stCurrAfter.push_back(static_cast<uint8_t>(remap[index]));
    }
    for (int index : foll) {
        sets->stFoll.push_back(static_cast<uint8_t>(remap[index]));
    }
    return true;
}

bool VkVaH265DecoderModel::Lists(const VkVaH265SliceHeader& h, const VkVaH265RefSets& sets, std::vector<uint8_t> lists[2],
                                 std::string* error) const {
    lists[0].clear();
    lists[1].clear();
    const uint32_t listCount = (h.sliceType == STD_VIDEO_H265_SLICE_TYPE_B)   ? 2
                               : (h.sliceType == STD_VIDEO_H265_SLICE_TYPE_P) ? 1
                                                                              : 0;
    const uint32_t numPicTotalCurr = static_cast<uint32_t>(sets.stCurrBefore.size() + sets.stCurrAfter.size());
    if ((listCount > 0) && (numPicTotalCurr == 0)) {
        return Fail(error, "a P or B slice whose reference picture set uses no picture");
    }
    for (uint32_t x = 0; x < listCount; x++) {
        // 8.3.4: RefPicListTemp0 cycles StCurrBefore then StCurrAfter, RefPicListTemp1 the other way.
        const std::vector<uint8_t>& first = x ? sets.stCurrAfter : sets.stCurrBefore;
        const std::vector<uint8_t>& second = x ? sets.stCurrBefore : sets.stCurrAfter;
        const uint32_t active = h.numRefIdxActiveMinus1[x] + 1;
        const uint32_t tempCount = std::max(active, numPicTotalCurr);
        std::vector<uint8_t> temp;
        while (temp.size() < tempCount) {
            for (size_t i = 0; (i < first.size()) && (temp.size() < tempCount); i++) {
                temp.push_back(first[i]);
            }
            for (size_t i = 0; (i < second.size()) && (temp.size() < tempCount); i++) {
                temp.push_back(second[i]);
            }
        }
        for (uint32_t i = 0; i < active; i++) {
            uint32_t position = i;
            if (h.modificationFlag[x]) {
                if (i >= h.listEntry[x].size()) {
                    return Fail(error, "list modification with fewer entries than the active references");
                }
                position = h.listEntry[x][i];
            }
            if (position >= temp.size()) {
                return Fail(error, "a list_entry past the reference picture set");
            }
            lists[x].push_back(temp[position]);
        }
    }
    return true;
}

void VkVaH265DecoderModel::Finish(const VkVaH265SliceHeader& h, uint32_t key, uint32_t surface, int32_t poc,
                                  StdVideoH265PictureType type) {
    VkVaH265DpbPicture picture;
    picture.key = key;
    picture.surface = surface;
    picture.poc = poc;
    picture.type = type;
    picture.temporalId = h.temporalId;
    picture.nalUnitType = h.nalUnitType;
    m_dpb.push_back(picture);
    if ((h.temporalId == 0) && !VkVaH265IsRasl(h.nalUnitType) && !VkVaH265IsRadl(h.nalUnitType) &&
        !VkVaH265IsSubLayerNonReference(h.nalUnitType)) {
        m_prevTid0Poc = poc;
    }
    m_noRaslOutput = false;
}

bool VkVaH265DecoderModel::ReleaseSurface(uint32_t surface) {
    bool released = false;
    for (VkVaH265DpbPicture& p : m_dpb) {
        if (p.surface == surface) {
            p.surface = VA_INVALID_SURFACE;
            released = true;
        }
    }
    return released;
}

// ---- The translator ----

VkVaH265EncodeTranslator::VkVaH265EncodeTranslator(const VkVaEncodeConfig& config)
    : m_config(config), m_rate(VkVaInitialRate(config)) {}

void VkVaH265EncodeTranslator::Forget(VASurfaceID surface) { m_model.ReleaseSurface(surface); }

namespace {

// The VPS of a client that packs none, from its SPS, with the SPS's sub-layers.
VkVaH265Vps VpsFromSps(const VkVaH265Sps& sps) {
    VkVaH265Vps vps;
    vps.std.vps_video_parameter_set_id = sps.std.sps_video_parameter_set_id;
    vps.std.vps_max_sub_layers_minus1 = sps.std.sps_max_sub_layers_minus1;
    vps.std.flags.vps_temporal_id_nesting_flag = 1;
    vps.std.flags.vps_sub_layer_ordering_info_present_flag = 1;
    vps.ptl = sps.ptl;
    vps.dpbMgr = sps.dpbMgr;
    if (sps.vui.flags.vui_timing_info_present_flag) {
        vps.std.flags.vps_timing_info_present_flag = 1;
        vps.std.vps_num_units_in_tick = sps.vui.vui_num_units_in_tick;
        vps.std.vps_time_scale = sps.vui.vui_time_scale;
    }
    return vps;
}

// A VA-built SPS of a coded sequence of the given temporal sub-layers: sps_max_sub_layers_minus1, and each
// sub-layer with the DPB size and reordering of the highest, as sps_sub_layer_ordering_info_present_flag
// codes them (7.4.3.2.1: non-decreasing with the sub-layer). Nesting stays on: a picture predicts from
// no picture of a higher sub-layer.
void SetSubLayers(uint32_t count, VkVaH265Sps* sps) {
    sps->std.sps_max_sub_layers_minus1 = static_cast<uint8_t>(count - 1);
    for (uint32_t i = 1; i < count; i++) {
        sps->dpbMgr.max_dec_pic_buffering_minus1[i] = sps->dpbMgr.max_dec_pic_buffering_minus1[0];
        sps->dpbMgr.max_num_reorder_pics[i] = sps->dpbMgr.max_num_reorder_pics[0];
        sps->dpbMgr.max_latency_increase_plus1[i] = sps->dpbMgr.max_latency_increase_plus1[0];
    }
}

// The block sizes the implementation codes an SPS with (log2). An implementation codes the CTB sizes and
// the transform blocks its capabilities list (VkVideoEncodeH265CapabilitiesKHR ctbSizes and
// transformBlockSizes; bit 0 is 16x16 and 4x4), and the driver writes the implementation's SPS in the
// stream, so an SPS of other sizes is coded with listed ones, as RADV does with every SPS: the CTB the
// largest listed size not above the client's, else the smallest listed; the transform bounds within the
// smallest and largest listed sizes and the CTB. The coding blocks stay. 0 masks keep every size.
struct H265BlockSizes {
    uint32_t ctbLog2 = 0;
    uint32_t minCbLog2 = 0;
    uint32_t minTbLog2 = 0;
    uint32_t maxTbLog2 = 0;

    bool operator!=(const H265BlockSizes& o) const {
        return (ctbLog2 != o.ctbLog2) || (minCbLog2 != o.minCbLog2) || (minTbLog2 != o.minTbLog2) || (maxTbLog2 != o.maxTbLog2);
    }
    std::string Text() const {
        const auto size = [](uint32_t log2) { return std::to_string(1u << log2) + "x" + std::to_string(1u << log2); };
        return size(ctbLog2) + " CTBs, " + size(minTbLog2) + " to " + size(maxTbLog2) + " transform blocks";
    }
};

H265BlockSizes ClientBlockSizes(const VkVaH265Sps& sps) {
    H265BlockSizes b;
    b.ctbLog2 = sps.CtbLog2();
    b.minCbLog2 = sps.std.log2_min_luma_coding_block_size_minus3 + 3u;
    b.minTbLog2 = sps.std.log2_min_luma_transform_block_size_minus2 + 2u;
    b.maxTbLog2 = b.minTbLog2 + sps.std.log2_diff_max_min_luma_transform_block_size;
    return b;
}

// The implementation's sizes for the client's, or false, with the reason, where no listed size keeps the
// syntax's order (7.4.3.2.1): MinTb < MinCb <= Ctb, MinTb <= MaxTb <= Min(Ctb, 32x32).
bool ImplementationBlockSizes(const H265BlockSizes& client, const VkVaEncodeConfig& config, H265BlockSizes* out,
                              std::string* reason) {
    *out = client;
    const auto listed = [](uint32_t mask, uint32_t smallestLog2, uint32_t log2) {
        return (log2 >= smallestLog2) && (log2 < smallestLog2 + 8) && ((mask >> (log2 - smallestLog2)) & 1u);
    };
    const uint32_t ctbs = config.h265CtbSizes;
    if ((ctbs != 0) && !listed(ctbs, 4, client.ctbLog2)) {
        uint32_t below = 0;
        uint32_t smallest = 0;
        for (uint32_t log2 = 4; log2 <= 6; log2++) {
            if (listed(ctbs, 4, log2)) {
                below = (log2 <= client.ctbLog2) ? log2 : below;
                smallest = (smallest == 0) ? log2 : smallest;
            }
        }
        out->ctbLog2 = (below != 0) ? below : smallest;
    }
    const uint32_t tbs = config.h265TransformBlockSizes;
    if (tbs != 0) {
        uint32_t smallest = 0;
        uint32_t largest = 0;
        for (uint32_t log2 = 2; log2 <= 5; log2++) {
            if (listed(tbs, 2, log2)) {
                smallest = (smallest == 0) ? log2 : smallest;
                largest = log2;
            }
        }
        out->minTbLog2 = std::clamp(client.minTbLog2, smallest, largest);
        out->maxTbLog2 = std::clamp(client.maxTbLog2, smallest, largest);
    }
    out->maxTbLog2 = std::min(out->maxTbLog2, out->ctbLog2);
    if ((out->minCbLog2 > out->ctbLog2) || (out->minTbLog2 >= out->minCbLog2) || (out->minTbLog2 > out->maxTbLog2)) {
        *reason = "the SPS's " + client.Text() + " have no equivalent among the sizes the device codes (" + out->Text() + " with " +
                  std::to_string(1u << out->minCbLog2) + "x" + std::to_string(1u << out->minCbLog2) + " coding blocks)";
        return false;
    }
    return true;
}

// A slice segment address in the client's CTBs as one in the implementation's: the same sample position, which must
// fall on a CTB of the implementation's size; false otherwise.
bool ConvertSliceAddress(uint32_t width, uint32_t clientCtbLog2, uint32_t ctbLog2, uint32_t* address) {
    const uint32_t clientWidth = (width + (1u << clientCtbLog2) - 1) >> clientCtbLog2;
    const uint32_t widthCtbs = (width + (1u << ctbLog2) - 1) >> ctbLog2;
    const uint32_t x = (*address % clientWidth) << clientCtbLog2;
    const uint32_t y = (*address / clientWidth) << clientCtbLog2;
    const uint32_t mask = (1u << ctbLog2) - 1;
    if ((x & mask) || (y & mask)) {
        return false;
    }
    *address = (y >> ctbLog2) * widthCtbs + (x >> ctbLog2);
    return true;
}

// The SPS of a client that packs none: VA's sequence parameters (7.4.3.2). VA has no field for the
// order count length, the DPB size or the conformance window: the order count gets 12 bits, the DPB
// its largest size, and the picture its full size.
VkVaH265Sps SpsFromVa(const VAEncSequenceParameterBufferHEVC& seq) {
    VkVaH265Sps sps;
    StdVideoH265SequenceParameterSet& s = sps.std;
    sps.ptl.std.general_profile_idc = static_cast<StdVideoH265ProfileIdc>(seq.general_profile_idc);
    sps.ptl.std.flags.general_tier_flag = seq.general_tier_flag ? 1 : 0;
    sps.ptl.std.flags.general_progressive_source_flag = 1;
    sps.ptl.std.flags.general_frame_only_constraint_flag = 1;
    sps.ptl.levelIdc = seq.general_level_idc;
    VkVaH265LevelOf(seq.general_level_idc, &sps.ptl.std.general_level_idc);
    s.flags.sps_temporal_id_nesting_flag = 1;
    s.chroma_format_idc = static_cast<StdVideoH265ChromaFormatIdc>(seq.seq_fields.bits.chroma_format_idc);
    s.flags.separate_colour_plane_flag = seq.seq_fields.bits.separate_colour_plane_flag;
    s.pic_width_in_luma_samples = seq.pic_width_in_luma_samples;
    s.pic_height_in_luma_samples = seq.pic_height_in_luma_samples;
    s.bit_depth_luma_minus8 = static_cast<uint8_t>(seq.seq_fields.bits.bit_depth_luma_minus8);
    s.bit_depth_chroma_minus8 = static_cast<uint8_t>(seq.seq_fields.bits.bit_depth_chroma_minus8);
    s.log2_max_pic_order_cnt_lsb_minus4 = 8;
    s.flags.sps_sub_layer_ordering_info_present_flag = 1;
    sps.dpbMgr.max_dec_pic_buffering_minus1[0] = STD_VIDEO_H265_MAX_DPB_SIZE - 1;
    sps.dpbMgr.max_num_reorder_pics[0] = static_cast<uint8_t>((seq.ip_period > 1) ? seq.ip_period - 1 : 0);
    s.log2_min_luma_coding_block_size_minus3 = seq.log2_min_luma_coding_block_size_minus3;
    s.log2_diff_max_min_luma_coding_block_size = seq.log2_diff_max_min_luma_coding_block_size;
    s.log2_min_luma_transform_block_size_minus2 = seq.log2_min_transform_block_size_minus2;
    s.log2_diff_max_min_luma_transform_block_size = seq.log2_diff_max_min_transform_block_size;
    s.max_transform_hierarchy_depth_inter = seq.max_transform_hierarchy_depth_inter;
    s.max_transform_hierarchy_depth_intra = seq.max_transform_hierarchy_depth_intra;
    s.flags.scaling_list_enabled_flag = seq.seq_fields.bits.scaling_list_enabled_flag;
    s.flags.amp_enabled_flag = seq.seq_fields.bits.amp_enabled_flag;
    s.flags.sample_adaptive_offset_enabled_flag = seq.seq_fields.bits.sample_adaptive_offset_enabled_flag;
    s.flags.pcm_enabled_flag = seq.seq_fields.bits.pcm_enabled_flag;
    s.flags.sps_temporal_mvp_enabled_flag = seq.seq_fields.bits.sps_temporal_mvp_enabled_flag;
    s.flags.strong_intra_smoothing_enabled_flag = seq.seq_fields.bits.strong_intra_smoothing_enabled_flag;
    s.flags.vui_parameters_present_flag = seq.vui_parameters_present_flag ? 1 : 0;
    StdVideoH265SequenceParameterSetVui& vui = sps.vui;
    vui.video_format = 5;
    vui.colour_primaries = 2;
    vui.transfer_characteristics = 2;
    vui.matrix_coeffs = 2;
    vui.max_bytes_per_pic_denom = 2;
    vui.max_bits_per_min_cu_denom = 1;
    vui.log2_max_mv_length_horizontal = 15;
    vui.log2_max_mv_length_vertical = 15;
    vui.flags.motion_vectors_over_pic_boundaries_flag = 1;
    if (seq.vui_parameters_present_flag) {
        vui.flags.aspect_ratio_info_present_flag = seq.vui_fields.bits.aspect_ratio_info_present_flag;
        vui.aspect_ratio_idc = static_cast<StdVideoH265AspectRatioIdc>(seq.aspect_ratio_idc);
        vui.sar_width = static_cast<uint16_t>(seq.sar_width);
        vui.sar_height = static_cast<uint16_t>(seq.sar_height);
        vui.flags.neutral_chroma_indication_flag = seq.vui_fields.bits.neutral_chroma_indication_flag;
        vui.flags.field_seq_flag = seq.vui_fields.bits.field_seq_flag;
        vui.flags.vui_timing_info_present_flag = seq.vui_fields.bits.vui_timing_info_present_flag;
        vui.vui_num_units_in_tick = seq.vui_num_units_in_tick;
        vui.vui_time_scale = seq.vui_time_scale;
        vui.flags.bitstream_restriction_flag = seq.vui_fields.bits.bitstream_restriction_flag;
        if (vui.flags.bitstream_restriction_flag) {
            vui.flags.tiles_fixed_structure_flag = seq.vui_fields.bits.tiles_fixed_structure_flag;
            vui.flags.motion_vectors_over_pic_boundaries_flag = seq.vui_fields.bits.motion_vectors_over_pic_boundaries_flag;
            vui.flags.restricted_ref_pic_lists_flag = seq.vui_fields.bits.restricted_ref_pic_lists_flag;
            vui.min_spatial_segmentation_idc = seq.min_spatial_segmentation_idc;
            vui.max_bytes_per_pic_denom = seq.max_bytes_per_pic_denom;
            vui.max_bits_per_min_cu_denom = seq.max_bits_per_min_cu_denom;
            vui.log2_max_mv_length_horizontal = static_cast<uint8_t>(seq.vui_fields.bits.log2_max_mv_length_horizontal);
            vui.log2_max_mv_length_vertical = static_cast<uint8_t>(seq.vui_fields.bits.log2_max_mv_length_vertical);
        }
    }
    return sps;
}

// The PPS of a client that packs none: VA's picture parameters. VA has no fields for the PPS flags
// that let slice segment headers carry chroma QP offsets, cabac_init_flag and deblocking overrides.
// With the picture's slices given, each flag is set only where a slice uses it, so a picture whose
// slices keep the defaults codes none of those slice syntax elements. Without them (the client packs
// its slice segment headers against a PPS it does not see), every flag is set so that any packed
// header parses.
VkVaH265Pps PpsFromVa(const VAEncPictureParameterBufferHEVC& pic, uint32_t spsId,
                      const std::vector<VAEncSliceParameterBufferHEVC>* slices) {
    VkVaH265Pps pps;
    StdVideoH265PictureParameterSet& p = pps.std;
    p.pps_pic_parameter_set_id = pic.slice_pic_parameter_set_id;
    p.pps_seq_parameter_set_id = static_cast<uint8_t>(spsId);
    p.num_ref_idx_l0_default_active_minus1 = pic.num_ref_idx_l0_default_active_minus1;
    p.num_ref_idx_l1_default_active_minus1 = pic.num_ref_idx_l1_default_active_minus1;
    p.init_qp_minus26 = static_cast<int8_t>(static_cast<int32_t>(pic.pic_init_qp) - 26);
    p.diff_cu_qp_delta_depth = pic.diff_cu_qp_delta_depth;
    p.pps_cb_qp_offset = pic.pps_cb_qp_offset;
    p.pps_cr_qp_offset = pic.pps_cr_qp_offset;
    p.log2_parallel_merge_level_minus2 = pic.log2_parallel_merge_level_minus2;
    p.flags.dependent_slice_segments_enabled_flag = pic.pic_fields.bits.dependent_slice_segments_enabled_flag;
    p.flags.sign_data_hiding_enabled_flag = pic.pic_fields.bits.sign_data_hiding_enabled_flag;
    p.flags.constrained_intra_pred_flag = pic.pic_fields.bits.constrained_intra_pred_flag;
    p.flags.transform_skip_enabled_flag = pic.pic_fields.bits.transform_skip_enabled_flag;
    p.flags.cu_qp_delta_enabled_flag = pic.pic_fields.bits.cu_qp_delta_enabled_flag;
    p.flags.weighted_pred_flag = pic.pic_fields.bits.weighted_pred_flag;
    p.flags.weighted_bipred_flag = pic.pic_fields.bits.weighted_bipred_flag;
    p.flags.transquant_bypass_enabled_flag = pic.pic_fields.bits.transquant_bypass_enabled_flag;
    p.flags.tiles_enabled_flag = pic.pic_fields.bits.tiles_enabled_flag;
    p.flags.entropy_coding_sync_enabled_flag = pic.pic_fields.bits.entropy_coding_sync_enabled_flag;
    p.flags.loop_filter_across_tiles_enabled_flag = pic.pic_fields.bits.loop_filter_across_tiles_enabled_flag;
    p.flags.pps_loop_filter_across_slices_enabled_flag = pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag;
    p.flags.pps_scaling_list_data_present_flag = pic.pic_fields.bits.scaling_list_data_present_flag;
    bool chromaOffsets = (slices == nullptr);
    bool cabacInit = (slices == nullptr);
    bool deblocking = (slices == nullptr);
    for (size_t i = 0; (slices != nullptr) && (i < slices->size()); i++) {
        const VAEncSliceParameterBufferHEVC& s = (*slices)[i];
        chromaOffsets = chromaOffsets || (s.slice_cb_qp_offset != 0) || (s.slice_cr_qp_offset != 0);
        cabacInit = cabacInit || (s.slice_fields.bits.cabac_init_flag != 0);
        // The PPS's deblocking defaults are enabled with zero offsets (7.4.3.3.1).
        deblocking = deblocking || (s.slice_fields.bits.slice_deblocking_filter_disabled_flag != 0) ||
                     (s.slice_beta_offset_div2 != 0) || (s.slice_tc_offset_div2 != 0);
    }
    p.flags.deblocking_filter_control_present_flag = deblocking ? 1 : 0;
    p.flags.deblocking_filter_override_enabled_flag = deblocking ? 1 : 0;
    p.flags.pps_slice_chroma_qp_offsets_present_flag = chromaOffsets ? 1 : 0;
    p.flags.cabac_init_present_flag = cabacInit ? 1 : 0;
    return pps;
}

// The slice segment header of a client that packs none: VA's slice parameters, with the reference
// picture set VA's references imply: every picture reference_frames lists stays a reference, those
// the slices' lists name are used, by order count before or after the picture.
VkVaH265SliceHeader SliceFromVa(const VAEncSliceParameterBufferHEVC& slice, const VAEncPictureParameterBufferHEVC& pic,
                                const std::vector<VAEncSliceParameterBufferHEVC>& slices, const VkVaH265Sps& sps,
                                const VkVaH265Pps& pps, bool first) {
    VkVaH265SliceHeader h;
    h.nalUnitType = pic.nal_unit_type;
    h.firstSliceSegmentInPic = first;
    h.noOutputOfPriorPics = pic.pic_fields.bits.no_output_of_prior_pics_flag;
    h.ppsId = slice.slice_pic_parameter_set_id;
    h.sliceSegmentAddress = slice.slice_segment_address;
    h.sliceType = slice.slice_type;
    const int32_t poc = pic.decoded_curr_pic.pic_order_cnt;
    h.picOrderCntLsb = static_cast<uint32_t>(poc) & (sps.MaxPocLsb() - 1);
    std::vector<std::pair<int32_t, bool>> negative;
    std::vector<std::pair<int32_t, bool>> positive;
    for (const VAPictureHEVC& ref : pic.reference_frames) {
        if (!Valid(ref)) {
            continue;
        }
        bool used = false;
        for (const VAEncSliceParameterBufferHEVC& s : slices) {
            for (uint32_t i = 0; i <= s.num_ref_idx_l0_active_minus1 && i < 15; i++) {
                used = used || (Valid(s.ref_pic_list0[i]) && (s.ref_pic_list0[i].picture_id == ref.picture_id));
            }
            for (uint32_t i = 0; (s.slice_type == STD_VIDEO_H265_SLICE_TYPE_B) && i <= s.num_ref_idx_l1_active_minus1 && i < 15;
                 i++) {
                used = used || (Valid(s.ref_pic_list1[i]) && (s.ref_pic_list1[i].picture_id == ref.picture_id));
            }
        }
        // The caller refused a reference farther than a reference picture set codes (2^15), so the
        // difference fits 32 bits.
        const int32_t delta = static_cast<int32_t>(static_cast<int64_t>(ref.pic_order_cnt) - poc);
        if (delta < 0) {
            negative.push_back({delta, used});
        } else if (delta > 0) {
            positive.push_back({delta, used});
        }
    }
    std::sort(negative.begin(), negative.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::sort(positive.begin(), positive.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    VkVaH265Rps& rps = h.rps;
    rps.numNegative = static_cast<uint32_t>(std::min<size_t>(negative.size(), STD_VIDEO_H265_MAX_DPB_SIZE - 1));
    rps.numPositive = static_cast<uint32_t>(std::min<size_t>(positive.size(), STD_VIDEO_H265_MAX_DPB_SIZE - 1 - rps.numNegative));
    for (uint32_t i = 0; i < rps.numNegative; i++) {
        rps.deltaPocS0[i] = negative[i].first;
        rps.usedS0[i] = negative[i].second;
    }
    for (uint32_t i = 0; i < rps.numPositive; i++) {
        rps.deltaPocS1[i] = positive[i].first;
        rps.usedS1[i] = positive[i].second;
    }
    rps.coded = rps.Explicit();
    h.sliceTemporalMvpEnabled = slice.slice_fields.bits.slice_temporal_mvp_enabled_flag;
    h.saoLuma = slice.slice_fields.bits.slice_sao_luma_flag;
    h.saoChroma = slice.slice_fields.bits.slice_sao_chroma_flag;
    h.numRefIdxActiveOverride = slice.slice_fields.bits.num_ref_idx_active_override_flag;
    h.numRefIdxActiveMinus1[0] = slice.num_ref_idx_l0_active_minus1;
    h.numRefIdxActiveMinus1[1] = slice.num_ref_idx_l1_active_minus1;
    h.mvdL1Zero = slice.slice_fields.bits.mvd_l1_zero_flag;
    h.cabacInit = slice.slice_fields.bits.cabac_init_flag;
    h.collocatedFromL0 = slice.slice_fields.bits.collocated_from_l0_flag;
    h.collocatedRefIdx = pic.collocated_ref_pic_index;
    h.fiveMinusMaxNumMergeCand =
        (slice.max_num_merge_cand >= 1 && slice.max_num_merge_cand <= 5) ? 5u - slice.max_num_merge_cand : 0u;
    h.sliceQpDelta = slice.slice_qp_delta;
    h.sliceCbQpOffset = slice.slice_cb_qp_offset;
    h.sliceCrQpOffset = slice.slice_cr_qp_offset;
    h.deblockingFilterDisabled = (slice.slice_fields.bits.slice_deblocking_filter_disabled_flag != 0);
    h.deblockingFilterOverride = (pps.std.flags.deblocking_filter_override_enabled_flag != 0);
    h.betaOffsetDiv2 = slice.slice_beta_offset_div2;
    h.tcOffsetDiv2 = slice.slice_tc_offset_div2;
    h.loopFilterAcrossSlices = slice.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag;
    return h;
}

StdVideoH265PictureType PictureTypeOf(const std::vector<VkVaH265SliceHeader>& headers) {
    if (headers.front().IsIdr()) {
        return STD_VIDEO_H265_PICTURE_TYPE_IDR;
    }
    bool p = false;
    bool b = false;
    for (const VkVaH265SliceHeader& h : headers) {
        p = p || (h.sliceType == STD_VIDEO_H265_SLICE_TYPE_P);
        b = b || (h.sliceType == STD_VIDEO_H265_SLICE_TYPE_B);
    }
    return b ? STD_VIDEO_H265_PICTURE_TYPE_B : p ? STD_VIDEO_H265_PICTURE_TYPE_P : STD_VIDEO_H265_PICTURE_TYPE_I;
}

void CopyHrd(const VkVaH265Hrd& from, enc::EncodeHrdH265* to) {
    to->hrd = from.std;
    to->hrd.pSubLayerHrdParametersNal = nullptr;
    to->hrd.pSubLayerHrdParametersVcl = nullptr;
    to->nal = from.nal;
    to->vcl = from.vcl;
}

bool SameReferenceLists(const VkVaH265SliceHeader& a, const VkVaH265SliceHeader& b) {
    for (uint32_t x = 0; x < 2; x++) {
        if ((a.numRefIdxActiveMinus1[x] != b.numRefIdxActiveMinus1[x]) || (a.modificationFlag[x] != b.modificationFlag[x]) ||
            (a.listEntry[x] != b.listEntry[x])) {
            return false;
        }
    }
    return true;
}

bool SameRps(const VkVaH265Rps& a, const VkVaH265Rps& b) {
    if ((a.numNegative != b.numNegative) || (a.numPositive != b.numPositive)) {
        return false;
    }
    for (uint32_t i = 0; i < a.numNegative; i++) {
        if ((a.deltaPocS0[i] != b.deltaPocS0[i]) || (a.usedS0[i] != b.usedS0[i])) {
            return false;
        }
    }
    for (uint32_t i = 0; i < a.numPositive; i++) {
        if ((a.deltaPocS1[i] != b.deltaPocS1[i]) || (a.usedS1[i] != b.usedS1[i])) {
            return false;
        }
    }
    return true;
}

}  // namespace

VAStatus VkVaH265EncodeTranslator::Translate(const VkVaEncodeInput& input, enc::EncodePacket* packet, std::string* error) {
    m_notes.clear();
    auto refuse = [error](const std::string& reason) {
        *error = reason;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    };

    // The parameter buffers, in call order.
    VAEncSequenceParameterBufferHEVC sequence = m_sequence;
    bool haveSequence = m_haveSequence;
    VAEncPictureParameterBufferHEVC picture = {};
    bool havePicture = false;
    std::vector<VAEncSliceParameterBufferHEVC> vaSlices;
    std::vector<const VkVaEncodeBuffer*> misc;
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
                    VAEncSliceParameterBufferHEVC slice = {};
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
    VkVaEncodeRate rate = m_rate;
    bool resetRequested = false;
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

    // The packed units: parameter sets update copies of the tables, slice segment headers are read
    // with them.
    std::vector<VkVaPackedUnit> units;
    if (!VkVaCollectPackedUnits(input, VkVaUnitSyntax::H265, &units, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    std::map<uint32_t, VkVaH265Vps> vpsTable = m_vps;
    std::map<uint32_t, VkVaH265Sps> spsTable = m_sps;
    std::map<uint32_t, VkVaH265Pps> ppsTable = m_pps;
    std::vector<size_t> sliceUnits;
    bool endOfSequence = false;
    for (size_t i = 0; i < units.size(); i++) {
        const VkVaPackedUnit& unit = units[i];
        const uint8_t* header = unit.bytes.data() + unit.headerOffset;
        if (((header[0] & 1u) != 0) || ((header[1] >> 3) != 0)) {
            return refuse("a packed NAL unit of a layer other than the base layer");
        }
        if (VkVaH265IsVcl(unit.nalUnitType)) {
            if (unit.temporalId >= m_config.maxTemporalLayers) {
                return refuse("a slice segment of temporal sub-layer " + std::to_string(unit.temporalId) + ": the device codes " +
                              std::to_string(m_config.maxTemporalLayers));
            }
            sliceUnits.push_back(i);
            continue;
        }
        const std::vector<uint8_t> rbsp = VkVaUnitRbsp(unit, 2);
        if (unit.nalUnitType == kVkVaH265NalVps) {
            VkVaH265Vps vps;
            if (!VkVaParseH265Vps(rbsp.data(), rbsp.size(), &vps, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            vps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, rbsp.data(), rbsp.size());
            vpsTable[vps.std.vps_video_parameter_set_id] = std::move(vps);
        } else if (unit.nalUnitType == kVkVaH265NalSps) {
            VkVaH265Sps sps;
            if (!VkVaParseH265Sps(rbsp.data(), rbsp.size(), &sps, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            sps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, rbsp.data(), rbsp.size());
            spsTable[sps.std.sps_seq_parameter_set_id] = std::move(sps);
        } else if (unit.nalUnitType == kVkVaH265NalPps) {
            VkVaH265Pps pps;
            if (!VkVaParseH265Pps(rbsp.data(), rbsp.size(), &pps, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            pps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, rbsp.data(), rbsp.size());
            ppsTable[pps.std.pps_pic_parameter_set_id] = pps;
        } else if ((unit.nalUnitType == kVkVaH265NalEndOfSequence) && !sliceUnits.empty()) {
            endOfSequence = true;
        }
    }
    const bool idr = picture.pic_fields.bits.idr_pic_flag != 0;
    // A client that packs no parameter sets gets them from VA's buffers: the VPS and SPS at each IDR,
    // the PPS with every picture. A client that packs an SPS but no PPS gets VA's PPS.
    if (!(m_config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE)) {
        if (idr) {
            if (!haveSequence) {
                return refuse("an IDR picture without sequence parameters, and no packed SPS");
            }
            VkVaH265Sps sps = SpsFromVa(sequence);
            SetSubLayers(layers.count, &sps);
            // The sizes the slice segment header parser and the packet check compute with (7.4.3.2): VA's fields hold
            // up to 255 where the syntax allows 3, and a CTB is 16 to 64 samples.
            if ((sps.std.log2_min_luma_coding_block_size_minus3 > 3) || (sps.std.log2_diff_max_min_luma_coding_block_size > 3) ||
                (sps.std.log2_min_luma_transform_block_size_minus2 > 3) ||
                (sps.std.log2_diff_max_min_luma_transform_block_size > 3) || (sps.CtbLog2() < 4) || (sps.CtbLog2() > 6) ||
                (sps.std.pic_width_in_luma_samples == 0) || (sps.std.pic_height_in_luma_samples == 0)) {
                return refuse("sequence parameters: a block size or the picture size out of its range");
            }
            sps.sourceHash = VkVaEncodeHash(VkVaEncodeHash(kVkVaEncodeHashSeed, &sequence, sizeof(sequence)), &layers.count,
                                            sizeof(layers.count));
            VkVaH265Vps vps = VpsFromSps(sps);
            vps.sourceHash = sps.sourceHash;
            spsTable[sps.std.sps_seq_parameter_set_id] = std::move(sps);
            vpsTable[vps.std.vps_video_parameter_set_id] = std::move(vps);
        }
        VkVaH265Pps pps = PpsFromVa(picture, 0, sliceUnits.empty() ? &vaSlices : nullptr);
        VAEncPictureParameterBufferHEVC ppsFields = picture;
        memset(&ppsFields.decoded_curr_pic, 0, sizeof(ppsFields.decoded_curr_pic));
        memset(ppsFields.reference_frames, 0, sizeof(ppsFields.reference_frames));
        ppsFields.coded_buf = 0;
        ppsFields.last_picture = 0;
        ppsFields.nal_unit_type = 0;
        ppsFields.collocated_ref_pic_index = 0;
        ppsFields.pic_fields.bits.idr_pic_flag = 0;
        ppsFields.pic_fields.bits.coding_type = 0;
        ppsFields.pic_fields.bits.reference_pic_flag = 0;
        ppsFields.pic_fields.bits.no_output_of_prior_pics_flag = 0;
        // The flags the slices decide, with VA's fields: a picture that changes them changes the PPS.
        const uint8_t sliceFlags = static_cast<uint8_t>(pps.std.flags.deblocking_filter_control_present_flag |
                                                        (pps.std.flags.pps_slice_chroma_qp_offsets_present_flag << 1) |
                                                        (pps.std.flags.cabac_init_present_flag << 2));
        pps.sourceHash = VkVaEncodeHash(VkVaEncodeHash(kVkVaEncodeHashSeed, &ppsFields, sizeof(ppsFields)), &sliceFlags, 1);
        ppsTable[picture.slice_pic_parameter_set_id] = pps;
    } else if (ppsTable.find(picture.slice_pic_parameter_set_id) == ppsTable.end()) {
        // Made once and kept for later pictures, whose slices it cannot see: every slice flag set.
        VkVaH265Pps pps = PpsFromVa(picture, 0, nullptr);
        pps.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, &pps.std, sizeof(pps.std) - 2 * sizeof(void*));
        ppsTable[picture.slice_pic_parameter_set_id] = pps;
        m_notes.push_back("no packed PPS: the PPS comes from the picture parameters");
    }

    // Either branch above leaves the picture's PPS in the table.
    const VkVaH265Pps& pps = ppsTable.at(picture.slice_pic_parameter_set_id);
    const auto spsIt = spsTable.find(pps.std.pps_seq_parameter_set_id);
    if (spsIt == spsTable.end()) {
        return refuse("the PPS's SPS was never given");
    }
    const VkVaH265Sps& sps = spsIt->second;
    // The block sizes the implementation codes the SPS with (ImplementationBlockSizes).
    const H265BlockSizes clientSizes = ClientBlockSizes(sps);
    H265BlockSizes sizes;
    std::string sizesError;
    if (!ImplementationBlockSizes(clientSizes, m_config, &sizes, &sizesError)) {
        return refuse(sizesError);
    }
    auto vpsIt = vpsTable.find(sps.std.sps_video_parameter_set_id);
    if (vpsIt == vpsTable.end()) {
        VkVaH265Vps vps = VpsFromSps(sps);
        vps.sourceHash = sps.sourceHash;
        vpsIt = vpsTable.emplace(sps.std.sps_video_parameter_set_id, std::move(vps)).first;
        m_notes.push_back("no VPS: the VPS comes from the SPS");
    }
    const VkVaH265Vps& vps = vpsIt->second;
    if ((m_config.width != 0) &&
        ((sps.std.pic_width_in_luma_samples > m_config.width) || (sps.std.pic_height_in_luma_samples > m_config.height))) {
        m_notes.push_back("the SPS's picture is larger than the context");
    }
    const VkVaVideoFormat* const video = VkVaFindVideoFormat(m_config.rtFormat);
    // The stream gets the configuration's profile, whatever the client's sets name: GStreamer's vah265enc names Main for
    // the 10-bit samples of a Main 10 configuration (releases up to 1.28).
    VkVaEncodeProfile coded;
    if ((video == nullptr) || !VkVaEncodeProfileOf(m_config.profile, m_config.entrypoint, m_config.rtFormat, &coded) ||
        !VkVaIsSpsFormat(*video, sps.std.chroma_format_idc, sps.std.bit_depth_luma_minus8, sps.std.bit_depth_chroma_minus8)) {
        return refuse("the SPS's chroma format or bit depth is not the configuration's");
    }
    if (sps.std.flags.separate_colour_plane_flag) {
        return refuse("separate colour planes are not encoded");
    }

    // The slice segment headers: the client's packed ones, else VA's slice parameters.
    std::vector<VkVaH265SliceHeader> headers;
    if (!sliceUnits.empty()) {
        if (sliceUnits.size() != vaSlices.size()) {
            return refuse("the packed slice segment headers and the slice parameters differ in number");
        }
        for (size_t index : sliceUnits) {
            const VkVaPackedUnit& unit = units[index];
            const std::vector<uint8_t> rbsp = VkVaUnitRbsp(unit, 2);
            VkVaH265SliceHeader header;
            if (!VkVaParseH265SliceHeader(rbsp.data(), rbsp.size(), unit.nalUnitType, unit.temporalId, sps, pps, &header, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            headers.push_back(std::move(header));
        }
    } else {
        if (pps.std.flags.weighted_pred_flag || pps.std.flags.weighted_bipred_flag) {
            return refuse("weighted prediction is not encoded");
        }
        if (pps.std.flags.tiles_enabled_flag || pps.std.flags.entropy_coding_sync_enabled_flag) {
            return refuse("tiles and wavefront parallel processing are not encoded");
        }
        // 7.4.8: a reference picture set codes order count differences of at most 2^15.
        for (const VAPictureHEVC& ref : picture.reference_frames) {
            const int64_t distance = static_cast<int64_t>(ref.pic_order_cnt) - picture.decoded_curr_pic.pic_order_cnt;
            if (Valid(ref) && ((distance > 32768) || (distance < -32768))) {
                return refuse("a reference picture's order count is farther from the picture's than a reference picture set codes");
            }
        }
        for (size_t i = 0; i < vaSlices.size(); i++) {
            headers.push_back(SliceFromVa(vaSlices[i], picture, vaSlices, sps, pps, i == 0));
            headers.back().temporalId = layers.LayerOf(sinceIdr);
            if (vaSlices[i].slice_fields.bits.dependent_slice_segment_flag) {
                return refuse("dependent slice segments are not encoded");
            }
        }
        m_notes.push_back("no packed slice header: the reference picture set comes from reference_frames and the slice lists");
    }
    const VkVaH265SliceHeader& first = headers.front();
    if (!first.firstSliceSegmentInPic) {
        return refuse("the picture's first slice segment is not first_slice_segment_in_pic");
    }
    for (size_t i = 1; i < headers.size(); i++) {
        const VkVaH265SliceHeader& h = headers[i];
        if (h.firstSliceSegmentInPic || (h.nalUnitType != first.nalUnitType) || (h.picOrderCntLsb != first.picOrderCntLsb) ||
            (h.ppsId != first.ppsId) || !SameRps(h.rps, first.rps)) {
            return refuse("the slice segments of one picture differ in type, order count, PPS or reference picture set");
        }
        if (!SameReferenceLists(h, first) || (h.sliceType != first.sliceType)) {
            return refuse("the slice segments of one picture have different reference lists: Vulkan takes one list per picture");
        }
    }
    if (first.ppsId != picture.slice_pic_parameter_set_id) {
        return refuse("the slice segment header and the picture parameters name different PPS ids");
    }
    if (first.IsIdr() != idr) {
        return refuse("the slice segment header and the picture parameters disagree on IDR");
    }
    // The picture's temporal sub-layer (7.4.2.2): one per picture, 0 for an IRAP picture, within the SPS's
    // sub-layers. A packed slice segment header's layer is the client's; the layer structure's, when it
    // differs, is noted.
    for (const VkVaH265SliceHeader& h : headers) {
        if (h.temporalId != first.temporalId) {
            return refuse("the slice segments of one picture are in different temporal sub-layers");
        }
    }
    if (first.IsIrap() && (first.temporalId != 0)) {
        return refuse("an IRAP picture in temporal sub-layer " + std::to_string(first.temporalId));
    }
    if (sps.std.sps_max_sub_layers_minus1 >= m_config.maxTemporalLayers) {
        return refuse("an SPS of " + std::to_string(sps.std.sps_max_sub_layers_minus1 + 1u) +
                      " temporal sub-layers; the device codes " + std::to_string(m_config.maxTemporalLayers));
    }
    if (first.temporalId > sps.std.sps_max_sub_layers_minus1) {
        return refuse("a picture in temporal sub-layer " + std::to_string(first.temporalId) + ", past the SPS's " +
                      std::to_string(sps.std.sps_max_sub_layers_minus1 + 1u));
    }
    if (!sliceUnits.empty() && (layers.count > 1) && (first.temporalId != layers.LayerOf(sinceIdr))) {
        m_notes.push_back("the packed slice segment header's temporal sub-layer differs from the layer structure's");
    }
    if (!sliceUnits.empty() && (picture.nal_unit_type != first.nalUnitType)) {
        char note[96];
        snprintf(note, sizeof(note), "nal_unit_type %u in the picture parameters, %u in the slice segment header",
                 picture.nal_unit_type, first.nalUnitType);
        m_notes.push_back(note);
    }
    if (VkVaH265IsRasl(first.nalUnitType) || VkVaH265IsRadl(first.nalUnitType)) {
        m_notes.push_back("a leading picture: the implementation codes its slices as TRAIL (driver item D6)");
    }

    // 7.4.7.1: num_ref_idx_l0_active_minus1 and num_ref_idx_l1_active_minus1 are at most 14, the Std
    // lists' 15 entries; VA's parameters hold up to 255.
    if ((first.numRefIdxActiveMinus1[0] > 14) || (first.numRefIdxActiveMinus1[1] > 14)) {
        return refuse("more than 15 active references in a list");
    }

    // The decoder model, on a copy until the picture is accepted.
    VkVaH265DecoderModel model = m_model;
    const VASurfaceID setupSurface = picture.decoded_curr_pic.picture_id;
    const uint32_t setupKey = VkVaPictureKey(m_pictureCount);
    const int32_t poc = model.OrderCount(sps, first);
    if (picture.decoded_curr_pic.pic_order_cnt != poc) {
        char note[128];
        snprintf(note, sizeof(note), "decoded_curr_pic.pic_order_cnt %d, the slice segment header's order count %d",
                 picture.decoded_curr_pic.pic_order_cnt, poc);
        m_notes.push_back(note);
    }
    VkVaH265RefSets sets;
    if (!model.ApplyRps(first, poc, &sets, &m_notes, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // The set is applied before the picture: only a picture it keeps can still be in the surface the
    // picture is reconstructed into.
    if (model.ReleaseSurface(setupSurface)) {
        m_notes.push_back("the reconstructed surface held a picture that is still a reference: VA no longer names it");
    }
    std::vector<uint8_t> lists[2];
    if (!model.Lists(first, sets, lists, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const std::vector<VkVaH265DpbPicture> dpb = model.Dpb();
    // 8.3.2: no picture of a higher temporal sub-layer in the picture's lists.
    for (uint32_t x = 0; x < 2; x++) {
        for (uint8_t entry : lists[x]) {
            if (dpb[entry].temporalId > first.temporalId) {
                return refuse("a reference of temporal sub-layer " + std::to_string(dpb[entry].temporalId) +
                              " in the lists of a picture of sub-layer " + std::to_string(first.temporalId));
            }
        }
    }
    // VA's own lists name the references by surface: the first entries must be the model's.
    for (uint32_t x = 0; x < 2; x++) {
        const VAPictureHEVC& vaFirst = x ? vaSlices.front().ref_pic_list1[0] : vaSlices.front().ref_pic_list0[0];
        if (lists[x].empty() || !Valid(vaFirst)) {
            continue;
        }
        if (dpb[lists[x][0]].surface != vaFirst.picture_id) {
            return refuse(std::string("ref_pic_list") + (x ? "1" : "0") +
                          "[0] of the slice parameters is not the first picture of the list the slice segment header builds");
        }
    }
    // The reference picture set decides the DPB, and the packet references only the pictures it keeps. A
    // reference VA lists that the set dropped is not read: a note, not a refusal. libva-utils' hevcencode lists
    // num_ref_frames pictures while its sets keep num_active_ref_p.
    for (const VAPictureHEVC& ref : picture.reference_frames) {
        if (!Valid(ref)) {
            continue;
        }
        if (std::none_of(dpb.begin(), dpb.end(), [&](const VkVaH265DpbPicture& p) { return p.surface == ref.picture_id; })) {
            char note[128];
            snprintf(note, sizeof(note), "reference_frames lists surface %#x, which the reference picture set does not keep",
                     ref.picture_id);
            m_notes.push_back(note);
        }
    }
    // ApplyRps leaves the pictures the set lists, at most STD_VIDEO_H265_MAX_DPB_SIZE - 1: a packet holds them.
    static_assert(STD_VIDEO_H265_MAX_DPB_SIZE - 1 <= enc::MaxReferenceEntries, "a packet holds the set's pictures");

    // The packet.
    enc::EncodePacket out;
    out.codec = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    out.input = input.input;
    out.setup = setupKey;
    out.format.codec = out.codec;
    out.format.stdProfile = coded.stdProfile;
    out.format.chromaSubsampling = video->chroma;
    out.format.bitDepth = video->bitDepth;
    out.format.tuningMode = (m_config.entrypoint == VAEntrypointEncSliceLP) ? VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR
                                                                            : VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR;
    out.format.codedExtent = {sps.std.pic_width_in_luma_samples, sps.std.pic_height_in_luma_samples};
    out.format.dpbSlotCount = sps.dpbMgr.max_dec_pic_buffering_minus1[0] + 1u;
    out.format.maxActiveReferences = std::max<uint32_t>(sps.dpbMgr.max_dec_pic_buffering_minus1[0], 1);

    // Parameter sets: shared while they do not change. Their identity is that of the bytes they
    // were parsed from.
    uint64_t identity = VkVaEncodeHash(kVkVaEncodeHashSeed, &vps.sourceHash, sizeof(vps.sourceHash));
    identity = VkVaEncodeHash(identity, &sps.sourceHash, sizeof(sps.sourceHash));
    identity = VkVaEncodeHash(identity, &pps.sourceHash, sizeof(pps.sourceHash));
    std::shared_ptr<const enc::EncodeParameterSets> parameterSets = m_parameterSets;
    if (!parameterSets || (parameterSets->identity != identity)) {
        auto sets265 = std::make_shared<enc::EncodeParameterSets>();
        sets265->codec = out.codec;
        sets265->identity = identity;
        enc::EncodeParameterSetsH265& h = sets265->h265;
        h.vps = vps.std;
        h.vps.pDecPicBufMgr = nullptr;
        h.vps.pHrdParameters = nullptr;
        h.vps.pProfileTierLevel = nullptr;
        h.vpsProfileTierLevel = vps.ptl.std;
        h.vpsProfileTierLevel.general_profile_idc = static_cast<StdVideoH265ProfileIdc>(coded.stdProfile);
        h.vpsDecPicBufMgr = vps.dpbMgr;
        h.vpsHasHrd = !vps.hrd.empty();
        if (h.vpsHasHrd) {
            CopyHrd(vps.hrd.front(), &h.vpsHrd);
        }
        h.sps = sps.std;
        h.pps = pps.std;
        if (sizes != clientSizes) {
            h.sps.log2_diff_max_min_luma_coding_block_size = static_cast<uint8_t>(sizes.ctbLog2 - sizes.minCbLog2);
            h.sps.log2_min_luma_transform_block_size_minus2 = static_cast<uint8_t>(sizes.minTbLog2 - 2);
            h.sps.log2_diff_max_min_luma_transform_block_size = static_cast<uint8_t>(sizes.maxTbLog2 - sizes.minTbLog2);
            const uint8_t depth = static_cast<uint8_t>(sizes.ctbLog2 - sizes.minTbLog2);
            h.sps.max_transform_hierarchy_depth_inter = std::min(h.sps.max_transform_hierarchy_depth_inter, depth);
            h.sps.max_transform_hierarchy_depth_intra = std::min(h.sps.max_transform_hierarchy_depth_intra, depth);
            h.pps.diff_cu_qp_delta_depth =
                std::min<uint8_t>(h.pps.diff_cu_qp_delta_depth, static_cast<uint8_t>(sizes.ctbLog2 - sizes.minCbLog2));
            h.pps.log2_parallel_merge_level_minus2 =
                std::min<uint8_t>(h.pps.log2_parallel_merge_level_minus2, static_cast<uint8_t>(sizes.ctbLog2 - 2));
            m_notes.push_back("the SPS's " + clientSizes.Text() + " are coded as " + sizes.Text() + ", the sizes the device codes");
        }
        if (m_config.h265MinTransformDepth != 0) {
            // The implementation's depths: at least the bound, at most what the SPS's block sizes allow
            // (7.4.3.2.1), which the implementation's own block sizes, when it replaces them, also allow.
            const uint32_t ctbLog2 =
                h.sps.log2_min_luma_coding_block_size_minus3 + 3u + h.sps.log2_diff_max_min_luma_coding_block_size;
            const uint32_t minTbLog2 = h.sps.log2_min_luma_transform_block_size_minus2 + 2u;
            const uint32_t depth = std::min(m_config.h265MinTransformDepth, (ctbLog2 > minTbLog2) ? ctbLog2 - minTbLog2 : 0u);
            h.sps.max_transform_hierarchy_depth_inter =
                std::max<uint8_t>(h.sps.max_transform_hierarchy_depth_inter, static_cast<uint8_t>(depth));
            h.sps.max_transform_hierarchy_depth_intra =
                std::max<uint8_t>(h.sps.max_transform_hierarchy_depth_intra, static_cast<uint8_t>(depth));
        }
        h.sps.pProfileTierLevel = nullptr;
        h.sps.pDecPicBufMgr = nullptr;
        h.sps.pScalingLists = nullptr;
        h.sps.pShortTermRefPicSet = nullptr;
        h.sps.pLongTermRefPicsSps = nullptr;
        h.sps.pSequenceParameterSetVui = nullptr;
        h.sps.pPredictorPaletteEntries = nullptr;
        h.spsProfileTierLevel = sps.ptl.std;
        h.spsProfileTierLevel.general_profile_idc = static_cast<StdVideoH265ProfileIdc>(coded.stdProfile);
        if (static_cast<uint32_t>(sps.ptl.std.general_profile_idc) != coded.stdProfile) {
            m_notes.push_back("the SPS names profile " + std::to_string(sps.ptl.std.general_profile_idc) +
                              ": the stream gets the configuration's, " + std::to_string(coded.stdProfile));
        }
        h.spsDecPicBufMgr = sps.dpbMgr;
        h.vui = sps.vui;
        h.vui.pHrdParameters = nullptr;
        CopyHrd(sps.hrd, &h.vuiHrd);
        for (const VkVaH265Rps& rps : sps.rps) {
            h.shortTermRefPicSets.push_back(rps.Explicit());
        }
        h.longTermRefPicsSps = sps.longTerm;
        h.pps.pScalingLists = nullptr;
        h.pps.pPredictorPaletteEntries = nullptr;
        parameterSets = sets265;
    }
    out.parameterSets = parameterSets;
    if (!vps.hrd.empty()) {
        m_notes.push_back("the VPS codes HRD parameters");
    }
    for (const VkVaH265Rps& rps : sps.rps) {
        if (rps.coded.flags.inter_ref_pic_set_prediction_flag) {
            m_notes.push_back("an SPS reference picture set coded by prediction is given in explicit form");
            break;
        }
    }

    // The reference state, with each picture's reference information.
    out.referenceCount = static_cast<uint32_t>(dpb.size());
    for (size_t i = 0; i < dpb.size(); i++) {
        enc::EncodeReference& ref = out.references[i];
        ref.picture = dpb[i].key;
        StdVideoEncodeH265ReferenceInfo& info = ref.info.h265;
        info = {};
        info.pic_type = dpb[i].type;
        info.PicOrderCntVal = dpb[i].poc;
        info.TemporalId = static_cast<uint8_t>(dpb[i].temporalId);
    }

    // The picture.
    const StdVideoH265PictureType pictureType = PictureTypeOf(headers);
    enc::EncodePictureH265& h265 = out.h265;
    h265.nalUnitType = static_cast<uint8_t>(first.nalUnitType);
    h265.info.flags.is_reference = VkVaH265IsSubLayerNonReference(first.nalUnitType) ? 0 : 1;
    h265.info.flags.IrapPicFlag = first.IsIrap() ? 1 : 0;
    h265.info.flags.pic_output_flag = first.picOutput ? 1 : 0;
    h265.info.flags.no_output_of_prior_pics_flag = first.noOutputOfPriorPics ? 1 : 0;
    h265.info.flags.short_term_ref_pic_set_sps_flag = first.shortTermRefPicSetSps ? 1 : 0;
    h265.info.flags.slice_temporal_mvp_enabled_flag = first.sliceTemporalMvpEnabled ? 1 : 0;
    h265.info.pic_type = pictureType;
    h265.info.sps_video_parameter_set_id = vps.std.vps_video_parameter_set_id;
    h265.info.pps_seq_parameter_set_id = sps.std.sps_seq_parameter_set_id;
    h265.info.pps_pic_parameter_set_id = pps.std.pps_pic_parameter_set_id;
    h265.info.short_term_ref_pic_set_idx = static_cast<uint8_t>(first.shortTermRefPicSetIdx);
    h265.info.PicOrderCntVal = poc;
    h265.info.TemporalId = static_cast<uint8_t>(first.temporalId);
    if (!first.IsIdr()) {
        h265.shortTermRefPicSet = first.rps.Explicit();
    }
    h265.lists.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(first.numRefIdxActiveMinus1[0]);
    h265.lists.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(first.numRefIdxActiveMinus1[1]);
    memset(h265.lists.RefPicList0, enc::NoEntry, sizeof(h265.lists.RefPicList0));
    memset(h265.lists.RefPicList1, enc::NoEntry, sizeof(h265.lists.RefPicList1));
    for (size_t i = 0; (i < lists[0].size()) && (i < STD_VIDEO_H265_MAX_NUM_LIST_REF); i++) {
        h265.lists.RefPicList0[i] = lists[0][i];
    }
    for (size_t i = 0; (i < lists[1].size()) && (i < STD_VIDEO_H265_MAX_NUM_LIST_REF); i++) {
        h265.lists.RefPicList1[i] = lists[1][i];
    }
    h265.lists.flags.ref_pic_list_modification_flag_l0 = first.modificationFlag[0] ? 1 : 0;
    h265.lists.flags.ref_pic_list_modification_flag_l1 = first.modificationFlag[1] ? 1 : 0;
    for (size_t i = 0; (i < first.listEntry[0].size()) && (i < STD_VIDEO_H265_MAX_NUM_LIST_REF); i++) {
        h265.lists.list_entry_l0[i] = static_cast<uint8_t>(first.listEntry[0][i]);
    }
    for (size_t i = 0; (i < first.listEntry[1].size()) && (i < STD_VIDEO_H265_MAX_NUM_LIST_REF); i++) {
        h265.lists.list_entry_l1[i] = static_cast<uint8_t>(first.listEntry[1][i]);
    }
    for (const VkVaH265SliceHeader& h : headers) {
        StdVideoEncodeH265SliceSegmentHeader slice = {};
        slice.flags.first_slice_segment_in_pic_flag = h.firstSliceSegmentInPic ? 1 : 0;
        slice.flags.slice_sao_luma_flag = h.saoLuma ? 1 : 0;
        slice.flags.slice_sao_chroma_flag = h.saoChroma ? 1 : 0;
        slice.flags.num_ref_idx_active_override_flag = h.numRefIdxActiveOverride ? 1 : 0;
        slice.flags.mvd_l1_zero_flag = h.mvdL1Zero ? 1 : 0;
        slice.flags.cabac_init_flag = h.cabacInit ? 1 : 0;
        slice.flags.deblocking_filter_override_flag = h.deblockingFilterOverride ? 1 : 0;
        slice.flags.slice_deblocking_filter_disabled_flag = h.deblockingFilterDisabled ? 1 : 0;
        slice.flags.collocated_from_l0_flag = h.collocatedFromL0 ? 1 : 0;
        slice.flags.slice_loop_filter_across_slices_enabled_flag = h.loopFilterAcrossSlices ? 1 : 0;
        slice.slice_type = static_cast<StdVideoH265SliceType>(h.sliceType);
        slice.slice_segment_address = h.sliceSegmentAddress;
        slice.collocated_ref_idx = static_cast<uint8_t>(h.collocatedRefIdx);
        slice.MaxNumMergeCand = static_cast<uint8_t>(5 - h.fiveMinusMaxNumMergeCand);
        slice.slice_cb_qp_offset = static_cast<int8_t>(h.sliceCbQpOffset);
        slice.slice_cr_qp_offset = static_cast<int8_t>(h.sliceCrQpOffset);
        slice.slice_beta_offset_div2 = static_cast<int8_t>(h.betaOffsetDiv2);
        slice.slice_tc_offset_div2 = static_cast<int8_t>(h.tcOffsetDiv2);
        slice.slice_qp_delta = static_cast<int8_t>(h.sliceQpDelta);
        h265.slices.push_back(slice);
        const int32_t qp = 26 + pps.std.init_qp_minus26 + h.sliceQpDelta;
        h265.constantQp.push_back((rate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) ? qp : 0);
    }

    // The quantization deltas the picture's ROI and delta QP per block buffers ask for.
    std::string mapError;
    if (!VkVaReadDeltaMap(input, m_config, out.format.codedExtent, &out.deltaMap, &mapError)) {
        return refuse(mapError);
    }
    // Rolling intra refresh of a P picture, per picture partition: one slice segment per refresh region
    // (VUID 10852), the slice segments splitting the picture's CTB rows evenly, and the region
    // intra_insertion_location falls in an I slice segment (10853). The client's slice segments give way to
    // the cycle's; a picture of the cycle predicts from one reference at most (10838).
    VkVaIntraRefreshRequest refresh;
    if (!VkVaReadIntraRefresh(input, &refresh, &mapError)) {
        return refuse(mapError);
    }
    if (refresh.rows && (pictureType == STD_VIDEO_H265_PICTURE_TYPE_P)) {
        const uint32_t ctb = 1u << sps.CtbLog2();
        const uint32_t widthCtbs = (sps.std.pic_width_in_luma_samples + ctb - 1) / ctb;
        const uint32_t heightCtbs = (sps.std.pic_height_in_luma_samples + ctb - 1) / ctb;
        const uint32_t subHeightC = (sps.std.chroma_format_idc == STD_VIDEO_H265_CHROMA_FORMAT_IDC_420) ? 2u : 1u;
        const uint32_t cropped = sps.std.flags.conformance_window_flag ? subHeightC * sps.std.conf_win_bottom_offset : 0u;
        const uint32_t height = (sps.std.pic_height_in_luma_samples > cropped) ? sps.std.pic_height_in_luma_samples - cropped
                                                                               : sps.std.pic_height_in_luma_samples;
        enc::EncodeIntraRefresh cycle;
        if (!VkVaRefreshCycle(refresh, m_config, height, heightCtbs, &cycle, &mapError)) {
            return refuse(mapError);
        }
        if (first.numRefIdxActiveMinus1[0] != 0) {
            return refuse("rolling intra refresh with more than one active reference");
        }
        const StdVideoEncodeH265SliceSegmentHeader base = h265.slices.front();
        const int32_t baseQp = h265.constantQp.front();
        const bool constantQp = rate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        const int32_t minQp = -6 * static_cast<int32_t>(sps.std.bit_depth_luma_minus8);
        const uint32_t partitions = VkVaRefreshPartitions(m_config, cycle);
        if (partitions != 0) {
            h265.slices.clear();
            h265.constantQp.clear();
        }
        for (uint32_t k = 0; k < partitions; k++) {
            StdVideoEncodeH265SliceSegmentHeader slice = base;
            slice.flags.first_slice_segment_in_pic_flag = (k == 0) ? 1 : 0;
            slice.flags.dependent_slice_segment_flag = 0;
            slice.slice_segment_address = (k * heightCtbs / cycle.cycleDuration) * widthCtbs;
            const bool refreshed = (k == cycle.index);
            if (refreshed) {
                slice.slice_type = STD_VIDEO_H265_SLICE_TYPE_I;
                slice.flags.num_ref_idx_active_override_flag = 0;
            }
            h265.slices.push_back(slice);
            h265.constantQp.push_back(constantQp ? std::clamp(baseQp + (refreshed ? refresh.qpDelta : 0), minQp, 51) : 0);
        }
        out.intraRefresh = cycle;
    }
    h265.setup.pic_type = pictureType;
    h265.setup.PicOrderCntVal = poc;
    h265.setup.TemporalId = static_cast<uint8_t>(first.temporalId);

    // Rate control: the first picture resets the session's state; a change is sent with its quality.
    VkVaRateControlOf(rate, m_rateSent, m_sessionStarted, resetRequested && first.IsIdr(), &out.rateControl);

    // The client's units around the implementation's output, each before or after the slice segments
    // as its type allows (VkVaUnitPrecedesSlices). Its VPS, SPS and PPS, which always go before them,
    // are replaced by the implementation's, in the place of the first of them.
    const size_t splice = sliceUnits.empty() ? units.size() : sliceUnits.front();
    size_t setsIndex = SIZE_MAX;  // the ParameterSets unit's index in out.prefix
    for (size_t i = 0; i < units.size(); i++) {
        const VkVaPackedUnit& unit = units[i];
        if (VkVaH265IsVcl(unit.nalUnitType)) {
            continue;
        }
        std::vector<enc::EncodeUnit>& list =
            VkVaUnitPrecedesSlices(VkVaUnitSyntax::H265, unit.nalUnitType, i, splice) ? out.prefix : out.suffix;
        if ((unit.nalUnitType == kVkVaH265NalVps) || (unit.nalUnitType == kVkVaH265NalSps) ||
            (unit.nalUnitType == kVkVaH265NalPps)) {
            if (setsIndex == SIZE_MAX) {
                setsIndex = out.prefix.size();
                enc::EncodeUnit setsUnit;
                setsUnit.kind = enc::EncodeUnit::Kind::ParameterSets;
                out.prefix.push_back(setsUnit);
            }
            enc::EncodeUnit& setsUnit = out.prefix[setsIndex];
            setsUnit.writeVps = setsUnit.writeVps || (unit.nalUnitType == kVkVaH265NalVps);
            setsUnit.writeSps = setsUnit.writeSps || (unit.nalUnitType == kVkVaH265NalSps);
            setsUnit.writePps = setsUnit.writePps || (unit.nalUnitType == kVkVaH265NalPps);
            continue;
        }
        enc::EncodeUnit bytes;
        bytes.bytes = VkVaStreamBytes(unit, 2);
        list.push_back(std::move(bytes));
    }
    if (!(m_config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE) && idr) {
        enc::EncodeUnit setsUnit;
        setsUnit.kind = enc::EncodeUnit::Kind::ParameterSets;
        setsUnit.writeVps = true;
        setsUnit.writeSps = true;
        setsUnit.writePps = true;
        out.prefix.insert(out.prefix.begin(), setsUnit);
    }
    if (picture.last_picture & HEVC_LAST_PICTURE_EOSEQ) {
        enc::EncodeUnit end;
        end.bytes = {0, 0, 0, 1, kVkVaH265NalEndOfSequence << 1, 1};
        out.suffix.push_back(end);
        endOfSequence = true;
    }
    if (picture.last_picture & HEVC_LAST_PICTURE_EOSTREAM) {
        enc::EncodeUnit end;
        end.bytes = {0, 0, 0, 1, kVkVaH265NalEndOfBitstream << 1, 1};
        out.suffix.push_back(end);
        endOfSequence = true;
    }

    // The model after the picture.
    model.Finish(first, setupKey, setupSurface, poc, pictureType);
    if (endOfSequence) {
        model.EndOfSequence();
    }

    // The slice segment addresses in the implementation's CTBs, where it codes another CTB size.
    if (sizes.ctbLog2 != clientSizes.ctbLog2) {
        for (StdVideoEncodeH265SliceSegmentHeader& slice : h265.slices) {
            uint32_t address = slice.slice_segment_address;
            if (!ConvertSliceAddress(sps.std.pic_width_in_luma_samples, clientSizes.ctbLog2, sizes.ctbLog2, &address)) {
                return refuse("slice segment address " + std::to_string(slice.slice_segment_address) + " of the SPS's " +
                              clientSizes.Text() + " is not on a CTB of the device's " + sizes.Text());
            }
            slice.slice_segment_address = address;
        }
    }

    // Every value of the packet in its range, or the picture is refused before the state moves on.
    std::string outOfRange;
    if (!VkVaValidatePacket(m_config, out, &outOfRange)) {
        return refuse("a value out of its range: " + outOfRange);
    }

    // Accepted: the state moves on.
    m_vps = std::move(vpsTable);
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
