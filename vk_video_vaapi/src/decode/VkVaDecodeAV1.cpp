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
 * VkVaDecodeAV1.cpp: an AV1 VA picture as a decode packet (VkVaDecode.h).
 *
 * The Std sequence header and picture information come from VADecPictureParameterBufferAV1, by the
 * field table of research/decode-av1-vp9-mapping.md section 2. What VA leaves out:
 *  - the sequence flags VA has no field for (enable_warped_motion, enable_superres,
 *    enable_restoration) and the color config flags separate_uv_delta_q and
 *    color_description_present_flag: 1, so that every frame's own decoded flags and values hold;
 *    enable_ref_frame_mvs, which the syntax allows only with order hints: enable_order_hint.
 *    Each is explained where it is set;
 *  - the maximum frame size: the target surface's extent, which every frame decoded into it fits
 *    in. A decoder sizes its working buffers by it; RADV passes it to the VCN firmware as the
 *    maximum picture size, as Mesa's VA driver does with the surface size;
 *  - refresh_frame_flags, which VA does not send: 0xFF, so every picture sets up its DPB slot, and
 *    a slot is released when its surface leaves ref_frame_map;
 *  - OrderHints and the reference information of each reference, which the reference builder keeps
 *    per surface (VkVaReferences.h); SkipModeFrame is derived from them (5.9.22).
 * VA's current_frame is the picture before film grain, which later pictures reference: the setup
 * picture. With apply_grain, current_display_picture is the output.
 * The tile data stays as the application sent it: each tile's offset is its slice data buffer's
 * place in the bytes plus its slice_data_offset, in raster order of the tiles.
 */

#if VA_API_SUPPORT

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "VkVaDecodeCodecs.h"

namespace vk {
namespace video {
namespace vaapi {
namespace {

// get_relative_dist (7.12.2).
int32_t RelativeDistance(const VADecPictureParameterBufferAV1& picture, int32_t a, int32_t b) {
    if (!picture.seq_info_fields.fields.enable_order_hint) {
        return 0;
    }
    const int32_t m = 1 << picture.order_hint_bits_minus_1;
    const int32_t diff = a - b;
    return (diff & (m - 1)) - (diff & m);
}

// The number of bits that code value: at least 1.
uint32_t BitsFor(uint32_t value) {
    uint32_t bits = 1;
    while ((bits < 32) && ((value >> bits) != 0)) {
        bits++;
    }
    return bits;
}

uint32_t TileLog2(uint32_t blockSize, uint32_t target) {
    uint32_t k = 0;
    while ((blockSize << k) < target) {
        k++;
    }
    return k;
}

// Compute tile sizes in superblocks for one axis (5.9.15). The last MI boundary is the frame
// extent, even when the frame ends in a partial superblock.
bool TileSizes(bool uniform, uint32_t tiles, uint32_t miCount, uint32_t sbShift, const uint16_t* vaSizesMinus1,
               uint16_t* sizesMinus1, uint16_t* miStarts) {
    const uint32_t sbCount = (miCount + (1u << sbShift) - 1) >> sbShift;
    if ((tiles == 0) || (tiles > 64) || (tiles > sbCount)) {
        return false;
    }
    if (uniform) {
        const uint32_t log2 = TileLog2(1, tiles);
        const uint32_t size = (sbCount + (1u << log2) - 1) >> log2;
        for (uint32_t i = 0; i < tiles; i++) {
            const uint32_t start = i * size;
            if (start >= sbCount) {
                return false;
            }
            sizesMinus1[i] = static_cast<uint16_t>(std::min(size, sbCount - start) - 1);
        }
    } else {
        // VA provides at most 63 sizes for 64 columns or rows. The final tile takes the remainder.
        uint32_t remaining = sbCount;
        for (uint32_t i = 0; i + 1 < tiles; i++) {
            const uint32_t size = vaSizesMinus1[i] + 1u;
            if (size >= remaining) {
                return false;
            }
            sizesMinus1[i] = vaSizesMinus1[i];
            remaining -= size;
        }
        sizesMinus1[tiles - 1] = static_cast<uint16_t>(remaining - 1);
    }
    uint32_t start = 0;
    for (uint32_t i = 0; i < tiles; i++) {
        miStarts[i] = static_cast<uint16_t>(start << sbShift);
        start += sizesMinus1[i] + 1u;
    }
    miStarts[tiles] = static_cast<uint16_t>(miCount);
    return true;
}

class VkVaAV1Translator final : public VkVaDecodeTranslator {
   public:
    VAStatus Translate(VASurfaceID target, VkExtent2D targetExtent, const std::vector<VkVaBufferView>& buffers,
                       VkVaDecodeJob* job) override;
    void Forget(VASurfaceID surface) override { m_references.Forget(surface); }

   private:
    VkVaAV1References m_references;
    uint64_t m_pictureCount = 0;
};

VAStatus VkVaAV1Translator::Translate(VASurfaceID target, VkExtent2D targetExtent, const std::vector<VkVaBufferView>& buffers,
                                      VkVaDecodeJob* job) {
    const VkVaBufferView* pictureBuffer =
        VkVaFindBuffer(buffers, VAPictureParameterBufferType, sizeof(VADecPictureParameterBufferAV1));
    if (pictureBuffer == nullptr) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VADecPictureParameterBufferAV1 picture;
    memcpy(&picture, pictureBuffer->data, sizeof(picture));
    const auto& seq = picture.seq_info_fields.fields;
    const auto& pic = picture.pic_info_fields.bits;
    const auto& grain = picture.film_grain_info.film_grain_info_fields.bits;
    // Large-scale tile decoding and monochrome have no Vulkan Std counterpart.
    if (pic.large_scale_tile || seq.mono_chrome || (picture.bit_depth_idx > 2)) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    // The setup picture: current_frame, before film grain. FFmpeg begins the picture on the output.
    const VASurfaceID current = (picture.current_frame != VA_INVALID_SURFACE) ? picture.current_frame : target;
    const VASurfaceID output = (grain.apply_grain && (picture.current_display_picture != VA_INVALID_SURFACE) &&
                                (picture.current_display_picture != current))
                                   ? picture.current_display_picture
                                   : VA_INVALID_SURFACE;

    // The tiles, in raster order, in the bytes of their slice data buffers.
    const uint32_t tileCols = picture.tile_cols;
    const uint32_t tileRows = picture.tile_rows;
    const uint32_t tileCount = tileCols * tileRows;
    if ((tileCount == 0) || (tileCols > STD_VIDEO_AV1_MAX_TILE_COLS) || (tileRows > STD_VIDEO_AV1_MAX_TILE_ROWS)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    std::vector<VASliceParameterBufferAV1> tileStorage;
    const auto tiles = VkVaCollectSlices(buffers, sizeof(VASliceParameterBufferAV1), &tileStorage);
    job->offsets.assign(tileCount, 0);
    job->sizes.assign(tileCount, 0);
    std::vector<bool> seen(tileCount, false);
    std::unordered_map<const VkVaBufferView*, uint32_t> bases;
    for (const auto& tile : tiles) {
        const VASliceParameterBufferAV1& parameters = *tile.parameters;
        if ((tile.data == nullptr) || (parameters.slice_data_flag != VA_SLICE_DATA_FLAG_ALL) || (parameters.tile_row >= tileRows) ||
            (parameters.tile_column >= tileCols) ||
            (static_cast<uint64_t>(parameters.slice_data_offset) + parameters.slice_data_size > tile.data->size)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        auto base = bases.find(tile.data);
        if (base == bases.end()) {
            base = bases.emplace(tile.data, static_cast<uint32_t>(job->bytes.size())).first;
            job->bytes.insert(job->bytes.end(), tile.data->data, tile.data->data + tile.data->size);
        }
        const uint32_t index = parameters.tile_row * tileCols + parameters.tile_column;
        job->offsets[index] = base->second + parameters.slice_data_offset;
        job->sizes[index] = parameters.slice_data_size;
        seen[index] = true;
    }
    for (bool tileSeen : seen) {
        if (!tileSeen) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;  // a decode takes every tile of the frame
        }
    }

    VkVaAV1Picture& av1 = job->av1;
    const uint32_t bitDepth = 8u + 2u * picture.bit_depth_idx;
    av1.colorConfig = {};
    av1.colorConfig.flags.color_range = seq.color_range;
    // VA sends the U and V delta Q values decoded, which may differ: the flag that lets them differ.
    av1.colorConfig.flags.separate_uv_delta_q = 1;
    // VA sends matrix_coefficients, which the color description carries.
    av1.colorConfig.flags.color_description_present_flag = 1;
    av1.colorConfig.BitDepth = static_cast<uint8_t>(bitDepth);
    av1.colorConfig.subsampling_x = seq.subsampling_x;
    av1.colorConfig.subsampling_y = seq.subsampling_y;
    av1.colorConfig.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_BT_UNSPECIFIED;
    av1.colorConfig.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
    av1.colorConfig.matrix_coefficients = static_cast<StdVideoAV1MatrixCoefficients>(picture.matrix_coefficients);
    av1.colorConfig.chroma_sample_position = STD_VIDEO_AV1_CHROMA_SAMPLE_POSITION_UNKNOWN;

    StdVideoAV1SequenceHeader& sequence = av1.sequence;
    sequence = {};
    sequence.flags.still_picture = seq.still_picture;
    sequence.flags.use_128x128_superblock = seq.use_128x128_superblock;
    sequence.flags.enable_filter_intra = seq.enable_filter_intra;
    sequence.flags.enable_intra_edge_filter = seq.enable_intra_edge_filter;
    sequence.flags.enable_interintra_compound = seq.enable_interintra_compound;
    sequence.flags.enable_masked_compound = seq.enable_masked_compound;
    // VA has no sequence field for warped motion; the frame's allow_warped_motion decides.
    sequence.flags.enable_warped_motion = 1;
    sequence.flags.enable_dual_filter = seq.enable_dual_filter;
    sequence.flags.enable_order_hint = seq.enable_order_hint;
    sequence.flags.enable_jnt_comp = seq.enable_jnt_comp;
    // VA has no sequence field for enable_ref_frame_mvs. The syntax codes it only with order
    // hints (5.5.1), so it is enable_order_hint: then the frame's use_ref_frame_mvs decides whether
    // a frame uses motion field projection, and every frame keeps the motion vectors a later frame
    // projects from. A decoder told 1 without order hints projects motion vectors that the stream
    // does not have (VCN: radeonsi passes enable_order_hint there too).
    sequence.flags.enable_ref_frame_mvs = seq.enable_order_hint;
    // VA has no sequence field for superres; the frame's use_superres decides.
    sequence.flags.enable_superres = 1;
    sequence.flags.enable_cdef = seq.enable_cdef;
    // VA has no sequence field for loop restoration; a decoder that reads 0 turns it off for every
    // frame, whatever the frame's lr_type values say.
    sequence.flags.enable_restoration = 1;
    sequence.flags.film_grain_params_present = seq.film_grain_params_present;
    sequence.seq_profile = static_cast<StdVideoAV1Profile>(picture.profile);
    // The maximum frame size is the target surface's: the backend refuses a frame larger than its
    // surface. The frame's own size bounds it from below, so the header holds either way.
    const uint32_t maxWidth = std::max(targetExtent.width, picture.frame_width_minus1 + 1u);
    const uint32_t maxHeight = std::max(targetExtent.height, picture.frame_height_minus1 + 1u);
    sequence.frame_width_bits_minus_1 = static_cast<uint8_t>(BitsFor(maxWidth - 1u) - 1u);
    sequence.frame_height_bits_minus_1 = static_cast<uint8_t>(BitsFor(maxHeight - 1u) - 1u);
    sequence.max_frame_width_minus_1 = static_cast<uint16_t>(maxWidth - 1u);
    sequence.max_frame_height_minus_1 = static_cast<uint16_t>(maxHeight - 1u);
    sequence.order_hint_bits_minus_1 = picture.order_hint_bits_minus_1;
    sequence.seq_force_integer_mv = STD_VIDEO_AV1_SELECT_INTEGER_MV;
    sequence.seq_force_screen_content_tools = STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS;
    sequence.pColorConfig = &av1.colorConfig;

    // The frame size in MI units, from the frame width before superres upscaling (7.16).
    const uint32_t upscaledWidth = picture.frame_width_minus1 + 1u;
    const uint32_t frameHeight = picture.frame_height_minus1 + 1u;
    const uint32_t denominator = pic.use_superres ? picture.superres_scale_denominator : 8u;
    if (pic.use_superres && ((denominator < 9) || (denominator > 16))) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const uint32_t frameWidth = pic.use_superres ? (upscaledWidth * 8u + denominator / 2u) / denominator : upscaledWidth;
    const uint32_t miCols = 2u * ((frameWidth + 7u) >> 3);
    const uint32_t miRows = 2u * ((frameHeight + 7u) >> 3);
    const uint32_t sbShift = seq.use_128x128_superblock ? 5u : 4u;
    StdVideoAV1TileInfo& tileInfo = av1.tileInfo;
    tileInfo = {};
    tileInfo.flags.uniform_tile_spacing_flag = pic.uniform_tile_spacing_flag;
    tileInfo.TileCols = static_cast<uint8_t>(tileCols);
    tileInfo.TileRows = static_cast<uint8_t>(tileRows);
    tileInfo.context_update_tile_id = picture.context_update_tile_id;
    tileInfo.tile_size_bytes_minus_1 = 3;
    if (!TileSizes(pic.uniform_tile_spacing_flag, tileCols, miCols, sbShift, picture.width_in_sbs_minus_1, av1.widthInSbsMinus1,
                   av1.miColStarts) ||
        !TileSizes(pic.uniform_tile_spacing_flag, tileRows, miRows, sbShift, picture.height_in_sbs_minus_1, av1.heightInSbsMinus1,
                   av1.miRowStarts)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    tileInfo.pMiColStarts = av1.miColStarts;
    tileInfo.pMiRowStarts = av1.miRowStarts;
    tileInfo.pWidthInSbsMinus1 = av1.widthInSbsMinus1;
    tileInfo.pHeightInSbsMinus1 = av1.heightInSbsMinus1;

    // Only record the target's new order hint once its tile data and geometry are valid.
    const VAStatus status = m_references.Build(current, picture, &job->references);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    StdVideoAV1Quantization& quantization = av1.quantization;
    quantization = {};
    quantization.flags.using_qmatrix = picture.qmatrix_fields.bits.using_qmatrix;
    quantization.flags.diff_uv_delta =
        ((picture.u_dc_delta_q != picture.v_dc_delta_q) || (picture.u_ac_delta_q != picture.v_ac_delta_q)) ? 1 : 0;
    quantization.base_q_idx = picture.base_qindex;
    quantization.DeltaQYDc = picture.y_dc_delta_q;
    quantization.DeltaQUDc = picture.u_dc_delta_q;
    quantization.DeltaQUAc = picture.u_ac_delta_q;
    quantization.DeltaQVDc = picture.v_dc_delta_q;
    quantization.DeltaQVAc = picture.v_ac_delta_q;
    quantization.qm_y = picture.qmatrix_fields.bits.qm_y;
    quantization.qm_u = picture.qmatrix_fields.bits.qm_u;
    quantization.qm_v = picture.qmatrix_fields.bits.qm_v;

    StdVideoAV1Segmentation& segmentation = av1.segmentation;
    segmentation = {};
    for (uint32_t s = 0; s < STD_VIDEO_AV1_MAX_SEGMENTS; s++) {
        segmentation.FeatureEnabled[s] = picture.seg_info.feature_mask[s];
        for (uint32_t j = 0; j < STD_VIDEO_AV1_SEG_LVL_MAX; j++) {
            segmentation.FeatureData[s][j] = picture.seg_info.feature_data[s][j];
        }
    }

    StdVideoAV1LoopFilter& loopFilter = av1.loopFilter;
    loopFilter = {};
    loopFilter.flags.loop_filter_delta_enabled = picture.loop_filter_info_fields.bits.mode_ref_delta_enabled;
    loopFilter.flags.loop_filter_delta_update = picture.loop_filter_info_fields.bits.mode_ref_delta_update;
    loopFilter.loop_filter_level[0] = picture.filter_level[0];
    loopFilter.loop_filter_level[1] = picture.filter_level[1];
    loopFilter.loop_filter_level[2] = picture.filter_level_u;
    loopFilter.loop_filter_level[3] = picture.filter_level_v;
    loopFilter.loop_filter_sharpness = picture.loop_filter_info_fields.bits.sharpness_level;
    for (uint32_t i = 0; i < STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME; i++) {
        loopFilter.loop_filter_ref_deltas[i] = picture.ref_deltas[i];
    }
    for (uint32_t i = 0; i < STD_VIDEO_AV1_LOOP_FILTER_ADJUSTMENTS; i++) {
        loopFilter.loop_filter_mode_deltas[i] = picture.mode_deltas[i];
    }

    // VA packs each strength as primary << 2 | secondary, the secondary as coded (3 for 4).
    StdVideoAV1CDEF& cdef = av1.cdef;
    cdef = {};
    cdef.cdef_damping_minus_3 = picture.cdef_damping_minus_3;
    cdef.cdef_bits = picture.cdef_bits;
    for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_CDEF_FILTER_STRENGTHS; i++) {
        cdef.cdef_y_pri_strength[i] = picture.cdef_y_strengths[i] >> 2;
        cdef.cdef_y_sec_strength[i] = picture.cdef_y_strengths[i] & 3;
        cdef.cdef_uv_pri_strength[i] = picture.cdef_uv_strengths[i] >> 2;
        cdef.cdef_uv_sec_strength[i] = picture.cdef_uv_strengths[i] & 3;
    }

    // LoopRestorationSize is log2 of the unit size minus 5.
    const auto& restoration = picture.loop_restoration_fields.bits;
    StdVideoAV1LoopRestoration& loopRestoration = av1.loopRestoration;
    loopRestoration = {};
    loopRestoration.FrameRestorationType[0] = static_cast<StdVideoAV1FrameRestorationType>(restoration.yframe_restoration_type);
    loopRestoration.FrameRestorationType[1] = static_cast<StdVideoAV1FrameRestorationType>(restoration.cbframe_restoration_type);
    loopRestoration.FrameRestorationType[2] = static_cast<StdVideoAV1FrameRestorationType>(restoration.crframe_restoration_type);
    loopRestoration.LoopRestorationSize[0] = static_cast<uint16_t>(1u + restoration.lr_unit_shift);
    loopRestoration.LoopRestorationSize[1] = static_cast<uint16_t>(1u + restoration.lr_unit_shift - restoration.lr_uv_shift);
    loopRestoration.LoopRestorationSize[2] = loopRestoration.LoopRestorationSize[1];

    StdVideoAV1GlobalMotion& globalMotion = av1.globalMotion;
    globalMotion = {};
    for (uint32_t i = 1; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        globalMotion.GmType[i] = static_cast<uint8_t>(picture.wm[i - 1].wmtype);
        for (uint32_t j = 0; j < STD_VIDEO_AV1_GLOBAL_MOTION_PARAMS; j++) {
            globalMotion.gm_params[i][j] = picture.wm[i - 1].wmmat[j];
        }
    }

    StdVideoAV1FilmGrain& filmGrain = av1.filmGrain;
    filmGrain = {};
    if (grain.apply_grain) {
        const VAFilmGrainStructAV1& va = picture.film_grain_info;
        filmGrain.flags.chroma_scaling_from_luma = grain.chroma_scaling_from_luma;
        filmGrain.flags.overlap_flag = grain.overlap_flag;
        filmGrain.flags.clip_to_restricted_range = grain.clip_to_restricted_range;
        filmGrain.flags.update_grain = 1;
        filmGrain.grain_scaling_minus_8 = grain.grain_scaling_minus_8;
        filmGrain.ar_coeff_lag = grain.ar_coeff_lag;
        filmGrain.ar_coeff_shift_minus_6 = grain.ar_coeff_shift_minus_6;
        filmGrain.grain_scale_shift = grain.grain_scale_shift;
        filmGrain.grain_seed = va.grain_seed;
        filmGrain.num_y_points = va.num_y_points;
        memcpy(filmGrain.point_y_value, va.point_y_value, sizeof(filmGrain.point_y_value));
        memcpy(filmGrain.point_y_scaling, va.point_y_scaling, sizeof(filmGrain.point_y_scaling));
        filmGrain.num_cb_points = va.num_cb_points;
        memcpy(filmGrain.point_cb_value, va.point_cb_value, sizeof(filmGrain.point_cb_value));
        memcpy(filmGrain.point_cb_scaling, va.point_cb_scaling, sizeof(filmGrain.point_cb_scaling));
        filmGrain.num_cr_points = va.num_cr_points;
        memcpy(filmGrain.point_cr_value, va.point_cr_value, sizeof(filmGrain.point_cr_value));
        memcpy(filmGrain.point_cr_scaling, va.point_cr_scaling, sizeof(filmGrain.point_cr_scaling));
        for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_NUM_POS_LUMA; i++) {
            filmGrain.ar_coeffs_y_plus_128[i] = static_cast<int8_t>(static_cast<uint8_t>(va.ar_coeffs_y[i] + 128));
        }
        for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_NUM_POS_CHROMA; i++) {
            filmGrain.ar_coeffs_cb_plus_128[i] = static_cast<int8_t>(static_cast<uint8_t>(va.ar_coeffs_cb[i] + 128));
            filmGrain.ar_coeffs_cr_plus_128[i] = static_cast<int8_t>(static_cast<uint8_t>(va.ar_coeffs_cr[i] + 128));
        }
        filmGrain.cb_mult = va.cb_mult;
        filmGrain.cb_luma_mult = va.cb_luma_mult;
        filmGrain.cb_offset = va.cb_offset;
        filmGrain.cr_mult = va.cr_mult;
        filmGrain.cr_luma_mult = va.cr_luma_mult;
        filmGrain.cr_offset = va.cr_offset;
    }

    const uint32_t frameType = pic.frame_type;
    const bool intra = (frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) || (frameType == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY);
    const StdVideoDecodeAV1ReferenceInfo& own = job->references.setup.av1;
    StdVideoDecodeAV1PictureInfo& std = av1.std;
    std = {};
    std.flags.error_resilient_mode = pic.error_resilient_mode;
    std.flags.disable_cdf_update = pic.disable_cdf_update;
    std.flags.use_superres = pic.use_superres;
    std.flags.allow_screen_content_tools = pic.allow_screen_content_tools;
    std.flags.is_filter_switchable = (picture.interp_filter == STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE) ? 1 : 0;
    std.flags.force_integer_mv = (pic.force_integer_mv || intra) ? 1 : 0;
    std.flags.allow_intrabc = pic.allow_intrabc;
    std.flags.allow_high_precision_mv = pic.allow_high_precision_mv;
    std.flags.is_motion_mode_switchable = pic.is_motion_mode_switchable;
    std.flags.use_ref_frame_mvs = pic.use_ref_frame_mvs;
    std.flags.disable_frame_end_update_cdf = pic.disable_frame_end_update_cdf;
    std.flags.allow_warped_motion = pic.allow_warped_motion;
    std.flags.reduced_tx_set = picture.mode_control_fields.bits.reduced_tx_set_used;
    std.flags.reference_select = picture.mode_control_fields.bits.reference_select;
    std.flags.skip_mode_present = picture.mode_control_fields.bits.skip_mode_present;
    std.flags.delta_q_present = picture.mode_control_fields.bits.delta_q_present_flag;
    std.flags.delta_lf_present = picture.mode_control_fields.bits.delta_lf_present_flag;
    std.flags.delta_lf_multi = picture.mode_control_fields.bits.delta_lf_multi;
    std.flags.segmentation_enabled = picture.seg_info.segment_info_fields.bits.enabled;
    std.flags.segmentation_update_map = picture.seg_info.segment_info_fields.bits.update_map;
    std.flags.segmentation_temporal_update = picture.seg_info.segment_info_fields.bits.temporal_update;
    std.flags.segmentation_update_data = picture.seg_info.segment_info_fields.bits.update_data;
    std.flags.UsesLr =
        (restoration.yframe_restoration_type || restoration.cbframe_restoration_type || restoration.crframe_restoration_type) ? 1
                                                                                                                              : 0;
    std.flags.usesChromaLr = (restoration.cbframe_restoration_type || restoration.crframe_restoration_type) ? 1 : 0;
    std.flags.apply_grain = grain.apply_grain;
    std.frame_type = static_cast<StdVideoAV1FrameType>(frameType);
    std.OrderHint = picture.order_hint;
    std.primary_ref_frame = picture.primary_ref_frame;
    std.refresh_frame_flags = 0xff;
    std.interpolation_filter = static_cast<StdVideoAV1InterpolationFilter>(picture.interp_filter);
    std.TxMode = static_cast<StdVideoAV1TxMode>(picture.mode_control_fields.bits.tx_mode);
    std.delta_q_res = picture.mode_control_fields.bits.log2_delta_q_res;
    std.delta_lf_res = picture.mode_control_fields.bits.log2_delta_lf_res;
    std.coded_denom = pic.use_superres ? static_cast<uint8_t>(picture.superres_scale_denominator - 9) : 0;
    // OrderHints[LAST..ALTREF]: the order hints of the references the picture names, which are the
    // SavedOrderHints its own decode leaves in its slot.
    for (uint32_t name = STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME; name < STD_VIDEO_AV1_NUM_REF_FRAMES; name++) {
        std.OrderHints[name] = own.SavedOrderHints[name];
    }
    // SkipModeFrame (5.9.22): the nearest forward and backward references, or the two nearest
    // forward ones.
    if (!intra && picture.mode_control_fields.bits.reference_select && seq.enable_order_hint) {
        int32_t forward = -1;
        int32_t backward = -1;
        int32_t forwardHint = 0;
        int32_t backwardHint = 0;
        for (int32_t i = 0; i < static_cast<int32_t>(STD_VIDEO_AV1_REFS_PER_FRAME); i++) {
            const int32_t hint = std.OrderHints[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + i];
            const int32_t distance = RelativeDistance(picture, hint, picture.order_hint);
            if (distance < 0) {
                if ((forward < 0) || (RelativeDistance(picture, hint, forwardHint) > 0)) {
                    forward = i;
                    forwardHint = hint;
                }
            } else if (distance > 0) {
                if ((backward < 0) || (RelativeDistance(picture, hint, backwardHint) < 0)) {
                    backward = i;
                    backwardHint = hint;
                }
            }
        }
        int32_t second = -1;
        if ((forward >= 0) && (backward < 0)) {
            int32_t secondHint = 0;
            for (int32_t i = 0; i < static_cast<int32_t>(STD_VIDEO_AV1_REFS_PER_FRAME); i++) {
                const int32_t hint = std.OrderHints[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + i];
                if ((RelativeDistance(picture, hint, forwardHint) < 0) &&
                    ((second < 0) || (RelativeDistance(picture, hint, secondHint) > 0))) {
                    second = i;
                    secondHint = hint;
                }
            }
        }
        const int32_t other = (backward >= 0) ? backward : second;
        if ((forward >= 0) && (other >= 0)) {
            std.SkipModeFrame[0] = static_cast<uint8_t>(STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + std::min(forward, other));
            std.SkipModeFrame[1] = static_cast<uint8_t>(STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + std::max(forward, other));
        }
    }
    std.pTileInfo = &tileInfo;
    std.pQuantization = &quantization;
    std.pSegmentation = &segmentation;
    std.pLoopFilter = &loopFilter;
    std.pCDEF = &cdef;
    std.pLoopRestoration = &loopRestoration;
    std.pGlobalMotion = &globalMotion;
    std.pFilmGrain = grain.apply_grain ? &filmGrain : nullptr;

    av1.inlineParameters = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_INLINE_SESSION_PARAMETERS_INFO_KHR, nullptr, &sequence};
    av1.info = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR};
    av1.info.pNext = &av1.inlineParameters;
    av1.info.pStdPictureInfo = &std;
    for (uint32_t i = 0; i < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; i++) {
        av1.info.referenceNameSlotIndices[i] = -1;
    }
    av1.info.frameHeaderOffset = 0;
    av1.info.tileCount = tileCount;
    av1.info.pTileOffsets = job->offsets.data();
    av1.info.pTileSizes = job->sizes.data();

    const VkExtent2D codedExtent = job->references.codedExtent;
    vk::video::dec::DecodePacket& packet = job->packet;
    packet.picture.target = current;
    packet.picture.output = (output != VA_INVALID_SURFACE) ? output : vk::video::dec::NoSurface;
    packet.picture.displayWidth = static_cast<int32_t>(codedExtent.width);
    packet.picture.displayHeight = static_cast<int32_t>(codedExtent.height);
    packet.picture.flags.progressiveFrame = 1;
    packet.picture.flags.refPic = 1;
    packet.picture.flags.applyFilmGrain = grain.apply_grain;
    packet.picture.decodePicCount = m_pictureCount++;
    packet.parameterSets.inlineParameterSets = true;
    packet.pCodecPictureInfo = &av1.info;
    packet.setup.pStdReferenceInfo = &job->references.setup.av1;
    packet.setup.codedExtent = codedExtent;
    VkVaFillPacketReferences(job);
    packet.bitstream.size = job->bytes.size();
    packet.bitstream.sliceCount = tileCount;

    vk::video::dec::DecodeFormat& format = job->format;
    format.codec = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
    format.codecProfile = picture.profile;
    format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    format.lumaBitDepth = VkVaBitDepthFlag(bitDepth);
    format.chromaBitDepth = VkVaBitDepthFlag(bitDepth);
    format.lumaBitDepthMinus8 = static_cast<uint8_t>(bitDepth - 8);
    format.chromaBitDepthMinus8 = static_cast<uint8_t>(bitDepth - 8);
    format.filmGrain = seq.film_grain_params_present;
    format.codedExtent = codedExtent;
    format.displayArea = {{0, 0}, codedExtent};
    format.minPictureCount = STD_VIDEO_AV1_NUM_REF_FRAMES + 1;
    format.progressive = true;
    return VA_STATUS_SUCCESS;
}

}  // namespace

std::unique_ptr<VkVaDecodeTranslator> CreateAV1Translator(VAProfile) { return std::make_unique<VkVaAV1Translator>(); }

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
