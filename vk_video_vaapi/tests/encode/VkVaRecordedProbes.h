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
 * VkVaRecordedProbes.h: the encode probes of a recorded device, for the device-free capture driver
 * and tests.
 *
 * VkVaRtx5080EncodeProbes is a GeForce RTX 5080 (Blackwell): the encode profiles it lists the two-plane
 * input format of, in the high-quality and low-latency tunings. The values are what the device returns for
 * the queries the device backend makes to fill the same structure.
 */

#ifndef VK_VA_RECORDED_PROBES_H_
#define VK_VA_RECORDED_PROBES_H_

#if VA_API_SUPPORT

#include <vector>

#include "VkVaEncodeCaps.h"
#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

inline VkVaEncodeProbe VkVaRtx5080EncodeProbe(
    VkVideoCodecOperationFlagBitsKHR codec, uint32_t stdProfile, VkVideoComponentBitDepthFlagBitsKHR bitDepth,
    VkVideoEncodeTuningModeKHR tuning, VkVideoChromaSubsamplingFlagBitsKHR chroma = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR) {
    VkVaEncodeProbe probe;
    probe.profile.codecOperation = codec;
    probe.profile.stdProfile = stdProfile;
    probe.profile.chromaSubsampling = chroma;
    probe.profile.bitDepth = bitDepth;
    probe.profile.tuningMode = tuning;
    for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
        if ((video.chroma == chroma) && (video.bitDepth == bitDepth)) {
            probe.inputFormats = {video.format};
        }
    }
    // The H.265 4:4:4 profiles also take RGB images.
    if ((codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) && (chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR)) {
        probe.inputFormats.push_back((bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR) ? VK_FORMAT_R8G8B8A8_UNORM
                                                                                          : VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    }

    VkVideoCapabilitiesKHR& caps = probe.capabilities;
    caps.flags = VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR;
    caps.minBitstreamBufferOffsetAlignment = 256;
    caps.minBitstreamBufferSizeAlignment = 256;
    VkVideoEncodeCapabilitiesKHR& encode = probe.encodeCapabilities;
    encode.rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR | VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                              VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
    encode.maxRateControlLayers = 1;
    encode.maxBitrate = 800000000;
    encode.supportedEncodeFeedbackFlags =
        VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR |
        VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_HAS_OVERRIDES_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_AVERAGE_QUANTIZATION_BIT_KHR |
        VK_VIDEO_ENCODE_FEEDBACK_MIN_QUANTIZATION_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_MAX_QUANTIZATION_BIT_KHR |
        VK_VIDEO_ENCODE_FEEDBACK_INTRA_PIXELS_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_INTER_PIXELS_BIT_KHR |
        VK_VIDEO_ENCODE_FEEDBACK_PICTURE_PARTITION_COUNT_BIT_KHR;
    const bool lowLatency = (tuning == VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR);

    switch (codec) {
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR: {
            caps.pictureAccessGranularity = {16, 16};
            caps.minCodedExtent = {160, 64};
            caps.maxCodedExtent = {4096, 4096};
            caps.maxDpbSlots = 17;
            caps.maxActiveReferencePictures = 16;
            encode.maxQualityLevels = lowLatency ? 7 : 5;
            encode.encodeInputPictureGranularity = {16, 16};
            VkVideoEncodeH264CapabilitiesKHR& h264 = probe.codec.h264;
            h264.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR;
            h264.flags = VK_VIDEO_ENCODE_H264_CAPABILITY_B_FRAME_IN_L0_LIST_BIT_KHR |
                         VK_VIDEO_ENCODE_H264_CAPABILITY_B_FRAME_IN_L1_LIST_BIT_KHR |
                         VK_VIDEO_ENCODE_H264_CAPABILITY_PER_PICTURE_TYPE_MIN_MAX_QP_BIT_KHR |
                         VK_VIDEO_ENCODE_H264_CAPABILITY_MB_QP_DIFF_WRAPAROUND_BIT_KHR;
            h264.maxLevelIdc = STD_VIDEO_H264_LEVEL_IDC_6_2;
            h264.maxSliceCount = 64;
            h264.maxPPictureL0ReferenceCount = 7;
            h264.maxBPictureL0ReferenceCount = 7;
            h264.maxL1ReferenceCount = 1;
            h264.maxTemporalLayerCount = 1;
            h264.minQp = 0;
            h264.maxQp = 51;
            h264.stdSyntaxFlags = VK_VIDEO_ENCODE_H264_STD_QPPRIME_Y_ZERO_TRANSFORM_BYPASS_FLAG_SET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_CHROMA_QP_INDEX_OFFSET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_SECOND_CHROMA_QP_INDEX_OFFSET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_PIC_INIT_QP_MINUS26_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_WEIGHTED_BIPRED_IDC_IMPLICIT_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_TRANSFORM_8X8_MODE_FLAG_SET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_DEBLOCKING_FILTER_DISABLED_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_DEBLOCKING_FILTER_ENABLED_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_DEBLOCKING_FILTER_PARTIAL_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_UNSET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_SET_BIT_KHR;
            break;
        }
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR: {
            caps.pictureAccessGranularity = {32, 32};
            caps.minCodedExtent = {160, 64};
            caps.maxCodedExtent = {8192, 8192};
            caps.maxDpbSlots = 16;
            caps.maxActiveReferencePictures = 15;
            encode.maxQualityLevels = lowLatency ? 5 : 7;
            encode.encodeInputPictureGranularity = {32, 32};
            VkVideoEncodeH265CapabilitiesKHR& h265 = probe.codec.h265;
            h265.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR;
            h265.flags = VK_VIDEO_ENCODE_H265_CAPABILITY_B_FRAME_IN_L0_LIST_BIT_KHR |
                         VK_VIDEO_ENCODE_H265_CAPABILITY_B_FRAME_IN_L1_LIST_BIT_KHR |
                         VK_VIDEO_ENCODE_H265_CAPABILITY_PER_PICTURE_TYPE_MIN_MAX_QP_BIT_KHR |
                         VK_VIDEO_ENCODE_H265_CAPABILITY_MULTIPLE_SLICE_SEGMENTS_PER_TILE_BIT_KHR |
                         VK_VIDEO_ENCODE_H265_CAPABILITY_CU_QP_DIFF_WRAPAROUND_BIT_KHR;
            h265.maxLevelIdc = STD_VIDEO_H265_LEVEL_IDC_6_2;
            h265.maxSliceSegmentCount = 64;
            h265.maxTiles = {1, 1};
            h265.ctbSizes = VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR;
            h265.transformBlockSizes =
                VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR |
                VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR;
            h265.maxPPictureL0ReferenceCount = 4;
            h265.maxBPictureL0ReferenceCount = 4;
            h265.maxL1ReferenceCount = 2;
            h265.maxSubLayerCount = 1;
            h265.minQp = 0;
            h265.maxQp = 51;
            h265.stdSyntaxFlags = VK_VIDEO_ENCODE_H265_STD_SAMPLE_ADAPTIVE_OFFSET_ENABLED_FLAG_SET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H265_STD_LOG2_PARALLEL_MERGE_LEVEL_MINUS2_BIT_KHR |
                                  VK_VIDEO_ENCODE_H265_STD_TRANSFORM_SKIP_ENABLED_FLAG_SET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H265_STD_TRANSFORM_SKIP_ENABLED_FLAG_UNSET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H265_STD_PPS_SLICE_CHROMA_QP_OFFSETS_PRESENT_FLAG_SET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H265_STD_TRANSQUANT_BYPASS_ENABLED_FLAG_SET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H265_STD_DEBLOCKING_FILTER_OVERRIDE_ENABLED_FLAG_SET_BIT_KHR |
                                  VK_VIDEO_ENCODE_H265_STD_DEPENDENT_SLICE_SEGMENT_FLAG_SET_BIT_KHR;
            break;
        }
        case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR: {
            caps.pictureAccessGranularity = {64, 64};
            caps.minCodedExtent = {192, 128};
            caps.maxCodedExtent = {8192, 8192};
            caps.maxDpbSlots = 17;
            caps.maxActiveReferencePictures = 7;
            encode.maxQualityLevels = 7;
            encode.encodeInputPictureGranularity = {64, 64};
            VkVideoEncodeAV1CapabilitiesKHR& av1 = probe.codec.av1;
            av1.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR;
            av1.flags = VK_VIDEO_ENCODE_AV1_CAPABILITY_PER_RATE_CONTROL_GROUP_MIN_MAX_Q_INDEX_BIT_KHR |
                        VK_VIDEO_ENCODE_AV1_CAPABILITY_PRIMARY_REFERENCE_CDF_ONLY_BIT_KHR |
                        VK_VIDEO_ENCODE_AV1_CAPABILITY_FRAME_SIZE_OVERRIDE_BIT_KHR;
            av1.maxLevel = STD_VIDEO_AV1_LEVEL_6_3;
            av1.codedPictureAlignment = {8, 8};
            av1.maxTiles = {16, 128};
            av1.minTileSize = {192, 64};
            av1.maxTileSize = {4096, 2304};
            av1.superblockSizes = VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_64_BIT_KHR;
            av1.maxSingleReferenceCount = 7;
            av1.singleReferenceNameMask = 0x7f;
            av1.maxUnidirectionalCompoundReferenceCount = 4;
            av1.maxUnidirectionalCompoundGroup1ReferenceCount = 4;
            av1.unidirectionalCompoundReferenceNameMask = 0xf;
            av1.maxBidirectionalCompoundReferenceCount = 7;
            av1.maxBidirectionalCompoundGroup1ReferenceCount = 4;
            av1.maxBidirectionalCompoundGroup2ReferenceCount = 3;
            av1.bidirectionalCompoundReferenceNameMask = 0x7f;
            av1.maxTemporalLayerCount = 1;
            av1.maxSpatialLayerCount = 1;
            av1.maxOperatingPoints = 1;
            av1.minQIndex = 1;
            av1.maxQIndex = 255;
            av1.stdSyntaxFlags = VK_VIDEO_ENCODE_AV1_STD_UNIFORM_TILE_SPACING_FLAG_SET_BIT_KHR |
                                 VK_VIDEO_ENCODE_AV1_STD_SKIP_MODE_PRESENT_UNSET_BIT_KHR |
                                 VK_VIDEO_ENCODE_AV1_STD_PRIMARY_REF_FRAME_BIT_KHR;
            break;
        }
        default:
            break;
    }
    // VK_KHR_video_encode_quantization_map: a linear R8_SINT delta map with one texel per block of the
    // picture access granularity, at most the largest picture in texels; QP deltas from -51 to 51 (H.264,
    // H.265) and quantizer index deltas from -128 to 127 (AV1). VK_KHR_video_encode_intra_refresh: per
    // picture partition, cycles of up to 64 pictures, one active reference.
    encode.flags |= VK_VIDEO_ENCODE_CAPABILITY_QUANTIZATION_DELTA_MAP_BIT_KHR;
    probe.deltaMapFormat = VK_FORMAT_R8_SINT;
    probe.deltaMapTexelSize = caps.pictureAccessGranularity;
    probe.maxDeltaMapExtent = {caps.maxCodedExtent.width / caps.pictureAccessGranularity.width,
                               caps.maxCodedExtent.height / caps.pictureAccessGranularity.height};
    const bool av1 = (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR);
    probe.minDelta = av1 ? -128 : -51;
    probe.maxDelta = av1 ? 127 : 51;
    probe.intraRefreshModes = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
    probe.maxIntraRefreshCycleDuration = 64;
    probe.maxIntraRefreshActiveReferences = 1;
    return probe;
}

inline std::vector<VkVaEncodeProbe> VkVaRtx5080EncodeProbes() {
    constexpr VkVideoCodecOperationFlagBitsKHR h264 = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    constexpr VkVideoCodecOperationFlagBitsKHR h265 = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    constexpr VkVideoCodecOperationFlagBitsKHR av1 = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    constexpr VkVideoChromaSubsamplingFlagBitsKHR c420 = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    constexpr VkVideoChromaSubsamplingFlagBitsKHR c422 = VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
    constexpr VkVideoChromaSubsamplingFlagBitsKHR c444 = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
    constexpr VkVideoComponentBitDepthFlagBitsKHR b8 = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    constexpr VkVideoComponentBitDepthFlagBitsKHR b10 = VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
    const struct {
        VkVideoCodecOperationFlagBitsKHR codec;
        uint32_t stdProfile;
        VkVideoChromaSubsamplingFlagBitsKHR chroma;
        VkVideoComponentBitDepthFlagBitsKHR bitDepth;
    } profiles[] = {
        {h264, STD_VIDEO_H264_PROFILE_IDC_BASELINE, c420, b8},
        {h264, STD_VIDEO_H264_PROFILE_IDC_MAIN, c420, b8},
        {h264, STD_VIDEO_H264_PROFILE_IDC_HIGH, c420, b8},
        {h264, STD_VIDEO_H264_PROFILE_IDC_HIGH_10, c420, b10},
        {h264, STD_VIDEO_H264_PROFILE_IDC_HIGH_422, c422, b8},
        {h264, STD_VIDEO_H264_PROFILE_IDC_HIGH_422, c422, b10},
        {h264, STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE, c444, b8},
        {h265, STD_VIDEO_H265_PROFILE_IDC_MAIN, c420, b8},
        {h265, STD_VIDEO_H265_PROFILE_IDC_MAIN_10, c420, b10},
        {h265, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS, c422, b8},
        {h265, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS, c422, b10},
        {h265, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS, c444, b8},
        {h265, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS, c444, b10},
        {av1, STD_VIDEO_AV1_PROFILE_MAIN, c420, b8},
        {av1, STD_VIDEO_AV1_PROFILE_MAIN, c420, b10},
    };
    std::vector<VkVaEncodeProbe> probes;
    for (const VkVideoEncodeTuningModeKHR tuning :
         {VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR, VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR}) {
        for (const auto& profile : profiles) {
            probes.push_back(VkVaRtx5080EncodeProbe(profile.codec, profile.stdProfile, profile.bitDepth, tuning, profile.chroma));
        }
    }
    return probes;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_RECORDED_PROBES_H_
