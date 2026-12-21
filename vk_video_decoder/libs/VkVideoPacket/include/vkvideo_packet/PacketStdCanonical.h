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

// Written by scripts/generate_std_canonical.py from the Vulkan Video Std headers: do not edit.
//
// Canonicalize(s, &c) zeroes c and copies the named members of s only: the copy holds no padding,
// no unused flag bits and no reserved field. Pointers are copied as they are. The size checks hold in
// 64-bit builds only: a structure that holds a pointer is smaller in a 32-bit build.

#ifndef VKVIDEO_PACKET_STD_CANONICAL_H_
#define VKVIDEO_PACKET_STD_CANONICAL_H_

#include <cstddef>
#include <cstring>

#include "vulkan/vulkan.h"

namespace vk {
namespace video {
namespace packet {

// Values that are not structures are copied as they are.
template <typename T>
inline void Canonicalize(const T& s, T* c) {
    *c = s;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264SpsVuiFlags) == 4,
              "StdVideoH264SpsVuiFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264SpsVuiFlags& s, StdVideoH264SpsVuiFlags* c) {
    memset(c, 0, sizeof(*c));
    c->aspect_ratio_info_present_flag = s.aspect_ratio_info_present_flag;
    c->overscan_info_present_flag = s.overscan_info_present_flag;
    c->overscan_appropriate_flag = s.overscan_appropriate_flag;
    c->video_signal_type_present_flag = s.video_signal_type_present_flag;
    c->video_full_range_flag = s.video_full_range_flag;
    c->color_description_present_flag = s.color_description_present_flag;
    c->chroma_loc_info_present_flag = s.chroma_loc_info_present_flag;
    c->timing_info_present_flag = s.timing_info_present_flag;
    c->fixed_frame_rate_flag = s.fixed_frame_rate_flag;
    c->bitstream_restriction_flag = s.bitstream_restriction_flag;
    c->nal_hrd_parameters_present_flag = s.nal_hrd_parameters_present_flag;
    c->vcl_hrd_parameters_present_flag = s.vcl_hrd_parameters_present_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264HrdParameters) == 308,
              "StdVideoH264HrdParameters changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264HrdParameters& s, StdVideoH264HrdParameters* c) {
    memset(c, 0, sizeof(*c));
    c->cpb_cnt_minus1 = s.cpb_cnt_minus1;
    c->bit_rate_scale = s.bit_rate_scale;
    c->cpb_size_scale = s.cpb_size_scale;
    memcpy(c->bit_rate_value_minus1, s.bit_rate_value_minus1, sizeof(c->bit_rate_value_minus1));
    memcpy(c->cpb_size_value_minus1, s.cpb_size_value_minus1, sizeof(c->cpb_size_value_minus1));
    memcpy(c->cbr_flag, s.cbr_flag, sizeof(c->cbr_flag));
    c->initial_cpb_removal_delay_length_minus1 = s.initial_cpb_removal_delay_length_minus1;
    c->cpb_removal_delay_length_minus1 = s.cpb_removal_delay_length_minus1;
    c->dpb_output_delay_length_minus1 = s.dpb_output_delay_length_minus1;
    c->time_offset_length = s.time_offset_length;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264SequenceParameterSetVui) == 40,
              "StdVideoH264SequenceParameterSetVui changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264SequenceParameterSetVui& s, StdVideoH264SequenceParameterSetVui* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->aspect_ratio_idc = s.aspect_ratio_idc;
    c->sar_width = s.sar_width;
    c->sar_height = s.sar_height;
    c->video_format = s.video_format;
    c->colour_primaries = s.colour_primaries;
    c->transfer_characteristics = s.transfer_characteristics;
    c->matrix_coefficients = s.matrix_coefficients;
    c->num_units_in_tick = s.num_units_in_tick;
    c->time_scale = s.time_scale;
    c->max_num_reorder_frames = s.max_num_reorder_frames;
    c->max_dec_frame_buffering = s.max_dec_frame_buffering;
    c->chroma_sample_loc_type_top_field = s.chroma_sample_loc_type_top_field;
    c->chroma_sample_loc_type_bottom_field = s.chroma_sample_loc_type_bottom_field;
    c->pHrdParameters = s.pHrdParameters;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264SpsFlags) == 4,
              "StdVideoH264SpsFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264SpsFlags& s, StdVideoH264SpsFlags* c) {
    memset(c, 0, sizeof(*c));
    c->constraint_set0_flag = s.constraint_set0_flag;
    c->constraint_set1_flag = s.constraint_set1_flag;
    c->constraint_set2_flag = s.constraint_set2_flag;
    c->constraint_set3_flag = s.constraint_set3_flag;
    c->constraint_set4_flag = s.constraint_set4_flag;
    c->constraint_set5_flag = s.constraint_set5_flag;
    c->direct_8x8_inference_flag = s.direct_8x8_inference_flag;
    c->mb_adaptive_frame_field_flag = s.mb_adaptive_frame_field_flag;
    c->frame_mbs_only_flag = s.frame_mbs_only_flag;
    c->delta_pic_order_always_zero_flag = s.delta_pic_order_always_zero_flag;
    c->separate_colour_plane_flag = s.separate_colour_plane_flag;
    c->gaps_in_frame_num_value_allowed_flag = s.gaps_in_frame_num_value_allowed_flag;
    c->qpprime_y_zero_transform_bypass_flag = s.qpprime_y_zero_transform_bypass_flag;
    c->frame_cropping_flag = s.frame_cropping_flag;
    c->seq_scaling_matrix_present_flag = s.seq_scaling_matrix_present_flag;
    c->vui_parameters_present_flag = s.vui_parameters_present_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264ScalingLists) == 484,
              "StdVideoH264ScalingLists changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264ScalingLists& s, StdVideoH264ScalingLists* c) {
    memset(c, 0, sizeof(*c));
    c->scaling_list_present_mask = s.scaling_list_present_mask;
    c->use_default_scaling_matrix_mask = s.use_default_scaling_matrix_mask;
    memcpy(c->ScalingList4x4, s.ScalingList4x4, sizeof(c->ScalingList4x4));
    memcpy(c->ScalingList8x8, s.ScalingList8x8, sizeof(c->ScalingList8x8));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264SequenceParameterSet) == 88,
              "StdVideoH264SequenceParameterSet changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264SequenceParameterSet& s, StdVideoH264SequenceParameterSet* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->profile_idc = s.profile_idc;
    c->level_idc = s.level_idc;
    c->chroma_format_idc = s.chroma_format_idc;
    c->seq_parameter_set_id = s.seq_parameter_set_id;
    c->bit_depth_luma_minus8 = s.bit_depth_luma_minus8;
    c->bit_depth_chroma_minus8 = s.bit_depth_chroma_minus8;
    c->log2_max_frame_num_minus4 = s.log2_max_frame_num_minus4;
    c->pic_order_cnt_type = s.pic_order_cnt_type;
    c->offset_for_non_ref_pic = s.offset_for_non_ref_pic;
    c->offset_for_top_to_bottom_field = s.offset_for_top_to_bottom_field;
    c->log2_max_pic_order_cnt_lsb_minus4 = s.log2_max_pic_order_cnt_lsb_minus4;
    c->num_ref_frames_in_pic_order_cnt_cycle = s.num_ref_frames_in_pic_order_cnt_cycle;
    c->max_num_ref_frames = s.max_num_ref_frames;
    c->pic_width_in_mbs_minus1 = s.pic_width_in_mbs_minus1;
    c->pic_height_in_map_units_minus1 = s.pic_height_in_map_units_minus1;
    c->frame_crop_left_offset = s.frame_crop_left_offset;
    c->frame_crop_right_offset = s.frame_crop_right_offset;
    c->frame_crop_top_offset = s.frame_crop_top_offset;
    c->frame_crop_bottom_offset = s.frame_crop_bottom_offset;
    c->pOffsetForRefFrame = s.pOffsetForRefFrame;
    c->pScalingLists = s.pScalingLists;
    c->pSequenceParameterSetVui = s.pSequenceParameterSetVui;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264PpsFlags) == 4,
              "StdVideoH264PpsFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264PpsFlags& s, StdVideoH264PpsFlags* c) {
    memset(c, 0, sizeof(*c));
    c->transform_8x8_mode_flag = s.transform_8x8_mode_flag;
    c->redundant_pic_cnt_present_flag = s.redundant_pic_cnt_present_flag;
    c->constrained_intra_pred_flag = s.constrained_intra_pred_flag;
    c->deblocking_filter_control_present_flag = s.deblocking_filter_control_present_flag;
    c->weighted_pred_flag = s.weighted_pred_flag;
    c->bottom_field_pic_order_in_frame_present_flag = s.bottom_field_pic_order_in_frame_present_flag;
    c->entropy_coding_mode_flag = s.entropy_coding_mode_flag;
    c->pic_scaling_matrix_present_flag = s.pic_scaling_matrix_present_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH264PictureParameterSet) == 24,
              "StdVideoH264PictureParameterSet changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH264PictureParameterSet& s, StdVideoH264PictureParameterSet* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->seq_parameter_set_id = s.seq_parameter_set_id;
    c->pic_parameter_set_id = s.pic_parameter_set_id;
    c->num_ref_idx_l0_default_active_minus1 = s.num_ref_idx_l0_default_active_minus1;
    c->num_ref_idx_l1_default_active_minus1 = s.num_ref_idx_l1_default_active_minus1;
    c->weighted_bipred_idc = s.weighted_bipred_idc;
    c->pic_init_qp_minus26 = s.pic_init_qp_minus26;
    c->pic_init_qs_minus26 = s.pic_init_qs_minus26;
    c->chroma_qp_index_offset = s.chroma_qp_index_offset;
    c->second_chroma_qp_index_offset = s.second_chroma_qp_index_offset;
    c->pScalingLists = s.pScalingLists;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH264PictureInfoFlags) == 4,
              "StdVideoDecodeH264PictureInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH264PictureInfoFlags& s, StdVideoDecodeH264PictureInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->field_pic_flag = s.field_pic_flag;
    c->is_intra = s.is_intra;
    c->IdrPicFlag = s.IdrPicFlag;
    c->bottom_field_flag = s.bottom_field_flag;
    c->is_reference = s.is_reference;
    c->complementary_field_pair = s.complementary_field_pair;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH264PictureInfo) == 20,
              "StdVideoDecodeH264PictureInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH264PictureInfo& s, StdVideoDecodeH264PictureInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->seq_parameter_set_id = s.seq_parameter_set_id;
    c->pic_parameter_set_id = s.pic_parameter_set_id;
    c->frame_num = s.frame_num;
    c->idr_pic_id = s.idr_pic_id;
    memcpy(c->PicOrderCnt, s.PicOrderCnt, sizeof(c->PicOrderCnt));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH264ReferenceInfoFlags) == 4,
              "StdVideoDecodeH264ReferenceInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH264ReferenceInfoFlags& s, StdVideoDecodeH264ReferenceInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->top_field_flag = s.top_field_flag;
    c->bottom_field_flag = s.bottom_field_flag;
    c->used_for_long_term_reference = s.used_for_long_term_reference;
    c->is_non_existing = s.is_non_existing;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH264ReferenceInfo) == 16,
              "StdVideoDecodeH264ReferenceInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH264ReferenceInfo& s, StdVideoDecodeH264ReferenceInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->FrameNum = s.FrameNum;
    memcpy(c->PicOrderCnt, s.PicOrderCnt, sizeof(c->PicOrderCnt));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265DecPicBufMgr) == 44,
              "StdVideoH265DecPicBufMgr changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265DecPicBufMgr& s, StdVideoH265DecPicBufMgr* c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->max_latency_increase_plus1, s.max_latency_increase_plus1, sizeof(c->max_latency_increase_plus1));
    memcpy(c->max_dec_pic_buffering_minus1, s.max_dec_pic_buffering_minus1, sizeof(c->max_dec_pic_buffering_minus1));
    memcpy(c->max_num_reorder_pics, s.max_num_reorder_pics, sizeof(c->max_num_reorder_pics));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265SubLayerHrdParameters) == 516,
              "StdVideoH265SubLayerHrdParameters changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265SubLayerHrdParameters& s, StdVideoH265SubLayerHrdParameters* c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->bit_rate_value_minus1, s.bit_rate_value_minus1, sizeof(c->bit_rate_value_minus1));
    memcpy(c->cpb_size_value_minus1, s.cpb_size_value_minus1, sizeof(c->cpb_size_value_minus1));
    memcpy(c->cpb_size_du_value_minus1, s.cpb_size_du_value_minus1, sizeof(c->cpb_size_du_value_minus1));
    memcpy(c->bit_rate_du_value_minus1, s.bit_rate_du_value_minus1, sizeof(c->bit_rate_du_value_minus1));
    c->cbr_flag = s.cbr_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265HrdFlags) == 4,
              "StdVideoH265HrdFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265HrdFlags& s, StdVideoH265HrdFlags* c) {
    memset(c, 0, sizeof(*c));
    c->nal_hrd_parameters_present_flag = s.nal_hrd_parameters_present_flag;
    c->vcl_hrd_parameters_present_flag = s.vcl_hrd_parameters_present_flag;
    c->sub_pic_hrd_params_present_flag = s.sub_pic_hrd_params_present_flag;
    c->sub_pic_cpb_params_in_pic_timing_sei_flag = s.sub_pic_cpb_params_in_pic_timing_sei_flag;
    c->fixed_pic_rate_general_flag = s.fixed_pic_rate_general_flag;
    c->fixed_pic_rate_within_cvs_flag = s.fixed_pic_rate_within_cvs_flag;
    c->low_delay_hrd_flag = s.low_delay_hrd_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265HrdParameters) == 56,
              "StdVideoH265HrdParameters changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265HrdParameters& s, StdVideoH265HrdParameters* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->tick_divisor_minus2 = s.tick_divisor_minus2;
    c->du_cpb_removal_delay_increment_length_minus1 = s.du_cpb_removal_delay_increment_length_minus1;
    c->dpb_output_delay_du_length_minus1 = s.dpb_output_delay_du_length_minus1;
    c->bit_rate_scale = s.bit_rate_scale;
    c->cpb_size_scale = s.cpb_size_scale;
    c->cpb_size_du_scale = s.cpb_size_du_scale;
    c->initial_cpb_removal_delay_length_minus1 = s.initial_cpb_removal_delay_length_minus1;
    c->au_cpb_removal_delay_length_minus1 = s.au_cpb_removal_delay_length_minus1;
    c->dpb_output_delay_length_minus1 = s.dpb_output_delay_length_minus1;
    memcpy(c->cpb_cnt_minus1, s.cpb_cnt_minus1, sizeof(c->cpb_cnt_minus1));
    memcpy(c->elemental_duration_in_tc_minus1, s.elemental_duration_in_tc_minus1, sizeof(c->elemental_duration_in_tc_minus1));
    c->pSubLayerHrdParametersNal = s.pSubLayerHrdParametersNal;
    c->pSubLayerHrdParametersVcl = s.pSubLayerHrdParametersVcl;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265VpsFlags) == 4,
              "StdVideoH265VpsFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265VpsFlags& s, StdVideoH265VpsFlags* c) {
    memset(c, 0, sizeof(*c));
    c->vps_temporal_id_nesting_flag = s.vps_temporal_id_nesting_flag;
    c->vps_sub_layer_ordering_info_present_flag = s.vps_sub_layer_ordering_info_present_flag;
    c->vps_timing_info_present_flag = s.vps_timing_info_present_flag;
    c->vps_poc_proportional_to_timing_flag = s.vps_poc_proportional_to_timing_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265ProfileTierLevelFlags) == 4,
              "StdVideoH265ProfileTierLevelFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265ProfileTierLevelFlags& s, StdVideoH265ProfileTierLevelFlags* c) {
    memset(c, 0, sizeof(*c));
    c->general_tier_flag = s.general_tier_flag;
    c->general_progressive_source_flag = s.general_progressive_source_flag;
    c->general_interlaced_source_flag = s.general_interlaced_source_flag;
    c->general_non_packed_constraint_flag = s.general_non_packed_constraint_flag;
    c->general_frame_only_constraint_flag = s.general_frame_only_constraint_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265ProfileTierLevel) == 12,
              "StdVideoH265ProfileTierLevel changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265ProfileTierLevel& s, StdVideoH265ProfileTierLevel* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->general_profile_idc = s.general_profile_idc;
    c->general_level_idc = s.general_level_idc;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265VideoParameterSet) == 48,
              "StdVideoH265VideoParameterSet changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265VideoParameterSet& s, StdVideoH265VideoParameterSet* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->vps_video_parameter_set_id = s.vps_video_parameter_set_id;
    c->vps_max_sub_layers_minus1 = s.vps_max_sub_layers_minus1;
    c->vps_num_units_in_tick = s.vps_num_units_in_tick;
    c->vps_time_scale = s.vps_time_scale;
    c->vps_num_ticks_poc_diff_one_minus1 = s.vps_num_ticks_poc_diff_one_minus1;
    c->pDecPicBufMgr = s.pDecPicBufMgr;
    c->pHrdParameters = s.pHrdParameters;
    c->pProfileTierLevel = s.pProfileTierLevel;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265ScalingLists) == 1000,
              "StdVideoH265ScalingLists changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265ScalingLists& s, StdVideoH265ScalingLists* c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->ScalingList4x4, s.ScalingList4x4, sizeof(c->ScalingList4x4));
    memcpy(c->ScalingList8x8, s.ScalingList8x8, sizeof(c->ScalingList8x8));
    memcpy(c->ScalingList16x16, s.ScalingList16x16, sizeof(c->ScalingList16x16));
    memcpy(c->ScalingList32x32, s.ScalingList32x32, sizeof(c->ScalingList32x32));
    memcpy(c->ScalingListDCCoef16x16, s.ScalingListDCCoef16x16, sizeof(c->ScalingListDCCoef16x16));
    memcpy(c->ScalingListDCCoef32x32, s.ScalingListDCCoef32x32, sizeof(c->ScalingListDCCoef32x32));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265SpsVuiFlags) == 4,
              "StdVideoH265SpsVuiFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265SpsVuiFlags& s, StdVideoH265SpsVuiFlags* c) {
    memset(c, 0, sizeof(*c));
    c->aspect_ratio_info_present_flag = s.aspect_ratio_info_present_flag;
    c->overscan_info_present_flag = s.overscan_info_present_flag;
    c->overscan_appropriate_flag = s.overscan_appropriate_flag;
    c->video_signal_type_present_flag = s.video_signal_type_present_flag;
    c->video_full_range_flag = s.video_full_range_flag;
    c->colour_description_present_flag = s.colour_description_present_flag;
    c->chroma_loc_info_present_flag = s.chroma_loc_info_present_flag;
    c->neutral_chroma_indication_flag = s.neutral_chroma_indication_flag;
    c->field_seq_flag = s.field_seq_flag;
    c->frame_field_info_present_flag = s.frame_field_info_present_flag;
    c->default_display_window_flag = s.default_display_window_flag;
    c->vui_timing_info_present_flag = s.vui_timing_info_present_flag;
    c->vui_poc_proportional_to_timing_flag = s.vui_poc_proportional_to_timing_flag;
    c->vui_hrd_parameters_present_flag = s.vui_hrd_parameters_present_flag;
    c->bitstream_restriction_flag = s.bitstream_restriction_flag;
    c->tiles_fixed_structure_flag = s.tiles_fixed_structure_flag;
    c->motion_vectors_over_pic_boundaries_flag = s.motion_vectors_over_pic_boundaries_flag;
    c->restricted_ref_pic_lists_flag = s.restricted_ref_pic_lists_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265SequenceParameterSetVui) == 56,
              "StdVideoH265SequenceParameterSetVui changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265SequenceParameterSetVui& s, StdVideoH265SequenceParameterSetVui* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->aspect_ratio_idc = s.aspect_ratio_idc;
    c->sar_width = s.sar_width;
    c->sar_height = s.sar_height;
    c->video_format = s.video_format;
    c->colour_primaries = s.colour_primaries;
    c->transfer_characteristics = s.transfer_characteristics;
    c->matrix_coeffs = s.matrix_coeffs;
    c->chroma_sample_loc_type_top_field = s.chroma_sample_loc_type_top_field;
    c->chroma_sample_loc_type_bottom_field = s.chroma_sample_loc_type_bottom_field;
    c->def_disp_win_left_offset = s.def_disp_win_left_offset;
    c->def_disp_win_right_offset = s.def_disp_win_right_offset;
    c->def_disp_win_top_offset = s.def_disp_win_top_offset;
    c->def_disp_win_bottom_offset = s.def_disp_win_bottom_offset;
    c->vui_num_units_in_tick = s.vui_num_units_in_tick;
    c->vui_time_scale = s.vui_time_scale;
    c->vui_num_ticks_poc_diff_one_minus1 = s.vui_num_ticks_poc_diff_one_minus1;
    c->min_spatial_segmentation_idc = s.min_spatial_segmentation_idc;
    c->max_bytes_per_pic_denom = s.max_bytes_per_pic_denom;
    c->max_bits_per_min_cu_denom = s.max_bits_per_min_cu_denom;
    c->log2_max_mv_length_horizontal = s.log2_max_mv_length_horizontal;
    c->log2_max_mv_length_vertical = s.log2_max_mv_length_vertical;
    c->pHrdParameters = s.pHrdParameters;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265PredictorPaletteEntries) == 768,
              "StdVideoH265PredictorPaletteEntries changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265PredictorPaletteEntries& s, StdVideoH265PredictorPaletteEntries* c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->PredictorPaletteEntries, s.PredictorPaletteEntries, sizeof(c->PredictorPaletteEntries));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265SpsFlags) == 4,
              "StdVideoH265SpsFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265SpsFlags& s, StdVideoH265SpsFlags* c) {
    memset(c, 0, sizeof(*c));
    c->sps_temporal_id_nesting_flag = s.sps_temporal_id_nesting_flag;
    c->separate_colour_plane_flag = s.separate_colour_plane_flag;
    c->conformance_window_flag = s.conformance_window_flag;
    c->sps_sub_layer_ordering_info_present_flag = s.sps_sub_layer_ordering_info_present_flag;
    c->scaling_list_enabled_flag = s.scaling_list_enabled_flag;
    c->sps_scaling_list_data_present_flag = s.sps_scaling_list_data_present_flag;
    c->amp_enabled_flag = s.amp_enabled_flag;
    c->sample_adaptive_offset_enabled_flag = s.sample_adaptive_offset_enabled_flag;
    c->pcm_enabled_flag = s.pcm_enabled_flag;
    c->pcm_loop_filter_disabled_flag = s.pcm_loop_filter_disabled_flag;
    c->long_term_ref_pics_present_flag = s.long_term_ref_pics_present_flag;
    c->sps_temporal_mvp_enabled_flag = s.sps_temporal_mvp_enabled_flag;
    c->strong_intra_smoothing_enabled_flag = s.strong_intra_smoothing_enabled_flag;
    c->vui_parameters_present_flag = s.vui_parameters_present_flag;
    c->sps_extension_present_flag = s.sps_extension_present_flag;
    c->sps_range_extension_flag = s.sps_range_extension_flag;
    c->transform_skip_rotation_enabled_flag = s.transform_skip_rotation_enabled_flag;
    c->transform_skip_context_enabled_flag = s.transform_skip_context_enabled_flag;
    c->implicit_rdpcm_enabled_flag = s.implicit_rdpcm_enabled_flag;
    c->explicit_rdpcm_enabled_flag = s.explicit_rdpcm_enabled_flag;
    c->extended_precision_processing_flag = s.extended_precision_processing_flag;
    c->intra_smoothing_disabled_flag = s.intra_smoothing_disabled_flag;
    c->high_precision_offsets_enabled_flag = s.high_precision_offsets_enabled_flag;
    c->persistent_rice_adaptation_enabled_flag = s.persistent_rice_adaptation_enabled_flag;
    c->cabac_bypass_alignment_enabled_flag = s.cabac_bypass_alignment_enabled_flag;
    c->sps_scc_extension_flag = s.sps_scc_extension_flag;
    c->sps_curr_pic_ref_enabled_flag = s.sps_curr_pic_ref_enabled_flag;
    c->palette_mode_enabled_flag = s.palette_mode_enabled_flag;
    c->sps_palette_predictor_initializers_present_flag = s.sps_palette_predictor_initializers_present_flag;
    c->intra_boundary_filtering_disabled_flag = s.intra_boundary_filtering_disabled_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265ShortTermRefPicSetFlags) == 4,
              "StdVideoH265ShortTermRefPicSetFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265ShortTermRefPicSetFlags& s, StdVideoH265ShortTermRefPicSetFlags* c) {
    memset(c, 0, sizeof(*c));
    c->inter_ref_pic_set_prediction_flag = s.inter_ref_pic_set_prediction_flag;
    c->delta_rps_sign = s.delta_rps_sign;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265ShortTermRefPicSet) == 88,
              "StdVideoH265ShortTermRefPicSet changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265ShortTermRefPicSet& s, StdVideoH265ShortTermRefPicSet* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->delta_idx_minus1 = s.delta_idx_minus1;
    c->use_delta_flag = s.use_delta_flag;
    c->abs_delta_rps_minus1 = s.abs_delta_rps_minus1;
    c->used_by_curr_pic_flag = s.used_by_curr_pic_flag;
    c->used_by_curr_pic_s0_flag = s.used_by_curr_pic_s0_flag;
    c->used_by_curr_pic_s1_flag = s.used_by_curr_pic_s1_flag;
    c->num_negative_pics = s.num_negative_pics;
    c->num_positive_pics = s.num_positive_pics;
    memcpy(c->delta_poc_s0_minus1, s.delta_poc_s0_minus1, sizeof(c->delta_poc_s0_minus1));
    memcpy(c->delta_poc_s1_minus1, s.delta_poc_s1_minus1, sizeof(c->delta_poc_s1_minus1));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265LongTermRefPicsSps) == 132,
              "StdVideoH265LongTermRefPicsSps changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265LongTermRefPicsSps& s, StdVideoH265LongTermRefPicsSps* c) {
    memset(c, 0, sizeof(*c));
    c->used_by_curr_pic_lt_sps_flag = s.used_by_curr_pic_lt_sps_flag;
    memcpy(c->lt_ref_pic_poc_lsb_sps, s.lt_ref_pic_poc_lsb_sps, sizeof(c->lt_ref_pic_poc_lsb_sps));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265SequenceParameterSet) == 112,
              "StdVideoH265SequenceParameterSet changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265SequenceParameterSet& s, StdVideoH265SequenceParameterSet* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->chroma_format_idc = s.chroma_format_idc;
    c->pic_width_in_luma_samples = s.pic_width_in_luma_samples;
    c->pic_height_in_luma_samples = s.pic_height_in_luma_samples;
    c->sps_video_parameter_set_id = s.sps_video_parameter_set_id;
    c->sps_max_sub_layers_minus1 = s.sps_max_sub_layers_minus1;
    c->sps_seq_parameter_set_id = s.sps_seq_parameter_set_id;
    c->bit_depth_luma_minus8 = s.bit_depth_luma_minus8;
    c->bit_depth_chroma_minus8 = s.bit_depth_chroma_minus8;
    c->log2_max_pic_order_cnt_lsb_minus4 = s.log2_max_pic_order_cnt_lsb_minus4;
    c->log2_min_luma_coding_block_size_minus3 = s.log2_min_luma_coding_block_size_minus3;
    c->log2_diff_max_min_luma_coding_block_size = s.log2_diff_max_min_luma_coding_block_size;
    c->log2_min_luma_transform_block_size_minus2 = s.log2_min_luma_transform_block_size_minus2;
    c->log2_diff_max_min_luma_transform_block_size = s.log2_diff_max_min_luma_transform_block_size;
    c->max_transform_hierarchy_depth_inter = s.max_transform_hierarchy_depth_inter;
    c->max_transform_hierarchy_depth_intra = s.max_transform_hierarchy_depth_intra;
    c->num_short_term_ref_pic_sets = s.num_short_term_ref_pic_sets;
    c->num_long_term_ref_pics_sps = s.num_long_term_ref_pics_sps;
    c->pcm_sample_bit_depth_luma_minus1 = s.pcm_sample_bit_depth_luma_minus1;
    c->pcm_sample_bit_depth_chroma_minus1 = s.pcm_sample_bit_depth_chroma_minus1;
    c->log2_min_pcm_luma_coding_block_size_minus3 = s.log2_min_pcm_luma_coding_block_size_minus3;
    c->log2_diff_max_min_pcm_luma_coding_block_size = s.log2_diff_max_min_pcm_luma_coding_block_size;
    c->palette_max_size = s.palette_max_size;
    c->delta_palette_max_predictor_size = s.delta_palette_max_predictor_size;
    c->motion_vector_resolution_control_idc = s.motion_vector_resolution_control_idc;
    c->sps_num_palette_predictor_initializers_minus1 = s.sps_num_palette_predictor_initializers_minus1;
    c->conf_win_left_offset = s.conf_win_left_offset;
    c->conf_win_right_offset = s.conf_win_right_offset;
    c->conf_win_top_offset = s.conf_win_top_offset;
    c->conf_win_bottom_offset = s.conf_win_bottom_offset;
    c->pProfileTierLevel = s.pProfileTierLevel;
    c->pDecPicBufMgr = s.pDecPicBufMgr;
    c->pScalingLists = s.pScalingLists;
    c->pShortTermRefPicSet = s.pShortTermRefPicSet;
    c->pLongTermRefPicsSps = s.pLongTermRefPicsSps;
    c->pSequenceParameterSetVui = s.pSequenceParameterSetVui;
    c->pPredictorPaletteEntries = s.pPredictorPaletteEntries;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265PpsFlags) == 4,
              "StdVideoH265PpsFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265PpsFlags& s, StdVideoH265PpsFlags* c) {
    memset(c, 0, sizeof(*c));
    c->dependent_slice_segments_enabled_flag = s.dependent_slice_segments_enabled_flag;
    c->output_flag_present_flag = s.output_flag_present_flag;
    c->sign_data_hiding_enabled_flag = s.sign_data_hiding_enabled_flag;
    c->cabac_init_present_flag = s.cabac_init_present_flag;
    c->constrained_intra_pred_flag = s.constrained_intra_pred_flag;
    c->transform_skip_enabled_flag = s.transform_skip_enabled_flag;
    c->cu_qp_delta_enabled_flag = s.cu_qp_delta_enabled_flag;
    c->pps_slice_chroma_qp_offsets_present_flag = s.pps_slice_chroma_qp_offsets_present_flag;
    c->weighted_pred_flag = s.weighted_pred_flag;
    c->weighted_bipred_flag = s.weighted_bipred_flag;
    c->transquant_bypass_enabled_flag = s.transquant_bypass_enabled_flag;
    c->tiles_enabled_flag = s.tiles_enabled_flag;
    c->entropy_coding_sync_enabled_flag = s.entropy_coding_sync_enabled_flag;
    c->uniform_spacing_flag = s.uniform_spacing_flag;
    c->loop_filter_across_tiles_enabled_flag = s.loop_filter_across_tiles_enabled_flag;
    c->pps_loop_filter_across_slices_enabled_flag = s.pps_loop_filter_across_slices_enabled_flag;
    c->deblocking_filter_control_present_flag = s.deblocking_filter_control_present_flag;
    c->deblocking_filter_override_enabled_flag = s.deblocking_filter_override_enabled_flag;
    c->pps_deblocking_filter_disabled_flag = s.pps_deblocking_filter_disabled_flag;
    c->pps_scaling_list_data_present_flag = s.pps_scaling_list_data_present_flag;
    c->lists_modification_present_flag = s.lists_modification_present_flag;
    c->slice_segment_header_extension_present_flag = s.slice_segment_header_extension_present_flag;
    c->pps_extension_present_flag = s.pps_extension_present_flag;
    c->cross_component_prediction_enabled_flag = s.cross_component_prediction_enabled_flag;
    c->chroma_qp_offset_list_enabled_flag = s.chroma_qp_offset_list_enabled_flag;
    c->pps_curr_pic_ref_enabled_flag = s.pps_curr_pic_ref_enabled_flag;
    c->residual_adaptive_colour_transform_enabled_flag = s.residual_adaptive_colour_transform_enabled_flag;
    c->pps_slice_act_qp_offsets_present_flag = s.pps_slice_act_qp_offsets_present_flag;
    c->pps_palette_predictor_initializers_present_flag = s.pps_palette_predictor_initializers_present_flag;
    c->monochrome_palette_flag = s.monochrome_palette_flag;
    c->pps_range_extension_flag = s.pps_range_extension_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoH265PictureParameterSet) == 144,
              "StdVideoH265PictureParameterSet changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoH265PictureParameterSet& s, StdVideoH265PictureParameterSet* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->pps_pic_parameter_set_id = s.pps_pic_parameter_set_id;
    c->pps_seq_parameter_set_id = s.pps_seq_parameter_set_id;
    c->sps_video_parameter_set_id = s.sps_video_parameter_set_id;
    c->num_extra_slice_header_bits = s.num_extra_slice_header_bits;
    c->num_ref_idx_l0_default_active_minus1 = s.num_ref_idx_l0_default_active_minus1;
    c->num_ref_idx_l1_default_active_minus1 = s.num_ref_idx_l1_default_active_minus1;
    c->init_qp_minus26 = s.init_qp_minus26;
    c->diff_cu_qp_delta_depth = s.diff_cu_qp_delta_depth;
    c->pps_cb_qp_offset = s.pps_cb_qp_offset;
    c->pps_cr_qp_offset = s.pps_cr_qp_offset;
    c->pps_beta_offset_div2 = s.pps_beta_offset_div2;
    c->pps_tc_offset_div2 = s.pps_tc_offset_div2;
    c->log2_parallel_merge_level_minus2 = s.log2_parallel_merge_level_minus2;
    c->log2_max_transform_skip_block_size_minus2 = s.log2_max_transform_skip_block_size_minus2;
    c->diff_cu_chroma_qp_offset_depth = s.diff_cu_chroma_qp_offset_depth;
    c->chroma_qp_offset_list_len_minus1 = s.chroma_qp_offset_list_len_minus1;
    memcpy(c->cb_qp_offset_list, s.cb_qp_offset_list, sizeof(c->cb_qp_offset_list));
    memcpy(c->cr_qp_offset_list, s.cr_qp_offset_list, sizeof(c->cr_qp_offset_list));
    c->log2_sao_offset_scale_luma = s.log2_sao_offset_scale_luma;
    c->log2_sao_offset_scale_chroma = s.log2_sao_offset_scale_chroma;
    c->pps_act_y_qp_offset_plus5 = s.pps_act_y_qp_offset_plus5;
    c->pps_act_cb_qp_offset_plus5 = s.pps_act_cb_qp_offset_plus5;
    c->pps_act_cr_qp_offset_plus3 = s.pps_act_cr_qp_offset_plus3;
    c->pps_num_palette_predictor_initializers = s.pps_num_palette_predictor_initializers;
    c->luma_bit_depth_entry_minus8 = s.luma_bit_depth_entry_minus8;
    c->chroma_bit_depth_entry_minus8 = s.chroma_bit_depth_entry_minus8;
    c->num_tile_columns_minus1 = s.num_tile_columns_minus1;
    c->num_tile_rows_minus1 = s.num_tile_rows_minus1;
    memcpy(c->column_width_minus1, s.column_width_minus1, sizeof(c->column_width_minus1));
    memcpy(c->row_height_minus1, s.row_height_minus1, sizeof(c->row_height_minus1));
    c->pScalingLists = s.pScalingLists;
    c->pPredictorPaletteEntries = s.pPredictorPaletteEntries;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH265PictureInfoFlags) == 4,
              "StdVideoDecodeH265PictureInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH265PictureInfoFlags& s, StdVideoDecodeH265PictureInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->IrapPicFlag = s.IrapPicFlag;
    c->IdrPicFlag = s.IdrPicFlag;
    c->IsReference = s.IsReference;
    c->short_term_ref_pic_set_sps_flag = s.short_term_ref_pic_set_sps_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH265PictureInfo) == 40,
              "StdVideoDecodeH265PictureInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH265PictureInfo& s, StdVideoDecodeH265PictureInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->sps_video_parameter_set_id = s.sps_video_parameter_set_id;
    c->pps_seq_parameter_set_id = s.pps_seq_parameter_set_id;
    c->pps_pic_parameter_set_id = s.pps_pic_parameter_set_id;
    c->NumDeltaPocsOfRefRpsIdx = s.NumDeltaPocsOfRefRpsIdx;
    c->PicOrderCntVal = s.PicOrderCntVal;
    c->NumBitsForSTRefPicSetInSlice = s.NumBitsForSTRefPicSetInSlice;
    memcpy(c->RefPicSetStCurrBefore, s.RefPicSetStCurrBefore, sizeof(c->RefPicSetStCurrBefore));
    memcpy(c->RefPicSetStCurrAfter, s.RefPicSetStCurrAfter, sizeof(c->RefPicSetStCurrAfter));
    memcpy(c->RefPicSetLtCurr, s.RefPicSetLtCurr, sizeof(c->RefPicSetLtCurr));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH265ReferenceInfoFlags) == 4,
              "StdVideoDecodeH265ReferenceInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH265ReferenceInfoFlags& s, StdVideoDecodeH265ReferenceInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->used_for_long_term_reference = s.used_for_long_term_reference;
    c->unused_for_reference = s.unused_for_reference;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeH265ReferenceInfo) == 8,
              "StdVideoDecodeH265ReferenceInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeH265ReferenceInfo& s, StdVideoDecodeH265ReferenceInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->PicOrderCntVal = s.PicOrderCntVal;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1ColorConfigFlags) == 4,
              "StdVideoAV1ColorConfigFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1ColorConfigFlags& s, StdVideoAV1ColorConfigFlags* c) {
    memset(c, 0, sizeof(*c));
    c->mono_chrome = s.mono_chrome;
    c->color_range = s.color_range;
    c->separate_uv_delta_q = s.separate_uv_delta_q;
    c->color_description_present_flag = s.color_description_present_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1ColorConfig) == 24,
              "StdVideoAV1ColorConfig changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1ColorConfig& s, StdVideoAV1ColorConfig* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->BitDepth = s.BitDepth;
    c->subsampling_x = s.subsampling_x;
    c->subsampling_y = s.subsampling_y;
    c->color_primaries = s.color_primaries;
    c->transfer_characteristics = s.transfer_characteristics;
    c->matrix_coefficients = s.matrix_coefficients;
    c->chroma_sample_position = s.chroma_sample_position;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1TimingInfoFlags) == 4,
              "StdVideoAV1TimingInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1TimingInfoFlags& s, StdVideoAV1TimingInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->equal_picture_interval = s.equal_picture_interval;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1TimingInfo) == 16,
              "StdVideoAV1TimingInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1TimingInfo& s, StdVideoAV1TimingInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->num_units_in_display_tick = s.num_units_in_display_tick;
    c->time_scale = s.time_scale;
    c->num_ticks_per_picture_minus_1 = s.num_ticks_per_picture_minus_1;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1LoopFilterFlags) == 4,
              "StdVideoAV1LoopFilterFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1LoopFilterFlags& s, StdVideoAV1LoopFilterFlags* c) {
    memset(c, 0, sizeof(*c));
    c->loop_filter_delta_enabled = s.loop_filter_delta_enabled;
    c->loop_filter_delta_update = s.loop_filter_delta_update;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1LoopFilter) == 24,
              "StdVideoAV1LoopFilter changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1LoopFilter& s, StdVideoAV1LoopFilter* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    memcpy(c->loop_filter_level, s.loop_filter_level, sizeof(c->loop_filter_level));
    c->loop_filter_sharpness = s.loop_filter_sharpness;
    c->update_ref_delta = s.update_ref_delta;
    memcpy(c->loop_filter_ref_deltas, s.loop_filter_ref_deltas, sizeof(c->loop_filter_ref_deltas));
    c->update_mode_delta = s.update_mode_delta;
    memcpy(c->loop_filter_mode_deltas, s.loop_filter_mode_deltas, sizeof(c->loop_filter_mode_deltas));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1QuantizationFlags) == 4,
              "StdVideoAV1QuantizationFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1QuantizationFlags& s, StdVideoAV1QuantizationFlags* c) {
    memset(c, 0, sizeof(*c));
    c->using_qmatrix = s.using_qmatrix;
    c->diff_uv_delta = s.diff_uv_delta;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1Quantization) == 16,
              "StdVideoAV1Quantization changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1Quantization& s, StdVideoAV1Quantization* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->base_q_idx = s.base_q_idx;
    c->DeltaQYDc = s.DeltaQYDc;
    c->DeltaQUDc = s.DeltaQUDc;
    c->DeltaQUAc = s.DeltaQUAc;
    c->DeltaQVDc = s.DeltaQVDc;
    c->DeltaQVAc = s.DeltaQVAc;
    c->qm_y = s.qm_y;
    c->qm_u = s.qm_u;
    c->qm_v = s.qm_v;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1Segmentation) == 136,
              "StdVideoAV1Segmentation changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1Segmentation& s, StdVideoAV1Segmentation* c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->FeatureEnabled, s.FeatureEnabled, sizeof(c->FeatureEnabled));
    memcpy(c->FeatureData, s.FeatureData, sizeof(c->FeatureData));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1TileInfoFlags) == 4,
              "StdVideoAV1TileInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1TileInfoFlags& s, StdVideoAV1TileInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->uniform_tile_spacing_flag = s.uniform_tile_spacing_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1TileInfo) == 48,
              "StdVideoAV1TileInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1TileInfo& s, StdVideoAV1TileInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->TileCols = s.TileCols;
    c->TileRows = s.TileRows;
    c->context_update_tile_id = s.context_update_tile_id;
    c->tile_size_bytes_minus_1 = s.tile_size_bytes_minus_1;
    c->pMiColStarts = s.pMiColStarts;
    c->pMiRowStarts = s.pMiRowStarts;
    c->pWidthInSbsMinus1 = s.pWidthInSbsMinus1;
    c->pHeightInSbsMinus1 = s.pHeightInSbsMinus1;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1CDEF) == 34, "StdVideoAV1CDEF changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1CDEF& s, StdVideoAV1CDEF* c) {
    memset(c, 0, sizeof(*c));
    c->cdef_damping_minus_3 = s.cdef_damping_minus_3;
    c->cdef_bits = s.cdef_bits;
    memcpy(c->cdef_y_pri_strength, s.cdef_y_pri_strength, sizeof(c->cdef_y_pri_strength));
    memcpy(c->cdef_y_sec_strength, s.cdef_y_sec_strength, sizeof(c->cdef_y_sec_strength));
    memcpy(c->cdef_uv_pri_strength, s.cdef_uv_pri_strength, sizeof(c->cdef_uv_pri_strength));
    memcpy(c->cdef_uv_sec_strength, s.cdef_uv_sec_strength, sizeof(c->cdef_uv_sec_strength));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1LoopRestoration) == 20,
              "StdVideoAV1LoopRestoration changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1LoopRestoration& s, StdVideoAV1LoopRestoration* c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->FrameRestorationType, s.FrameRestorationType, sizeof(c->FrameRestorationType));
    memcpy(c->LoopRestorationSize, s.LoopRestorationSize, sizeof(c->LoopRestorationSize));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1GlobalMotion) == 200,
              "StdVideoAV1GlobalMotion changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1GlobalMotion& s, StdVideoAV1GlobalMotion* c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->GmType, s.GmType, sizeof(c->GmType));
    memcpy(c->gm_params, s.gm_params, sizeof(c->gm_params));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1FilmGrainFlags) == 4,
              "StdVideoAV1FilmGrainFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1FilmGrainFlags& s, StdVideoAV1FilmGrainFlags* c) {
    memset(c, 0, sizeof(*c));
    c->chroma_scaling_from_luma = s.chroma_scaling_from_luma;
    c->overlap_flag = s.overlap_flag;
    c->clip_to_restricted_range = s.clip_to_restricted_range;
    c->update_grain = s.update_grain;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1FilmGrain) == 164,
              "StdVideoAV1FilmGrain changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1FilmGrain& s, StdVideoAV1FilmGrain* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->grain_scaling_minus_8 = s.grain_scaling_minus_8;
    c->ar_coeff_lag = s.ar_coeff_lag;
    c->ar_coeff_shift_minus_6 = s.ar_coeff_shift_minus_6;
    c->grain_scale_shift = s.grain_scale_shift;
    c->grain_seed = s.grain_seed;
    c->film_grain_params_ref_idx = s.film_grain_params_ref_idx;
    c->num_y_points = s.num_y_points;
    memcpy(c->point_y_value, s.point_y_value, sizeof(c->point_y_value));
    memcpy(c->point_y_scaling, s.point_y_scaling, sizeof(c->point_y_scaling));
    c->num_cb_points = s.num_cb_points;
    memcpy(c->point_cb_value, s.point_cb_value, sizeof(c->point_cb_value));
    memcpy(c->point_cb_scaling, s.point_cb_scaling, sizeof(c->point_cb_scaling));
    c->num_cr_points = s.num_cr_points;
    memcpy(c->point_cr_value, s.point_cr_value, sizeof(c->point_cr_value));
    memcpy(c->point_cr_scaling, s.point_cr_scaling, sizeof(c->point_cr_scaling));
    memcpy(c->ar_coeffs_y_plus_128, s.ar_coeffs_y_plus_128, sizeof(c->ar_coeffs_y_plus_128));
    memcpy(c->ar_coeffs_cb_plus_128, s.ar_coeffs_cb_plus_128, sizeof(c->ar_coeffs_cb_plus_128));
    memcpy(c->ar_coeffs_cr_plus_128, s.ar_coeffs_cr_plus_128, sizeof(c->ar_coeffs_cr_plus_128));
    c->cb_mult = s.cb_mult;
    c->cb_luma_mult = s.cb_luma_mult;
    c->cb_offset = s.cb_offset;
    c->cr_mult = s.cr_mult;
    c->cr_luma_mult = s.cr_luma_mult;
    c->cr_offset = s.cr_offset;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1SequenceHeaderFlags) == 4,
              "StdVideoAV1SequenceHeaderFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1SequenceHeaderFlags& s, StdVideoAV1SequenceHeaderFlags* c) {
    memset(c, 0, sizeof(*c));
    c->still_picture = s.still_picture;
    c->reduced_still_picture_header = s.reduced_still_picture_header;
    c->use_128x128_superblock = s.use_128x128_superblock;
    c->enable_filter_intra = s.enable_filter_intra;
    c->enable_intra_edge_filter = s.enable_intra_edge_filter;
    c->enable_interintra_compound = s.enable_interintra_compound;
    c->enable_masked_compound = s.enable_masked_compound;
    c->enable_warped_motion = s.enable_warped_motion;
    c->enable_dual_filter = s.enable_dual_filter;
    c->enable_order_hint = s.enable_order_hint;
    c->enable_jnt_comp = s.enable_jnt_comp;
    c->enable_ref_frame_mvs = s.enable_ref_frame_mvs;
    c->frame_id_numbers_present_flag = s.frame_id_numbers_present_flag;
    c->enable_superres = s.enable_superres;
    c->enable_cdef = s.enable_cdef;
    c->enable_restoration = s.enable_restoration;
    c->film_grain_params_present = s.film_grain_params_present;
    c->timing_info_present_flag = s.timing_info_present_flag;
    c->initial_display_delay_present_flag = s.initial_display_delay_present_flag;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoAV1SequenceHeader) == 40,
              "StdVideoAV1SequenceHeader changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoAV1SequenceHeader& s, StdVideoAV1SequenceHeader* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->seq_profile = s.seq_profile;
    c->frame_width_bits_minus_1 = s.frame_width_bits_minus_1;
    c->frame_height_bits_minus_1 = s.frame_height_bits_minus_1;
    c->max_frame_width_minus_1 = s.max_frame_width_minus_1;
    c->max_frame_height_minus_1 = s.max_frame_height_minus_1;
    c->delta_frame_id_length_minus_2 = s.delta_frame_id_length_minus_2;
    c->additional_frame_id_length_minus_1 = s.additional_frame_id_length_minus_1;
    c->order_hint_bits_minus_1 = s.order_hint_bits_minus_1;
    c->seq_force_integer_mv = s.seq_force_integer_mv;
    c->seq_force_screen_content_tools = s.seq_force_screen_content_tools;
    c->pColorConfig = s.pColorConfig;
    c->pTimingInfo = s.pTimingInfo;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeAV1PictureInfoFlags) == 4,
              "StdVideoDecodeAV1PictureInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeAV1PictureInfoFlags& s, StdVideoDecodeAV1PictureInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->error_resilient_mode = s.error_resilient_mode;
    c->disable_cdf_update = s.disable_cdf_update;
    c->use_superres = s.use_superres;
    c->render_and_frame_size_different = s.render_and_frame_size_different;
    c->allow_screen_content_tools = s.allow_screen_content_tools;
    c->is_filter_switchable = s.is_filter_switchable;
    c->force_integer_mv = s.force_integer_mv;
    c->frame_size_override_flag = s.frame_size_override_flag;
    c->buffer_removal_time_present_flag = s.buffer_removal_time_present_flag;
    c->allow_intrabc = s.allow_intrabc;
    c->frame_refs_short_signaling = s.frame_refs_short_signaling;
    c->allow_high_precision_mv = s.allow_high_precision_mv;
    c->is_motion_mode_switchable = s.is_motion_mode_switchable;
    c->use_ref_frame_mvs = s.use_ref_frame_mvs;
    c->disable_frame_end_update_cdf = s.disable_frame_end_update_cdf;
    c->allow_warped_motion = s.allow_warped_motion;
    c->reduced_tx_set = s.reduced_tx_set;
    c->reference_select = s.reference_select;
    c->skip_mode_present = s.skip_mode_present;
    c->delta_q_present = s.delta_q_present;
    c->delta_lf_present = s.delta_lf_present;
    c->delta_lf_multi = s.delta_lf_multi;
    c->segmentation_enabled = s.segmentation_enabled;
    c->segmentation_update_map = s.segmentation_update_map;
    c->segmentation_temporal_update = s.segmentation_temporal_update;
    c->segmentation_update_data = s.segmentation_update_data;
    c->UsesLr = s.UsesLr;
    c->usesChromaLr = s.usesChromaLr;
    c->apply_grain = s.apply_grain;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeAV1PictureInfo) == 136,
              "StdVideoDecodeAV1PictureInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeAV1PictureInfo& s, StdVideoDecodeAV1PictureInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->frame_type = s.frame_type;
    c->current_frame_id = s.current_frame_id;
    c->OrderHint = s.OrderHint;
    c->primary_ref_frame = s.primary_ref_frame;
    c->refresh_frame_flags = s.refresh_frame_flags;
    c->interpolation_filter = s.interpolation_filter;
    c->TxMode = s.TxMode;
    c->delta_q_res = s.delta_q_res;
    c->delta_lf_res = s.delta_lf_res;
    memcpy(c->SkipModeFrame, s.SkipModeFrame, sizeof(c->SkipModeFrame));
    c->coded_denom = s.coded_denom;
    memcpy(c->OrderHints, s.OrderHints, sizeof(c->OrderHints));
    memcpy(c->expectedFrameId, s.expectedFrameId, sizeof(c->expectedFrameId));
    c->pTileInfo = s.pTileInfo;
    c->pQuantization = s.pQuantization;
    c->pSegmentation = s.pSegmentation;
    c->pLoopFilter = s.pLoopFilter;
    c->pCDEF = s.pCDEF;
    c->pLoopRestoration = s.pLoopRestoration;
    c->pGlobalMotion = s.pGlobalMotion;
    c->pFilmGrain = s.pFilmGrain;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeAV1ReferenceInfoFlags) == 4,
              "StdVideoDecodeAV1ReferenceInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeAV1ReferenceInfoFlags& s, StdVideoDecodeAV1ReferenceInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->disable_frame_end_update_cdf = s.disable_frame_end_update_cdf;
    c->segmentation_enabled = s.segmentation_enabled;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeAV1ReferenceInfo) == 16,
              "StdVideoDecodeAV1ReferenceInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeAV1ReferenceInfo& s, StdVideoDecodeAV1ReferenceInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->frame_type = s.frame_type;
    c->RefFrameSignBias = s.RefFrameSignBias;
    c->OrderHint = s.OrderHint;
    memcpy(c->SavedOrderHints, s.SavedOrderHints, sizeof(c->SavedOrderHints));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoVP9ColorConfigFlags) == 4,
              "StdVideoVP9ColorConfigFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoVP9ColorConfigFlags& s, StdVideoVP9ColorConfigFlags* c) {
    memset(c, 0, sizeof(*c));
    c->color_range = s.color_range;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoVP9ColorConfig) == 12,
              "StdVideoVP9ColorConfig changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoVP9ColorConfig& s, StdVideoVP9ColorConfig* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->BitDepth = s.BitDepth;
    c->subsampling_x = s.subsampling_x;
    c->subsampling_y = s.subsampling_y;
    c->color_space = s.color_space;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoVP9LoopFilterFlags) == 4,
              "StdVideoVP9LoopFilterFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoVP9LoopFilterFlags& s, StdVideoVP9LoopFilterFlags* c) {
    memset(c, 0, sizeof(*c));
    c->loop_filter_delta_enabled = s.loop_filter_delta_enabled;
    c->loop_filter_delta_update = s.loop_filter_delta_update;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoVP9LoopFilter) == 16,
              "StdVideoVP9LoopFilter changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoVP9LoopFilter& s, StdVideoVP9LoopFilter* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->loop_filter_level = s.loop_filter_level;
    c->loop_filter_sharpness = s.loop_filter_sharpness;
    c->update_ref_delta = s.update_ref_delta;
    memcpy(c->loop_filter_ref_deltas, s.loop_filter_ref_deltas, sizeof(c->loop_filter_ref_deltas));
    c->update_mode_delta = s.update_mode_delta;
    memcpy(c->loop_filter_mode_deltas, s.loop_filter_mode_deltas, sizeof(c->loop_filter_mode_deltas));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoVP9SegmentationFlags) == 4,
              "StdVideoVP9SegmentationFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoVP9SegmentationFlags& s, StdVideoVP9SegmentationFlags* c) {
    memset(c, 0, sizeof(*c));
    c->segmentation_update_map = s.segmentation_update_map;
    c->segmentation_temporal_update = s.segmentation_temporal_update;
    c->segmentation_update_data = s.segmentation_update_data;
    c->segmentation_abs_or_delta_update = s.segmentation_abs_or_delta_update;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoVP9Segmentation) == 88,
              "StdVideoVP9Segmentation changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoVP9Segmentation& s, StdVideoVP9Segmentation* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    memcpy(c->segmentation_tree_probs, s.segmentation_tree_probs, sizeof(c->segmentation_tree_probs));
    memcpy(c->segmentation_pred_prob, s.segmentation_pred_prob, sizeof(c->segmentation_pred_prob));
    memcpy(c->FeatureEnabled, s.FeatureEnabled, sizeof(c->FeatureEnabled));
    memcpy(c->FeatureData, s.FeatureData, sizeof(c->FeatureData));
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeVP9PictureInfoFlags) == 4,
              "StdVideoDecodeVP9PictureInfoFlags changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeVP9PictureInfoFlags& s, StdVideoDecodeVP9PictureInfoFlags* c) {
    memset(c, 0, sizeof(*c));
    c->error_resilient_mode = s.error_resilient_mode;
    c->intra_only = s.intra_only;
    c->allow_high_precision_mv = s.allow_high_precision_mv;
    c->refresh_frame_context = s.refresh_frame_context;
    c->frame_parallel_decoding_mode = s.frame_parallel_decoding_mode;
    c->segmentation_enabled = s.segmentation_enabled;
    c->show_frame = s.show_frame;
    c->UsePrevFrameMvs = s.UsePrevFrameMvs;
}

static_assert(sizeof(void*) != 8 || sizeof(StdVideoDecodeVP9PictureInfo) == 56,
              "StdVideoDecodeVP9PictureInfo changed: run generate_std_canonical.py again");
inline void Canonicalize(const StdVideoDecodeVP9PictureInfo& s, StdVideoDecodeVP9PictureInfo* c) {
    memset(c, 0, sizeof(*c));
    Canonicalize(s.flags, &c->flags);
    c->profile = s.profile;
    c->frame_type = s.frame_type;
    c->frame_context_idx = s.frame_context_idx;
    c->reset_frame_context = s.reset_frame_context;
    c->refresh_frame_flags = s.refresh_frame_flags;
    c->ref_frame_sign_bias_mask = s.ref_frame_sign_bias_mask;
    c->interpolation_filter = s.interpolation_filter;
    c->base_q_idx = s.base_q_idx;
    c->delta_q_y_dc = s.delta_q_y_dc;
    c->delta_q_uv_dc = s.delta_q_uv_dc;
    c->delta_q_uv_ac = s.delta_q_uv_ac;
    c->tile_cols_log2 = s.tile_cols_log2;
    c->tile_rows_log2 = s.tile_rows_log2;
    c->pColorConfig = s.pColorConfig;
    c->pLoopFilter = s.pLoopFilter;
    c->pSegmentation = s.pSegmentation;
}

}  // namespace packet
}  // namespace video
}  // namespace vk

#endif  // VKVIDEO_PACKET_STD_CANONICAL_H_
