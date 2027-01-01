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
 * VkVaDecodeH265.cpp: an H.265 VA picture as a decode packet (VkVaDecode.h).
 *
 * The Std VPS, SPS and PPS come from VAPictureParameterBufferHEVC (with its range extension for the
 * 12-bit profile) and VAIQMatrixBufferHEVC, field by field.
 * VA has no VPS and resolves the SPS's reference
 * picture sets into its reference flags: the VPS, profile-tier-level and DPB sizes hold values that
 * describe one sub-layer, and the SPS's short-term and long-term sets hold zeros. The decoder reads
 * the counts and not the sets.
 *
 * NumDeltaPocsOfRefRpsIdx, which the decoder needs for a short-term set the slice codes by
 * prediction from another, is found in the first slice's header: the prediction loop of
 * st_ref_pic_set() (7.3.7) runs NumDeltaPocs[RefRpsIdx] + 1 times and ends where VA's st_rps_bits
 * says the set ends.
 */

#if VA_API_SUPPORT

#include <cstddef>
#include <cstring>

#include "VkVaDecodeCodecs.h"
#include "VkVaHeaderBits.h"

namespace vk {
namespace video {
namespace vaapi {
namespace {

// The up-right diagonal scan of a square block (6.5.3): the raster position of the k-th coefficient.
template <uint32_t kSize>
struct DiagonalScan {
    uint8_t raster[kSize * kSize] = {};
    constexpr DiagonalScan() {
        uint32_t i = 0;
        int32_t x = 0;
        int32_t y = 0;
        while (i < kSize * kSize) {
            while (y >= 0) {
                if ((x < static_cast<int32_t>(kSize)) && (y < static_cast<int32_t>(kSize))) {
                    raster[i++] = static_cast<uint8_t>(y * static_cast<int32_t>(kSize) + x);
                }
                y--;
                x++;
            }
            y = x;
            x = 0;
        }
    }
};
constexpr DiagonalScan<4> kDiagonal4x4;
constexpr DiagonalScan<8> kDiagonal8x8;

uint32_t CeilLog2(uint32_t value) {
    uint32_t log2 = 0;
    while ((1u << log2) < value) {
        log2++;
    }
    return log2;
}

// What the translator reads of the first slice segment header (7.3.6.1), up to the short-term set.
struct SliceHeader {
    bool read = false;
    uint32_t shortTermRefPicSetSpsFlag = 0;
    uint32_t numDeltaPocsOfRefRpsIdx = 0;
};

bool ReadSliceHeader(const VAPictureParameterBufferHEVC& picture, const uint8_t* nal, size_t size, SliceHeader* header) {
    if ((size >= 3) && (nal[0] == 0) && (nal[1] == 0) && (nal[2] == 1)) {
        nal += 3;
        size -= 3;
    }
    VkVaHeaderBits bits(nal, size);
    uint32_t value = 0;
    if (!bits.Read(16, &value)) {
        return false;
    }
    const uint32_t nalUnitType = (value >> 9) & 0x3f;
    uint32_t firstSliceSegmentInPic = 0;
    if (!bits.Read(1, &firstSliceSegmentInPic)) {
        return false;
    }
    if ((nalUnitType >= 16) && (nalUnitType <= 23) && !bits.Read(1, &value)) {  // no_output_of_prior_pics_flag
        return false;
    }
    if (!bits.ReadUe(&value)) {  // slice_pic_parameter_set_id
        return false;
    }
    const auto& pic = picture.pic_fields.bits;
    const auto& parsing = picture.slice_parsing_fields.bits;
    if (!firstSliceSegmentInPic) {
        uint32_t dependent = 0;
        if (parsing.dependent_slice_segments_enabled_flag && !bits.Read(1, &dependent)) {
            return false;
        }
        const uint32_t minCbLog2 = picture.log2_min_luma_coding_block_size_minus3 + 3u;
        const uint32_t ctbLog2 = minCbLog2 + picture.log2_diff_max_min_luma_coding_block_size;
        const uint32_t ctbSize = 1u << ctbLog2;
        const uint32_t pictureCtbs = ((picture.pic_width_in_luma_samples + ctbSize - 1) / ctbSize) *
                                     ((picture.pic_height_in_luma_samples + ctbSize - 1) / ctbSize);
        if (!bits.Read(CeilLog2(pictureCtbs), &value) || dependent) {
            return false;  // a dependent segment repeats no header
        }
    }
    if (!bits.Skip(picture.num_extra_slice_header_bits) || !bits.ReadUe(&value)) {  // slice_type
        return false;
    }
    if (parsing.output_flag_present_flag && !bits.Read(1, &value)) {
        return false;
    }
    if (pic.separate_colour_plane_flag && !bits.Read(2, &value)) {
        return false;
    }
    header->read = true;
    if ((nalUnitType == 19) || (nalUnitType == 20)) {
        return true;  // an IDR picture codes no reference picture set
    }
    if (!bits.Read(picture.log2_max_pic_order_cnt_lsb_minus4 + 4u, &value) || !bits.Read(1, &header->shortTermRefPicSetSpsFlag)) {
        return false;
    }
    if (header->shortTermRefPicSetSpsFlag) {
        return true;
    }
    // st_ref_pic_set(num_short_term_ref_pic_sets): only a set predicted from another needs reading.
    const size_t start = bits.Position();
    uint32_t predicted = 0;
    if ((picture.num_short_term_ref_pic_sets > 0) && !bits.Read(1, &predicted)) {
        return false;
    }
    if (!predicted) {
        return true;
    }
    if (!bits.ReadUe(&value) || !bits.Read(1, &value) || !bits.ReadUe(&value)) {  // delta_idx_minus1, sign, abs_delta_rps_minus1
        return false;
    }
    uint32_t iterations = 0;
    while (bits.Position() - start < picture.st_rps_bits) {
        uint32_t used = 0;
        if (!bits.Read(1, &used) || (!used && !bits.Read(1, &value))) {
            return false;
        }
        iterations++;
    }
    if ((iterations == 0) || (bits.Position() - start != picture.st_rps_bits)) {
        return false;
    }
    header->numDeltaPocsOfRefRpsIdx = iterations - 1;
    return true;
}

// The Vulkan profile of a picture: Main and Main 10 by its bit depth, and the format range extensions for every
// picture of a range extensions profile, whose 4:2:0 streams use the extensions' coding tools too.
StdVideoH265ProfileIdc StdProfileOf(VAProfile profile, uint32_t chromaFormatIdc, uint32_t bitDepthLuma, uint32_t bitDepthChroma) {
    if ((chromaFormatIdc == 1) && !VkVaIsH265RangeProfile(profile)) {
        if ((bitDepthLuma == 8) && (bitDepthChroma == 8)) {
            return STD_VIDEO_H265_PROFILE_IDC_MAIN;
        }
        if ((bitDepthLuma <= 10) && (bitDepthChroma <= 10)) {
            return STD_VIDEO_H265_PROFILE_IDC_MAIN_10;
        }
    }
    return STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS;
}

class VkVaH265Translator final : public VkVaDecodeTranslator {
   public:
    explicit VkVaH265Translator(VAProfile profile) : m_profile(profile) {}

    VAStatus Translate(VASurfaceID target, VkExtent2D targetExtent, const std::vector<VkVaBufferView>& buffers,
                       VkVaDecodeJob* job) override;

    void Forget(VASurfaceID surface) override { m_references.Forget(surface); }

   private:
    const VAProfile m_profile;
    VkVaH265References m_references;
    uint64_t m_pictureCount = 0;
};

VAStatus VkVaH265Translator::Translate(VASurfaceID target, VkExtent2D /*targetExtent*/, const std::vector<VkVaBufferView>& buffers,
                                       VkVaDecodeJob* job) {
    const VkVaBufferView* pictureBuffer =
        VkVaFindBuffer(buffers, VAPictureParameterBufferType, sizeof(VAPictureParameterBufferHEVC));
    if (pictureBuffer == nullptr) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VAPictureParameterBufferHEVC picture;
    memcpy(&picture, pictureBuffer->data, sizeof(picture));
    // The range extension, which applications send for the RExt profiles.
    VAPictureParameterBufferHEVCRext rext = {};
    const bool hasRext = pictureBuffer->elementSize >= sizeof(VAPictureParameterBufferHEVCExtension);
    if (hasRext) {
        memcpy(&rext, pictureBuffer->data + offsetof(VAPictureParameterBufferHEVCExtension, rext), sizeof(rext));
    }
    const auto& range = rext.range_extension_pic_fields.bits;
    const auto& pic = picture.pic_fields.bits;
    // A.3.5: separate colour planes and aligned CABAC bypass bins are in no profile of the driver, nor is extended
    // precision, which the 16-bit profiles have.
    if (pic.separate_colour_plane_flag || range.extended_precision_processing_flag || range.cabac_bypass_alignment_enabled_flag) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    const auto& parsing = picture.slice_parsing_fields.bits;

    std::vector<VASliceParameterBufferHEVC> sliceStorage;
    const auto slices = VkVaCollectSlices(buffers, sizeof(VASliceParameterBufferHEVC), &sliceStorage);
    if (slices.empty()) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    std::vector<VkVaH265Slice> referenceSlices(slices.size());
    for (size_t i = 0; i < slices.size(); i++) {
        referenceSlices[i].parameters = slices[i].parameters;
        if (slices[i].data != nullptr) {
            referenceSlices[i].data = slices[i].data->data;
            referenceSlices[i].dataSize = slices[i].data->size;
        }
    }
    VAStatus status = m_references.Build(target, picture, referenceSlices.data(), referenceSlices.size(), &job->references);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    SliceHeader header;
    for (size_t i = 0; i < slices.size(); i++) {
        const VASliceParameterBufferHEVC& slice = *slices[i].parameters;
        const VkVaBufferView* data = slices[i].data;
        if (data == nullptr) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if ((i == 0) && (static_cast<uint64_t>(slice.slice_data_offset) + slice.slice_data_size <= data->size)) {
            ReadSliceHeader(picture, data->data + slice.slice_data_offset, slice.slice_data_size, &header);
        }
        if (!VkVaAppendSlice(*data, slice.slice_data_offset, slice.slice_data_size, slice.slice_data_flag, &job->bytes,
                             &job->offsets)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }
    if (!header.read) {
        // The flag the decoder takes when the header cannot be read: a slice that codes no set of
        // its own uses one of the SPS's (st_rps_bits 0), which the decoder also treats this way.
        header.shortTermRefPicSetSpsFlag = (!parsing.IdrPicFlag && (picture.st_rps_bits == 0)) ? 1 : 0;
    }

    VkVaH265Picture& h265 = job->h265;
    const uint32_t bitDepthLuma = picture.bit_depth_luma_minus8 + 8u;
    const uint32_t bitDepthChroma = picture.bit_depth_chroma_minus8 + 8u;

    StdVideoH265ProfileTierLevel& ptl = h265.profileTierLevel;
    ptl = {};
    ptl.general_profile_idc = StdProfileOf(m_profile, pic.chroma_format_idc, bitDepthLuma, bitDepthChroma);
    ptl.general_level_idc = STD_VIDEO_H265_LEVEL_IDC_6_2;

    StdVideoH265DecPicBufMgr& dpb = h265.decPicBufMgr;
    dpb = {};
    dpb.max_dec_pic_buffering_minus1[0] = picture.sps_max_dec_pic_buffering_minus1;
    dpb.max_num_reorder_pics[0] = pic.NoPicReorderingFlag ? 0 : picture.sps_max_dec_pic_buffering_minus1;

    StdVideoH265VideoParameterSet& vps = h265.vps;
    vps = {};
    vps.flags.vps_temporal_id_nesting_flag = 1;
    vps.pDecPicBufMgr = &dpb;
    vps.pProfileTierLevel = &ptl;

    StdVideoH265SequenceParameterSet& sps = h265.sps;
    sps = {};
    sps.flags.sps_temporal_id_nesting_flag = 1;
    sps.flags.scaling_list_enabled_flag = pic.scaling_list_enabled_flag;
    sps.flags.amp_enabled_flag = pic.amp_enabled_flag;
    sps.flags.sample_adaptive_offset_enabled_flag = parsing.sample_adaptive_offset_enabled_flag;
    sps.flags.pcm_enabled_flag = pic.pcm_enabled_flag;
    sps.flags.pcm_loop_filter_disabled_flag = pic.pcm_loop_filter_disabled_flag;
    sps.flags.long_term_ref_pics_present_flag = parsing.long_term_ref_pics_present_flag;
    sps.flags.sps_temporal_mvp_enabled_flag = parsing.sps_temporal_mvp_enabled_flag;
    sps.flags.strong_intra_smoothing_enabled_flag = pic.strong_intra_smoothing_enabled_flag;
    if (hasRext) {
        sps.flags.transform_skip_rotation_enabled_flag = range.transform_skip_rotation_enabled_flag;
        sps.flags.transform_skip_context_enabled_flag = range.transform_skip_context_enabled_flag;
        sps.flags.implicit_rdpcm_enabled_flag = range.implicit_rdpcm_enabled_flag;
        sps.flags.explicit_rdpcm_enabled_flag = range.explicit_rdpcm_enabled_flag;
        sps.flags.intra_smoothing_disabled_flag = range.intra_smoothing_disabled_flag;
        sps.flags.high_precision_offsets_enabled_flag = range.high_precision_offsets_enabled_flag;
        sps.flags.persistent_rice_adaptation_enabled_flag = range.persistent_rice_adaptation_enabled_flag;
        sps.flags.sps_range_extension_flag = 1;
        sps.flags.sps_extension_present_flag = 1;
    }
    sps.chroma_format_idc = static_cast<StdVideoH265ChromaFormatIdc>(pic.chroma_format_idc);
    sps.pic_width_in_luma_samples = picture.pic_width_in_luma_samples;
    sps.pic_height_in_luma_samples = picture.pic_height_in_luma_samples;
    sps.bit_depth_luma_minus8 = picture.bit_depth_luma_minus8;
    sps.bit_depth_chroma_minus8 = picture.bit_depth_chroma_minus8;
    sps.log2_max_pic_order_cnt_lsb_minus4 = picture.log2_max_pic_order_cnt_lsb_minus4;
    sps.log2_min_luma_coding_block_size_minus3 = picture.log2_min_luma_coding_block_size_minus3;
    sps.log2_diff_max_min_luma_coding_block_size = picture.log2_diff_max_min_luma_coding_block_size;
    sps.log2_min_luma_transform_block_size_minus2 = picture.log2_min_transform_block_size_minus2;
    sps.log2_diff_max_min_luma_transform_block_size = picture.log2_diff_max_min_transform_block_size;
    sps.max_transform_hierarchy_depth_inter = picture.max_transform_hierarchy_depth_inter;
    sps.max_transform_hierarchy_depth_intra = picture.max_transform_hierarchy_depth_intra;
    sps.num_short_term_ref_pic_sets = picture.num_short_term_ref_pic_sets;
    sps.num_long_term_ref_pics_sps = picture.num_long_term_ref_pic_sps;
    sps.pcm_sample_bit_depth_luma_minus1 = picture.pcm_sample_bit_depth_luma_minus1;
    sps.pcm_sample_bit_depth_chroma_minus1 = picture.pcm_sample_bit_depth_chroma_minus1;
    sps.log2_min_pcm_luma_coding_block_size_minus3 = picture.log2_min_pcm_luma_coding_block_size_minus3;
    sps.log2_diff_max_min_pcm_luma_coding_block_size = picture.log2_diff_max_min_pcm_luma_coding_block_size;
    sps.pProfileTierLevel = &ptl;
    sps.pDecPicBufMgr = &dpb;
    memset(h265.shortTermRefPicSets, 0, sizeof(h265.shortTermRefPicSets));
    sps.pShortTermRefPicSet = (picture.num_short_term_ref_pic_sets > 0) ? h265.shortTermRefPicSets : nullptr;
    h265.longTermRefPicsSps = {};
    sps.pLongTermRefPicsSps = parsing.long_term_ref_pics_present_flag ? &h265.longTermRefPicsSps : nullptr;

    StdVideoH265PictureParameterSet& pps = h265.pps;
    pps = {};
    pps.flags.dependent_slice_segments_enabled_flag = parsing.dependent_slice_segments_enabled_flag;
    pps.flags.output_flag_present_flag = parsing.output_flag_present_flag;
    pps.flags.sign_data_hiding_enabled_flag = pic.sign_data_hiding_enabled_flag;
    pps.flags.cabac_init_present_flag = parsing.cabac_init_present_flag;
    pps.flags.constrained_intra_pred_flag = pic.constrained_intra_pred_flag;
    pps.flags.transform_skip_enabled_flag = pic.transform_skip_enabled_flag;
    pps.flags.cu_qp_delta_enabled_flag = pic.cu_qp_delta_enabled_flag;
    pps.flags.pps_slice_chroma_qp_offsets_present_flag = parsing.pps_slice_chroma_qp_offsets_present_flag;
    pps.flags.weighted_pred_flag = pic.weighted_pred_flag;
    pps.flags.weighted_bipred_flag = pic.weighted_bipred_flag;
    pps.flags.transquant_bypass_enabled_flag = pic.transquant_bypass_enabled_flag;
    pps.flags.tiles_enabled_flag = pic.tiles_enabled_flag;
    pps.flags.entropy_coding_sync_enabled_flag = pic.entropy_coding_sync_enabled_flag;
    // VA always sends the tile sizes, uniform or not: the explicit sizes give the same tiles.
    pps.flags.uniform_spacing_flag = 0;
    pps.flags.loop_filter_across_tiles_enabled_flag = pic.loop_filter_across_tiles_enabled_flag;
    pps.flags.pps_loop_filter_across_slices_enabled_flag = pic.pps_loop_filter_across_slices_enabled_flag;
    pps.flags.deblocking_filter_override_enabled_flag = parsing.deblocking_filter_override_enabled_flag;
    pps.flags.pps_deblocking_filter_disabled_flag = parsing.pps_disable_deblocking_filter_flag;
    pps.flags.deblocking_filter_control_present_flag =
        (parsing.deblocking_filter_override_enabled_flag || parsing.pps_disable_deblocking_filter_flag ||
         (picture.pps_beta_offset_div2 != 0) || (picture.pps_tc_offset_div2 != 0))
            ? 1
            : 0;
    pps.flags.lists_modification_present_flag = parsing.lists_modification_present_flag;
    pps.flags.slice_segment_header_extension_present_flag = parsing.slice_segment_header_extension_present_flag;
    if (hasRext) {
        pps.flags.cross_component_prediction_enabled_flag = range.cross_component_prediction_enabled_flag;
        pps.flags.chroma_qp_offset_list_enabled_flag = range.chroma_qp_offset_list_enabled_flag;
        pps.flags.pps_range_extension_flag = 1;
        pps.flags.pps_extension_present_flag = 1;
        pps.log2_max_transform_skip_block_size_minus2 = rext.log2_max_transform_skip_block_size_minus2;
        pps.diff_cu_chroma_qp_offset_depth = rext.diff_cu_chroma_qp_offset_depth;
        pps.chroma_qp_offset_list_len_minus1 = rext.chroma_qp_offset_list_len_minus1;
        for (uint32_t i = 0; i < STD_VIDEO_H265_CHROMA_QP_OFFSET_LIST_SIZE; i++) {
            pps.cb_qp_offset_list[i] = rext.cb_qp_offset_list[i];
            pps.cr_qp_offset_list[i] = rext.cr_qp_offset_list[i];
        }
        pps.log2_sao_offset_scale_luma = rext.log2_sao_offset_scale_luma;
        pps.log2_sao_offset_scale_chroma = rext.log2_sao_offset_scale_chroma;
    }
    pps.num_extra_slice_header_bits = picture.num_extra_slice_header_bits;
    pps.num_ref_idx_l0_default_active_minus1 = picture.num_ref_idx_l0_default_active_minus1;
    pps.num_ref_idx_l1_default_active_minus1 = picture.num_ref_idx_l1_default_active_minus1;
    pps.init_qp_minus26 = picture.init_qp_minus26;
    pps.diff_cu_qp_delta_depth = picture.diff_cu_qp_delta_depth;
    pps.pps_cb_qp_offset = picture.pps_cb_qp_offset;
    pps.pps_cr_qp_offset = picture.pps_cr_qp_offset;
    pps.pps_beta_offset_div2 = picture.pps_beta_offset_div2;
    pps.pps_tc_offset_div2 = picture.pps_tc_offset_div2;
    pps.log2_parallel_merge_level_minus2 = picture.log2_parallel_merge_level_minus2;
    pps.luma_bit_depth_entry_minus8 = picture.bit_depth_luma_minus8;
    pps.chroma_bit_depth_entry_minus8 = picture.bit_depth_chroma_minus8;
    pps.num_tile_columns_minus1 = picture.num_tile_columns_minus1;
    pps.num_tile_rows_minus1 = picture.num_tile_rows_minus1;
    for (uint32_t i = 0; (i < STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_COLS_LIST_SIZE) && (i < 19); i++) {
        pps.column_width_minus1[i] = picture.column_width_minus1[i];
    }
    for (uint32_t i = 0; (i < STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_ROWS_LIST_SIZE) && (i < 21); i++) {
        pps.row_height_minus1[i] = picture.row_height_minus1[i];
    }

    // VA sends the lists the picture uses in raster order, the DC values as scaling_list_dc_coef_minus8
    // + 8. They go in the PPS in the coded (up-right diagonal) order; without them the decoder takes
    // the default lists.
    const VkVaBufferView* iqBuffer = VkVaFindBuffer(buffers, VAIQMatrixBufferType, sizeof(VAIQMatrixBufferHEVC));
    if (pic.scaling_list_enabled_flag && (iqBuffer != nullptr)) {
        VAIQMatrixBufferHEVC iq;
        memcpy(&iq, iqBuffer->data, sizeof(iq));
        StdVideoH265ScalingLists& lists = h265.scalingLists;
        lists = {};
        for (uint32_t m = 0; m < STD_VIDEO_H265_SCALING_LIST_4X4_NUM_LISTS; m++) {
            for (uint32_t k = 0; k < STD_VIDEO_H265_SCALING_LIST_4X4_NUM_ELEMENTS; k++) {
                lists.ScalingList4x4[m][k] = iq.ScalingList4x4[m][kDiagonal4x4.raster[k]];
            }
        }
        for (uint32_t m = 0; m < STD_VIDEO_H265_SCALING_LIST_8X8_NUM_LISTS; m++) {
            for (uint32_t k = 0; k < STD_VIDEO_H265_SCALING_LIST_8X8_NUM_ELEMENTS; k++) {
                lists.ScalingList8x8[m][k] = iq.ScalingList8x8[m][kDiagonal8x8.raster[k]];
                lists.ScalingList16x16[m][k] = iq.ScalingList16x16[m][kDiagonal8x8.raster[k]];
            }
            lists.ScalingListDCCoef16x16[m] = iq.ScalingListDC16x16[m];
        }
        for (uint32_t m = 0; m < STD_VIDEO_H265_SCALING_LIST_32X32_NUM_LISTS; m++) {
            for (uint32_t k = 0; k < STD_VIDEO_H265_SCALING_LIST_32X32_NUM_ELEMENTS; k++) {
                lists.ScalingList32x32[m][k] = iq.ScalingList32x32[m][kDiagonal8x8.raster[k]];
            }
            lists.ScalingListDCCoef32x32[m] = iq.ScalingListDC32x32[m];
        }
        pps.flags.pps_scaling_list_data_present_flag = 1;
        pps.pScalingLists = &lists;
    }

    StdVideoDecodeH265PictureInfo& std = h265.std;
    std = {};
    std.flags.IrapPicFlag = parsing.RapPicFlag;
    std.flags.IdrPicFlag = parsing.IdrPicFlag;
    // VA's reference lists decide how long a picture stays a reference: every picture sets up its
    // slot, so a sub-layer non-reference picture a higher sub-layer uses is there.
    std.flags.IsReference = 1;
    std.flags.short_term_ref_pic_set_sps_flag = header.shortTermRefPicSetSpsFlag;
    std.NumDeltaPocsOfRefRpsIdx = static_cast<uint8_t>(header.numDeltaPocsOfRefRpsIdx);
    std.PicOrderCntVal = picture.CurrPic.pic_order_cnt;
    std.NumBitsForSTRefPicSetInSlice = static_cast<uint16_t>(picture.st_rps_bits);
    memset(std.RefPicSetStCurrBefore, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(std.RefPicSetStCurrBefore));
    memset(std.RefPicSetStCurrAfter, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(std.RefPicSetStCurrAfter));
    memset(std.RefPicSetLtCurr, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(std.RefPicSetLtCurr));

    h265.inlineParameters = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_INLINE_SESSION_PARAMETERS_INFO_KHR, nullptr, &vps, &sps, &pps};
    h265.info = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR, &h265.inlineParameters, &std,
                 static_cast<uint32_t>(job->offsets.size()), job->offsets.data()};

    const VkExtent2D codedExtent = {picture.pic_width_in_luma_samples, picture.pic_height_in_luma_samples};
    vk::video::dec::DecodePacket& packet = job->packet;
    packet.picture.target = target;
    packet.picture.displayWidth = static_cast<int32_t>(codedExtent.width);
    packet.picture.displayHeight = static_cast<int32_t>(codedExtent.height);
    packet.picture.flags.progressiveFrame = 1;
    packet.picture.flags.refPic = 1;
    packet.picture.decodePicCount = m_pictureCount++;
    packet.parameterSets.inlineParameterSets = true;
    packet.pCodecPictureInfo = &h265.info;
    packet.setup.pStdReferenceInfo = &job->references.setup.h265;
    VkVaFillPacketReferences(job);
    packet.bitstream.size = job->bytes.size();
    packet.bitstream.sliceCount = static_cast<uint32_t>(job->offsets.size());

    vk::video::dec::DecodeFormat& format = job->format;
    format.codec = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
    format.codecProfile = ptl.general_profile_idc;
    format.chromaSubsampling = VkVaChromaOfFormatIdc(pic.chroma_format_idc);
    format.lumaBitDepth = VkVaBitDepthFlag(bitDepthLuma);
    format.chromaBitDepth = VkVaBitDepthFlag(bitDepthChroma);
    format.lumaBitDepthMinus8 = picture.bit_depth_luma_minus8;
    format.chromaBitDepthMinus8 = picture.bit_depth_chroma_minus8;
    format.codedExtent = codedExtent;
    format.displayArea = {{0, 0}, codedExtent};
    format.minPictureCount = picture.sps_max_dec_pic_buffering_minus1 + 2u;
    format.progressive = true;
    return VA_STATUS_SUCCESS;
}

}  // namespace

std::unique_ptr<VkVaDecodeTranslator> CreateH265Translator(VAProfile profile) {
    return std::make_unique<VkVaH265Translator>(profile);
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
