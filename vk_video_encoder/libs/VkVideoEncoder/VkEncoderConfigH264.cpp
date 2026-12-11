/*
* Copyright 2023 NVIDIA Corporation.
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

#include "VkVideoEncoder/VkEncoderConfigH264.h"
#include <string>
#include <cstdlib>
#include "Logger.h"

// Vulkan-Headers >= 1.4.360 added the High 10 and High 4:2:2 enumerators to
// StdVideoH264ProfileIdc. Older SDKs (e.g. the 1.4.341 Windows SDK) stop at
// HIGH_444_PREDICTIVE, so an unguarded reference would restrict this file to a
// header at 1.4.360 or newer: the Linux build fetches such a copy, an installed
// Windows SDK need not be that new. Defining the enumerators when they are
// absent keeps both builds compiling; where the header defines them the shim is
// inert. The values are the H.264 profile_idc numbers themselves, fixed by the
// codec spec.
#ifndef STD_VIDEO_H264_PROFILE_IDC_HIGH_10
#define STD_VIDEO_H264_PROFILE_IDC_HIGH_10  ((StdVideoH264ProfileIdc)110)
#endif
#ifndef STD_VIDEO_H264_PROFILE_IDC_HIGH_422
#define STD_VIDEO_H264_PROFILE_IDC_HIGH_422 ((StdVideoH264ProfileIdc)122)
#endif


int EncoderConfigH264::DoParseArguments(int argc, const char* argv[])
{
    std::vector<std::string> args(argv, argv + argc);

    for (int32_t i = 0; i < argc; i++) {
        if (args[i] == "--slices") {
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            char* end = nullptr;
            sliceCount = static_cast<int32_t>(strtol(args[i].c_str(), &end, 10));
            if (end == args[i].c_str()) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--maxNumRefFrames") {
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            char* end = nullptr;
            const long refs = strtol(args[i].c_str(), &end, 10);
            if ((end == args[i].c_str()) || (*end != '\0') || (refs < 1) || (refs > 16)) {
                LOG_ERROR("%s takes 1 to 16 reference frames, not %s\n", args[i - 1].c_str(), args[i].c_str());
                return -1;
            }
            // Set before InitializeParameters(), whose level selection needs a DPB that holds them.
            maxNumRefFramesOption = static_cast<uint8_t>(refs);
            numRefFrames = maxNumRefFramesOption;
        } else if (args[i] == "--profile") {
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            std::string profileStr = args[i];
            if (profileStr == "baseline" || profileStr == "0") {
                profileIdc = STD_VIDEO_H264_PROFILE_IDC_BASELINE;
            } else if (profileStr == "main" || profileStr == "1") {
                profileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
            } else if (profileStr == "high" || profileStr == "2") {
                profileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
            } else if (profileStr == "high422" || profileStr == "4") {
                profileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH_422;
            } else if (profileStr == "high444" || profileStr == "3") {
                profileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE;
            } else {
                LOG_ERROR("Invalid H.264 profile: %s\n", profileStr.c_str());
                return -1;
            }
        } else {
            LOG_ERROR("Unrecognized option: %s\n", argv[i]);
            return -1;
        }
    }

    return 0;
}

StdVideoH264LevelIdc EncoderConfigH264::DetermineLevel(uint8_t dpbSize,
                                                       uint32_t bitrate,
                                                       uint32_t _vbvBufferSize,
                                                       double frameRate)
{
    uint32_t cpbBrNalFactor = 1200;

    // Adjust cpbBrNalFactor depending on whether the High (or greater) profile
    // is being used
    if (profileIdc >= STD_VIDEO_H264_PROFILE_IDC_HIGH) {
        cpbBrNalFactor = (profileIdc >= STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE) ? 4800 : 1500;
    }

    uint32_t frameSizeInMbs = pic_width_in_mbs * pic_height_in_map_units;
    for (uint32_t idx = 0; idx < levelLimitsSize; idx++) {
        if ((frameSizeInMbs * frameRate) > levelLimits[idx].maxMBPS) continue;

        if ((frameSizeInMbs) > ((uint32_t)levelLimits[idx].maxFS)) continue;
        if ((frameSizeInMbs * numRefFrames * 384) > levelLimits[idx].maxDPB * 1024) continue;

        if ((bitrate != 0) && (bitrate > ((uint32_t)levelLimits[idx].maxBR * cpbBrNalFactor))) continue;
        if ((_vbvBufferSize != 0) && (_vbvBufferSize > ((uint32_t)levelLimits[idx].maxCPB * cpbBrNalFactor))) continue;

        return levelLimits[idx].level;
    }

    assert(!"Invalid h264_level");
    return STD_VIDEO_H264_LEVEL_IDC_INVALID;
}

void EncoderConfigH264::SetAspectRatio(StdVideoH264SequenceParameterSetVui *vui,
                                       int32_t width, int32_t height,
                                       int32_t darWidth, int32_t darHeight) {

    static const struct {
        int32_t width;
        int32_t height;
        StdVideoH264AspectRatioIdc ratio;
    } sar_table[] = {{ 1, 1, STD_VIDEO_H264_ASPECT_RATIO_IDC_SQUARE},   {12, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_12_11},
                     { 10, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_10_11},  {16, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_16_11},
                     { 40, 33, STD_VIDEO_H264_ASPECT_RATIO_IDC_40_33},  {24, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_24_11},
                     { 20, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_20_11},  {32, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_32_11},
                     { 80, 33, STD_VIDEO_H264_ASPECT_RATIO_IDC_80_33},  {18, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_18_11},
                     { 15, 11, STD_VIDEO_H264_ASPECT_RATIO_IDC_15_11},  {64, 33, STD_VIDEO_H264_ASPECT_RATIO_IDC_64_33},
                     { 160, 99, STD_VIDEO_H264_ASPECT_RATIO_IDC_160_99}};

    if (darWidth <= 0 && darHeight <= 0) {
        return;
    }

    vui->flags.aspect_ratio_info_present_flag = true;

    // convert DAR to SAR
    uint32_t w = height * darWidth;
    uint32_t h = width  * darHeight;
    int32_t d = Gcd(w, h);
    w /= d;
    h /= d;

    vui->aspect_ratio_idc = STD_VIDEO_H264_ASPECT_RATIO_IDC_INVALID;
    for (uint32_t i = 0; i < ARRAYSIZE(sar_table); i++) {
        if (((unsigned int)(sar_table[i].width) == w) && ((unsigned int)(sar_table[i].height) == h)) {
            vui->aspect_ratio_idc = sar_table[i].ratio;
            break;
        }
    }

    if (vui->aspect_ratio_idc == STD_VIDEO_H264_ASPECT_RATIO_IDC_INVALID) {
        vui->aspect_ratio_idc = STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR;
        assert(w <= 0xFFFF);
        assert(h <= 0xFFFF);
        vui->sar_width = w & 0xFFFF;
        vui->sar_height = h & 0xFFFF;
    }
}

StdVideoH264SequenceParameterSetVui*
EncoderConfigH264::InitVuiParameters(StdVideoH264SequenceParameterSetVui *vui,
                                     StdVideoH264HrdParameters *pHrdParameters) {

    SetAspectRatio(vui, PictureWidth(), PictureHeight(), darWidth, darHeight);

    if (!!overscan_info_present_flag) {
        vui->flags.overscan_info_present_flag = true;
        vui->flags.overscan_appropriate_flag = !!overscan_appropriate_flag;
    }

    if (!!video_signal_type_present_flag) {
        vui->flags.video_signal_type_present_flag = true;

        vui->video_format = video_format;

        vui->flags.video_full_range_flag = !!video_full_range_flag;

        if (!!color_description_present_flag) {
            vui->flags.color_description_present_flag = true;

            vui->colour_primaries = colour_primaries;
            vui->transfer_characteristics = transfer_characteristics;
            vui->matrix_coefficients = matrix_coefficients;
        }
    }

    vui->flags.chroma_loc_info_present_flag = chroma_loc_info_present_flag;
    if (!!chroma_loc_info_present_flag) {
        // BOTH FIELDS, and the same value in both -- see the identical note
        // in EncoderConfigH265::InitVuiParameters. The flag was plumbed and
        // the type was not, so the flag could only ever advertise 0.
        vui->chroma_sample_loc_type_top_field    = chroma_sample_loc_type;
        vui->chroma_sample_loc_type_bottom_field = chroma_sample_loc_type;
    }

    if ((frameRateNumerator > 0) && (frameRateDenominator > 0)) {
        double frameRate = (double)frameRateNumerator / frameRateDenominator;

        const int ticks_1000 = (int)(frameRate * 1000.0 + 0.5);
        const int ticks_1001 = (int)(frameRate * 1001.0 + 0.5);

        if ((ticks_1001 % 500) == 0) {
            vui->time_scale = ticks_1001 * 2;
            vui->num_units_in_tick = 1001;
        } else {
            vui->time_scale = ticks_1000 * 2;
            vui->num_units_in_tick = 1000;
        }

        vui->flags.timing_info_present_flag = true;
        vui->flags.fixed_frame_rate_flag = true;
    }

    if (!!bitstream_restriction_flag) {
        vui->flags.bitstream_restriction_flag = true;
    }

    // TODO: set this to true when enabling buffering period SEI messages
    vui->flags.nal_hrd_parameters_present_flag = false;

    if (vui->flags.nal_hrd_parameters_present_flag) {
        assert(pHrdParameters);
        pHrdParameters->cpb_cnt_minus1 = 0;  // one CPB
        pHrdParameters->bit_rate_scale = 0;  // 64 bits units
        pHrdParameters->cpb_size_scale = 0;  // 16 bits units

        uint64_t bitrate = (hrdBitrate >> (6 + pHrdParameters->bit_rate_scale)) - 1;
        assert((bitrate & 0xFFFFFFFF00000000) == 0);

        uint64_t cbpsize = (vbvBufferSize >> (4 + pHrdParameters->cpb_size_scale)) - 1;
        assert((cbpsize & 0xFFFFFFFF00000000) == 0);

        pHrdParameters->bit_rate_value_minus1[0] = (uint32_t)bitrate;
        pHrdParameters->cpb_size_value_minus1[0] = (uint32_t)cbpsize;
        pHrdParameters->cbr_flag[0] = (rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR);

        pHrdParameters->initial_cpb_removal_delay_length_minus1 = 23;
        pHrdParameters->cpb_removal_delay_length_minus1 = 15;  // has to be >= ld(2*gop_length+1)-1
        pHrdParameters->dpb_output_delay_length_minus1 = 5;    // has to be >= ld(2*(num_b_frames+1)+1)-1
        pHrdParameters->time_offset_length = 24;

        vui->pHrdParameters = pHrdParameters;
    }

    // One or more B-frames
    vui->max_num_reorder_frames = gopStructure.GetConsecutiveBFrameCount();

    const bool vui_parameters_present_flag =
               (vui->flags.aspect_ratio_info_present_flag  ||
                vui->flags.overscan_info_present_flag      ||
                vui->flags.video_signal_type_present_flag  ||
                vui->flags.chroma_loc_info_present_flag    ||
                vui->flags.timing_info_present_flag        ||
                vui->flags.nal_hrd_parameters_present_flag ||
                vui->flags.vcl_hrd_parameters_present_flag ||
                vui->flags.bitstream_restriction_flag);

    if (vui_parameters_present_flag) {
        return vui;
    } else {
        return nullptr;
    }
}

// H.264 Annex A: entropy_coding_mode_flag is not available in the Baseline
// profile. profile_idc 66 covers Baseline AND Constrained Baseline -- they are
// the same profile_idc, narrowed by constraint_set1_flag, which
// InitSpsPpsParameters() sets for 66 -- and neither admits CABAC. Main (77)
// and every High profile do admit it.
//
// The file already asserts this rule itself, one branch away, in
// InitProfileLevel(): "Upgrade to MAIN profile if using B-frames or CABAC
// entropy coding". That upgrade only ever runs when NO profile was requested,
// so it never sees an explicit --profile baseline, which is how a Baseline
// session could reach the PPS writer with CABAC still set.
//
// Clamping the TOOL and keeping the requested PROFILE is the same shape the
// file already uses for the other per-profile tool restriction it enforces,
// transform_8x8_mode_flag below (High and above only). It is the right way
// round here too: the profile is the caller's explicit request, and is what
// the level and the DPB were sized against, whereas the entropy coder is not
// requested by anyone -- there is no command-line switch for it, it is taken
// from the device's preferredStdEntropyCodingModeFlag. The resulting
// parameter sets then describe honestly what was emitted: profile_idc 66,
// constraint_set0_flag/constraint_set1_flag set, entropy_coding_mode_flag 0.
EncoderConfigH264::EntropyCodingMode
EncoderConfigH264::ConformantEntropyCodingMode(StdVideoH264ProfileIdc profile,
                                               EntropyCodingMode requested)
{
    if ((profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE) &&
        (requested == ENTROPY_CODING_MODE_CABAC)) {
        return ENTROPY_CODING_MODE_CAVLC;
    }
    return requested;
}

bool EncoderConfigH264::InitSpsPpsParameters(StdVideoH264SequenceParameterSet *sps,
                                             StdVideoH264PictureParameterSet *pps,
                                             StdVideoH264SequenceParameterSetVui* vui)
{
    sps->pic_width_in_mbs_minus1 = pic_width_in_mbs - 1;
    sps->pic_height_in_map_units_minus1 = pic_height_in_map_units - 1;

    sps->chroma_format_idc = (StdVideoH264ChromaFormatIdc)(FastIntLog2<uint32_t>(encodeChromaSubsampling) - 1);

    sps->flags.frame_mbs_only_flag = true;

    // The macroblocks cover the coded extent; the cropping leaves the picture's.
    if (16 * (pic_width_in_mbs) > PictureWidth() ||
        16 * (sps->pic_height_in_map_units_minus1 + 1) > PictureHeight()) {
        sps->flags.frame_cropping_flag = true;

        sps->frame_crop_right_offset = (16 * (pic_width_in_mbs) - PictureWidth());
        sps->frame_crop_bottom_offset = (16 * (sps->pic_height_in_map_units_minus1 + 1) - PictureHeight());

        // ITU-T H.264 7.4.2.1.1: the crop offsets are in units of CropUnitX = SubWidthC
        // and CropUnitY = SubHeightC * (2 - frame_mbs_only_flag). Per Table 6-1
        // SubWidthC/SubHeightC are (2,2) for 4:2:0, (2,1) for 4:2:2 and (1,1) for 4:4:4 --
        // they differ from each other ONLY for 4:2:2, so the two axes have to be scaled
        // independently. One shared factor gives 4:2:2 an unscaled horizontal offset and
        // therefore a crop twice as wide as intended. frame_mbs_only_flag is set true
        // just above, so CropUnitY == SubHeightC.
        const uint32_t subWidthC  =
            (sps->chroma_format_idc == STD_VIDEO_H264_CHROMA_FORMAT_IDC_444) ? 1 : 2;
        const uint32_t subHeightC =
            (sps->chroma_format_idc == STD_VIDEO_H264_CHROMA_FORMAT_IDC_420) ? 2 : 1;

        sps->frame_crop_right_offset  /= subWidthC;
        sps->frame_crop_bottom_offset /= subHeightC;
    }

    // The SPS has to carry the real sample depth. Left at zero it claims 8-bit whatever
    // the input is, so a 10-bit encode emits a valid, decodable, silently 8-bit stream,
    // and the driver refuses H.264 High 10 and 10-bit 4:2:2 for want of the signalled
    // depth. The HEVC config signals the same pair in VkEncoderConfigH265.cpp.
    sps->bit_depth_luma_minus8   = (uint8_t)(encodeBitDepthLuma - 8);
    sps->bit_depth_chroma_minus8 = (uint8_t)(encodeBitDepthChroma - 8);

    if (!!qpprime_y_zero_transform_bypass_flag &&
        (tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_LOSSLESS_KHR)) {
        sps->flags.qpprime_y_zero_transform_bypass_flag = true;
    }

    // Set this unconditionally because we always seem to signal this bit in
    // the stream (see InitializeSeqParSet()).
    sps->flags.direct_8x8_inference_flag = true;

    sps->seq_parameter_set_id = spsId;

    // TODO: Update the values based on settings
    sps->log2_max_frame_num_minus4 = 4;
    sps->log2_max_pic_order_cnt_lsb_minus4 = 4;

    sps->max_num_ref_frames = numRefFrames;

    // Initialize PPS values
    pps->seq_parameter_set_id = sps->seq_parameter_set_id;
    pps->pic_parameter_set_id = ppsId;
    pps->weighted_bipred_idc = STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_DEFAULT;
    pps->num_ref_idx_l0_default_active_minus1 = numRefL0 > 0 ? numRefL0 - 1 : 0;
    pps->num_ref_idx_l1_default_active_minus1 = numRefL1 > 0 ? numRefL1 - 1 : 0;

    if (enableIntraRefresh) {
        uint8_t maxReferencePictures = std::min((uint8_t)intraRefreshCapabilities.maxIntraRefreshActiveReferencePictures,
                                                (uint8_t)(pps->num_ref_idx_l0_default_active_minus1 + 1));

        pps->num_ref_idx_l0_default_active_minus1 = maxReferencePictures - 1;

        // TODO: Allow reference frames in reference list L1 if the implementation
        // supports using B-frames in intra-refresh.
        pps->num_ref_idx_l1_default_active_minus1 = 0;
    }

    if ((sps->chroma_format_idc == 3) && !sps->flags.qpprime_y_zero_transform_bypass_flag) {
        pps->chroma_qp_index_offset = pps->second_chroma_qp_index_offset = 6;
    }

    // We need to set max_num_ref_frames to a sane value, for writing to the
    // bitstream later. The check for 0 is to handle cases where the client
    // did not provide a DPB size, and the other check is to recompute
    // max_num_ref_frames if required (in case of multi-ref).
    if ((sps->max_num_ref_frames == 0) ||
           (sps->max_num_ref_frames <= pps->num_ref_idx_l0_default_active_minus1)) {
        sps->max_num_ref_frames = (uint8_t)(pps->num_ref_idx_l0_default_active_minus1 + 1);
        if (gopStructure.GetConsecutiveBFrameCount() > 0) {
            sps->max_num_ref_frames = (uint8_t)(sps->max_num_ref_frames + pps->num_ref_idx_l1_default_active_minus1 + 1U);
        }
    }

    // The dpbCount slots of the session hold the reference frames and the picture being set up, so
    // max_num_ref_frames is at most dpbCount - 1: within the DPB size of the selected level, and
    // within H.264's 16. With more, the sliding window keeps a frame whose slot the DPB manager
    // has already given to a later picture.
    sps->max_num_ref_frames = std::min(sps->max_num_ref_frames, (uint8_t)std::max(dpbCount - 1, 0));

    if (gopStructure.GetConsecutiveBFrameCount() > 0) {
        sps->pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_0;
    } else {
        sps->pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_2;
    }

    // 8x8 transform is only valid for High profile and above (H.264 spec Table A-2).
    // Main and Baseline profiles must use 4x4 transform only.
    if (profileIdc < STD_VIDEO_H264_PROFILE_IDC_HIGH) {
        pps->flags.transform_8x8_mode_flag = false;
    } else if (adaptiveTransformMode == ADAPTIVE_TRANSFORM_ENABLE) {
        pps->flags.transform_8x8_mode_flag = true;
    } else if (adaptiveTransformMode == ADAPTIVE_TRANSFORM_DISABLE) {
        pps->flags.transform_8x8_mode_flag = false;
    } else {
        // Autoselect for High profile and above
        pps->flags.transform_8x8_mode_flag = true;
    }

    // Derive the emitted flag through the profile rule rather than from
    // |entropyCodingMode| directly, so that the PPS is conformant with the
    // sps->profile_idc written below on EVERY path reaching this writer,
    // including one that never ran InitDeviceCapabilities().
    pps->flags.entropy_coding_mode_flag =
        (ConformantEntropyCodingMode(profileIdc, entropyCodingMode) ==
         ENTROPY_CODING_MODE_CABAC);

    // Always write out deblocking_filter_control_present_flag
    pps->flags.deblocking_filter_control_present_flag = true;

    if (constrained_intra_pred_flag) {
        pps->flags.constrained_intra_pred_flag = true;
    }

    sps->profile_idc = profileIdc;
    sps->level_idc = levelIdc;

    // constraint_setX_flag values
    sps->flags.constraint_set0_flag = profileIdc == STD_VIDEO_H264_PROFILE_IDC_BASELINE;
    sps->flags.constraint_set1_flag = ((profileIdc == STD_VIDEO_H264_PROFILE_IDC_BASELINE) ||
                                       (profileIdc == STD_VIDEO_H264_PROFILE_IDC_MAIN));

    if ((profileIdc == STD_VIDEO_H264_PROFILE_IDC_MAIN) ||
        (profileIdc == STD_VIDEO_H264_PROFILE_IDC_HIGH)) {
        // FIXME: set values based on constraint profiles
        sps->flags.constraint_set4_flag = 0;
        sps->flags.constraint_set5_flag = 0;
    }

    sps->pSequenceParameterSetVui = vui;
    sps->flags.vui_parameters_present_flag = (vui != nullptr);
    return true;
}

VkResult EncoderConfigH264::InitDeviceCapabilities(const VulkanDeviceContext* vkDevCtx)
{
    VkResult result = VulkanVideoCapabilities::GetVideoEncodeCapabilities<VkVideoEncodeH264CapabilitiesKHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR,
                                                                          VkVideoEncodeH264QuantizationMapCapabilitiesKHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_QUANTIZATION_MAP_CAPABILITIES_KHR>
                                                                (vkDevCtx, videoCoreProfile,
                                                                 videoCapabilities,
                                                                 videoEncodeCapabilities,
                                                                 h264EncodeCapabilities,
                                                                 quantizationMapCapabilities,
                                                                 h264QuantizationMapCapabilities,
                                                                 intraRefreshCapabilities,
                                                                 &downsampledPicturesCapabilities,
                                                                 &rateLimitedQuantizationMapCapabilities);
    if (result != VK_SUCCESS) {
        LOG_S_ERROR << "[" << __FILE__ << ":" << __LINE__ << "]: "
                  << "Could not get Video Encode Capabilities for H264. VkResult: " << result
                  << " (0x" << std::hex << result << std::dec << ")" << std::endl;
        return result;
    }

    if (verboseMsg) {
        LOG_S_INFO << "\t\t\t" << VkVideoCoreProfile::CodecToName(codec) << "encode capabilities: " << std::endl;
        LOG_S_INFO << "\t\t\t" << "minBitstreamBufferOffsetAlignment: " << videoCapabilities.minBitstreamBufferOffsetAlignment << std::endl;
        LOG_S_INFO << "\t\t\t" << "minBitstreamBufferSizeAlignment: " << videoCapabilities.minBitstreamBufferSizeAlignment << std::endl;
        LOG_S_INFO << "\t\t\t" << "pictureAccessGranularity: " << videoCapabilities.pictureAccessGranularity.width << " x " << videoCapabilities.pictureAccessGranularity.height << std::endl;
        LOG_S_INFO << "\t\t\t" << "minExtent: " << videoCapabilities.minCodedExtent.width << " x " << videoCapabilities.minCodedExtent.height << std::endl;
        LOG_S_INFO << "\t\t\t" << "maxExtent: " << videoCapabilities.maxCodedExtent.width  << " x " << videoCapabilities.maxCodedExtent.height << std::endl;
        LOG_S_INFO << "\t\t\t" << "maxDpbSlots: " << videoCapabilities.maxDpbSlots << std::endl;
        LOG_S_INFO << "\t\t\t" << "maxActiveReferencePictures: " << videoCapabilities.maxActiveReferencePictures << std::endl;
        LOG_S_INFO << "\t\t\t" << "maxBPictureL0ReferenceCount: " << h264EncodeCapabilities.maxBPictureL0ReferenceCount << std::endl;
    }

    result = VulkanVideoCapabilities::GetPhysicalDeviceVideoEncodeQualityLevelProperties<VkVideoEncodeH264QualityLevelPropertiesKHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_QUALITY_LEVEL_PROPERTIES_KHR>
                                                                                (vkDevCtx, videoCoreProfile, qualityLevel,
                                                                                 qualityLevelProperties,
                                                                                 h264QualityLevelProperties,
                                                                                 &downsampledPicturesQualityLevelProperties);
    if (result != VK_SUCCESS) {
        LOG_S_ERROR << "[" << __FILE__ << ":" << __LINE__ << "]: "
                  << "Could not get Video Encode QualityLevel Properties for H264. VkResult: " << result
                  << " (0x" << std::hex << result << std::dec << "), qualityLevel: " << qualityLevel << std::endl;
        return result;
    }

    if (verboseMsg) {
        LOG_S_INFO << "\t\t" << VkVideoCoreProfile::CodecToName(codec) << "encode quality level properties: " << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredRateControlMode : " << qualityLevelProperties.preferredRateControlMode << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredRateControlLayerCount : " << qualityLevelProperties.preferredRateControlLayerCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredRateControlFlags : " << h264QualityLevelProperties.preferredRateControlFlags << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredGopFrameCount : " << h264QualityLevelProperties.preferredGopFrameCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredIdrPeriod : " << h264QualityLevelProperties.preferredIdrPeriod << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConsecutiveBFrameCount : " << h264QualityLevelProperties.preferredConsecutiveBFrameCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredTemporalLayerCount : " << h264QualityLevelProperties.preferredTemporalLayerCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConstantQp.qpI : " << h264QualityLevelProperties.preferredConstantQp.qpI << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConstantQp.qpP : " << h264QualityLevelProperties.preferredConstantQp.qpP << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConstantQp.qpB : " << h264QualityLevelProperties.preferredConstantQp.qpB << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxL0ReferenceCount : " << h264QualityLevelProperties.preferredMaxL0ReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxL1ReferenceCount : " << h264QualityLevelProperties.preferredMaxL1ReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredStdEntropyCodingModeFlag : " << h264QualityLevelProperties.preferredStdEntropyCodingModeFlag << std::endl;
    }

    if (rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_FLAG_BITS_MAX_ENUM_KHR) {
        rateControlMode = qualityLevelProperties.preferredRateControlMode;
    }
    if (gopStructure.GetGopFrameCount() == ZERO_GOP_FRAME_COUNT) {
        // A device may state no preferred GOP length (0). The GOP structure needs one, so it
        // takes the codec's default then.
        const uint32_t preferredGopFrameCount = h264QualityLevelProperties.preferredGopFrameCount;
        gopStructure.SetGopFrameCount((preferredGopFrameCount != 0) ? preferredGopFrameCount : uint32_t(GOP_LENGTH_DEFAULT));
    }
    if (gopStructure.GetIdrPeriod() == ZERO_GOP_IDR_PERIOD) {
        gopStructure.SetIdrPeriod(h264QualityLevelProperties.preferredIdrPeriod);
    }
    if (gopStructure.GetConsecutiveBFrameCount() == CONSECUTIVE_B_FRAME_COUNT_MAX_VALUE) {
        gopStructure.SetConsecutiveBFrameCount(h264QualityLevelProperties.preferredConsecutiveBFrameCount);
    }
    // The direct binder resolves all three QPs and marks constQpSet: an
    // explicit 0 there is lossless, not unset, and must keep its value.
    if (!constQpSet && (constQp.qpIntra == 0)) {
        constQp.qpIntra = h264QualityLevelProperties.preferredConstantQp.qpI;
    }
    if (!constQpSet && (constQp.qpInterP == 0)) {
        constQp.qpInterP = h264QualityLevelProperties.preferredConstantQp.qpP;
    }
    if (!constQpSet && (constQp.qpInterB == 0)) {
        constQp.qpInterB = h264QualityLevelProperties.preferredConstantQp.qpB;
    }
    if (rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) {
        minQp = h264QualityLevelProperties.preferredConstantQp;
        maxQp = h264QualityLevelProperties.preferredConstantQp;
    }
    // Caller-requested QP clamps override the quality-level defaults. The
    // base-class ints carry the request (marked by minQpSet/maxQpSet); these
    // derived VkVideoEncodeH264QpKHR members are what GetRateControlParameters
    // reads -- without this hop a caller's minQp/maxQp never reached rate
    // control at all.
    if (minQpSet) {
        minQp.qpI = minQp.qpP = minQp.qpB = EncoderConfig::minQp;
    }
    if (maxQpSet) {
        maxQp.qpI = maxQp.qpP = maxQp.qpB = EncoderConfig::maxQp;
    }
    // Device QP window check for caller clamps (the binder already enforced
    // the syntactic 0..51 range): with the use flags raised, the spec
    // requires the clamp values inside the device's [minQp, maxQp]
    // capability window. Reject rather than silently narrow the caller's
    // request.
    if (minQpSet &&
        ((EncoderConfig::minQp < h264EncodeCapabilities.minQp) ||
         (EncoderConfig::minQp > h264EncodeCapabilities.maxQp))) {
        LOG_S_ERROR << "[EncoderConfigH264] requested minQp "
                   << EncoderConfig::minQp
                   << " is outside the device QP window ["
                   << h264EncodeCapabilities.minQp << ", "
                   << h264EncodeCapabilities.maxQp << "]" << std::endl;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (maxQpSet &&
        ((EncoderConfig::maxQp < h264EncodeCapabilities.minQp) ||
         (EncoderConfig::maxQp > h264EncodeCapabilities.maxQp))) {
        LOG_S_ERROR << "[EncoderConfigH264] requested maxQp "
                   << EncoderConfig::maxQp
                   << " is outside the device QP window ["
                   << h264EncodeCapabilities.minQp << ", "
                   << h264EncodeCapabilities.maxQp << "]" << std::endl;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    numRefL0 = h264QualityLevelProperties.preferredMaxL0ReferenceCount;
    numRefL1 = h264QualityLevelProperties.preferredMaxL1ReferenceCount;
    // The DPB keeps the frames the reference lists draw on: the device's preferred L0 and L1 counts,
    // or more with --maxNumRefFrames.
    numRefFrames = std::max<uint8_t>(maxNumRefFramesOption, static_cast<uint8_t>(numRefL0 + numRefL1));
    if ((maxNumRefFramesOption != 0) && (numRefFrames != maxNumRefFramesOption)) {
        LOG_S_INFO << "[EncoderConfigH264] --maxNumRefFrames " << static_cast<uint32_t>(maxNumRefFramesOption)
                   << " is below the " << static_cast<uint32_t>(numRefFrames)
                   << " reference frames of the device's preferred lists; keeping " << static_cast<uint32_t>(numRefFrames)
                   << std::endl;
    }
    // The device's preferred entropy coder, clamped to what the selected
    // profile permits.
    //
    // This assignment is the LAST unconditional writer of |entropyCodingMode|,
    // which is why the clamp belongs here. InitProfileLevel() has already run
    // by the time InitDeviceCapabilities() is called -- InitializeParameters()
    // calls it at config-construction time, this runs later, from
    // VkVideoEncoder::InitEncoder() -- so a clamp placed alongside the profile
    // decision would be overwritten by this line and would be inert.
    const EntropyCodingMode devicePreferred =
        (h264QualityLevelProperties.preferredStdEntropyCodingModeFlag == VK_TRUE)
            ? ENTROPY_CODING_MODE_CABAC
            : ENTROPY_CODING_MODE_CAVLC;
    entropyCodingMode = ConformantEntropyCodingMode(profileIdc, devicePreferred);

    if (entropyCodingMode != devicePreferred) {
        LOG_S_INFO << "[EncoderConfigH264] H.264 Baseline (profile_idc "
                   << static_cast<uint32_t>(profileIdc)
                   << ") does not permit CABAC; encoding with CAVLC instead of "
                      "the device's preferred entropy coder, so that the "
                      "bitstream conforms to the requested profile."
                   << std::endl;

        // The one case where the clamp itself may not be expressible: a device
        // that cannot emit entropy_coding_mode_flag = 0 cannot produce a
        // conformant Baseline stream at all. Reported, not refused --
        // stdSyntaxFlags is advisory and unevenly populated across drivers,
        // and turning a working session into a hard initialisation failure on
        // an unverified capability bit is the larger risk. If it is real, the
        // encode fails downstream carrying the driver's own error.
        if ((h264EncodeCapabilities.stdSyntaxFlags &
             VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_UNSET_BIT_KHR) == 0) {
            LOG_S_WARN << "[EncoderConfigH264] the device does not advertise "
                          "ENTROPY_CODING_MODE_FLAG_UNSET; CAVLC may be "
                          "unsupported here, in which case Baseline is not "
                          "encodable on this device." << std::endl;
        }
    }

    return VK_SUCCESS;
}

void EncoderConfigH264::InitProfileLevel()
{
    // 8x8 transform is only supported by High profile and above.
    // Main and Baseline profiles only support 4x4 transform.
    //
    // adaptiveTransformMode HAS NO SETTER ON ANY SURFACE, and the narration
    // below describes a configuration that cannot occur because of it. The
    // field has exactly one write -- its ENABLE constructor default in
    // VkEncoderConfigH264.h -- so the first branch is always taken,
    // use8x8Transform is always true, and the derivation below can never
    // reach BASELINE or MAIN: the 8x8 clause overwrites whatever the
    // B-frame / CABAC clause chose. The narration is kept rather than
    // deleted because it states the INTENT, and deleting it would delete the
    // record that the intent is unreachable. Giving the field a setter is
    // what would make it reachable; that is a decision, not a cleanup.
    bool use8x8Transform = false;

    if (adaptiveTransformMode == ADAPTIVE_TRANSFORM_ENABLE) {
        use8x8Transform = true;
    } else if (adaptiveTransformMode == ADAPTIVE_TRANSFORM_DISABLE) {
        use8x8Transform = false;
    } else {
        // Autoselect: enable 8x8 only for High profile and above
        if ((profileIdc == STD_VIDEO_H264_PROFILE_IDC_INVALID) ||
            (profileIdc >= STD_VIDEO_H264_PROFILE_IDC_HIGH)) {
            use8x8Transform = true;
        }
    }

    // If the profileIdc hasn't been specified, force set it now.
    if (profileIdc == STD_VIDEO_H264_PROFILE_IDC_INVALID) {
        profileIdc = STD_VIDEO_H264_PROFILE_IDC_BASELINE;

        // Upgrade to MAIN profile if using B-frames or CABAC entropy coding
        if ((gopStructure.GetConsecutiveBFrameCount() > 0) || (entropyCodingMode == ENTROPY_CODING_MODE_CABAC))
            profileIdc = STD_VIDEO_H264_PROFILE_IDC_MAIN;

        if (use8x8Transform) {
            profileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
        }

        // THE ENCODE SIDE, ON BOTH AXES, AND THAT IS WHAT A PROFILE IS
        // DEFINED OVER. ITU-T H.264 Annex A Table A-1 constrains profile_idc
        // against the values the BITSTREAM carries -- the SPS's
        // chroma_format_idc and bit_depth_luma_minus8 -- and this file writes
        // both of those from encodeChromaSubsampling and encodeBitDepthLuma
        // (InitializeSpsRefPicSet's caller, sps->chroma_format_idc and
        // sps->bit_depth_*_minus8). A derivation that read the INPUT side
        // would select the profile for a picture that is not the one the
        // syntax describes: on the first change that makes input and encode
        // differ -- a chroma resampler, a device-driven depth downgrade --
        // this arm would pick 244 from a 4:4:4 input and write
        // chroma_format_idc 1 from the encode value, inside one SPS.
        //
        // The fields are separate PRECISELY so the two can differ, so the
        // reads are what is fixed and never the fields.
        if (encodeBitDepthLuma > 8) {
            profileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH_10;
        }

        // 4:2:2 needs High 4:2:2 (122). High (100) and below cannot code
        // chroma_format_idc == 2 at all, so without this a 4:2:2 stream would be
        // silently downgraded. With it the request carries 122 into the device
        // question, and on a device with no 4:2:2 encode profile InitializeExt
        // refuses it there -- naming the format, its subsampling and this
        // profile -- rather than letting it reach the driver's own capability
        // query, which would refuse it while naming none of the three.
        if (encodeChromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR) {
            profileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH_422;
        }

        // Upgrade to HIGH_444_PREDICTIVE for lossless encoding or 4:4:4 chroma
        if ((tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_LOSSLESS_KHR) ||
            (encodeChromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR)) {
            profileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE;
        }
    }

    uint32_t levelBitRate = ((rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) && hrdBitrate == 0)
                                ? averageBitrate // constrained by avg bitrate
                                : hrdBitrate;  // constrained by max bitrate

    assert(pic_width_in_mbs > 0);
    assert(pic_height_in_map_units > 0);

    double frameRate = ((frameRateNumerator > 0) && (frameRateDenominator > 0))
                           ? (double)frameRateNumerator / frameRateDenominator
                           : (double)FRAME_RATE_NUM_DEFAULT / (double)FRAME_RATE_DEN_DEFAULT;

    // find lowest possible level
    levelIdc = DetermineLevel(dpbCount, levelBitRate, vbvBufferSize, frameRate);
}

int8_t EncoderConfigH264::InitDpbCount()
{
    // Need-based DPB sizing: size the DPB by the references this encoder
    // will actually use (numRefFrames: numRefL0 + numRefL1 from the driver's
    // preferred quality-level properties, or --maxNumRefFrames) instead of leaving
    // dpbCount at 0, which selected the LEVEL-MAX DPB below -- 16+1 slots at
    // Level >= 5.0 for a sliding-window encode that uses ~3 references,
    // wasting ~12 full-resolution DPB images. If the quality-level query has
    // not populated numRefFrames yet (0), fall through to the legacy
    // level-max sizing, which the DpbSequenceStart() clamp keeps safe.
    dpbCount = (numRefFrames > 0) ? numRefFrames : 0;

    uint8_t levelDpbSize = (uint8_t)(((1024 * levelLimits[levelIdc].maxDPB)) /
                            ((pic_width_in_mbs * pic_height_in_map_units) * 384));

    levelDpbSize = std::min(uint8_t(DEFAULT_MAX_NUM_REF_FRAMES), levelDpbSize);

    uint8_t dpbSize = (uint8_t)((dpbCount < 1) ? levelDpbSize : (uint8_t)(std::min((uint8_t)dpbCount, levelDpbSize))) + 1;

    dpbCount = dpbSize;
    return dpbSize;
}

bool EncoderConfigH264::InitRateControl()
{
    uint32_t levelBitRate = ((rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) && hrdBitrate == 0)
                                ? averageBitrate
                                :            // constrained by avg bitrate
                                hrdBitrate;  // constrained by max bitrate

    // Update levelBitrate to the maximum allowed (used to determine default average and HRD bitrates below)
    //  800 instead of 1000 is to remain BD-compliant for level 4.1 (40Mbps at level 4.x)
    // 120Mbps limit is mainly to prevent overflows in fullness computations (~(2^31)/16) -> FIXME: hunt down all these
    // overflows
    levelBitRate = std::min(std::max(levelBitRate, (uint32_t)levelLimits[levelIdc].maxBR * 800u), uint32_t(120000000));

    // If no bitrate is specified, use the level limit
    if (averageBitrate == 0) {
        averageBitrate = hrdBitrate ? hrdBitrate : levelBitRate;
    }

    // If no HRD bitrate is specified, use 3x average for VBR (without going above level limit) or equal to average bitrate for
    // CBR
    if (hrdBitrate == 0) {
        if ((rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) && (averageBitrate < levelBitRate)) {
            hrdBitrate = std::min(averageBitrate * 3, levelBitRate);
            // At least 500ms at peak rate if the application specifies the buffersize but not the HRD bitrate
            if (vbvBufferSize != 0) {
                hrdBitrate = std::min(hrdBitrate, std::max(vbvBufferSize * 2, averageBitrate));
            }
        } else {
            hrdBitrate = averageBitrate;
        }
    }

    // avg bitrate must not be higher than max bitrate,
    if (averageBitrate > hrdBitrate) {
        averageBitrate = hrdBitrate;
    }

    if (rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) {
        hrdBitrate = averageBitrate;
    }

    // Use the level limit for the max VBV buffer size, and no more than 8 seconds at peak rate
    if (vbvBufferSize == 0) {
        vbvBufferSize = std::min(levelLimits[levelIdc].maxCPB * 1000, 120000000U);
        if (rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR)
            if ((vbvBufferSize >> 3) > hrdBitrate) {
                vbvBufferSize = hrdBitrate << 3;
            }
    }

    if (vbvInitialDelay == 0) {
        // 90% occupancy or at least one second of fullness if possible
        vbvInitialDelay = std::max(vbvBufferSize - vbvBufferSize / 10, std::min(vbvBufferSize, hrdBitrate));
    }

    return true;
}

bool EncoderConfigH264::GetRateControlParameters(VkVideoEncodeRateControlInfoKHR *pRateControlInfo,
                                                 VkVideoEncodeRateControlLayerInfoKHR *pRateControlLayersInfo,
                                                 VkVideoEncodeH264RateControlInfoKHR *pRateControlInfoH264,
                                                 VkVideoEncodeH264RateControlLayerInfoKHR *pRateControlLayerInfoH264)
{
    pRateControlLayersInfo->frameRateNumerator = frameRateNumerator;
    pRateControlLayersInfo->frameRateDenominator = frameRateDenominator;

    pRateControlInfo->rateControlMode = rateControlMode;

    if (pRateControlInfo->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) {
        pRateControlLayerInfoH264->minQp = pRateControlLayerInfoH264->maxQp = minQp;
    } else {
        pRateControlLayerInfoH264->minQp = minQp;
        pRateControlLayerInfoH264->maxQp = maxQp;
        // A caller's QP clamp is only visible to the driver when the
        // matching use flag is raised: useMinQp/useMaxQp default to
        // VK_FALSE and the spec lets a conformant implementation ignore
        // the values entirely without them. The only code that ever
        // raised these flags was InitRateControl(VkCommandBuffer,
        // uint32_t), which has no caller. Source the values from the
        // base-class request directly, so the flag and the value travel
        // together on every path, device-initialized or not.
        if (minQpSet) {
            pRateControlLayerInfoH264->useMinQp = VK_TRUE;
            pRateControlLayerInfoH264->minQp.qpI = EncoderConfig::minQp;
            pRateControlLayerInfoH264->minQp.qpP = EncoderConfig::minQp;
            pRateControlLayerInfoH264->minQp.qpB = EncoderConfig::minQp;
        }
        if (maxQpSet) {
            pRateControlLayerInfoH264->useMaxQp = VK_TRUE;
            pRateControlLayerInfoH264->maxQp.qpI = EncoderConfig::maxQp;
            pRateControlLayerInfoH264->maxQp.qpP = EncoderConfig::maxQp;
            pRateControlLayerInfoH264->maxQp.qpB = EncoderConfig::maxQp;
        }
    }

    pRateControlLayersInfo->averageBitrate = averageBitrate;
    pRateControlLayersInfo->maxBitrate = hrdBitrate;

    if (averageBitrate > 0 || hrdBitrate > 0) {
       pRateControlInfo->virtualBufferSizeInMs = (uint32_t)(vbvBufferSize * 1000ull / (hrdBitrate ? hrdBitrate : averageBitrate));
       pRateControlInfo->initialVirtualBufferSizeInMs = (uint32_t)(vbvInitialDelay * 1000ull / (hrdBitrate ? hrdBitrate : averageBitrate));
    }

    pRateControlInfoH264->consecutiveBFrameCount = gopStructure.GetConsecutiveBFrameCount();

    pRateControlInfoH264->gopFrameCount = (gopStructure.GetGopFrameCount() > 0) ? gopStructure.GetGopFrameCount() : (uint32_t)GOP_LENGTH_DEFAULT;
    // The period the GOP emits: 0, the rate control's "unspecified", when it emits no periodic IDR, as
    // when the device states no preferred period.
    pRateControlInfoH264->idrPeriod = gopStructure.GetIdrPeriod();

    // Validation: If idrPeriod is not 0, it must be >= gopFrameCount
    // If gopFrameCount is very large (e.g., UINT32_MAX for infinite GOP), set idrPeriod to 0
    if (pRateControlInfoH264->idrPeriod != 0 &&
        pRateControlInfoH264->idrPeriod < pRateControlInfoH264->gopFrameCount) {
        pRateControlInfoH264->idrPeriod = 0;  // Disable IDR period when GOP is larger
    }

    return true;
}
