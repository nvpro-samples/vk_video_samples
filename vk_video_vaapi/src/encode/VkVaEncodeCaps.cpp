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

#include "VkVaEncodeCaps.h"

#include "vkvideo_encoder/VkVideoEncodeDeltaMap.h"

#include <va/va_enc_av1.h>
#include <va/va_enc_hevc.h>
#include <vk_video/vulkan_video_codec_av1std.h>
#include <vk_video/vulkan_video_codec_h264std.h>
#include <vk_video/vulkan_video_codec_h265std.h>

#include <algorithm>
#include <climits>
#include <iterator>

#include "VkVaPixelLayout.h"
#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

// The VA profiles the driver encodes, each with its Vulkan codec operation and Std profile and the RT
// formats it encodes. AV1 Profile 0, the 4:2:2 profiles and H.265 Main 4:4:4 10 cover 8 and 10 bits in one VA
// profile; 4:2:0 H.264 and H.265 have one VA profile per bit depth.
struct EncodeProfile {
    VAProfile profile;
    VkVideoCodecOperationFlagBitsKHR codecOperation;
    uint32_t stdProfile;
    uint32_t rtFormats;
};
constexpr EncodeProfile kEncodeProfiles[] = {
    {VAProfileH264ConstrainedBaseline, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_BASELINE,
     VA_RT_FORMAT_YUV420},
    {VAProfileH264Main, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_MAIN, VA_RT_FORMAT_YUV420},
    {VAProfileH264High, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH, VA_RT_FORMAT_YUV420},
    {VkVaProfileH264High10, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH_10,
     VA_RT_FORMAT_YUV420_10},
    {VkVaProfileH264High422, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH_422,
     VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10},
    {VkVaProfileH264High444Predictive, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE,
     VA_RT_FORMAT_YUV444},
    {VAProfileHEVCMain, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN, VA_RT_FORMAT_YUV420},
    {VAProfileHEVCMain10, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN_10, VA_RT_FORMAT_YUV420_10},
    {VAProfileHEVCMain422_10, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS,
     VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10},
    {VAProfileHEVCMain444, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS,
     VA_RT_FORMAT_YUV444},
    {VAProfileHEVCMain444_10, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS,
     VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10},
    {VAProfileAV1Profile0, VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR, STD_VIDEO_AV1_PROFILE_MAIN,
     VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10},
};

uint32_t Log2(uint32_t value) {
    uint32_t log2 = 0;
    while (value > 1) {
        value >>= 1;
        log2++;
    }
    return log2;
}

// The lowest and highest set bit of a mask, as the value of that bit; 0 for an empty mask.
uint32_t LowestBit(uint32_t mask) { return mask & (~mask + 1); }
uint32_t HighestBit(uint32_t mask) {
    uint32_t bit = 0;
    for (; mask; mask &= mask - 1) {
        bit = mask & (~mask + 1);
    }
    return bit;
}

// The limit every probe meets: the smallest count, or the bits every mask has.
template <typename Get>
uint32_t MinOf(const std::vector<const VkVaEncodeProbe*>& probes, Get get) {
    uint32_t value = UINT32_MAX;
    for (const VkVaEncodeProbe* probe : probes) {
        value = std::min(value, static_cast<uint32_t>(get(*probe)));
    }
    return value;
}
template <typename Get>
uint32_t AndOf(const std::vector<const VkVaEncodeProbe*>& probes, Get get) {
    uint32_t value = UINT32_MAX;
    for (const VkVaEncodeProbe* probe : probes) {
        value &= static_cast<uint32_t>(get(*probe));
    }
    return value;
}

// VAConfigAttribRateControl: Vulkan's DISABLED (a constant QP per picture), CBR and VBR. The
// implementation-defined DEFAULT mode is never offered: its starting state is not specified.
uint32_t RateControlModes(VkVideoEncodeRateControlModeFlagsKHR modes) {
    uint32_t va = 0;
    if (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) {
        va |= VA_RC_CQP;
    }
    if (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) {
        va |= VA_RC_CBR;
    }
    if (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) {
        va |= VA_RC_VBR;
    }
    return va;
}

// The regions a ROI buffer may hold: the most VAConfigAttribValEncROI states. The regions become a
// quantization delta map on the host, so the device sets no bound.
constexpr uint32_t kRoiRegions = 255;

// The texel of the quantization delta maps every probe codes: the same square texel of 16, 32 or 64
// pixels in a linear image of a format the encode context writes (R8_SINT, R16_SINT or R32_SINT; the probes may
// differ in the format); 0 when the probes do not all code one.
uint32_t MapTexel(const std::vector<const VkVaEncodeProbe*>& probes) {
    const VkExtent2D texel = probes.front()->deltaMapTexelSize;
    bool maps =
        (texel.width == texel.height) && (texel.width >= 16) && (texel.width <= 64) && ((texel.width & (texel.width - 1)) == 0);
    for (const VkVaEncodeProbe* probe : probes) {
        maps = maps && (vk::video::enc::DeltaMapTexelBytes(probe->deltaMapFormat) != 0) &&
               (probe->deltaMapTexelSize.width == texel.width) && (probe->deltaMapTexelSize.height == texel.height);
    }
    return maps ? texel.width : 0;
}

// VAConfigAttribEncROI and VAConfigAttribEncPerBlockControl where every probe codes quantization delta maps
// (MapTexel): ROI as QP deltas (or quantizer index deltas for AV1) with and without rate control, and no
// priorities; a delta QP per block buffer of one byte per texel. VAConfigAttribEncIntraRefresh where every
// probe refreshes per picture partition or by rows of blocks, with a cycle of two or more: rolling intra
// refresh by rows, of P pictures (AV1 inter frames, in tile rows the implementation lays out; by rows of
// blocks the implementation lays out the regions).
void AddMapAttributes(const std::vector<const VkVaEncodeProbe*>& probes, VkVideoCodecOperationFlagBitsKHR codecOperation,
                      VkVaProfileCaps* caps) {
    const VkExtent2D texel = {MapTexel(probes), MapTexel(probes)};
    if (texel.width != 0) {
        VAConfigAttribValEncROI roi = {};
        roi.bits.num_roi_regions = kRoiRegions;
        roi.bits.roi_rc_priority_support = 0;
        roi.bits.roi_rc_qp_delta_support = 1;
        caps->attributes.push_back({VAConfigAttribEncROI, roi.value});
        VAConfigAttribValEncPerBlockControl perBlock = {};
        perBlock.bits.delta_qp_support = 1;
        perBlock.bits.log2_delta_qp_block_size = (texel.width == 16) ? 4 : (texel.width == 32) ? 5 : 6;
        perBlock.bits.delta_qp_size_in_bytes = 1;
        caps->attributes.push_back({VAConfigAttribEncPerBlockControl, perBlock.value});
    }
    const uint32_t modes = AndOf(probes, [](const VkVaEncodeProbe& p) { return p.intraRefreshModes; });
    if ((modes & (VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR |
                  VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_ROW_BASED_BIT_KHR)) &&
        (MinOf(probes, [](const VkVaEncodeProbe& p) { return p.maxIntraRefreshCycleDuration; }) >= 2) &&
        (MinOf(probes, [](const VkVaEncodeProbe& p) { return p.maxIntraRefreshActiveReferences; }) >= 1)) {
        caps->attributes.push_back(
            {VAConfigAttribEncIntraRefresh, VA_ENC_INTRA_REFRESH_ROLLING_ROW | VA_ENC_INTRA_REFRESH_P_FRAME});
    }
}

// VAConfigAttribEncMaxRefFrames: the most references in list 0 (low 16 bits) and list 1 (high 16
// bits). List 1 is reported only where B pictures can be coded.
uint32_t MaxRefFrames(uint32_t l0, uint32_t l1) { return std::min(l0, 0xFFFFu) | (std::min(l1, 0xFFFFu) << 16); }

void AddH26xAttributes(const std::vector<const VkVaEncodeProbe*>& probes, bool h265, VkVaProfileCaps* caps) {
    uint32_t l0 = 0;
    uint32_t bL0 = 0;
    uint32_t l1 = 0;
    uint32_t slices = 0;
    if (h265) {
        l0 = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.h265.maxPPictureL0ReferenceCount; });
        bL0 = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.h265.maxBPictureL0ReferenceCount; });
        l1 = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.h265.maxL1ReferenceCount; });
        slices = MinOf(probes, [](const VkVaEncodeProbe& p) { return VkVaH265MaxSliceSegments(p.driverID, p.codec.h265); });
    } else {
        l0 = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.h264.maxPPictureL0ReferenceCount; });
        bL0 = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.h264.maxBPictureL0ReferenceCount; });
        l1 = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.h264.maxL1ReferenceCount; });
        slices = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.h264.maxSliceCount; });
    }
    if (bL0 == 0) {
        l1 = 0;
    }
    caps->attributes.push_back({VAConfigAttribEncPackedHeaders, VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE |
                                                                    VA_ENC_PACKED_HEADER_SLICE | VA_ENC_PACKED_HEADER_MISC |
                                                                    VA_ENC_PACKED_HEADER_RAW_DATA});
    caps->attributes.push_back({VAConfigAttribEncMaxRefFrames, MaxRefFrames(l0, l1)});
    // VAConfigAttribEncRateControlExt where every probe has two or more rate control layers within the
    // codec's temporal layers: that many layers, at most 4 (radeonsi's offer), with rate control per
    // layer. One layer (NVIDIA's devices) reports no attribute.
    const uint32_t layers =
        h265 ? MinOf(probes,
                     [](const VkVaEncodeProbe& p) {
                         return std::min(p.encodeCapabilities.maxRateControlLayers, p.codec.h265.maxSubLayerCount);
                     })
             : MinOf(probes, [](const VkVaEncodeProbe& p) {
                   return std::min(p.encodeCapabilities.maxRateControlLayers, p.codec.h264.maxTemporalLayerCount);
               });
    if ((layers >= 2) && (layers != UINT32_MAX)) {
        VAConfigAttribValEncRateControlExt ext = {};
        ext.bits.max_num_temporal_layers_minus1 = std::min(layers, 4u) - 1;
        ext.bits.temporal_layer_bitrate_control_flag = 1;
        caps->attributes.push_back({VAConfigAttribEncRateControlExt, ext.value});
    }
    caps->attributes.push_back(
        {VAConfigAttribPredictionDirection, VA_PREDICTION_DIRECTION_PREVIOUS | ((l1 > 0) ? VA_PREDICTION_DIRECTION_FUTURE : 0u)});
    if (slices > 0) {
        caps->attributes.push_back({VAConfigAttribEncMaxSlices, slices});
        // Vulkan takes a slice count and the implementation places the slices (NVIDIA splits the rows
        // evenly). ARBITRARY_ROWS lets a client ask for any count of whole-row slices; FFmpeg, offered
        // only EQUAL_ROWS, makes one slice per row, more than 64 at 1080p.
        caps->attributes.push_back({VAConfigAttribEncSliceStructure, VA_ENC_SLICE_STRUCTURE_ARBITRARY_ROWS});
    }
    if (!h265) {
        return;
    }

    // VAConfigAttribEncHEVCFeatures: a tool the Std syntax flags say the implementation codes when
    // the application sets it is supported. The tools without such a flag are carried by the Std
    // structures as given, and the implementation reports its overrides through the session
    // parameters' feedback.
    const uint32_t std = AndOf(probes, [](const VkVaEncodeProbe& p) { return static_cast<uint32_t>(p.codec.h265.stdSyntaxFlags); });
    auto feature = [std](VkVideoEncodeH265StdFlagBitsKHR flag) {
        return (std & flag) ? VA_FEATURE_SUPPORTED : VA_FEATURE_NOT_SUPPORTED;
    };
    VAConfigAttribValEncHEVCFeatures features = {};
    features.bits.separate_colour_planes = VA_FEATURE_NOT_SUPPORTED;  // the translator refuses separate colour planes
    features.bits.scaling_lists = VA_FEATURE_NOT_SUPPORTED;           // the translator refuses scaling lists
    features.bits.amp = VA_FEATURE_SUPPORTED;
    features.bits.sao = feature(VK_VIDEO_ENCODE_H265_STD_SAMPLE_ADAPTIVE_OFFSET_ENABLED_FLAG_SET_BIT_KHR);
    features.bits.pcm = VA_FEATURE_NOT_SUPPORTED;  // the translator refuses PCM
    features.bits.temporal_mvp = feature(VK_VIDEO_ENCODE_H265_STD_SPS_TEMPORAL_MVP_ENABLED_FLAG_SET_BIT_KHR);
    features.bits.strong_intra_smoothing = VA_FEATURE_SUPPORTED;
    features.bits.dependent_slices = VA_FEATURE_NOT_SUPPORTED;  // the translator refuses dependent slice segments
    features.bits.sign_data_hiding = feature(VK_VIDEO_ENCODE_H265_STD_SIGN_DATA_HIDING_ENABLED_FLAG_SET_BIT_KHR);
    features.bits.constrained_intra_pred = feature(VK_VIDEO_ENCODE_H265_STD_CONSTRAINED_INTRA_PRED_FLAG_SET_BIT_KHR);
    features.bits.transform_skip = feature(VK_VIDEO_ENCODE_H265_STD_TRANSFORM_SKIP_ENABLED_FLAG_SET_BIT_KHR);
    features.bits.cu_qp_delta = VA_FEATURE_SUPPORTED;
    features.bits.weighted_prediction = VA_FEATURE_NOT_SUPPORTED;  // the translator refuses weighted prediction
    features.bits.transquant_bypass = feature(VK_VIDEO_ENCODE_H265_STD_TRANSQUANT_BYPASS_ENABLED_FLAG_SET_BIT_KHR);
    features.bits.deblocking_filter_disable = VA_FEATURE_SUPPORTED;
    caps->attributes.push_back({VAConfigAttribEncHEVCFeatures, features.value});

    // VAConfigAttribEncHEVCBlockSizes from the CTB and transform block sizes every probe codes. The
    // smallest coding block offered is 16x16, which clients write into their SPS: with 8x8 coding blocks
    // NVIDIA's encoders code H.265 at less than half the rate for a few hundredths of a dB at the same
    // bitrate. The transform hierarchy goes from the CTB to the smallest transform block, at most 3 levels
    // deep as the attribute's field holds.
    const uint32_t ctbSizes = AndOf(probes, [](const VkVaEncodeProbe& p) { return static_cast<uint32_t>(p.codec.h265.ctbSizes); });
    const uint32_t transformSizes =
        AndOf(probes, [](const VkVaEncodeProbe& p) { return static_cast<uint32_t>(p.codec.h265.transformBlockSizes); });
    if ((ctbSizes == 0) || (transformSizes == 0)) {
        return;
    }
    // VkVideoEncodeH265CtbSizeFlagBitsKHR: bit 0 is 16x16. VkVideoEncodeH265TransformBlockSizeFlagBitsKHR:
    // bit 0 is 4x4.
    const uint32_t log2MaxCtb = Log2(HighestBit(ctbSizes)) + 4;
    const uint32_t log2MinCtb = Log2(LowestBit(ctbSizes)) + 4;
    const uint32_t log2MaxTb = Log2(HighestBit(transformSizes)) + 2;
    const uint32_t log2MinTb = Log2(LowestBit(transformSizes)) + 2;
    const uint32_t depth = std::min(3u, log2MaxCtb - log2MinTb);
    VAConfigAttribValEncHEVCBlockSizes blockSizes = {};
    blockSizes.bits.log2_max_coding_tree_block_size_minus3 = log2MaxCtb - 3;
    blockSizes.bits.log2_min_coding_tree_block_size_minus3 = log2MinCtb - 3;
    blockSizes.bits.log2_min_luma_coding_block_size_minus3 = 1;
    blockSizes.bits.log2_max_luma_transform_block_size_minus2 = log2MaxTb - 2;
    blockSizes.bits.log2_min_luma_transform_block_size_minus2 = log2MinTb - 2;
    blockSizes.bits.max_max_transform_hierarchy_depth_inter = depth;
    blockSizes.bits.min_max_transform_hierarchy_depth_inter = 0;
    blockSizes.bits.max_max_transform_hierarchy_depth_intra = depth;
    blockSizes.bits.min_max_transform_hierarchy_depth_intra = 0;
    caps->attributes.push_back({VAConfigAttribEncHEVCBlockSizes, blockSizes.value});
}

void AddAV1Attributes(const std::vector<const VkVaEncodeProbe*>& probes, VkVaProfileCaps* caps) {
    const uint32_t single = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.av1.maxSingleReferenceCount; });
    const uint32_t bidirectional =
        MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.av1.maxBidirectionalCompoundReferenceCount; });
    const uint32_t group1 =
        MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.av1.maxBidirectionalCompoundGroup1ReferenceCount; });
    const uint32_t group2 =
        MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.av1.maxBidirectionalCompoundGroup2ReferenceCount; });
    // Forward references (LAST to GOLDEN) in the low half, backward ones (BWDREF to ALTREF) in the
    // high half; a device without bidirectional compound prediction codes no backward reference.
    const uint32_t l0 = (bidirectional > 0) ? group1 : single;
    const uint32_t l1 = (bidirectional > 0) ? group2 : 0;
    caps->attributes.push_back({VAConfigAttribEncPackedHeaders, VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE |
                                                                    VA_ENC_PACKED_HEADER_MISC | VA_ENC_PACKED_HEADER_RAW_DATA});
    caps->attributes.push_back({VAConfigAttribEncMaxRefFrames, MaxRefFrames(l0, l1)});
    caps->attributes.push_back(
        {VAConfigAttribPredictionDirection, VA_PREDICTION_DIRECTION_PREVIOUS | ((l1 > 0) ? VA_PREDICTION_DIRECTION_FUTURE : 0u)});

    const uint32_t tileColumns = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.av1.maxTiles.width; });
    const uint32_t tileRows = MinOf(probes, [](const VkVaEncodeProbe& p) { return p.codec.av1.maxTiles.height; });
    const uint32_t superblocks =
        AndOf(probes, [](const VkVaEncodeProbe& p) { return static_cast<uint32_t>(p.codec.av1.superblockSizes); });
    caps->attributes.push_back({VAConfigAttribEncTileSupport, (tileColumns * tileRows > 1) ? 1u : 0u});
#if VA_CHECK_VERSION(1, 21, 0)
    // The tile grid limits exist from VA-API 1.21 (libva 2.21).
    caps->attributes.push_back({VAConfigAttribEncMaxTileCols, tileColumns});
    caps->attributes.push_back({VAConfigAttribEncMaxTileRows, tileRows});
#endif

    // VAConfigAttribEncAV1: the sequence and frame tools a client may turn on. The implementation
    // writes the frame header from the Std picture information; tools it may override are reported
    // as unsupported, so that a client's header asks for what the stream will hold. Loop restoration is
    // carried by the Std structures. Dual filters are too, but not every implementation codes them, and
    // Vulkan does not report which (VkVaAV1Encode.cpp).
    VAConfigAttribValEncAV1 av1 = {};
    av1.bits.support_128x128_superblock =
        (superblocks & VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_128_BIT_KHR) ? VA_FEATURE_SUPPORTED : VA_FEATURE_NOT_SUPPORTED;
    av1.bits.support_restoration = VA_FEATURE_SUPPORTED;
    caps->attributes.push_back({VAConfigAttribEncAV1, av1.value});
    // VAConfigAttribEncAV1Ext1: the switchable interpolation filter only (bit 4). Where every probe codes
    // quantization delta maps, a client's segmentation becomes one: its quantizer feature (SEG_LVL_ALT_Q,
    // bit 0), on segment blocks down to the 8 pixels VA names. Each texel of the map takes the mean of the
    // finer blocks it covers: a client that chose blocks of the texel's size itself would merge its blocks by
    // majority (Chromium does), which keeps none of a cyclic refresh's few refreshed blocks.
    VAConfigAttribValEncAV1Ext1 ext1 = {};
    ext1.bits.interpolation_filter = 1u << 4;
    if (MapTexel(probes) != 0) {
        ext1.bits.min_segid_block_size_accepted = 8;
        ext1.bits.segment_feature_support = 1u;
    }
    caps->attributes.push_back({VAConfigAttribEncAV1Ext1, ext1.value});
    // VAConfigAttribEncAV1Ext2: the transform mode the implementation codes is TX_MODE_SELECT (bit 2).
    // The size fields describe the client's own frame header, which the driver does not emit: 4-byte
    // tile and OBU sizes. At most 128 tiles, the largest count of any AV1 level (Annex A).
    VAConfigAttribValEncAV1Ext2 ext2 = {};
    ext2.bits.tile_size_bytes_minus1 = 3;
    ext2.bits.obu_size_bytes_minus1 = 3;
    ext2.bits.tx_mode_support = 1u << 2;
    ext2.bits.max_tile_num_minus1 = std::max(1u, std::min(tileColumns * tileRows, 128u)) - 1;
    caps->attributes.push_back({VAConfigAttribEncAV1Ext2, ext2.value});
}

}  // namespace

const std::vector<std::pair<VAProfile, VAEntrypoint>>& VkVaEncodeConfigurations() {
    static const std::vector<std::pair<VAProfile, VAEntrypoint>> kConfigurations = [] {
        std::vector<std::pair<VAProfile, VAEntrypoint>> configurations;
        for (const EncodeProfile& encode : kEncodeProfiles) {
            configurations.emplace_back(encode.profile, VAEntrypointEncSlice);
            configurations.emplace_back(encode.profile, VAEntrypointEncSliceLP);
        }
        return configurations;
    }();
    return kConfigurations;
}

bool VkVaEncodeProfileOf(VAProfile profile, VAEntrypoint entrypoint, uint32_t rtFormat, VkVaEncodeProfile* encodeProfile) {
    VkVaEncodeProfile result;
    switch (entrypoint) {
        case VAEntrypointEncSlice:
            result.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR;
            break;
        case VAEntrypointEncSliceLP:
            result.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR;
            break;
        default:
            return false;
    }
    const auto encode = std::find_if(std::begin(kEncodeProfiles), std::end(kEncodeProfiles),
                                     [profile](const EncodeProfile& e) { return e.profile == profile; });
    const VkVaVideoFormat* const video = VkVaFindVideoFormat(rtFormat);
    if ((encode == std::end(kEncodeProfiles)) || !(encode->rtFormats & rtFormat) || (video == nullptr)) {
        return false;
    }
    result.chromaSubsampling = video->chroma;
    result.bitDepth = video->bitDepth;
    result.codecOperation = encode->codecOperation;
    result.stdProfile = encode->stdProfile;
    *encodeProfile = result;
    return true;
}

std::vector<VkVaEncodeProfile> VkVaEncodeProfiles(VkVideoCodecOperationFlagsKHR codecs) {
    std::vector<VkVaEncodeProfile> profiles;
    for (const auto& [profile, entrypoint] : VkVaEncodeConfigurations()) {
        for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
            VkVaEncodeProfile encodeProfile;
            if (VkVaEncodeProfileOf(profile, entrypoint, video.rtFormat, &encodeProfile) &&
                (codecs & encodeProfile.codecOperation) &&
                (std::find(profiles.begin(), profiles.end(), encodeProfile) == profiles.end())) {
                profiles.push_back(encodeProfile);
            }
        }
    }
    return profiles;
}

bool VkVaEncodeProfileCaps(VAProfile profile, VAEntrypoint entrypoint, const std::vector<VkVaEncodeProbe>& probes,
                           VkVaProfileCaps* caps) {
    VkVaProfileCaps result;
    result.profile = profile;
    result.entrypoint = entrypoint;
    result.minWidth = 0;
    result.minHeight = 0;
    result.maxWidth = UINT32_MAX;
    result.maxHeight = UINT32_MAX;
    std::vector<const VkVaEncodeProbe*> used;
    for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
        VkVaEncodeProfile wanted;
        if (!VkVaEncodeProfileOf(profile, entrypoint, video.rtFormat, &wanted)) {
            continue;
        }
        const auto probe = std::find_if(probes.begin(), probes.end(), [&](const VkVaEncodeProbe& p) {
            return (p.profile == wanted) && VkVaEncodeProbeHolds(p) &&
                   (std::find(p.inputFormats.begin(), p.inputFormats.end(), video.format) != p.inputFormats.end());
        });
        if (probe == probes.end()) {
            continue;
        }
        used.push_back(&*probe);
        result.rtFormats |= video.rtFormat;
        for (const uint32_t fourcc : VkVaSurfaceFourccs(video.rtFormat)) {
            result.fourccs.emplace_back(video.rtFormat, fourcc);
        }
        result.minWidth = std::max(result.minWidth, probe->capabilities.minCodedExtent.width);
        result.minHeight = std::max(result.minHeight, probe->capabilities.minCodedExtent.height);
        result.maxWidth = std::min(result.maxWidth, probe->capabilities.maxCodedExtent.width);
        result.maxHeight = std::min(result.maxHeight, probe->capabilities.maxCodedExtent.height);
    }
    if (used.empty()) {
        return false;
    }

    const uint32_t rateControl =
        RateControlModes(AndOf(used, [](const VkVaEncodeProbe& p) { return p.encodeCapabilities.rateControlModes; }));
    if (rateControl != 0) {
        result.attributes.push_back({VAConfigAttribRateControl, rateControl});
    }
    // VAConfigAttribMaxFrameSize is not reported. The translators hand a client's bound to each codec's
    // rate-control layer (useMaxFrameSize), but Vulkan has no capability that says a device keeps pictures
    // under it, and the NVIDIA driver does not: a client that is told the bound is not kept drops it,
    // as FFmpeg drops -max_frame_size, rather than rely on it.
    result.attributes.push_back({VAConfigAttribEncInterlaced, VA_ENC_INTERLACED_NONE});
    result.attributes.push_back({VAConfigAttribEncQualityRange,
                                 MinOf(used, [](const VkVaEncodeProbe& p) { return p.encodeCapabilities.maxQualityLevels; })});
    // The probes are those of the codec operation VkVaEncodeProfileOf gave: H.264, H.265 or AV1 encode.
    const VkVideoCodecOperationFlagBitsKHR codecOperation = used.front()->profile.codecOperation;
    if (codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        AddAV1Attributes(used, &result);
    } else {
        AddH26xAttributes(used, codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, &result);
    }
    AddMapAttributes(used, codecOperation, &result);
#if VKVA_ENCODE_SYNC
    // The core driver takes no context lock in vaSyncSurface, vaSyncBuffer, vaMapBuffer or vaUnmapBuffer,
    // and a coded buffer is collected under its own mutex (va_vulkan.h).
    result.attributes.push_back({VKVA_CONFIG_ATTRIB_ENCODE_SYNC, VKVA_ENCODE_SYNC_ANY_THREAD});
#endif
    *caps = std::move(result);
    return true;
}

bool VkVaEncodeProbeHolds(const VkVaEncodeProbe& probe) {
    const bool depthUnchecked =
        (probe.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA) && (probe.driverVersion < VK_MAKE_VERSION(25, 3, 0));
    return !(depthUnchecked && (probe.profile.codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) &&
             (probe.profile.bitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR));
}

bool VkVaH264CodesCabac(VkDriverId driver, const VkVideoEncodeH264CapabilitiesKHR& caps,
                        VkVideoChromaSubsamplingFlagBitsKHR chroma) {
    return (caps.stdSyntaxFlags & VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_SET_BIT_KHR) &&
           !((driver == VK_DRIVER_ID_NVIDIA_PROPRIETARY) && (chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR));
}

uint32_t VkVaH265MaxSliceSegments(VkDriverId driver, const VkVideoEncodeH265CapabilitiesKHR& caps) {
    return (driver == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA) ? std::min<uint32_t>(caps.maxSliceSegmentCount, 1)
                                                           : caps.maxSliceSegmentCount;
}

uint32_t VkVaH265MinTransformDepth(VkDriverId driver, const VkVideoEncodeH265CapabilitiesKHR& caps) {
    const uint32_t ctbSizes = static_cast<uint32_t>(caps.ctbSizes);
    const uint32_t transformSizes = static_cast<uint32_t>(caps.transformBlockSizes);
    if ((driver != VK_DRIVER_ID_MESA_RADV) || (ctbSizes == 0) || (transformSizes == 0)) {
        return 0;
    }
    // VkVideoEncodeH265CtbSizeFlagBitsKHR: bit 0 is 16x16. VkVideoEncodeH265TransformBlockSizeFlagBitsKHR:
    // bit 0 is 4x4.
    const uint32_t ctbLog2 = Log2(HighestBit(ctbSizes)) + 4;
    const uint32_t minTbLog2 = Log2(LowestBit(transformSizes)) + 2;
    return (ctbLog2 > minTbLog2) ? ctbLog2 - minTbLog2 : 0;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
