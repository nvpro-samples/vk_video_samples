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

#include "VkVaEncodeValidate.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>

#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

class Validator {
   public:
    explicit Validator(const VkVaEncodeConfig& config) : m_config(config) {}

    bool Validate(const enc::EncodePacket& p, std::string* why) {
        m_why.clear();
        const bool ok = CheckCommon(p) && CheckRate(p) && CheckUnits(p) && CheckMap(p) && CheckRefresh(p) &&
                        ((p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)   ? CheckH264(p)
                         : (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ? CheckH265(p)
                                                                                     : CheckAV1(p));
        *why = m_why;
        return ok;
    }

   private:
    bool Fail(const std::string& what) {
        m_why = what;
        return false;
    }
    bool In(int64_t value, int64_t low, int64_t high, const char* name) {
        if ((value < low) || (value > high)) {
            return Fail(std::string(name) + " " + std::to_string(value) + " outside [" + std::to_string(low) + ", " +
                        std::to_string(high) + "]");
        }
        return true;
    }
    bool Holds(bool condition, const char* what) { return condition || Fail(what); }

    VkVideoCodecOperationFlagBitsKHR CodecOfConfig() const {
        return VkVaIsH264Profile(m_config.profile)   ? VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR
               : VkVaIsH265Profile(m_config.profile) ? VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR
                                                     : VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    }

    // The luma samples one chroma sample spans, SubWidthC and SubHeightC (Table 6-1 of H.264 and H.265): the
    // cropping units of a progressive SPS.
    static VkExtent2D ChromaUnit(const enc::EncodeFormat& f) {
        return {(f.chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR) ? 1u : 2u,
                (f.chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR) ? 2u : 1u};
    }

    // The samples a cropping of unit x (first + last) takes off a picture's width or height.
    static uint64_t Cropped(uint32_t unit, uint32_t first, uint32_t last) { return uint64_t(unit) * (uint64_t(first) + last); }

    // Whether an H.264 profile is one the configurations of the format encode: the first that codes its chroma
    // subsampling and bit depth (A.2.1 to A.2.7), or any of the three of 8-bit 4:2:0.
    static bool IsH264ProfileOf(const enc::EncodeFormat& f, uint32_t profileIdc) {
        switch (f.chromaSubsampling) {
            case VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR:
                return profileIdc == STD_VIDEO_H264_PROFILE_IDC_HIGH_422;
            case VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR:
                return profileIdc == STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE;
            default:
                return (f.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR)
                           ? (profileIdc == STD_VIDEO_H264_PROFILE_IDC_HIGH_10)
                           : ((profileIdc == STD_VIDEO_H264_PROFILE_IDC_BASELINE) ||
                              (profileIdc == STD_VIDEO_H264_PROFILE_IDC_MAIN) || (profileIdc == STD_VIDEO_H264_PROFILE_IDC_HIGH));
        }
    }

    // A list position: an entry of the reference state, or NoEntry.
    bool Entry(uint8_t entry, uint32_t referenceCount, bool mayBeEmpty, const char* name) {
        if (entry == enc::NoEntry) {
            return mayBeEmpty || Fail(std::string(name) + " names no reference");
        }
        return In(entry, 0, static_cast<int64_t>(referenceCount) - 1, name);
    }

    bool CheckCommon(const enc::EncodePacket& p) {
        if (!Holds(p.codec == CodecOfConfig(), "the packet's codec is not the configuration's") ||
            !Holds(p.format.codec == p.codec, "the format's codec is not the packet's") ||
            !Holds(p.parameterSets != nullptr, "no parameter sets") ||
            !Holds(p.parameterSets->codec == p.codec, "the parameter sets' codec is not the packet's") ||
            !Holds(p.setup != enc::NoPicture, "no setup picture key")) {
            return false;
        }
        const enc::EncodeFormat& f = p.format;
        // The input surfaces are of the configuration's RT format, and the session's pictures are theirs.
        const VkVaVideoFormat* const video = VkVaFindVideoFormat(m_config.rtFormat);
        if (!Holds((video != nullptr) && (f.chromaSubsampling == video->chroma) && (f.bitDepth == video->bitDepth),
                   "a chroma subsampling or bit depth other than the configuration's") ||
            !Holds(
                (f.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR) || (f.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR),
                "a bit depth other than 8 or 10") ||
            !Holds((f.tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR) ||
                       (f.tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR),
                   "a tuning mode the entry points do not name") ||
            !In(f.codedExtent.width, 1, 16384, "coded width") || !In(f.codedExtent.height, 1, 16384, "coded height") ||
            !In(f.dpbSlotCount, 1, enc::MaxReferenceEntries + 1, "DPB slot count") ||
            !In(f.maxActiveReferences, 0, enc::MaxReferenceEntries, "maximum active references") ||
            !In(p.referenceCount, 0, f.dpbSlotCount - 1, "reference state entries")) {
            return false;
        }
        std::set<enc::PictureKey> keys;
        for (uint32_t i = 0; i < p.referenceCount; i++) {
            const enc::PictureKey key = p.references[i].picture;
            if (!Holds(key != enc::NoPicture, "a reference state entry without a picture") ||
                !Holds(keys.insert(key).second, "a picture twice in the reference state") ||
                !Holds(key != p.setup, "the setup picture in the reference state")) {
                return false;
            }
        }
        return true;
    }

    bool CheckRate(const enc::EncodePacket& p) {
        const enc::EncodeRateControl& rc = p.rateControl;
        const VkVideoCodingControlFlagsKHR known = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR |
                                                   VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR |
                                                   VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR;
        if (!Holds((rc.control & ~known) == 0, "an unknown coding control flag") ||
            !Holds((rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) ||
                       (rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) ||
                       (rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR),
                   "a rate control mode other than disabled, CBR or VBR") ||
            !In(rc.qualityLevel, 0, (m_config.qualityLevels > 0) ? m_config.qualityLevels - 1 : 0, "quality level")) {
            return false;
        }
        if (rc.mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) {
            // VkVideoEncodeRateControlInfoKHR and VkVideoEncodeRateControlLayerInfoKHR.
            if (!Holds(rc.maxBitrate > 0, "rate control without a bitrate") ||
                !Holds(rc.averageBitrate <= rc.maxBitrate, "an average bitrate above the maximum") ||
                !Holds((rc.mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) || (rc.averageBitrate == rc.maxBitrate),
                       "CBR with an average bitrate other than the maximum") ||
                !Holds((rc.frameRateNumerator > 0) && (rc.frameRateDenominator > 0), "a frame rate of zero") ||
                !Holds(rc.virtualBufferSizeInMs > 0, "a virtual buffer of 0 ms") ||
                !Holds(rc.initialVirtualBufferSizeInMs < rc.virtualBufferSizeInMs,
                       "an initial virtual buffer size not below the buffer size")) {
                return false;
            }
        } else if (!Holds(!rc.fillerData, "filler without rate control") ||
                   !Holds(rc.maxFrameSize == 0, "a largest frame size without rate control")) {
            return false;
        }
        const int64_t maxQp = (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) ? 255 : 51;
        if ((rc.useMinQp && !In(rc.minQp, 0, maxQp, "minimum QP")) || (rc.useMaxQp && !In(rc.maxQp, 0, maxQp, "maximum QP")) ||
            (rc.useMinQp && rc.useMaxQp && !Holds(rc.minQp <= rc.maxQp, "a minimum QP above the maximum"))) {
            return false;
        }
        return true;
    }

    bool CheckUnits(const enc::EncodePacket& p) {
        for (const std::vector<enc::EncodeUnit>* units : {&p.prefix, &p.suffix}) {
            for (const enc::EncodeUnit& unit : *units) {
                if (unit.kind == enc::EncodeUnit::Kind::Bytes) {
                    if (!Holds(!unit.bytes.empty(), "an empty output unit")) {
                        return false;
                    }
                } else if (!Holds(unit.kind == enc::EncodeUnit::Kind::ParameterSets, "an unknown output unit kind") ||
                           !Holds(unit.bytes.empty(), "a parameter-set unit with bytes")) {
                    return false;
                }
            }
        }
        return true;
    }

    // The quantization delta map: a delta per block of 8, 16, 32 or 64 pixels over the whole picture, regions
    // inside the picture, and deltas a signed byte holds.
    bool CheckMap(const enc::EncodePacket& p) {
        const enc::EncodeDeltaMap& map = p.deltaMap;
        const VkExtent2D picture =
            (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) ? p.av1.frameExtent : p.format.codedExtent;
        if (!map.blockDeltas.empty()) {
            const uint32_t block = map.blockSize.width;
            if (!Holds(((block == 8) || (block == 16) || (block == 32) || (block == 64)) && (map.blockSize.height == block),
                       "a delta map block other than 8, 16, 32 or 64 pixels square") ||
                !Holds((map.blocks.width == (picture.width + block - 1) / block) &&
                           (map.blocks.height == (picture.height + block - 1) / block),
                       "delta map blocks that do not cover the picture") ||
                !Holds(map.blockDeltas.size() == static_cast<size_t>(map.blocks.width) * map.blocks.height,
                       "a delta map block count other than its grid's")) {
                return false;
            }
        } else if (!Holds((map.blocks.width == 0) && (map.blocks.height == 0), "delta map blocks without deltas")) {
            return false;
        }
        if (!In(map.regions.size(), 0, 256, "delta map regions")) {
            return false;
        }
        for (const enc::EncodeDeltaRegion& region : map.regions) {
            const VkRect2D& r = region.rect;
            if (!Holds((r.offset.x >= 0) && (r.offset.y >= 0) && (r.extent.width > 0) && (r.extent.height > 0) &&
                           (static_cast<uint64_t>(r.offset.x) + r.extent.width <= picture.width) &&
                           (static_cast<uint64_t>(r.offset.y) + r.extent.height <= picture.height),
                       "a delta map region outside the picture") ||
                !In(region.delta, -128, 127, "delta map region delta")) {
                return false;
            }
        }
        return true;
    }

    // Intra refresh: a cycle of two or more regions (VUID 10844), the index inside it (10841), and one
    // active reference (10838 for a device that allows one). H.264 and H.265: a P picture; per picture
    // partition, one partition per region (10846, 10852) with the refreshed one intra (10847, 10853) and
    // the others P; by rows of blocks the implementation lays out the regions in the client's slices. AV1:
    // an inter frame, whose tiles the implementation lays out.
    bool CheckRefresh(const enc::EncodePacket& p) {
        const enc::EncodeIntraRefresh& refresh = p.intraRefresh;
        if (refresh.cycleDuration == 0) {
            return Holds(refresh.index == 0, "an intra refresh index without a cycle");
        }
        const bool h264 = (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
        const bool partitions = (VkVaRefreshPartitions(m_config, refresh) != 0);
        if (!Holds(refresh.cycleDuration >= 2, "an intra refresh cycle of fewer than two regions") ||
            !In(refresh.index, 0, refresh.cycleDuration - 1, "intra refresh index")) {
            return false;
        }
        if (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
            uint8_t active = enc::NoEntry;
            bool more = false;
            for (uint8_t entry : p.av1.referenceNames) {
                more = more || ((entry != enc::NoEntry) && (active != enc::NoEntry) && (entry != active));
                active = (entry != enc::NoEntry) ? entry : active;
            }
            return Holds(p.av1.info.frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTER,
                         "AV1 intra refresh of a frame other than an inter frame") &&
                   Holds(!more, "AV1 intra refresh with more than one active reference");
        }
        if (h264) {
            const enc::EncodePictureH264& pic = p.h264;
            if (!Holds(pic.info.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_P,
                       "H.264 intra refresh of a picture other than P") ||
                !Holds(!partitions || (pic.slices.size() == refresh.cycleDuration),
                       "H.264 intra refresh with a slice count other than the cycle") ||
                !Holds((pic.lists.num_ref_idx_l0_active_minus1 == 0) && (pic.lists.num_ref_idx_l1_active_minus1 == 0),
                       "H.264 intra refresh with more than one active reference")) {
                return false;
            }
            for (size_t i = 0; partitions && (i < pic.slices.size()); i++) {
                const StdVideoH264SliceType wanted =
                    (i == refresh.index) ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
                if (!Holds(pic.slices[i].slice_type == wanted, "an H.264 intra refresh slice of the wrong type")) {
                    return false;
                }
            }
            return true;
        }
        const enc::EncodePictureH265& pic = p.h265;
        if (!Holds(pic.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_P, "H.265 intra refresh of a picture other than P") ||
            !Holds(!partitions || (pic.slices.size() == refresh.cycleDuration),
                   "H.265 intra refresh with a slice segment count other than the cycle") ||
            !Holds((pic.lists.num_ref_idx_l0_active_minus1 == 0) && (pic.lists.num_ref_idx_l1_active_minus1 == 0),
                   "H.265 intra refresh with more than one active reference")) {
            return false;
        }
        for (size_t i = 0; partitions && (i < pic.slices.size()); i++) {
            const StdVideoH265SliceType wanted = (i == refresh.index) ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P;
            if (!Holds(pic.slices[i].slice_type == wanted, "an H.265 intra refresh slice segment of the wrong type") ||
                !Holds(!pic.slices[i].flags.dependent_slice_segment_flag, "a dependent H.265 intra refresh slice segment")) {
                return false;
            }
        }
        return true;
    }

    // The QP of a CQP picture's slice; 0 under rate control (the Vulkan valid usage of constantQp).
    bool ConstantQp(int32_t qp, int64_t low, int64_t high, bool rateControl, const char* name) {
        return rateControl ? Holds(qp == 0, "a constant QP under rate control") : In(qp, low, high, name);
    }

    bool CheckH264Vui(const StdVideoH264SequenceParameterSetVui& vui, const StdVideoH264HrdParameters& hrd) {
        if (vui.flags.aspect_ratio_info_present_flag &&
            !Holds((vui.aspect_ratio_idc <= STD_VIDEO_H264_ASPECT_RATIO_IDC_2_1) ||
                       (vui.aspect_ratio_idc == STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR),
                   "H.264 aspect_ratio_idc reserved")) {
            return false;
        }
        if (!In(vui.video_format, 0, 5, "H.264 video_format") ||
            !In(vui.chroma_sample_loc_type_top_field, 0, 5, "H.264 chroma_sample_loc_type_top_field") ||
            !In(vui.chroma_sample_loc_type_bottom_field, 0, 5, "H.264 chroma_sample_loc_type_bottom_field")) {
            return false;
        }
        if (vui.flags.timing_info_present_flag &&
            !Holds((vui.num_units_in_tick > 0) && (vui.time_scale > 0), "H.264 timing with a zero tick or time scale")) {
            return false;
        }
        if (vui.flags.bitstream_restriction_flag &&
            (!In(vui.max_dec_frame_buffering, 0, 16, "H.264 max_dec_frame_buffering") ||
             !In(vui.max_num_reorder_frames, 0, vui.max_dec_frame_buffering, "H.264 max_num_reorder_frames"))) {
            return false;
        }
        if (vui.flags.nal_hrd_parameters_present_flag || vui.flags.vcl_hrd_parameters_present_flag) {
            if (!In(hrd.cpb_cnt_minus1, 0, 31, "H.264 cpb_cnt_minus1") || !In(hrd.bit_rate_scale, 0, 15, "H.264 bit_rate_scale") ||
                !In(hrd.cpb_size_scale, 0, 15, "H.264 cpb_size_scale") ||
                !In(hrd.initial_cpb_removal_delay_length_minus1, 0, 31, "H.264 initial_cpb_removal_delay_length_minus1") ||
                !In(hrd.cpb_removal_delay_length_minus1, 0, 31, "H.264 cpb_removal_delay_length_minus1") ||
                !In(hrd.dpb_output_delay_length_minus1, 0, 31, "H.264 dpb_output_delay_length_minus1") ||
                !In(hrd.time_offset_length, 0, 31, "H.264 time_offset_length")) {
                return false;
            }
            for (uint32_t i = 0; i <= hrd.cpb_cnt_minus1; i++) {
                if (!In(hrd.cbr_flag[i], 0, 1, "H.264 cbr_flag")) {
                    return false;
                }
            }
        }
        return true;
    }

    bool CheckH264(const enc::EncodePacket& p) {
        const enc::EncodeParameterSetsH264& ps = p.parameterSets->h264;
        const StdVideoH264SequenceParameterSet& sps = ps.sps;
        const StdVideoH264PictureParameterSet& pps = ps.pps;
        const bool rateControl = p.rateControl.mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        const int32_t qpBdOffset = 6 * sps.bit_depth_luma_minus8;
        // The SPS (7.4.2.1.1) as the encode takes it: progressive frames of the format, POC types 0 and 2.
        if (!Holds(IsH264ProfileOf(p.format, sps.profile_idc), "an H.264 profile_idc other than the format's") ||
            !In(sps.level_idc, STD_VIDEO_H264_LEVEL_IDC_1_0, STD_VIDEO_H264_LEVEL_IDC_6_2, "H.264 level_idc") ||
            !Holds(VkVaChromaOfFormatIdc(sps.chroma_format_idc) == p.format.chromaSubsampling,
                   "an H.264 chroma_format_idc other than the format's") ||
            !In(sps.seq_parameter_set_id, 0, 31, "H.264 seq_parameter_set_id") ||
            !Holds((VkVaBitDepthFlag(sps.bit_depth_luma_minus8 + 8u) ==
                    static_cast<VkVideoComponentBitDepthFlagsKHR>(p.format.bitDepth)) &&
                       (sps.bit_depth_chroma_minus8 == sps.bit_depth_luma_minus8),
                   "an H.264 bit depth other than the format's") ||
            !In(sps.log2_max_frame_num_minus4, 0, 12, "H.264 log2_max_frame_num_minus4") ||
            !Holds((sps.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) || (sps.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_2),
                   "H.264 pic_order_cnt_type other than 0 or 2") ||
            !In(sps.log2_max_pic_order_cnt_lsb_minus4, 0, 12, "H.264 log2_max_pic_order_cnt_lsb_minus4") ||
            !In(sps.max_num_ref_frames, 0, 16, "H.264 max_num_ref_frames") ||
            !Holds(sps.flags.frame_mbs_only_flag, "H.264 interlaced SPS") ||
            !Holds(!sps.flags.separate_colour_plane_flag, "H.264 separate colour planes") ||
            !Holds(!sps.flags.seq_scaling_matrix_present_flag, "H.264 SPS scaling matrices") ||
            !Holds(!sps.flags.qpprime_y_zero_transform_bypass_flag, "H.264 lossless transform bypass") ||
            !In(sps.pic_width_in_mbs_minus1, 0, 1023, "H.264 pic_width_in_mbs_minus1") ||
            !In(sps.pic_height_in_map_units_minus1, 0, 1023, "H.264 pic_height_in_map_units_minus1") ||
            !Holds(ps.offsetForRefFrame.empty(), "H.264 POC type 1 offsets")) {
            return false;
        }
        const uint32_t widthMbs = sps.pic_width_in_mbs_minus1 + 1;
        const uint32_t heightMbs = sps.pic_height_in_map_units_minus1 + 1;
        if (!Holds((p.format.codedExtent.width == widthMbs * 16) && (p.format.codedExtent.height == heightMbs * 16),
                   "the coded extent is not the SPS's") ||
            // A session has DPB slots and active references or neither (VUID-VkVideoSessionCreateInfoKHR-maxDpbSlots-04850):
            // an intra-only stream still has one slot for a reference beside the current picture's.
            !Holds(p.format.dpbSlotCount <= std::max<uint32_t>(sps.max_num_ref_frames, 1) + 1,
                   "more DPB slots than the SPS's frames and the current one")) {
            return false;
        }
        const VkExtent2D crop = ChromaUnit(p.format);
        if (sps.flags.frame_cropping_flag &&
            !Holds((Cropped(crop.width, sps.frame_crop_left_offset, sps.frame_crop_right_offset) < widthMbs * 16) &&
                       (Cropped(crop.height, sps.frame_crop_top_offset, sps.frame_crop_bottom_offset) < heightMbs * 16),
                   "H.264 cropping past the picture")) {
            return false;
        }
        if (sps.flags.vui_parameters_present_flag && !CheckH264Vui(ps.vui, ps.hrd)) {
            return false;
        }
        // The PPS (7.4.2.2).
        if (!In(pps.pic_parameter_set_id, 0, 255, "H.264 pic_parameter_set_id") ||
            !Holds(pps.seq_parameter_set_id == sps.seq_parameter_set_id, "the PPS names another SPS") ||
            !In(pps.num_ref_idx_l0_default_active_minus1, 0, 31, "H.264 num_ref_idx_l0_default_active_minus1") ||
            !In(pps.num_ref_idx_l1_default_active_minus1, 0, 31, "H.264 num_ref_idx_l1_default_active_minus1") ||
            !In(pps.weighted_bipred_idc, STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_DEFAULT, STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_IMPLICIT,
                "H.264 weighted_bipred_idc") ||
            !In(pps.pic_init_qp_minus26, -(26 + qpBdOffset), 25, "H.264 pic_init_qp_minus26") ||
            !In(pps.pic_init_qs_minus26, -26, 25, "H.264 pic_init_qs_minus26") ||
            !In(pps.chroma_qp_index_offset, -12, 12, "H.264 chroma_qp_index_offset") ||
            !In(pps.second_chroma_qp_index_offset, -12, 12, "H.264 second_chroma_qp_index_offset") ||
            !Holds(!pps.flags.pic_scaling_matrix_present_flag, "H.264 PPS scaling matrices") ||
            !Holds(!pps.flags.redundant_pic_cnt_present_flag, "H.264 redundant pictures") ||
            !Holds((sps.profile_idc != STD_VIDEO_H264_PROFILE_IDC_BASELINE) || !pps.flags.entropy_coding_mode_flag,
                   "H.264 CABAC in a Baseline stream") ||
            !Holds(((sps.profile_idc != STD_VIDEO_H264_PROFILE_IDC_BASELINE) &&
                    (sps.profile_idc != STD_VIDEO_H264_PROFILE_IDC_MAIN)) ||
                       !pps.flags.transform_8x8_mode_flag,
                   "H.264 8x8 transform in a Baseline or Main stream")) {
            return false;
        }
        // The picture (7.4.3).
        const enc::EncodePictureH264& pic = p.h264;
        const StdVideoEncodeH264PictureInfo& info = pic.info;
        const uint32_t maxFrameNum = 1u << (sps.log2_max_frame_num_minus4 + 4);
        const StdVideoH264PictureType type = info.primary_pic_type;
        if (!Holds((type == STD_VIDEO_H264_PICTURE_TYPE_P) || (type == STD_VIDEO_H264_PICTURE_TYPE_B) ||
                       (type == STD_VIDEO_H264_PICTURE_TYPE_I) || (type == STD_VIDEO_H264_PICTURE_TYPE_IDR),
                   "H.264 primary_pic_type") ||
            !Holds(info.flags.IdrPicFlag == (type == STD_VIDEO_H264_PICTURE_TYPE_IDR),
                   "H.264 IdrPicFlag against the picture type") ||
            !Holds(info.seq_parameter_set_id == sps.seq_parameter_set_id, "the picture names another SPS") ||
            !Holds(info.pic_parameter_set_id == pps.pic_parameter_set_id, "the picture names another PPS") ||
            !In(info.frame_num, 0, maxFrameNum - 1, "H.264 frame_num") || !In(info.temporal_id, 0, 7, "H.264 temporal_id") ||
            !Holds(!info.flags.IdrPicFlag || (info.temporal_id == 0), "an H.264 IDR picture in a temporal layer") ||
            !Holds(pic.setup.temporal_id == info.temporal_id, "the H.264 setup reference in another temporal layer") ||
            !Holds(!info.flags.IdrPicFlag || (info.frame_num == 0), "an IDR picture with a frame_num")) {
            return false;
        }
        // The slices (7.4.3): one type rule per picture, increasing macroblock addresses, the QP in range.
        const uint32_t picSizeInMbs = widthMbs * heightMbs;
        if (!In(pic.slices.size(), 1, picSizeInMbs, "H.264 slice count") ||
            !Holds(pic.constantQp.size() == pic.slices.size(), "a constant QP count other than the slice count")) {
            return false;
        }
        bool predicts = false;
        bool bipredicts = false;
        for (size_t i = 0; i < pic.slices.size(); i++) {
            const StdVideoEncodeH264SliceHeader& slice = pic.slices[i];
            const StdVideoH264SliceType sliceType = slice.slice_type;
            const bool allowed = (sliceType == STD_VIDEO_H264_SLICE_TYPE_I) ||
                                 ((sliceType == STD_VIDEO_H264_SLICE_TYPE_P) &&
                                  ((type == STD_VIDEO_H264_PICTURE_TYPE_P) || (type == STD_VIDEO_H264_PICTURE_TYPE_B))) ||
                                 ((sliceType == STD_VIDEO_H264_SLICE_TYPE_B) && (type == STD_VIDEO_H264_PICTURE_TYPE_B));
            const int32_t sliceQp = 26 + pps.pic_init_qp_minus26 + slice.slice_qp_delta;
            if (!Holds(allowed, "an H.264 slice type the picture type does not allow") ||
                !Holds((i == 0) ? (slice.first_mb_in_slice == 0) : (slice.first_mb_in_slice > pic.slices[i - 1].first_mb_in_slice),
                       "H.264 first_mb_in_slice out of order") ||
                !In(slice.first_mb_in_slice, 0, picSizeInMbs - 1, "H.264 first_mb_in_slice") ||
                !In(slice.cabac_init_idc, 0, 2, "H.264 cabac_init_idc") ||
                !In(slice.disable_deblocking_filter_idc, 0, 2, "H.264 disable_deblocking_filter_idc") ||
                !In(slice.slice_alpha_c0_offset_div2, -6, 6, "H.264 slice_alpha_c0_offset_div2") ||
                !In(slice.slice_beta_offset_div2, -6, 6, "H.264 slice_beta_offset_div2") ||
                !In(sliceQp, -qpBdOffset, 51, "H.264 SliceQPY") ||
                !ConstantQp(pic.constantQp[i], -qpBdOffset, 51, rateControl, "H.264 constant QP") ||
                !Holds(slice.pWeightTable == nullptr, "an H.264 weight table pointer in the packet")) {
                return false;
            }
            predicts = predicts || (sliceType != STD_VIDEO_H264_SLICE_TYPE_I);
            bipredicts = bipredicts || (sliceType == STD_VIDEO_H264_SLICE_TYPE_B);
        }
        // Explicit weighted prediction, which a P slice under weighted_pred_flag and a B slice under
        // weighted_bipred_idc 1 would code, has no weights in the packet.
        if (!Holds(!(predicts && pps.flags.weighted_pred_flag) &&
                       !(bipredicts && (pps.weighted_bipred_idc == STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_EXPLICIT)),
                   "H.264 explicit weighted prediction")) {
            return false;
        }
        // The lists: the active entries name the reference state, the rest nothing.
        const StdVideoEncodeH264ReferenceListsInfo& lists = pic.lists;
        if (!In(lists.num_ref_idx_l0_active_minus1, 0, 31, "H.264 num_ref_idx_l0_active_minus1") ||
            !In(lists.num_ref_idx_l1_active_minus1, 0, 31, "H.264 num_ref_idx_l1_active_minus1")) {
            return false;
        }
        for (uint32_t i = 0; i < STD_VIDEO_H264_MAX_NUM_LIST_REF; i++) {
            const bool active0 = predicts && (i <= lists.num_ref_idx_l0_active_minus1);
            const bool active1 = bipredicts && (i <= lists.num_ref_idx_l1_active_minus1);
            if ((active0 ? !Entry(lists.RefPicList0[i], p.referenceCount, false, "H.264 RefPicList0")
                         : !Holds(lists.RefPicList0[i] == enc::NoEntry,
                                  "H.264 RefPicList0 names a reference past its active entries")) ||
                (active1 ? !Entry(lists.RefPicList1[i], p.referenceCount, false, "H.264 RefPicList1")
                         : !Holds(lists.RefPicList1[i] == enc::NoEntry,
                                  "H.264 RefPicList1 names a reference past its active entries"))) {
                return false;
            }
            // A temporal layer's lists hold no picture of a higher layer.
            if ((active0 && !Holds(p.references[lists.RefPicList0[i]].info.h264.temporal_id <= info.temporal_id,
                                   "an H.264 RefPicList0 picture of a higher temporal layer")) ||
                (active1 && !Holds(p.references[lists.RefPicList1[i]].info.h264.temporal_id <= info.temporal_id,
                                   "an H.264 RefPicList1 picture of a higher temporal layer"))) {
                return false;
            }
        }
        // List modification (7.4.3.1) and marking (7.4.3.3), without their end operations.
        for (int x = 0; x < 2; x++) {
            if (!In(pic.modifications[x].size(), 0, 32, "H.264 list modification count")) {
                return false;
            }
            for (const StdVideoEncodeH264RefListModEntry& m : pic.modifications[x]) {
                if (!In(m.modification_of_pic_nums_idc, STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_SHORT_TERM_SUBTRACT,
                        STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_LONG_TERM, "H.264 modification_of_pic_nums_idc") ||
                    !In(m.abs_diff_pic_num_minus1, 0, maxFrameNum - 1, "H.264 abs_diff_pic_num_minus1") ||
                    !In(m.long_term_pic_num, 0, 15, "H.264 long_term_pic_num")) {
                    return false;
                }
            }
        }
        if (!In(pic.marking.size(), 0, 8, "H.264 marking operation count")) {
            return false;
        }
        for (const StdVideoEncodeH264RefPicMarkingEntry& m : pic.marking) {
            if (!In(m.memory_management_control_operation, STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_UNMARK_SHORT_TERM,
                    STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_MARK_CURRENT_AS_LONG_TERM, "H.264 memory_management_control_operation") ||
                !In(m.difference_of_pic_nums_minus1, 0, maxFrameNum - 1, "H.264 difference_of_pic_nums_minus1") ||
                !In(m.long_term_pic_num, 0, 15, "H.264 MMCO long_term_pic_num") ||
                !In(m.long_term_frame_idx, 0, 15, "H.264 long_term_frame_idx") ||
                !In(m.max_long_term_frame_idx_plus1, 0, 16, "H.264 max_long_term_frame_idx_plus1")) {
                return false;
            }
        }
        // What the setup slot and each reference record.
        for (uint32_t i = 0; i <= p.referenceCount; i++) {
            const StdVideoEncodeH264ReferenceInfo& ref = (i < p.referenceCount) ? p.references[i].info.h264 : pic.setup;
            if (!Holds((ref.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_P) ||
                           (ref.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_B) ||
                           (ref.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_I) ||
                           (ref.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_IDR),
                       "H.264 reference primary_pic_type") ||
                !In(ref.FrameNum, 0, maxFrameNum - 1, "H.264 reference FrameNum") ||
                !In(ref.long_term_frame_idx, 0, 15, "H.264 reference long_term_frame_idx") ||
                !In(ref.temporal_id, 0, 7, "H.264 reference temporal_id")) {
                return false;
            }
        }
        return true;
    }

    bool CheckH265Hrd(const enc::EncodeHrdH265& hrd, uint32_t subLayers) {
        const StdVideoH265HrdParameters& h = hrd.hrd;
        if (!In(h.bit_rate_scale, 0, 15, "H.265 bit_rate_scale") || !In(h.cpb_size_scale, 0, 15, "H.265 cpb_size_scale") ||
            !In(h.initial_cpb_removal_delay_length_minus1, 0, 31, "H.265 initial_cpb_removal_delay_length_minus1") ||
            !In(h.au_cpb_removal_delay_length_minus1, 0, 31, "H.265 au_cpb_removal_delay_length_minus1") ||
            !In(h.dpb_output_delay_length_minus1, 0, 31, "H.265 dpb_output_delay_length_minus1")) {
            return false;
        }
        for (uint32_t i = 0; i < subLayers; i++) {
            if (!In(h.cpb_cnt_minus1[i], 0, 31, "H.265 cpb_cnt_minus1")) {
                return false;
            }
        }
        return Holds(hrd.nal.size() <= subLayers, "more H.265 NAL HRD sub-layers than sub-layers") &&
               Holds(hrd.vcl.size() <= subLayers, "more H.265 VCL HRD sub-layers than sub-layers");
    }

    bool CheckH265Rps(const StdVideoH265ShortTermRefPicSet& rps, uint32_t maxDecPicBuffering, const char* name) {
        if (!Holds(!rps.flags.inter_ref_pic_set_prediction_flag, "an H.265 RPS in predicted form in the packet") ||
            !In(rps.num_negative_pics, 0, 16, name) || !In(rps.num_positive_pics, 0, 16, name) ||
            !In(rps.num_negative_pics + rps.num_positive_pics, 0, maxDecPicBuffering, name)) {
            return false;
        }
        // 7.4.8: each delta_poc_s0_minus1 and delta_poc_s1_minus1 within 0 to 2^15 - 1.
        for (uint32_t i = 0; i < rps.num_negative_pics; i++) {
            if (!In(rps.delta_poc_s0_minus1[i], 0, 32767, "H.265 delta_poc_s0_minus1")) {
                return false;
            }
        }
        for (uint32_t i = 0; i < rps.num_positive_pics; i++) {
            if (!In(rps.delta_poc_s1_minus1[i], 0, 32767, "H.265 delta_poc_s1_minus1")) {
                return false;
            }
        }
        return true;
    }

    bool CheckH265(const enc::EncodePacket& p) {
        const enc::EncodeParameterSetsH265& ps = p.parameterSets->h265;
        const StdVideoH265VideoParameterSet& vps = ps.vps;
        const StdVideoH265SequenceParameterSet& sps = ps.sps;
        const StdVideoH265PictureParameterSet& pps = ps.pps;
        const bool rateControl = p.rateControl.mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        const bool tenBit = (p.format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR);
        const int32_t qpBdOffset = 6 * sps.bit_depth_luma_minus8;
        // The VPS (7.4.3.1) and the profile, tier and level.
        if (!In(vps.vps_video_parameter_set_id, 0, 15, "H.265 vps_video_parameter_set_id") ||
            !In(vps.vps_max_sub_layers_minus1, 0, 6, "H.265 vps_max_sub_layers_minus1") ||
            !In(ps.vpsProfileTierLevel.general_level_idc, STD_VIDEO_H265_LEVEL_IDC_1_0, STD_VIDEO_H265_LEVEL_IDC_6_2,
                "H.265 VPS general_level_idc") ||
            !In(ps.spsProfileTierLevel.general_level_idc, STD_VIDEO_H265_LEVEL_IDC_1_0, STD_VIDEO_H265_LEVEL_IDC_6_2,
                "H.265 SPS general_level_idc") ||
            !Holds(ps.spsProfileTierLevel.general_profile_idc ==
                       ((p.format.chromaSubsampling != VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR)
                            ? STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS
                        : tenBit ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10
                                 : STD_VIDEO_H265_PROFILE_IDC_MAIN),
                   "an H.265 profile other than the format's") ||
            (ps.vpsHasHrd && !CheckH265Hrd(ps.vpsHrd, vps.vps_max_sub_layers_minus1 + 1u))) {
            return false;
        }
        // The SPS (7.4.3.2).
        const uint32_t minCbLog2 = sps.log2_min_luma_coding_block_size_minus3 + 3u;
        const uint32_t ctbLog2 = minCbLog2 + sps.log2_diff_max_min_luma_coding_block_size;
        const uint32_t minTbLog2 = sps.log2_min_luma_transform_block_size_minus2 + 2u;
        const uint32_t maxTbLog2 = minTbLog2 + sps.log2_diff_max_min_luma_transform_block_size;
        if (!Holds(sps.sps_video_parameter_set_id == vps.vps_video_parameter_set_id, "the SPS names another VPS") ||
            !In(sps.sps_max_sub_layers_minus1, 0, vps.vps_max_sub_layers_minus1, "H.265 sps_max_sub_layers_minus1") ||
            !In(sps.sps_seq_parameter_set_id, 0, 15, "H.265 sps_seq_parameter_set_id") ||
            !Holds(VkVaChromaOfFormatIdc(sps.chroma_format_idc) == p.format.chromaSubsampling,
                   "an H.265 chroma_format_idc other than the format's") ||
            !Holds((sps.bit_depth_luma_minus8 == (tenBit ? 2 : 0)) && (sps.bit_depth_chroma_minus8 == sps.bit_depth_luma_minus8),
                   "an H.265 bit depth other than the format's") ||
            !In(sps.log2_max_pic_order_cnt_lsb_minus4, 0, 12, "H.265 log2_max_pic_order_cnt_lsb_minus4") ||
            !In(minCbLog2, 3, 6, "H.265 MinCbLog2SizeY") || !In(ctbLog2, 4, 6, "H.265 CtbLog2SizeY") ||
            !In(minTbLog2, 2, minCbLog2 - 1, "H.265 MinTbLog2SizeY") ||
            !In(maxTbLog2, minTbLog2, std::min(5u, ctbLog2), "H.265 MaxTbLog2SizeY") ||
            !In(sps.max_transform_hierarchy_depth_inter, 0, ctbLog2 - minTbLog2, "H.265 max_transform_hierarchy_depth_inter") ||
            !In(sps.max_transform_hierarchy_depth_intra, 0, ctbLog2 - minTbLog2, "H.265 max_transform_hierarchy_depth_intra") ||
            !In(sps.pic_width_in_luma_samples, 1, 16888, "H.265 pic_width_in_luma_samples") ||
            !In(sps.pic_height_in_luma_samples, 1, 16888, "H.265 pic_height_in_luma_samples") ||
            !Holds(((sps.pic_width_in_luma_samples | sps.pic_height_in_luma_samples) & ((1u << minCbLog2) - 1)) == 0,
                   "an H.265 picture size not a multiple of MinCbSizeY") ||
            !Holds((p.format.codedExtent.width == sps.pic_width_in_luma_samples) &&
                       (p.format.codedExtent.height == sps.pic_height_in_luma_samples),
                   "the coded extent is not the SPS's") ||
            !In(sps.num_short_term_ref_pic_sets, 0, 64, "H.265 num_short_term_ref_pic_sets") ||
            !Holds(ps.shortTermRefPicSets.size() == sps.num_short_term_ref_pic_sets, "an SPS RPS count other than the SPS's") ||
            !Holds(!sps.flags.scaling_list_enabled_flag, "H.265 scaling lists") ||
            !Holds(!sps.flags.separate_colour_plane_flag, "H.265 separate colour planes")) {
            return false;
        }
        const StdVideoH265DecPicBufMgr& dpb = ps.spsDecPicBufMgr;
        const uint32_t top = sps.sps_max_sub_layers_minus1;
        if (!In(dpb.max_dec_pic_buffering_minus1[top], 0, 15, "H.265 sps_max_dec_pic_buffering_minus1") ||
            !In(dpb.max_num_reorder_pics[top], 0, dpb.max_dec_pic_buffering_minus1[top], "H.265 sps_max_num_reorder_pics") ||
            !Holds(p.format.dpbSlotCount <= dpb.max_dec_pic_buffering_minus1[top] + 1u, "more DPB slots than the SPS's DPB")) {
            return false;
        }
        const VkExtent2D crop = ChromaUnit(p.format);
        if (sps.flags.conformance_window_flag &&
            !Holds((Cropped(crop.width, sps.conf_win_left_offset, sps.conf_win_right_offset) < sps.pic_width_in_luma_samples) &&
                       (Cropped(crop.height, sps.conf_win_top_offset, sps.conf_win_bottom_offset) < sps.pic_height_in_luma_samples),
                   "an H.265 conformance window past the picture")) {
            return false;
        }
        for (const StdVideoH265ShortTermRefPicSet& rps : ps.shortTermRefPicSets) {
            if (!CheckH265Rps(rps, dpb.max_dec_pic_buffering_minus1[top], "H.265 SPS RPS pictures")) {
                return false;
            }
        }
        if (sps.flags.vui_parameters_present_flag) {
            const StdVideoH265SequenceParameterSetVui& vui = ps.vui;
            if (!In(vui.video_format, 0, 5, "H.265 video_format") ||
                !In(vui.chroma_sample_loc_type_top_field, 0, 5, "H.265 chroma_sample_loc_type_top_field") ||
                !In(vui.chroma_sample_loc_type_bottom_field, 0, 5, "H.265 chroma_sample_loc_type_bottom_field") ||
                (vui.flags.vui_timing_info_present_flag && !Holds((vui.vui_num_units_in_tick > 0) && (vui.vui_time_scale > 0),
                                                                  "H.265 timing with a zero tick or time scale")) ||
                (vui.flags.vui_hrd_parameters_present_flag && !CheckH265Hrd(ps.vuiHrd, sps.sps_max_sub_layers_minus1 + 1u))) {
                return false;
            }
        }
        // The PPS (7.4.3.3).
        if (!In(pps.pps_pic_parameter_set_id, 0, 63, "H.265 pps_pic_parameter_set_id") ||
            !Holds(pps.pps_seq_parameter_set_id == sps.sps_seq_parameter_set_id, "the PPS names another SPS") ||
            !In(pps.num_extra_slice_header_bits, 0, 2, "H.265 num_extra_slice_header_bits") ||
            !In(pps.num_ref_idx_l0_default_active_minus1, 0, 14, "H.265 num_ref_idx_l0_default_active_minus1") ||
            !In(pps.num_ref_idx_l1_default_active_minus1, 0, 14, "H.265 num_ref_idx_l1_default_active_minus1") ||
            !In(pps.init_qp_minus26, -(26 + qpBdOffset), 25, "H.265 init_qp_minus26") ||
            !In(pps.diff_cu_qp_delta_depth, 0, sps.log2_diff_max_min_luma_coding_block_size, "H.265 diff_cu_qp_delta_depth") ||
            !In(pps.pps_cb_qp_offset, -12, 12, "H.265 pps_cb_qp_offset") ||
            !In(pps.pps_cr_qp_offset, -12, 12, "H.265 pps_cr_qp_offset") ||
            !In(pps.pps_beta_offset_div2, -6, 6, "H.265 pps_beta_offset_div2") ||
            !In(pps.pps_tc_offset_div2, -6, 6, "H.265 pps_tc_offset_div2") ||
            !In(pps.log2_parallel_merge_level_minus2, 0, ctbLog2 - 2, "H.265 log2_parallel_merge_level_minus2") ||
            !Holds(!pps.flags.tiles_enabled_flag, "H.265 tiles") ||
            !Holds(!pps.flags.entropy_coding_sync_enabled_flag, "H.265 WPP") ||
            !Holds(!pps.flags.pps_scaling_list_data_present_flag, "H.265 PPS scaling lists")) {
            return false;
        }
        // transquant_bypass_enabled_flag only lets coding units signal a lossless bypass, which the
        // implementation decides per unit; VAConfigAttribEncHEVCFeatures offers it where the
        // implementation's Std syntax flags say it codes the flag as the client sets it.
        // The picture (7.4.7).
        const enc::EncodePictureH265& pic = p.h265;
        const StdVideoEncodeH265PictureInfo& info = pic.info;
        const StdVideoH265PictureType type = info.pic_type;
        const uint32_t nal = pic.nalUnitType;
        const bool irap = (nal >= 16) && (nal <= 21);
        if (!Holds((type == STD_VIDEO_H265_PICTURE_TYPE_P) || (type == STD_VIDEO_H265_PICTURE_TYPE_B) ||
                       (type == STD_VIDEO_H265_PICTURE_TYPE_I) || (type == STD_VIDEO_H265_PICTURE_TYPE_IDR),
                   "H.265 pic_type") ||
            !Holds((nal <= 9) || ((nal >= 16) && (nal <= 21)), "an H.265 nal_unit_type that is no picture") ||
            !Holds(((nal == 19) || (nal == 20)) == (type == STD_VIDEO_H265_PICTURE_TYPE_IDR),
                   "an H.265 IDR type against its NAL unit type") ||
            !Holds(!irap || (type == STD_VIDEO_H265_PICTURE_TYPE_I) || (type == STD_VIDEO_H265_PICTURE_TYPE_IDR),
                   "an H.265 IRAP picture that predicts") ||
            !Holds(info.flags.IrapPicFlag == irap, "H.265 IrapPicFlag against the NAL unit type") ||
            !Holds(info.sps_video_parameter_set_id == vps.vps_video_parameter_set_id, "the picture names another VPS") ||
            !Holds(info.pps_seq_parameter_set_id == sps.sps_seq_parameter_set_id, "the picture names another SPS") ||
            !Holds(info.pps_pic_parameter_set_id == pps.pps_pic_parameter_set_id, "the picture names another PPS") ||
            !In(info.TemporalId, 0, sps.sps_max_sub_layers_minus1, "H.265 TemporalId") ||
            !Holds(!irap || (info.TemporalId == 0), "an H.265 IRAP picture in a temporal sub-layer") ||
            !Holds(pic.setup.TemporalId == info.TemporalId, "the H.265 setup reference in another temporal sub-layer") ||
            !Holds(
                !info.flags.short_term_ref_pic_set_sps_flag || (info.short_term_ref_pic_set_idx < sps.num_short_term_ref_pic_sets),
                "H.265 short_term_ref_pic_set_idx past the SPS's sets") ||
            (!info.flags.short_term_ref_pic_set_sps_flag &&
             !CheckH265Rps(pic.shortTermRefPicSet, dpb.max_dec_pic_buffering_minus1[top], "H.265 slice RPS pictures"))) {
            return false;
        }
        // The slice segments (7.4.7.1).
        const uint32_t ctbSize = 1u << ctbLog2;
        const uint32_t picSizeInCtbs =
            ((sps.pic_width_in_luma_samples + ctbSize - 1) / ctbSize) * ((sps.pic_height_in_luma_samples + ctbSize - 1) / ctbSize);
        if (!In(pic.slices.size(), 1, picSizeInCtbs, "H.265 slice segment count") ||
            !Holds((m_config.h265MaxSliceSegments == 0) || (pic.slices.size() <= m_config.h265MaxSliceSegments),
                   "more H.265 slice segments than the implementation encodes in a picture (VAConfigAttribEncMaxSlices)") ||
            !Holds(pic.constantQp.size() == pic.slices.size(), "a constant QP count other than the slice segment count")) {
            return false;
        }
        bool predicts = false;
        bool bipredicts = false;
        for (size_t i = 0; i < pic.slices.size(); i++) {
            const StdVideoEncodeH265SliceSegmentHeader& slice = pic.slices[i];
            const StdVideoH265SliceType sliceType = slice.slice_type;
            const bool allowed = (sliceType == STD_VIDEO_H265_SLICE_TYPE_I) ||
                                 ((sliceType == STD_VIDEO_H265_SLICE_TYPE_P) &&
                                  ((type == STD_VIDEO_H265_PICTURE_TYPE_P) || (type == STD_VIDEO_H265_PICTURE_TYPE_B))) ||
                                 ((sliceType == STD_VIDEO_H265_SLICE_TYPE_B) && (type == STD_VIDEO_H265_PICTURE_TYPE_B));
            const int32_t sliceQp = 26 + pps.init_qp_minus26 + slice.slice_qp_delta;
            if (!Holds(allowed, "an H.265 slice type the picture type does not allow") ||
                !Holds((i == 0) ? (slice.slice_segment_address == 0)
                                : (slice.slice_segment_address > pic.slices[i - 1].slice_segment_address),
                       "H.265 slice_segment_address out of order") ||
                !In(slice.slice_segment_address, 0, picSizeInCtbs - 1, "H.265 slice_segment_address") ||
                !In(slice.MaxNumMergeCand, 1, 5, "H.265 MaxNumMergeCand") || !In(sliceQp, -qpBdOffset, 51, "H.265 SliceQpY") ||
                !In(slice.slice_cb_qp_offset, -12, 12, "H.265 slice_cb_qp_offset") ||
                !In(slice.slice_cr_qp_offset, -12, 12, "H.265 slice_cr_qp_offset") ||
                !In(pps.pps_cb_qp_offset + slice.slice_cb_qp_offset, -12, 12, "H.265 pps_cb_qp_offset + slice_cb_qp_offset") ||
                !In(pps.pps_cr_qp_offset + slice.slice_cr_qp_offset, -12, 12, "H.265 pps_cr_qp_offset + slice_cr_qp_offset") ||
                !In(slice.slice_beta_offset_div2, -6, 6, "H.265 slice_beta_offset_div2") ||
                !In(slice.slice_tc_offset_div2, -6, 6, "H.265 slice_tc_offset_div2") ||
                !ConstantQp(pic.constantQp[i], -qpBdOffset, 51, rateControl, "H.265 constant QP") ||
                !Holds(slice.pWeightTable == nullptr, "an H.265 weight table pointer in the packet")) {
                return false;
            }
            predicts = predicts || (sliceType != STD_VIDEO_H265_SLICE_TYPE_I);
            bipredicts = bipredicts || (sliceType == STD_VIDEO_H265_SLICE_TYPE_B);
        }
        // Weighted prediction, which a P slice under weighted_pred_flag and a B slice under
        // weighted_bipred_flag would code, has no weights in the packet; long-term pictures are not encoded.
        if (!Holds(!(predicts && pps.flags.weighted_pred_flag) && !(bipredicts && pps.flags.weighted_bipred_flag),
                   "H.265 weighted prediction") ||
            !Holds((pic.longTermRefPics.num_long_term_sps == 0) && (pic.longTermRefPics.num_long_term_pics == 0),
                   "H.265 long-term reference pictures")) {
            return false;
        }
        const StdVideoEncodeH265ReferenceListsInfo& lists = pic.lists;
        if (!In(lists.num_ref_idx_l0_active_minus1, 0, 14, "H.265 num_ref_idx_l0_active_minus1") ||
            !In(lists.num_ref_idx_l1_active_minus1, 0, 14, "H.265 num_ref_idx_l1_active_minus1")) {
            return false;
        }
        for (uint32_t i = 0; i < STD_VIDEO_H265_MAX_NUM_LIST_REF; i++) {
            const bool active0 = predicts && (i <= lists.num_ref_idx_l0_active_minus1);
            const bool active1 = bipredicts && (i <= lists.num_ref_idx_l1_active_minus1);
            if ((active0 ? !Entry(lists.RefPicList0[i], p.referenceCount, false, "H.265 RefPicList0")
                         : !Holds(lists.RefPicList0[i] == enc::NoEntry,
                                  "H.265 RefPicList0 names a reference past its active entries")) ||
                (active1 ? !Entry(lists.RefPicList1[i], p.referenceCount, false, "H.265 RefPicList1")
                         : !Holds(lists.RefPicList1[i] == enc::NoEntry,
                                  "H.265 RefPicList1 names a reference past its active entries")) ||
                !In(lists.list_entry_l0[i], 0, 15, "H.265 list_entry_l0") ||
                !In(lists.list_entry_l1[i], 0, 15, "H.265 list_entry_l1")) {
                return false;
            }
            // 8.3.2: a picture's lists hold no picture of a higher temporal sub-layer.
            if ((active0 && !Holds(p.references[lists.RefPicList0[i]].info.h265.TemporalId <= info.TemporalId,
                                   "an H.265 RefPicList0 picture of a higher temporal sub-layer")) ||
                (active1 && !Holds(p.references[lists.RefPicList1[i]].info.h265.TemporalId <= info.TemporalId,
                                   "an H.265 RefPicList1 picture of a higher temporal sub-layer"))) {
                return false;
            }
        }
        for (uint32_t i = 0; i <= p.referenceCount; i++) {
            const StdVideoEncodeH265ReferenceInfo& ref = (i < p.referenceCount) ? p.references[i].info.h265 : pic.setup;
            if (!Holds((ref.pic_type == STD_VIDEO_H265_PICTURE_TYPE_P) || (ref.pic_type == STD_VIDEO_H265_PICTURE_TYPE_B) ||
                           (ref.pic_type == STD_VIDEO_H265_PICTURE_TYPE_I) || (ref.pic_type == STD_VIDEO_H265_PICTURE_TYPE_IDR),
                       "H.265 reference pic_type") ||
                !In(ref.TemporalId, 0, sps.sps_max_sub_layers_minus1, "H.265 reference TemporalId") ||
                !Holds(!ref.flags.used_for_long_term_reference, "an H.265 long-term reference")) {
                return false;
            }
        }
        return true;
    }

    bool CheckAV1(const enc::EncodePacket& p) {
        const enc::EncodeParameterSetsAV1& ps = p.parameterSets->av1;
        const StdVideoAV1SequenceHeader& seq = ps.sequenceHeader;
        const StdVideoAV1ColorConfig& color = ps.colorConfig;
        const bool rateControl = p.rateControl.mode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        // The sequence header (6.4) as the encode takes it: profile 0, 4:2:0, 8 or 10 bits, 64x64 superblocks.
        const uint32_t orderHintBits = seq.flags.enable_order_hint ? seq.order_hint_bits_minus_1 + 1u : 0u;
        if (!Holds(seq.seq_profile == STD_VIDEO_AV1_PROFILE_MAIN, "an AV1 profile other than Main") ||
            !In(seq.frame_width_bits_minus_1, 0, 15, "AV1 frame_width_bits_minus_1") ||
            !In(seq.frame_height_bits_minus_1, 0, 15, "AV1 frame_height_bits_minus_1") ||
            !In(seq.max_frame_width_minus_1, 0, (1 << (seq.frame_width_bits_minus_1 + 1)) - 1, "AV1 max_frame_width_minus_1") ||
            !In(seq.max_frame_height_minus_1, 0, (1 << (seq.frame_height_bits_minus_1 + 1)) - 1, "AV1 max_frame_height_minus_1") ||
            !In(seq.order_hint_bits_minus_1, 0, 7, "AV1 order_hint_bits_minus_1") ||
            !In(seq.seq_force_integer_mv, 0, STD_VIDEO_AV1_SELECT_INTEGER_MV, "AV1 seq_force_integer_mv") ||
            !In(seq.seq_force_screen_content_tools, 0, STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS,
                "AV1 seq_force_screen_content_tools") ||
            !Holds(!seq.flags.enable_superres, "AV1 superres") || !Holds(!seq.flags.film_grain_params_present, "AV1 film grain") ||
            !Holds(!seq.flags.reduced_still_picture_header || seq.flags.still_picture, "an AV1 reduced header on a sequence") ||
            !Holds(!color.flags.mono_chrome, "monochrome AV1") ||
            !Holds((color.subsampling_x == 1) && (color.subsampling_y == 1), "AV1 subsampling other than 4:2:0") ||
            !Holds(color.BitDepth == ((p.format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) ? 10 : 8),
                   "an AV1 bit depth other than the format's") ||
            !In(color.chroma_sample_position, 0, 3, "AV1 chroma_sample_position") ||
            !Holds((p.format.codedExtent.width <= seq.max_frame_width_minus_1 + 1u) &&
                       (p.format.codedExtent.height <= seq.max_frame_height_minus_1 + 1u),
                   "a coded extent past the sequence's maximum frame size") ||
            (seq.flags.timing_info_present_flag &&
             !Holds((ps.timingInfo.num_units_in_display_tick > 0) && (ps.timingInfo.time_scale > 0),
                    "AV1 timing with a zero tick or time scale")) ||
            !In(ps.operatingPoint.seq_level_idx, 0, 31, "AV1 seq_level_idx") ||
            !In(ps.operatingPoint.seq_tier, 0, 1, "AV1 seq_tier")) {
            return false;
        }
        if (seq.flags.frame_id_numbers_present_flag &&
            (!In(seq.delta_frame_id_length_minus_2, 0, 14, "AV1 delta_frame_id_length_minus_2") ||
             !In(seq.additional_frame_id_length_minus_1, 0, 16 - (seq.delta_frame_id_length_minus_2 + 2) - 1,
                 "AV1 additional_frame_id_length_minus_1"))) {
            return false;
        }
        // The frame header (6.8).
        const enc::EncodePictureAV1& pic = p.av1;
        const StdVideoEncodeAV1PictureInfo& info = pic.info;
        const StdVideoAV1FrameType type = info.frame_type;
        const bool intra = (type == STD_VIDEO_AV1_FRAME_TYPE_KEY) || (type == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY);
        if (!In(type, STD_VIDEO_AV1_FRAME_TYPE_KEY, STD_VIDEO_AV1_FRAME_TYPE_SWITCH, "AV1 frame_type") ||
            !Holds(!info.flags.use_superres, "an AV1 superres frame") ||
            !Holds((orderHintBits == 0) || (info.order_hint < (1u << orderHintBits)), "AV1 order_hint past its bits") ||
            !In(info.primary_ref_frame, 0, STD_VIDEO_AV1_PRIMARY_REF_NONE, "AV1 primary_ref_frame") ||
            !Holds(!(intra || info.flags.error_resilient_mode) || (info.primary_ref_frame == STD_VIDEO_AV1_PRIMARY_REF_NONE),
                   "an intra or error-resilient AV1 frame with a primary reference frame") ||
            !Holds((type != STD_VIDEO_AV1_FRAME_TYPE_KEY) || !info.flags.show_frame || (info.refresh_frame_flags == 0xFF),
                   "a shown AV1 key frame that does not refresh every reference frame") ||
            !Holds((type != STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY) || (info.refresh_frame_flags != 0xFF),
                   "an AV1 intra-only frame that refreshes every reference frame") ||
            !In(info.interpolation_filter, STD_VIDEO_AV1_INTERPOLATION_FILTER_EIGHTTAP,
                STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE, "AV1 interpolation_filter") ||
            !In(info.TxMode, STD_VIDEO_AV1_TX_MODE_ONLY_4X4, STD_VIDEO_AV1_TX_MODE_SELECT, "AV1 TxMode") ||
            !In(info.delta_q_res, 0, 3, "AV1 delta_q_res") || !In(info.delta_lf_res, 0, 3, "AV1 delta_lf_res") ||
            !Holds((pic.frameExtent.width >= 1) && (pic.frameExtent.height >= 1), "an empty AV1 frame") ||
            !Holds((pic.frameExtent.width <= p.format.codedExtent.width) && (pic.frameExtent.height <= p.format.codedExtent.height),
                   "an AV1 frame past the format's coded extent") ||
            !Holds(info.flags.frame_size_override_flag || ((pic.frameExtent.width == seq.max_frame_width_minus_1 + 1u) &&
                                                           (pic.frameExtent.height == seq.max_frame_height_minus_1 + 1u)),
                   "an AV1 frame size other than the maximum without frame_size_override_flag")) {
            return false;
        }
        for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
            if (((orderHintBits != 0) &&
                 !Holds(info.ref_order_hint[i] < (1u << orderHintBits), "AV1 ref_order_hint past its bits")) ||
                !Entry(pic.referenceFrames[i], p.referenceCount, true, "AV1 reference frame entry")) {
                return false;
            }
        }
        bool names = false;
        for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
            // ref_frame_idx is coded for frames that predict; an intra frame's are -1, as no frame is named.
            if (!In(info.ref_frame_idx[i], intra ? -1 : 0, 7, "AV1 ref_frame_idx") ||
                !Entry(pic.referenceNames[i], p.referenceCount, true, "AV1 reference name entry")) {
                return false;
            }
            names = names || (pic.referenceNames[i] != enc::NoEntry);
        }
        if (!In(pic.predictionMode, VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR,
                VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR, "AV1 prediction mode") ||
            !In(pic.rateControlGroup, VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR,
                VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_BIPREDICTIVE_KHR, "AV1 rate control group") ||
            !Holds(!intra || (pic.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR),
                   "an intra AV1 frame that predicts") ||
            !Holds((pic.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR) || names,
                   "an AV1 frame that predicts from no reference name")) {
            return false;
        }
        // Tiles (6.8.14): the column and row starts cover the frame's mode-info units in order.
        const StdVideoAV1TileInfo& tiles = pic.tileInfo;
        const uint32_t miCols = 2 * ((pic.frameExtent.width + 7) >> 3);
        const uint32_t miRows = 2 * ((pic.frameExtent.height + 7) >> 3);
        const uint32_t tileCount = static_cast<uint32_t>(tiles.TileCols) * tiles.TileRows;
        if (!In(tiles.TileCols, 1, 64, "AV1 TileCols") || !In(tiles.TileRows, 1, 64, "AV1 TileRows") ||
            !Holds(pic.miColStarts.size() == tiles.TileCols + 1u, "AV1 MiColStarts of another count than TileCols + 1") ||
            !Holds(pic.miRowStarts.size() == tiles.TileRows + 1u, "AV1 MiRowStarts of another count than TileRows + 1") ||
            !In(tiles.context_update_tile_id, 0, tileCount - 1, "AV1 context_update_tile_id") ||
            !In(tiles.tile_size_bytes_minus_1, 0, 3, "AV1 tile_size_bytes_minus_1") ||
            !Holds(pic.widthInSbsMinus1.empty() || (pic.widthInSbsMinus1.size() == tiles.TileCols),
                   "AV1 tile widths of another count than TileCols") ||
            !Holds(pic.heightInSbsMinus1.empty() || (pic.heightInSbsMinus1.size() == tiles.TileRows),
                   "AV1 tile heights of another count than TileRows")) {
            return false;
        }
        for (const std::vector<uint16_t>* starts : {&pic.miColStarts, &pic.miRowStarts}) {
            const uint32_t end = (starts == &pic.miColStarts) ? miCols : miRows;
            for (size_t i = 0; i < starts->size(); i++) {
                const uint32_t start = (*starts)[i];
                if (!Holds((i == 0) ? (start == 0) : (start > (*starts)[i - 1]), "AV1 tile starts out of order") ||
                    !Holds((i + 1 < starts->size()) ? (start < end) : (start >= end),
                           "AV1 tile starts past the frame or short of it")) {
                    return false;
                }
            }
        }
        uint32_t next = 0;
        for (const auto& [first, last] : pic.tileGroups) {
            if (!Holds((first == next) && (first <= last) && (last < tileCount),
                       "AV1 tile groups that do not cover the tiles in order")) {
                return false;
            }
            next = last + 1;
        }
        if (!Holds(pic.tileGroups.empty() || (next == tileCount), "AV1 tile groups that stop before the last tile")) {
            return false;
        }
        // Quantization (6.8.11), segmentation (6.8.13), the loop filter (6.8.10), CDEF (6.10.14) and restoration (6.10.15).
        const StdVideoAV1Quantization& q = pic.quantization;
        if (!In(q.DeltaQYDc, -64, 63, "AV1 DeltaQYDc") || !In(q.DeltaQUDc, -64, 63, "AV1 DeltaQUDc") ||
            !In(q.DeltaQUAc, -64, 63, "AV1 DeltaQUAc") || !In(q.DeltaQVDc, -64, 63, "AV1 DeltaQVDc") ||
            !In(q.DeltaQVAc, -64, 63, "AV1 DeltaQVAc") || !Holds(!q.flags.using_qmatrix, "AV1 quantizer matrices") ||
            !ConstantQp(static_cast<int32_t>(pic.constantQIndex), 0, 255, rateControl, "AV1 constant quantizer index")) {
            return false;
        }
        // CodedLossless (5.9.2) without segmentation: quantizer index 0 and no DC or AC delta.
        const bool lossless = !rateControl && (pic.constantQIndex == 0) && !info.flags.segmentation_enabled && (q.DeltaQYDc == 0) &&
                              (q.DeltaQUDc == 0) && (q.DeltaQUAc == 0) && (q.DeltaQVDc == 0) && (q.DeltaQVAc == 0);
        if (!Holds(!lossless, "a lossless AV1 frame")) {
            return false;
        }
        if (info.flags.segmentation_enabled) {
            const StdVideoAV1Segmentation& s = pic.segmentation;
            for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_SEGMENTS; i++) {
                if (!In(s.FeatureData[i][0], -255, 255, "AV1 segment alternative quantizer") ||
                    !In(s.FeatureData[i][1], -63, 63, "AV1 segment loop filter Y vertical") ||
                    !In(s.FeatureData[i][2], -63, 63, "AV1 segment loop filter Y horizontal") ||
                    !In(s.FeatureData[i][3], -63, 63, "AV1 segment loop filter U") ||
                    !In(s.FeatureData[i][4], -63, 63, "AV1 segment loop filter V") ||
                    !In(s.FeatureData[i][5], 0, 7, "AV1 segment reference frame")) {
                    return false;
                }
            }
        }
        const StdVideoAV1LoopFilter& lf = pic.loopFilter;
        for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_LOOP_FILTER_STRENGTHS; i++) {
            if (!In(lf.loop_filter_level[i], 0, 63, "AV1 loop_filter_level")) {
                return false;
            }
        }
        for (uint32_t i = 0; i < STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME; i++) {
            if (!In(lf.loop_filter_ref_deltas[i], -64, 63, "AV1 loop_filter_ref_deltas")) {
                return false;
            }
        }
        if (!In(lf.loop_filter_sharpness, 0, 7, "AV1 loop_filter_sharpness") ||
            !In(lf.loop_filter_mode_deltas[0], -64, 63, "AV1 loop_filter_mode_deltas") ||
            !In(lf.loop_filter_mode_deltas[1], -64, 63, "AV1 loop_filter_mode_deltas")) {
            return false;
        }
        const StdVideoAV1CDEF& cdef = pic.cdef;
        if (!In(cdef.cdef_damping_minus_3, 0, 3, "AV1 cdef_damping_minus_3") || !In(cdef.cdef_bits, 0, 3, "AV1 cdef_bits")) {
            return false;
        }
        for (uint32_t i = 0; i < (1u << cdef.cdef_bits); i++) {
            if (!In(cdef.cdef_y_pri_strength[i], 0, 15, "AV1 cdef_y_pri_strength") ||
                !In(cdef.cdef_y_sec_strength[i], 0, 3, "AV1 cdef_y_sec_strength") ||
                !In(cdef.cdef_uv_pri_strength[i], 0, 15, "AV1 cdef_uv_pri_strength") ||
                !In(cdef.cdef_uv_sec_strength[i], 0, 3, "AV1 cdef_uv_sec_strength")) {
                return false;
            }
        }
        for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_NUM_PLANES; i++) {
            if (!In(pic.loopRestoration.FrameRestorationType[i], STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE,
                    STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SWITCHABLE, "AV1 FrameRestorationType")) {
                return false;
            }
        }
        for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
            if (!In(pic.globalMotion.GmType[i], 0, 3, "AV1 GmType")) {
                return false;
            }
        }
        for (uint32_t i = 0; i <= p.referenceCount; i++) {
            const StdVideoEncodeAV1ReferenceInfo& ref = (i < p.referenceCount) ? p.references[i].info.av1 : pic.setup;
            if (!In(ref.frame_type, STD_VIDEO_AV1_FRAME_TYPE_KEY, STD_VIDEO_AV1_FRAME_TYPE_SWITCH, "AV1 reference frame_type") ||
                !Holds((orderHintBits == 0) || (ref.OrderHint < (1u << orderHintBits)), "AV1 reference OrderHint past its bits") ||
                !Holds(ref.pExtensionHeader == nullptr, "an AV1 extension header pointer in the packet")) {
                return false;
            }
        }
        return true;
    }

    VkVaEncodeConfig m_config;
    std::string m_why;
};

}  // namespace

bool VkVaValidatePacket(const VkVaEncodeConfig& config, const enc::EncodePacket& packet, std::string* why) {
    return Validator(config).Validate(packet, why);
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
