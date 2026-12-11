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

#include "VkVideoEncoder/VkEncoderConfigAV1.h"
#include <string>
#include <cstring>
#include <cstdlib>
#include "Logger.h"

#define READ_PARAM(i, param, type) {                                    \
    if (++i >= argc) {                                                  \
        LOG_ERROR("invalid parameter");                           \
        return -1;                                                      \
    }                                                                   \
    char* _end = nullptr;                                                \
    long long _val = strtoll(argv[i], &_end, 10);                        \
    if (_end == argv[i]) {                                              \
        LOG_ERROR("invalid parameter");                           \
        return -1;                                                      \
    }                                                                   \
    param = static_cast<type>(_val);                                    \
}

int EncoderConfigAV1::DoParseArguments(int argc, const char* argv[])
{
    // No validation of command line options.  So, all options must be valid and
    // values with in the limits of vulkan and av1 specification
    std::vector<std::string> args(argv, argv + argc);
    for (int32_t i = 0; i < argc; i++) {

        if (args[i] == "--tiles") {
            enableTiles = true;

            if (((i + 1) < argc) && (args[i + 1] == "--params")) {
                ++i;
                customTileConfig = true;
                READ_PARAM(i, tileConfig.flags.uniform_tile_spacing_flag, bool);
                READ_PARAM(i, tileConfig.TileCols, uint8_t);
                if (!tileConfig.flags.uniform_tile_spacing_flag) {
                    for (int32_t j = 0; j < tileConfig.TileCols; j++) {
                        READ_PARAM(i, tileWidthInSbsMinus1[j], uint16_t);
                    }
                }
                READ_PARAM(i, tileConfig.TileRows, uint8_t);
                if (!tileConfig.flags.uniform_tile_spacing_flag) {
                    for (int32_t j = 0; j < tileConfig.TileRows; j++) {
                        READ_PARAM(i, tileHeightInSbsMinus1[j], uint16_t);
                    }
                }
                READ_PARAM(i, tileConfig.context_update_tile_id, uint16_t);
            }
        } else if (args[i] == "--quant"){
            enableQuant = true;

            if (((i + 1) < argc) && (args[i + 1] == "--params")) {
                ++i;
                customQuantConfig = true;
                // parase quant params
                READ_PARAM(i, quantConfig.base_q_idx, uint8_t);
                READ_PARAM(i, quantConfig.DeltaQYDc, int8_t);
                READ_PARAM(i, quantConfig.DeltaQUDc, int8_t);
                READ_PARAM(i, quantConfig.DeltaQUAc, int8_t);
                READ_PARAM(i, quantConfig.flags.diff_uv_delta, bool); // must be 0 if separate_uv_delta_q = 0
                if (quantConfig.flags.diff_uv_delta) {
                    READ_PARAM(i, quantConfig.DeltaQVDc, int8_t);
                    READ_PARAM(i, quantConfig.DeltaQVAc, int8_t);
                }
                READ_PARAM(i, quantConfig.flags.using_qmatrix, bool);
                if (quantConfig.flags.using_qmatrix) {
                    READ_PARAM(i, quantConfig.qm_y, uint8_t);
                    READ_PARAM(i, quantConfig.qm_u, uint8_t);
                    READ_PARAM(i, quantConfig.qm_v, uint8_t);
                }
            }
        } else if (args[i] == "--lf"){
            enableLf = true;

            if (((i + 1) < argc) && (args[i + 1] == "--params")) {
                ++i;
                customLfConfig = true;
                // parase LF params
                READ_PARAM(i, lfConfig.loop_filter_level[0], uint8_t);
                READ_PARAM(i, lfConfig.loop_filter_level[1], uint8_t);
                if (lfConfig.loop_filter_level[0] || lfConfig.loop_filter_level[1]) {
                    READ_PARAM(i, lfConfig.loop_filter_level[2], uint8_t);
                    READ_PARAM(i, lfConfig.loop_filter_level[3], uint8_t);
                }
                READ_PARAM(i, lfConfig.loop_filter_sharpness, uint8_t);
                READ_PARAM(i, lfConfig.flags.loop_filter_delta_enabled, bool);
                if (lfConfig.flags.loop_filter_delta_enabled) {
                    READ_PARAM(i, lfConfig.flags.loop_filter_delta_update, bool);
                    if (lfConfig.flags.loop_filter_delta_update) {
                        READ_PARAM(i, lfConfig.update_ref_delta, uint8_t);
                        for (uint32_t j = 0; j < STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME; j++) {
                            READ_PARAM(i, lfConfig.loop_filter_ref_deltas[j], int8_t);
                        }
                        READ_PARAM(i, lfConfig.update_mode_delta, uint8_t);
                        for (uint32_t j = 0; j < STD_VIDEO_AV1_LOOP_FILTER_ADJUSTMENTS; j++) {
                            READ_PARAM(i, lfConfig.loop_filter_mode_deltas[j], int8_t);
                        }
                    }
                }
            }
        } else if (args[i] == "--cdef"){
            enableCdef = true;

            if (((i + 1) < argc) && ((args[i + 1] == "0") || (args[i + 1] == "1"))) {
                enableCdef = (args[++i] == "1");
            } else if (((i + 1) < argc) && (args[i + 1] == "--params")) {
                ++i;
                customCdefConfig = true;
                // parse CDEF params
                READ_PARAM(i, cdefConfig.cdef_damping_minus_3, uint8_t);
                READ_PARAM(i, cdefConfig.cdef_bits, uint8_t);
                for (int32_t j = 0; j < (1 << cdefConfig.cdef_bits); j++) {
                    READ_PARAM(i, cdefConfig.cdef_y_pri_strength[j], uint8_t);
                    READ_PARAM(i, cdefConfig.cdef_y_sec_strength[j], uint8_t);
                    READ_PARAM(i, cdefConfig.cdef_uv_pri_strength[j], uint8_t);
                    READ_PARAM(i, cdefConfig.cdef_uv_sec_strength[j], uint8_t);
                }
            }
        } else if (args[i] == "--lr"){
            enableLr = true;
            lrRequested = true;

            // [ 0 | 1 | --params <type[0]> <...> <size[0]> <...> ]
            // Eg: --lr --params 2 2 2   1 1 1
            if (((i + 1) < argc) && ((args[i + 1] == "0") || (args[i + 1] == "1"))) {
                enableLr = (args[++i] == "1");
            } else if (((i + 1) < argc) && (args[i + 1] == "--params")) {
                ++i;
                customLrConfig = true;
                // parse LR params
                for (uint32_t j = 0; j < STD_VIDEO_AV1_MAX_NUM_PLANES; j++) {
                    READ_PARAM(i, lrConfig.FrameRestorationType[j], StdVideoAV1FrameRestorationType);
                }
                for (uint32_t j = 0; j < STD_VIDEO_AV1_MAX_NUM_PLANES; j++) {
                    READ_PARAM(i, lrConfig.LoopRestorationSize[j], uint16_t);
                }
            }
        } else if (args[i] == "--profile"){
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i-1].c_str());
                return -1;
            }
            std::string prfl = args[i];
            if ( prfl == "0" || prfl == "main") {
                profile = STD_VIDEO_AV1_PROFILE_MAIN;
            } else if (prfl == "1" || prfl == "high") {
                profile = STD_VIDEO_AV1_PROFILE_HIGH;
            } else if (prfl == "2" || prfl == "professional") {
                profile = STD_VIDEO_AV1_PROFILE_PROFESSIONAL;
            } else {
                // Invalid profile
                LOG_ERROR("Invalid profile: %s\n", prfl.c_str());
                return -1;
            }
        } else {
            LOG_ERROR("Unrecognized option: %s\n", argv[i]);
            //printAV1Help();
            return -1;
        }
    }
    return 0;
}

bool EncoderConfigAV1::InitSequenceHeader(StdVideoAV1SequenceHeader *seqHdr,
                                          StdVideoEncodeAV1OperatingPointInfo* opInfo)
{
    memset(seqHdr, 0, sizeof(StdVideoAV1SequenceHeader));

    seqHdr->max_frame_width_minus_1 = (uint16_t)(encodeWidth - 1);
    seqHdr->max_frame_height_minus_1 = (uint16_t)(encodeHeight - 1);
    seqHdr->frame_width_bits_minus_1 = (uint8_t)(std::max((int)FastIntLog2(encodeWidth) - 1, 0));
    seqHdr->frame_height_bits_minus_1 = (uint8_t)(std::max((int)FastIntLog2(encodeHeight) - 1, 0));
    seqHdr->flags.frame_id_numbers_present_flag = 0;
    seqHdr->additional_frame_id_length_minus_1 = FRAME_ID_BITS - DELTA_FRAME_ID_BITS - 1;
    seqHdr->delta_frame_id_length_minus_2 = DELTA_FRAME_ID_BITS - 2;
    seqHdr->flags.enable_order_hint = 1;
    seqHdr->order_hint_bits_minus_1 = ORDER_HINT_BITS - 1;
    seqHdr->flags.enable_cdef = enableCdef ? 1 : 0;
    seqHdr->flags.enable_restoration = UsesLoopRestoration() ? 1 : 0;

    // A1 colour wiring, AV1 arm: emit the sequence header's color_config --
    // AV1's counterpart of the H.26x VUI colour description. AV1 uses the
    // same ISO/IEC 23091-4 code points as the H.26x VUI fields, so the
    // colour half is a copy, not a conversion.
    //
    // ALWAYS SUPPLIED, never conditional. Gating it on
    // color_description_present_flag alone, or on that OR
    // video_signal_type_present_flag, is the wrong SHAPE, because
    // color_config is not a colour-description struct that happens to carry
    // some other members. It is a STRUCTURAL struct -- BitDepth,
    // subsampling_x/y, mono_chrome, chroma_sample_position and color_range
    // are all members of it, none of them is conditioned on
    // color_description_present_flag in the AV1 syntax, and color_range has
    // no absent state at all. Every one of those is a property of the SESSION
    // that this config knows and the driver would otherwise have to supply.
    //
    // WHAT DELEGATION MEANT IN PRACTICE. With pColorConfig null the driver
    // writes its own color_config from the session, and on the one driver
    // this was measured against it wrote high_bitdepth and mono_chrome
    // correctly (a 10-bit AV1 session read back as pix_fmt=yuv420p10le with
    // colour unknown/unknown/unknown). That is a fact about that driver, not
    // a requirement of the Vulkan specification, and it is not a basis for
    // surrendering fields we know. Supplying the struct unconditionally makes
    // the structural fields OURS on every driver while leaving the colour
    // description genuinely absent -- which is the combination a
    // non-declaring caller asked for, and the only one that is
    // driver-independent.
    //
    // color_range IS WRITTEN EVEN WHEN NOTHING WAS DECLARED, and that is not
    // a fabrication: color_range is unconditional AV1 syntax with no "absent"
    // encoding, so SOME value is in every AV1 bitstream whether we write it
    // or the driver does. video_full_range_flag is 0 unless a caller raised
    // it, and 0 is studio range, which is what this encoder produces.
    av1ColorConfig = {};
    av1ColorConfig.flags.color_range = video_full_range_flag;
    if (color_description_present_flag) {
        av1ColorConfig.flags.color_description_present_flag = 1;
        av1ColorConfig.color_primaries =
            (StdVideoAV1ColorPrimaries)colour_primaries;
        av1ColorConfig.transfer_characteristics =
            (StdVideoAV1TransferCharacteristics)transfer_characteristics;
        av1ColorConfig.matrix_coefficients =
            (StdVideoAV1MatrixCoefficients)matrix_coefficients;
    } else {
        // color_description_present_flag == 0 does NOT mean "leave the
        // three fields zero": zero is CP_BT_709 / TC_BT_709 / MC_IDENTITY
        // in AV1's enums, and MC_IDENTITY additionally asserts the
        // samples are RGB. The AV1 specification's own default for an
        // absent description is UNSPECIFIED (2) in all three, so write
        // that.
        //
        // UNTESTABLE BY DESIGN, said here so nobody builds a gate for it:
        // with color_description_present_flag == 0 the AV1 bitstream OMITS
        // all three fields, so no decoder and no bitstream analyser can tell
        // 0/0/0 from 2/2/2 in this struct. The assertion is a struct-level
        // one or it is nothing.
        av1ColorConfig.color_primaries =
            STD_VIDEO_AV1_COLOR_PRIMARIES_BT_UNSPECIFIED;
        av1ColorConfig.transfer_characteristics =
            STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
        av1ColorConfig.matrix_coefficients =
            STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
    }
    // The non-colour members are structural and must match the session: the
    // SESSION's chroma subsampling, at the configured bit depth.
    //
    // HARDCODING 4:2:0 HERE CONTRADICTED InitProfileLevel BELOW, which derives
    // seq_profile 1 from 4:4:4 input and 2 from 4:2:2 -- and AV1 6.4.1 gives
    // seq_profile 1 subsampling_x == subsampling_y == 0 and seq_profile 2 at
    // ten bits or fewer subsampling_x == 1, subsampling_y == 0. The pair was an
    // invalid sequence header. The derivation is the codec-correct side, so the
    // comment that called 4:2:0 "the only chroma format this encoder admits"
    // was the stale one: the input taxonomy routes 4:2:2 and 4:4:4 and the
    // profile derivation names their seq_profiles.
    //
    // 4:2:0 -> (1, 1), 4:2:2 -> (1, 0), 4:4:4 -> (0, 0), which is AV1 5.5.2's
    // mapping. mono_chrome keeps its zeroed value from the `= {}` above --
    // there is no monochrome input path -- and is named here because it is one
    // of the fields this config owns rather than the driver.
    // THE SEQUENCE HEADER'S OWN BitDepth SYNTAX ELEMENT, so it reads the
    // encode side like the subsampling two lines below it. Reading
    // input.bpp here would put two members of ONE struct on opposite sides of the
    // input/encode boundary -- and seq_profile, which AV1 6.4.1 defines
    // against this very field, is derived from the encode side in
    // InitProfileLevel.
    av1ColorConfig.BitDepth = encodeBitDepthLuma;
    av1ColorConfig.subsampling_x =
        (encodeChromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR)
            ? 0 : 1;
    av1ColorConfig.subsampling_y =
        (encodeChromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR)
            ? 1 : 0;
    // UNKNOWN, and it is not a gap that can be closed. The RGBA
    // preprocess filter sites its chroma at the CENTRE of the 2x2 luma
    // block (a box average), which H.26x expresses as
    // chroma_sample_loc_type 1 and which AV1 CANNOT express at all: its
    // chroma_sample_position offers UNKNOWN, VERTICAL (co-sited
    // horizontally, between rows -- MPEG-2) and COLOCATED (top-left)
    // only. Signalling VERTICAL to look decisive would assert a siting
    // half a chroma sample away from the one written. For DIRECT input
    // the siting is the caller's content's and this library never learns
    // it, so UNKNOWN is right there too.
    av1ColorConfig.chroma_sample_position =
        STD_VIDEO_AV1_CHROMA_SAMPLE_POSITION_UNKNOWN;
    seqHdr->pColorConfig = &av1ColorConfig;

    opInfo->seq_level_idx = level;
    opInfo->seq_tier = tier;

    return true;
}

VkResult EncoderConfigAV1::InitDeviceCapabilities(const VulkanDeviceContext* vkDevCtx)
{
    VkResult result = VulkanVideoCapabilities::GetVideoEncodeCapabilities<VkVideoEncodeAV1CapabilitiesKHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR,
                                                                          VkVideoEncodeAV1QuantizationMapCapabilitiesKHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_QUANTIZATION_MAP_CAPABILITIES_KHR>
                                                        (vkDevCtx, videoCoreProfile,
                                                         videoCapabilities,
                                                         videoEncodeCapabilities,
                                                         av1EncodeCapabilities,
                                                         quantizationMapCapabilities,
                                                         av1QuantizationMapCapabilities,
                                                         intraRefreshCapabilities,
                                                         &downsampledPicturesCapabilities,
                                                         &rateLimitedQuantizationMapCapabilities);
    if (result != VK_SUCCESS) {
        LOG_S_ERROR << "[" << __FILE__ << ":" << __LINE__ << "]: "
                  << "Could not get Video Encode Capabilities for AV1. VkResult: " << result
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
    }

    result = VulkanVideoCapabilities::GetPhysicalDeviceVideoEncodeQualityLevelProperties<VkVideoEncodeAV1QualityLevelPropertiesKHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_QUALITY_LEVEL_PROPERTIES_KHR>
                                                                                (vkDevCtx, videoCoreProfile, qualityLevel,
                                                                                 qualityLevelProperties,
                                                                                 av1QualityLevelProperties,
                                                                                 &downsampledPicturesQualityLevelProperties);
    if (result != VK_SUCCESS) {
        LOG_S_ERROR << "[" << __FILE__ << ":" << __LINE__ << "]: "
                  << "Could not get Video Encode QualityLevel Properties for AV1. VkResult: " << result
                  << " (0x" << std::hex << result << std::dec << "), qualityLevel: " << qualityLevel << std::endl;
        return result;
    }

    if (verboseMsg) {
        LOG_S_INFO << "\t\t" << VkVideoCoreProfile::CodecToName(codec) << "encode quality level properties: " << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredRateControlMode : " << qualityLevelProperties.preferredRateControlMode << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredRateControlLayerCount : " << qualityLevelProperties.preferredRateControlLayerCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredRateControlFlags : " << av1QualityLevelProperties.preferredRateControlFlags << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredGopFrameCount : " << av1QualityLevelProperties.preferredGopFrameCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredKeyFramePeriod : " << av1QualityLevelProperties.preferredKeyFramePeriod << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConsecutiveBipredictiveFrameCount : " << av1QualityLevelProperties.preferredConsecutiveBipredictiveFrameCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredTemporalLayerCount : " << av1QualityLevelProperties.preferredTemporalLayerCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConstantQIndex.intraQIndex : " << av1QualityLevelProperties.preferredConstantQIndex.intraQIndex << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConstantQIndex.predictiveQIndex : " << av1QualityLevelProperties.preferredConstantQIndex.predictiveQIndex << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredConstantQIndex.bipredictiveQIndex : " << av1QualityLevelProperties.preferredConstantQIndex.bipredictiveQIndex << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxSingleReferenceCount : " << av1QualityLevelProperties.preferredMaxSingleReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredSingleReferenceNameMask : " << av1QualityLevelProperties.preferredSingleReferenceNameMask << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxUnidirectionalCompoundReferenceCount : " << av1QualityLevelProperties.preferredMaxUnidirectionalCompoundReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxUnidirectionalCompoundGroup1ReferenceCount : " << av1QualityLevelProperties.preferredMaxUnidirectionalCompoundGroup1ReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredUnidirectionalCompoundReferenceNameMask : " << av1QualityLevelProperties.preferredUnidirectionalCompoundReferenceNameMask << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxBidirectionalCompoundReferenceCount : " << av1QualityLevelProperties.preferredMaxBidirectionalCompoundReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxBidirectionalCompoundGroup1ReferenceCount : " << av1QualityLevelProperties.preferredMaxBidirectionalCompoundGroup1ReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredMaxBidirectionalCompoundGroup2ReferenceCount : " << av1QualityLevelProperties.preferredMaxBidirectionalCompoundGroup2ReferenceCount << std::endl;
        LOG_S_INFO << "\t\t\t" << "preferredBidirectionalCompoundReferenceNameMask : " << av1QualityLevelProperties.preferredBidirectionalCompoundReferenceNameMask << std::endl;
    }

    if (rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_FLAG_BITS_MAX_ENUM_KHR) {
        rateControlMode = qualityLevelProperties.preferredRateControlMode;
    }
    if (gopStructure.GetGopFrameCount() == ZERO_GOP_FRAME_COUNT) {
        // A device may state no preferred GOP length (0). The GOP structure needs one, so it
        // takes the codec's default then.
        const uint32_t preferredGopFrameCount = av1QualityLevelProperties.preferredGopFrameCount;
        gopStructure.SetGopFrameCount((preferredGopFrameCount != 0) ? preferredGopFrameCount : uint32_t(GOP_LENGTH_DEFAULT));
    }
    if (gopStructure.GetIdrPeriod() == ZERO_GOP_IDR_PERIOD) {
        gopStructure.SetIdrPeriod(av1QualityLevelProperties.preferredKeyFramePeriod);
    }
    if (gopStructure.GetConsecutiveBFrameCount() == CONSECUTIVE_B_FRAME_COUNT_MAX_VALUE) {
        gopStructure.SetConsecutiveBFrameCount(av1QualityLevelProperties.preferredConsecutiveBipredictiveFrameCount);
    }
    // The direct binder resolves all three qindices and marks constQpSet:
    // an explicit 0 there is lossless, not unset, and must keep its value.
    if (!constQpSet && (constQp.qpIntra == 0)) {
        constQp.qpIntra = av1QualityLevelProperties.preferredConstantQIndex.intraQIndex;
    }
    if (!constQpSet && (constQp.qpInterP == 0)) {
        constQp.qpInterP = av1QualityLevelProperties.preferredConstantQIndex.predictiveQIndex;
    }
    if (!constQpSet && (constQp.qpInterB == 0)) {
        constQp.qpInterB = av1QualityLevelProperties.preferredConstantQIndex.bipredictiveQIndex;
    }

    // A driver that reports NO preference leaves these at 0, and 0 is not a
    // neutral default here -- it is the lowest quantizer index, i.e. very
    // nearly lossless, with the bitrate that implies. Floor an unexpressed
    // preference to the mid-range index instead. 128 is derived, not picked:
    // it is the qindex that maps to libaom quantizer 32 of 63 (the midpoint),
    // which is what QP 26 is for H.26x on 0..51.
    //
    // Only reachable when constQpSet is clear, i.e. the caller specified
    // nothing -- an explicit qindex, 0 for lossless included, sets constQpSet
    // and never arrives here.
    if (!constQpSet) {
        static const uint32_t kMidRangeQIndex = 128;
        if (constQp.qpIntra  == 0) constQp.qpIntra  = kMidRangeQIndex;
        if (constQp.qpInterP == 0) constQp.qpInterP = kMidRangeQIndex;
        if (constQp.qpInterB == 0) constQp.qpInterB = kMidRangeQIndex;
    }

    return VK_SUCCESS;
}

void EncoderConfigAV1::InitProfileLevel()
{
    // If profile hasn't been specified, determine it based on bit depth and chroma
    //
    // BOTH TERMS READ THE ENCODE SIDE. AV1 6.4.1 defines seq_profile over the
    // SEQUENCE HEADER's BitDepth, mono_chrome and subsampling_x/y, and
    // InitSequenceHeader writes all of those from the encode fields. The
    // chroma term already read the encode value; the depth term read
    // input.bpp, so seq_profile and the BitDepth it is defined against came
    // from opposite sides of the boundary.
    if (profile == STD_VIDEO_AV1_PROFILE_INVALID) {
        // PROFESSIONAL is required for 12-bit or 422
        if ((encodeBitDepthLuma > 10) ||
            (encodeChromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR)) {
            profile = STD_VIDEO_AV1_PROFILE_PROFESSIONAL;
        }
        // HIGH is required for 444 chroma
        else if (encodeChromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR) {
            profile = STD_VIDEO_AV1_PROFILE_HIGH;
        }
        // MAIN supports 8-bit and 10-bit with 420
        else {
            profile = STD_VIDEO_AV1_PROFILE_MAIN;
        }
    }

    // Determine level and tier based on encoder configuration
    DetermineLevelTier();
}

int8_t EncoderConfigAV1::InitDpbCount()
{
    dpbCount = STD_VIDEO_AV1_NUM_REF_FRAMES + 1; // BUFFER_POOL_MAX_SIZE = Number of frames in buffer pool = 10
    return dpbCount;
}

bool EncoderConfigAV1::ValidateLevel(uint32_t lvl, uint32_t lvlTier)
{
    uint32_t frameRateNum = (frameRateNumerator > 0) ? frameRateNumerator : (uint32_t)FRAME_RATE_NUM_DEFAULT;
    uint32_t frameRateDenom = (frameRateDenominator > 0) ? frameRateDenominator : (uint32_t)FRAME_RATE_DEN_DEFAULT;
    uint32_t hSize = picWidthInSbs * SUPERBLOCK_SIZE;
    uint32_t vSize = picHeightInSbs * SUPERBLOCK_SIZE;
    uint32_t picSize = hSize * vSize;
    uint64_t displayRate = ((uint64_t)frameRateNum * picSize) / frameRateDenom;
    uint64_t decodeRate = (((uint64_t)frameRateNum + 0) * picSize) / frameRateDenom;
    uint32_t headerRate = (frameRateNum + 0) / frameRateDenom;

    if (levelLimits[lvl].level == STD_VIDEO_AV1_LEVEL_INVALID) return false;

    if (picSize > levelLimits[lvl].maxPicSize) return false;
    if (hSize > levelLimits[lvl].maxHSize) return false;
    if (vSize > levelLimits[lvl].maxVSize) return false;
    if (displayRate > levelLimits[lvl].maxDisplayRate) return false;
    if (decodeRate > levelLimits[lvl].maxDecodeRate) return false;
    if (headerRate > levelLimits[lvl].maxHeaderRate) return false;

    if ((hrdBitrate != 0) || (averageBitrate != 0)) {
        uint32_t _maxBitrate = std::max(hrdBitrate, averageBitrate);
        uint32_t picSizeProfileFactor = (profile == STD_VIDEO_AV1_PROFILE_MAIN) ? 15 : ((profile == STD_VIDEO_AV1_PROFILE_HIGH ? 30 : 26));
        // Estimate max compressed size to be up to 16 frames at average rate
        uint32_t maxCompressedSize = std::max(1u, ((_maxBitrate << 4) / frameRateNum) * frameRateDenom);
        double minCR = ((double)picSize * picSizeProfileFactor) / maxCompressedSize;

        if (minCR < GetLevelMinCR(lvl, lvlTier, (double)decodeRate)) return false;
        // Add a safety margin of 1.5x
        if (((3 * _maxBitrate) >> 1) > GetLevelMaxBitrate(lvl, lvlTier)) return false;
    }

    return true;
}

bool EncoderConfigAV1::DetermineLevelTier()
{
    uint32_t lvl = STD_VIDEO_AV1_LEVEL_2_0;

    for (; lvl <= STD_VIDEO_AV1_LEVEL_7_3; lvl++) {
        if (ValidateLevel(lvl, 0)) { // validate with tier 0
            level = (StdVideoAV1Level)lvl;
            tier = 0;
            break;
        }

        if ((lvl >= STD_VIDEO_AV1_LEVEL_4_0) && ValidateLevel(lvl, 1)) { // validate with tier 1
            level = (StdVideoAV1Level)lvl;
            tier = 1;
            break;
        }
    }
    if (lvl > STD_VIDEO_AV1_LEVEL_7_3) {
        level = STD_VIDEO_AV1_LEVEL_7_3;
        tier = 0;
    }

    return true;
}

bool EncoderConfigAV1::InitRateControl()
{
    // Level and tier are already initialized by InitProfileLevel()
    // use level max values for now. Limit it to 120Mbits/sec
    uint32_t levelBitrate = std::min(GetLevelBitrate(level, tier), 120000000u);

    // If no bitrate is specified, use the level limit
    if (averageBitrate == 0) {
        averageBitrate = hrdBitrate ? hrdBitrate : levelBitrate;
    }

    // If no HRD bitrate is specified, use 3x average for VBR (without going above level limit) or equal to average bitrate for
    // CBR
    if (hrdBitrate == 0) {
        if ((rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) && (averageBitrate < levelBitrate)) {
            hrdBitrate = std::min(averageBitrate * 3, levelBitrate);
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

    // Use the level limit for the max VBV buffer size (1 second at MaxBitrate), and no more than 8 seconds at peak rate
    uint32_t maxVbvBufferSize = levelBitrate;
    vbvBufferSize = std::min(vbvBufferSize, maxVbvBufferSize);
    if (vbvBufferSize == 0) {
        vbvBufferSize = std::min(maxVbvBufferSize, 100000000u);
        if (rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) {
            if ((vbvBufferSize >> 3) > hrdBitrate) {
                vbvBufferSize = hrdBitrate << 3;
            }
        }
    }

    if (vbvInitialDelay == 0) {
        // 90% occupancy or at least on second of fullness if possible
        vbvInitialDelay = std::max(vbvBufferSize - vbvBufferSize / 10, std::min(vbvBufferSize, hrdBitrate));
    } else if (vbvInitialDelay > vbvBufferSize) {
        vbvInitialDelay = vbvBufferSize;
    }

    minQIndex.intraQIndex        = av1EncodeCapabilities.minQIndex;
    minQIndex.predictiveQIndex   = av1EncodeCapabilities.minQIndex;
    minQIndex.bipredictiveQIndex = av1EncodeCapabilities.minQIndex;
    maxQIndex.intraQIndex        = av1EncodeCapabilities.maxQIndex;
    maxQIndex.predictiveQIndex   = av1EncodeCapabilities.maxQIndex;
    maxQIndex.bipredictiveQIndex = av1EncodeCapabilities.maxQIndex;

    return true;
}

bool EncoderConfigAV1::GetRateControlParameters(VkVideoEncodeRateControlInfoKHR* pRcInfo,
                                  VkVideoEncodeRateControlLayerInfoKHR* pRcLayerInfo,
                                  VkVideoEncodeAV1RateControlInfoKHR* pRcInfoAV1,
                                  VkVideoEncodeAV1RateControlLayerInfoKHR* pRcLayerInfoAV1)
{
    pRcLayerInfo->averageBitrate = averageBitrate;
    pRcLayerInfo->maxBitrate = hrdBitrate;
    pRcLayerInfo->frameRateNumerator = frameRateNumerator;
    pRcLayerInfo->frameRateDenominator = frameRateDenominator;

    if (rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR) {
        pRcInfo->rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
    } else {
        pRcInfo->rateControlMode = rateControlMode;
    }
    pRcInfo->virtualBufferSizeInMs = (uint32_t)(vbvBufferSize * 1000ull / hrdBitrate);
    pRcInfo->initialVirtualBufferSizeInMs = (uint32_t)(vbvInitialDelay * 1000ull / hrdBitrate);

    if (pRcInfo->rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) {
        pRcLayerInfoAV1->useMinQIndex = VK_TRUE;
        pRcLayerInfoAV1->minQIndex = minQIndex;
        pRcLayerInfoAV1->useMaxQIndex = VK_TRUE;
        pRcLayerInfoAV1->maxQIndex = maxQIndex;
    }

    pRcInfoAV1->gopFrameCount = gopStructure.GetGopFrameCount();
    pRcInfoAV1->keyFramePeriod = gopStructure.GetIdrPeriod();
    pRcInfoAV1->consecutiveBipredictiveFrameCount = gopStructure.GetConsecutiveBFrameCount();
    pRcInfoAV1->temporalLayerCount = 1;

    return true;
}
