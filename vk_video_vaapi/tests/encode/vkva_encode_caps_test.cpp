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
 * vkva-encode-caps-test: the VA encode configurations from Vulkan encode probes, device-free. The
 * recorded RTX 5080 gives the attribute values FFmpeg and Chromium read; probes without B pictures,
 * without bidirectional compound prediction, without an input format or without a bit depth give
 * the narrower entries they must.
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_av1.h>
#include <va/va_enc_hevc.h>

#include <cstdio>
#include <string>

#include "VkVaEncodeCaps.h"
#include "VkVaRecordedProbes.h"
#include "VkVaVideoFormat.h"

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

void CheckValue(const VkVaProfileCaps& caps, VAConfigAttribType type, uint32_t expected, const std::string& what) {
    const uint32_t value = caps.AttributeOf(type);
    if (value != expected) {
        fprintf(stderr, "FAIL: %s: attribute %d is 0x%x, expected 0x%x\n", what.c_str(), type, value, expected);
        g_failures++;
    }
}

VkVaProfileCaps CapsOf(VAProfile profile, VAEntrypoint entrypoint, const std::vector<VkVaEncodeProbe>& probes, bool* offered) {
    VkVaProfileCaps caps;
    *offered = VkVaEncodeProfileCaps(profile, entrypoint, probes, &caps);
    return caps;
}

void TestRtx5080() {
    const std::vector<VkVaEncodeProbe> probes = VkVaRtx5080EncodeProbes();
    bool offered = false;
    for (const auto& [profile, entrypoint] : VkVaEncodeConfigurations()) {
        CapsOf(profile, entrypoint, probes, &offered);
        Check(offered, "the RTX 5080 offers VA profile " + std::to_string(profile) + " entry point " + std::to_string(entrypoint));
    }

    const VkVaProfileCaps h264 = CapsOf(VAProfileH264High, VAEntrypointEncSlice, probes, &offered);
    Check(h264.rtFormats == VA_RT_FORMAT_YUV420, "H.264 High encodes 4:2:0 8-bit");
    Check((h264.fourccs.size() == 1) && (h264.FourccOf(VA_RT_FORMAT_YUV420) == VA_FOURCC_NV12), "H.264 surfaces are NV12");
    Check((h264.minWidth == 160) && (h264.minHeight == 64) && (h264.maxWidth == 4096) && (h264.maxHeight == 4096), "H.264 sizes");
    CheckValue(h264, VAConfigAttribRateControl, VA_RC_CQP | VA_RC_CBR | VA_RC_VBR, "H.264 rate control");
    CheckValue(h264, VAConfigAttribEncPackedHeaders, 0x1F, "H.264 packed headers");
    CheckValue(h264, VAConfigAttribEncInterlaced, VA_ENC_INTERLACED_NONE, "H.264 interlace");
    CheckValue(h264, VAConfigAttribEncQualityRange, 5, "H.264 high-quality levels");
    CheckValue(h264, VAConfigAttribEncMaxRefFrames, (1u << 16) | 7u, "H.264 references");
    CheckValue(h264, VAConfigAttribPredictionDirection, VA_PREDICTION_DIRECTION_PREVIOUS | VA_PREDICTION_DIRECTION_FUTURE,
               "H.264 prediction");
    CheckValue(h264, VAConfigAttribEncMaxSlices, 64, "H.264 slices");
    CheckValue(h264, VAConfigAttribEncSliceStructure, VA_ENC_SLICE_STRUCTURE_ARBITRARY_ROWS, "H.264 slice structure");
    CheckValue(h264, VAConfigAttribEncHEVCFeatures, VA_ATTRIB_NOT_SUPPORTED, "H.264 has no HEVC features");
    VAConfigAttribValEncROI roi = {};
    roi.value = h264.AttributeOf(VAConfigAttribEncROI);
    Check((roi.value != VA_ATTRIB_NOT_SUPPORTED) && (roi.bits.num_roi_regions == 255) && !roi.bits.roi_rc_priority_support &&
              roi.bits.roi_rc_qp_delta_support,
          "H.264 ROI: 255 regions of QP deltas, no priorities");
    VAConfigAttribValEncPerBlockControl perBlock = {};
    perBlock.value = h264.AttributeOf(VAConfigAttribEncPerBlockControl);
    Check((perBlock.value != VA_ATTRIB_NOT_SUPPORTED) && perBlock.bits.delta_qp_support &&
              (perBlock.bits.log2_delta_qp_block_size == 4) && (perBlock.bits.delta_qp_size_in_bytes == 1),
          "H.264 delta QP per 16x16 block, one byte each");
    CheckValue(h264, VAConfigAttribEncIntraRefresh, VA_ENC_INTRA_REFRESH_ROLLING_ROW | VA_ENC_INTRA_REFRESH_P_FRAME,
               "H.264 rolling intra refresh by rows, of P pictures");
    CheckValue(h264, VAConfigAttribMaxFrameSize, VA_ATTRIB_NOT_SUPPORTED, "no maximum frame size");
    const VkVaProfileCaps h264Lp = CapsOf(VAProfileH264ConstrainedBaseline, VAEntrypointEncSliceLP, probes, &offered);
    CheckValue(h264Lp, VAConfigAttribEncQualityRange, 7, "H.264 low-latency levels");

    const VkVaProfileCaps hevc10 = CapsOf(VAProfileHEVCMain10, VAEntrypointEncSlice, probes, &offered);
    Check(hevc10.rtFormats == VA_RT_FORMAT_YUV420_10, "HEVC Main10 encodes 4:2:0 10-bit");
    Check(hevc10.FourccOf(VA_RT_FORMAT_YUV420_10) == VA_FOURCC_P010, "HEVC Main10 surfaces are P010");
    Check((hevc10.maxWidth == 8192) && (hevc10.maxHeight == 8192), "HEVC sizes");
    CheckValue(hevc10, VAConfigAttribEncQualityRange, 7, "HEVC high-quality levels");
    CheckValue(hevc10, VAConfigAttribEncMaxRefFrames, (2u << 16) | 4u, "HEVC references");
    VAConfigAttribValEncHEVCFeatures features = {};
    features.value = hevc10.AttributeOf(VAConfigAttribEncHEVCFeatures);
    Check(features.bits.amp == VA_FEATURE_SUPPORTED, "HEVC AMP");
    Check(features.bits.sao == VA_FEATURE_SUPPORTED, "HEVC SAO from the Std syntax flags");
    Check(features.bits.temporal_mvp == VA_FEATURE_NOT_SUPPORTED, "HEVC TMVP: the device does not code it set");
    Check(features.bits.sign_data_hiding == VA_FEATURE_NOT_SUPPORTED, "HEVC sign data hiding: not in the Std syntax flags");
    Check(features.bits.transform_skip == VA_FEATURE_SUPPORTED, "HEVC transform skip");
    Check(features.bits.dependent_slices == VA_FEATURE_NOT_SUPPORTED, "HEVC dependent slices are refused");
    Check(features.bits.scaling_lists == VA_FEATURE_NOT_SUPPORTED, "HEVC scaling lists are refused");
    Check(features.bits.cu_qp_delta == VA_FEATURE_SUPPORTED, "HEVC CU QP delta");
    VAConfigAttribValEncHEVCBlockSizes blocks = {};
    blocks.value = hevc10.AttributeOf(VAConfigAttribEncHEVCBlockSizes);
    Check(blocks.value != VA_ATTRIB_NOT_SUPPORTED, "HEVC block sizes are reported");
    Check((blocks.bits.log2_max_coding_tree_block_size_minus3 == 2) && (blocks.bits.log2_min_coding_tree_block_size_minus3 == 2),
          "HEVC CTB 32 only");
    Check(blocks.bits.log2_min_luma_coding_block_size_minus3 == 1, "HEVC coding blocks from 16x16");
    Check((blocks.bits.log2_max_luma_transform_block_size_minus2 == 3) &&
              (blocks.bits.log2_min_luma_transform_block_size_minus2 == 0),
          "HEVC transform blocks 4 to 32");
    Check((blocks.bits.max_max_transform_hierarchy_depth_inter == 3) && (blocks.bits.max_max_transform_hierarchy_depth_intra == 3),
          "HEVC transform hierarchy from the CTB to 4x4");
    const VkVaProfileCaps hevcLp = CapsOf(VAProfileHEVCMain, VAEntrypointEncSliceLP, probes, &offered);
    CheckValue(hevcLp, VAConfigAttribEncQualityRange, 5, "HEVC low-latency levels");
    perBlock.value = hevc10.AttributeOf(VAConfigAttribEncPerBlockControl);
    Check((perBlock.value != VA_ATTRIB_NOT_SUPPORTED) && (perBlock.bits.log2_delta_qp_block_size == 5),
          "HEVC delta QP per 32x32 block");
    CheckValue(hevc10, VAConfigAttribEncIntraRefresh, VA_ENC_INTRA_REFRESH_ROLLING_ROW | VA_ENC_INTRA_REFRESH_P_FRAME,
               "HEVC rolling intra refresh by rows, of P pictures");

    const VkVaProfileCaps av1 = CapsOf(VAProfileAV1Profile0, VAEntrypointEncSlice, probes, &offered);
    Check(av1.rtFormats == (VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10), "AV1 Profile 0 encodes 8 and 10 bit");
    Check((av1.FourccOf(VA_RT_FORMAT_YUV420) == VA_FOURCC_NV12) && (av1.FourccOf(VA_RT_FORMAT_YUV420_10) == VA_FOURCC_P010),
          "AV1 surfaces");
    Check((av1.minWidth == 192) && (av1.minHeight == 128), "AV1 minimum size");
    CheckValue(av1, VAConfigAttribEncPackedHeaders, 0x1B, "AV1 packed headers: no slice type");
    CheckValue(av1, VAConfigAttribEncMaxRefFrames, (3u << 16) | 4u, "AV1 references: bidirectional groups");
    CheckValue(av1, VAConfigAttribEncTileSupport, 1, "AV1 tiles");
#if VA_CHECK_VERSION(1, 21, 0)
    CheckValue(av1, VAConfigAttribEncMaxTileCols, 16, "AV1 tile columns");
    CheckValue(av1, VAConfigAttribEncMaxTileRows, 128, "AV1 tile rows");
#endif
    CheckValue(av1, VAConfigAttribEncMaxSlices, VA_ATTRIB_NOT_SUPPORTED, "AV1 has no slices");
    VAConfigAttribValEncAV1 tools = {};
    tools.value = av1.AttributeOf(VAConfigAttribEncAV1);
    Check(tools.bits.support_128x128_superblock == VA_FEATURE_NOT_SUPPORTED, "AV1 64x64 superblocks only");
    Check(tools.bits.support_superres == VA_FEATURE_NOT_SUPPORTED, "AV1 superres is refused");
    Check(tools.bits.support_dual_filter == VA_FEATURE_NOT_SUPPORTED, "AV1 dual filters: not every implementation codes them");
    Check(tools.bits.support_restoration == VA_FEATURE_SUPPORTED, "AV1 loop restoration");
    VAConfigAttribValEncAV1Ext1 ext1 = {};
    ext1.value = av1.AttributeOf(VAConfigAttribEncAV1Ext1);
    Check(ext1.bits.interpolation_filter == 0x10, "AV1 switchable interpolation filter only");
    Check((ext1.bits.min_segid_block_size_accepted == 8) && (ext1.bits.segment_feature_support == 1),
          "AV1 segmentation: the quantizer feature on blocks of 8 pixels and up");
    VAConfigAttribValEncAV1Ext2 ext2 = {};
    ext2.value = av1.AttributeOf(VAConfigAttribEncAV1Ext2);
    Check((ext2.bits.tx_mode_support == 0x4) && (ext2.bits.max_tile_num_minus1 == 127) && (ext2.bits.obu_size_bytes_minus1 == 3),
          "AV1 transform mode select, 128 tiles, 4-byte OBU sizes");
    roi.value = av1.AttributeOf(VAConfigAttribEncROI);
    Check((roi.value != VA_ATTRIB_NOT_SUPPORTED) && roi.bits.roi_rc_qp_delta_support, "AV1 ROI of quantizer index deltas");
    perBlock.value = av1.AttributeOf(VAConfigAttribEncPerBlockControl);
    Check((perBlock.value != VA_ATTRIB_NOT_SUPPORTED) && (perBlock.bits.log2_delta_qp_block_size == 6),
          "AV1 deltas per 64x64 block");
    CheckValue(av1, VAConfigAttribEncIntraRefresh, VA_ENC_INTRA_REFRESH_ROLLING_ROW | VA_ENC_INTRA_REFRESH_P_FRAME,
               "AV1 rolling intra refresh by rows, of inter frames");
}

// The RT formats and the default surface layout of each, for the profiles beyond 4:2:0 and 8 bits.
void TestChromaFormats() {
    constexpr uint32_t k420 = VA_RT_FORMAT_YUV420;
    constexpr uint32_t k420Deep = VA_RT_FORMAT_YUV420_10;
    constexpr uint32_t k422 = VA_RT_FORMAT_YUV422;
    constexpr uint32_t k422Deep = VA_RT_FORMAT_YUV422_10;
    constexpr uint32_t k444 = VA_RT_FORMAT_YUV444;
    constexpr uint32_t k444Deep = VA_RT_FORMAT_YUV444_10;
    const std::vector<VkVaEncodeProbe> probes = VkVaRtx5080EncodeProbes();
    const struct {
        VAProfile profile;
        uint32_t rtFormats;
        uint32_t size;
        const char* name;
    } profiles[] = {
        {VkVaProfileH264High10, k420Deep, 4096, "H.264 High 10"},
        {VkVaProfileH264High422, k422 | k422Deep, 4096, "H.264 High 4:2:2"},
        {VkVaProfileH264High444Predictive, k444, 4096, "H.264 High 4:4:4 Predictive"},
        {VAProfileHEVCMain422_10, k422 | k422Deep, 8192, "HEVC Main 4:2:2 10"},
        {VAProfileHEVCMain444, k444, 8192, "HEVC Main 4:4:4"},
        {VAProfileHEVCMain444_10, k444 | k444Deep, 8192, "HEVC Main 4:4:4 10"},
    };
    const struct {
        uint32_t rtFormat;
        uint32_t fourcc;
    } defaults[] = {{k420, VA_FOURCC_NV12},     {k420Deep, VA_FOURCC_P010}, {k422, VA_FOURCC_YUY2},
                    {k422Deep, VA_FOURCC_Y210}, {k444, VA_FOURCC_444P},     {k444Deep, VA_FOURCC_Y410}};
    for (const VAEntrypoint entrypoint : {VAEntrypointEncSlice, VAEntrypointEncSliceLP}) {
        for (const auto& p : profiles) {
            const std::string what = p.name + std::string((entrypoint == VAEntrypointEncSliceLP) ? ", low latency" : "");
            bool offered = false;
            const VkVaProfileCaps caps = CapsOf(p.profile, entrypoint, probes, &offered);
            Check(offered && (caps.rtFormats == p.rtFormats), what + ": its RT formats");
            Check((caps.maxWidth == p.size) && (caps.maxHeight == p.size), what + ": its largest picture");
            for (const auto& d : defaults) {
                if (p.rtFormats & d.rtFormat) {
                    Check(caps.FourccOf(d.rtFormat) == d.fourcc,
                          what + ": the default layout of RT format " + std::to_string(d.rtFormat));
                }
            }
        }
    }

    // One format of two: the profile offers the format whose pictures the device takes.
    std::vector<VkVaEncodeProbe> only8;
    for (const VkVaEncodeProbe& probe : probes) {
        if (probe.profile.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR) {
            only8.push_back(probe);
        }
    }
    bool offered = false;
    Check((CapsOf(VkVaProfileH264High422, VAEntrypointEncSlice, only8, &offered).rtFormats == k422) && offered,
          "H.264 High 4:2:2 of a device without 10-bit encode");
    Check((CapsOf(VAProfileHEVCMain444_10, VAEntrypointEncSlice, only8, &offered).rtFormats == k444) && offered,
          "HEVC Main 4:4:4 10 of a device without 10-bit encode");
    CapsOf(VkVaProfileH264High10, VAEntrypointEncSlice, only8, &offered);
    Check(!offered, "no H.264 High 10 without 10-bit encode");

    // 4:2:0 alone: none of the 4:2:2 and 4:4:4 profiles.
    std::vector<VkVaEncodeProbe> only420;
    for (const VkVaEncodeProbe& probe : probes) {
        if (probe.profile.chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR) {
            only420.push_back(probe);
        }
    }
    for (const auto& p : profiles) {
        CapsOf(p.profile, VAEntrypointEncSlice, only420, &offered);
        Check(offered == ((p.rtFormats & k420Deep) != 0), std::string(p.name) + " of a device that encodes 4:2:0 only");
    }
}

// What a device is probed for: the Vulkan profiles of every configuration, each once.
void TestEncodeProfiles() {
    const auto of = [](VkVideoCodecOperationFlagsKHR codecs) { return VkVaEncodeProfiles(codecs); };
    const size_t h264 = of(VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR).size();
    const size_t h265 = of(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR).size();
    const size_t av1 = of(VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR).size();
    // Two tunings of: Baseline, Main, High, High 10, High 4:2:2 at two depths and High 4:4:4; Main, Main 10 and
    // the range extensions' 4:2:2 and 4:4:4 at two depths; AV1 Main at two depths.
    Check((h264 == 14) && (h265 == 12) && (av1 == 4),
          "the encode profiles of each codec: " + std::to_string(h264) + ", " + std::to_string(h265) + ", " + std::to_string(av1));
    const std::vector<VkVaEncodeProfile> all =
        of(VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR | VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
           VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR);
    Check(all.size() == h264 + h265 + av1, "the encode profiles of all codecs");
    for (size_t i = 0; i < all.size(); i++) {
        for (size_t j = i + 1; j < all.size(); j++) {
            Check(!(all[i] == all[j]), "each encode profile once");
        }
    }
    Check(of(VK_VIDEO_CODEC_OPERATION_NONE_KHR).empty(), "no encode profile without a codec");
}

// entropy_coding_mode_flag: as the device's Std syntax flags say, except 4:4:4 on NVIDIA's driver.
void TestH264Cabac() {
    VkVideoEncodeH264CapabilitiesKHR caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
    for (const VkVideoChromaSubsamplingFlagBitsKHR chroma :
         {VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR,
          VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR}) {
        const bool is444 = (chroma == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR);
        const std::string name = "CABAC at chroma subsampling " + std::to_string(chroma);
        caps.stdSyntaxFlags = VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_SET_BIT_KHR;
        Check(VkVaH264CodesCabac(VK_DRIVER_ID_NVIDIA_PROPRIETARY, caps, chroma) == !is444, name + ": NVIDIA");
        Check(VkVaH264CodesCabac(VK_DRIVER_ID_MESA_RADV, caps, chroma), name + ": RADV");
        Check(VkVaH264CodesCabac(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, caps, chroma), name + ": ANV");
        caps.stdSyntaxFlags = VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_UNSET_BIT_KHR;
        Check(!VkVaH264CodesCabac(VK_DRIVER_ID_NVIDIA_PROPRIETARY, caps, chroma), name + ": a device without it");
        Check(!VkVaH264CodesCabac(VK_DRIVER_ID_MESA_RADV, caps, chroma), name + ": another device without it");
    }
}

// A driver that answers for H.264 encode of 10-bit samples without checking them (Mesa ANV before 25.3.0) offers no
// High 10 encode; its 8-bit H.264 and its 10-bit H.265 stay, and every other driver's answer counts.
void TestUncheckedDepth() {
    const struct {
        VkDriverId driver;
        uint32_t version;
        bool high10;
        const char* name;
    } drivers[] = {
        {VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, VK_MAKE_VERSION(25, 2, 8), false, "ANV 25.2.8"},
        {VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, VK_MAKE_VERSION(25, 3, 0), true, "ANV 25.3.0"},
        {VK_DRIVER_ID_MESA_RADV, VK_MAKE_VERSION(25, 2, 8), true, "RADV 25.2.8"},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, 0, true, "NVIDIA"},
    };
    for (const auto& driver : drivers) {
        const auto offers = [&](VAProfile profile, VkVideoCodecOperationFlagBitsKHR codec, uint32_t stdProfile,
                                VkVideoComponentBitDepthFlagBitsKHR bitDepth) {
            VkVaEncodeProbe probe =
                VkVaRtx5080EncodeProbe(codec, stdProfile, bitDepth, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
            probe.driverID = driver.driver;
            probe.driverVersion = driver.version;
            bool offered = false;
            CapsOf(profile, VAEntrypointEncSlice, {probe}, &offered);
            return offered;
        };
        const std::string name = driver.name;
        Check(offers(VkVaProfileH264High10, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH_10,
                     VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) == driver.high10,
              name + ": H.264 High 10 encode");
        Check(offers(VAProfileH264High, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                     VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR),
              name + ": H.264 High encode");
        Check(offers(VAProfileHEVCMain10, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN_10,
                     VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR),
              name + ": H.265 Main 10 encode");
    }
}

void TestNarrowerDevices() {
    bool offered = true;

    // A device without AV1 encode (the RTX 3080 Ti): no AV1 configuration.
    std::vector<VkVaEncodeProbe> noAv1;
    for (const VkVaEncodeProbe& probe : VkVaRtx5080EncodeProbes()) {
        if (probe.profile.codecOperation != VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
            noAv1.push_back(probe);
        }
    }
    CapsOf(VAProfileAV1Profile0, VAEntrypointEncSlice, noAv1, &offered);
    Check(!offered, "no AV1 configuration without AV1 probes");

    // AV1 at 8 bits only: Profile 0 offers YUV420 alone.
    std::vector<VkVaEncodeProbe> av18 = {VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR,
                                                                STD_VIDEO_AV1_PROFILE_MAIN, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
                                                                VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR)};
    const VkVaProfileCaps av1 = CapsOf(VAProfileAV1Profile0, VAEntrypointEncSlice, av18, &offered);
    Check(offered && (av1.rtFormats == VA_RT_FORMAT_YUV420), "AV1 at 8 bits only");
    // The low-latency entry point needs probes of its own tuning.
    CapsOf(VAProfileAV1Profile0, VAEntrypointEncSliceLP, av18, &offered);
    Check(!offered, "no low-latency entry point from high-quality probes");

    // HEVC Main10 whose probe does not list P010 as an input format.
    VkVaEncodeProbe main10 =
        VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN_10,
                               VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
    main10.inputFormats = {VK_FORMAT_G8_B8R8_2PLANE_420_UNORM};
    CapsOf(VAProfileHEVCMain10, VAEntrypointEncSlice, {main10}, &offered);
    Check(!offered, "no HEVC Main10 without a 10-bit input format");

    // HEVC without B pictures (TU117): no list 1, previous pictures only.
    VkVaEncodeProbe noB =
        VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN,
                               VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
    noB.codec.h265.maxBPictureL0ReferenceCount = 0;
    noB.codec.h265.maxL1ReferenceCount = 0;
    const VkVaProfileCaps hevc = CapsOf(VAProfileHEVCMain, VAEntrypointEncSlice, {noB}, &offered);
    CheckValue(hevc, VAConfigAttribEncMaxRefFrames, 4u, "HEVC without B pictures: list 0 only");
    CheckValue(hevc, VAConfigAttribPredictionDirection, VA_PREDICTION_DIRECTION_PREVIOUS, "HEVC without B pictures: previous only");
    // A device whose B pictures have no list 0 cannot code them either.
    noB.codec.h265.maxL1ReferenceCount = 2;
    CheckValue(CapsOf(VAProfileHEVCMain, VAEntrypointEncSlice, {noB}, &offered), VAConfigAttribEncMaxRefFrames, 4u,
               "HEVC B pictures need a list 0");

    // HEVC probes without CTB sizes: the block sizes attribute is not reported.
    VkVaEncodeProbe noCtb =
        VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN,
                               VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
    noCtb.codec.h265.ctbSizes = 0;
    CheckValue(CapsOf(VAProfileHEVCMain, VAEntrypointEncSlice, {noCtb}, &offered), VAConfigAttribEncHEVCBlockSizes,
               VA_ATTRIB_NOT_SUPPORTED, "no block sizes attribute without CTB sizes");

    // AV1 without bidirectional compound prediction: single references, no backward list.
    VkVaEncodeProbe single = av18.front();
    single.codec.av1.maxBidirectionalCompoundReferenceCount = 0;
    CheckValue(CapsOf(VAProfileAV1Profile0, VAEntrypointEncSlice, {single}, &offered), VAConfigAttribEncMaxRefFrames, 7u,
               "AV1 without bidirectional compound prediction");

    // Maps where every probe codes one of the same texels in a linear R8_SINT, R16_SINT or R32_SINT image;
    // intra refresh where every probe refreshes per picture partition.
    VkVaEncodeProbe noMap =
        VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                               VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
    noMap.deltaMapFormat = VK_FORMAT_UNDEFINED;
    noMap.intraRefreshModes = 0;
    const VkVaProfileCaps plain = CapsOf(VAProfileH264High, VAEntrypointEncSlice, {noMap}, &offered);
    CheckValue(plain, VAConfigAttribEncROI, VA_ATTRIB_NOT_SUPPORTED, "no ROI without a map format");
    CheckValue(plain, VAConfigAttribEncPerBlockControl, VA_ATTRIB_NOT_SUPPORTED, "no per-block deltas without a map format");
    CheckValue(plain, VAConfigAttribEncIntraRefresh, VA_ATTRIB_NOT_SUPPORTED, "no intra refresh without the mode");
    // RADV lists R16_SINT or R32_SINT maps, 16x16 or 64x64 texels: ROI and per-block deltas as for R8_SINT.
    for (VkFormat wide : {VK_FORMAT_R16_SINT, VK_FORMAT_R32_SINT}) {
        VkVaEncodeProbe wideMap = noMap;
        wideMap.deltaMapFormat = wide;
        wideMap.deltaMapTexelSize = {64, 64};
        const VkVaProfileCaps wideCaps = CapsOf(VAProfileH264High, VAEntrypointEncSlice, {wideMap}, &offered);
        VAConfigAttribValEncROI wideRoi = {};
        wideRoi.value = wideCaps.AttributeOf(VAConfigAttribEncROI);
        Check((wideRoi.value != VA_ATTRIB_NOT_SUPPORTED) && wideRoi.bits.roi_rc_qp_delta_support,
              (wide == VK_FORMAT_R16_SINT) ? "ROI with R16_SINT maps" : "ROI with R32_SINT maps");
        VAConfigAttribValEncPerBlockControl widePerBlock = {};
        widePerBlock.value = wideCaps.AttributeOf(VAConfigAttribEncPerBlockControl);
        Check((widePerBlock.value != VA_ATTRIB_NOT_SUPPORTED) && (widePerBlock.bits.log2_delta_qp_block_size == 6) &&
                  (widePerBlock.bits.delta_qp_size_in_bytes == 1),
              "per-block deltas of 64x64 blocks with a wide map format");
    }
    noMap.deltaMapFormat = VK_FORMAT_R8_UINT;
    noMap.deltaMapTexelSize = {16, 16};
    CheckValue(CapsOf(VAProfileH264High, VAEntrypointEncSlice, {noMap}, &offered), VAConfigAttribEncROI, VA_ATTRIB_NOT_SUPPORTED,
               "no ROI for a map format the encode context does not write");
    noMap.deltaMapFormat = VK_FORMAT_R8_SINT;
    noMap.deltaMapTexelSize = {8, 8};
    CheckValue(CapsOf(VAProfileH264High, VAEntrypointEncSlice, {noMap}, &offered), VAConfigAttribEncROI, VA_ATTRIB_NOT_SUPPORTED,
               "no ROI for texels other than 16, 32 or 64 pixels");
    // RADV refreshes by blocks, rows of blocks or columns of blocks: rows give rolling refresh by rows.
    VkVaEncodeProbe blocks = noMap;
    blocks.deltaMapFormat = VK_FORMAT_UNDEFINED;
    blocks.intraRefreshModes = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_BASED_BIT_KHR |
                               VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_ROW_BASED_BIT_KHR |
                               VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_COLUMN_BASED_BIT_KHR;
    blocks.maxIntraRefreshCycleDuration = 256;
    blocks.maxIntraRefreshActiveReferences = 1;
    CheckValue(CapsOf(VAProfileH264High, VAEntrypointEncSlice, {blocks}, &offered), VAConfigAttribEncIntraRefresh,
               VA_ENC_INTRA_REFRESH_ROLLING_ROW | VA_ENC_INTRA_REFRESH_P_FRAME, "rolling refresh by rows of blocks");
    blocks.intraRefreshModes = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_BASED_BIT_KHR;
    CheckValue(CapsOf(VAProfileH264High, VAEntrypointEncSlice, {blocks}, &offered), VAConfigAttribEncIntraRefresh,
               VA_ATTRIB_NOT_SUPPORTED, "no rolling refresh from blocks alone");
    noMap.intraRefreshModes = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
    noMap.maxIntraRefreshCycleDuration = 1;
    CheckValue(CapsOf(VAProfileH264High, VAEntrypointEncSlice, {noMap}, &offered), VAConfigAttribEncIntraRefresh,
               VA_ATTRIB_NOT_SUPPORTED, "no intra refresh with cycles of one picture");

    // AV1 probes without maps: no segment feature, no segment block size.
    VkVaEncodeProbe noAv1Map = av18.front();
    noAv1Map.deltaMapFormat = VK_FORMAT_UNDEFINED;
    VAConfigAttribValEncAV1Ext1 plainExt1 = {};
    plainExt1.value =
        CapsOf(VAProfileAV1Profile0, VAEntrypointEncSlice, {noAv1Map}, &offered).AttributeOf(VAConfigAttribEncAV1Ext1);
    Check((plainExt1.bits.min_segid_block_size_accepted == 0) && (plainExt1.bits.segment_feature_support == 0),
          "AV1 without maps: no client segmentation");

    // Without any rate-control mode the attribute is not reported.
    VkVaEncodeProbe noRc = av18.front();
    noRc.encodeCapabilities.rateControlModes = 0;
    CheckValue(CapsOf(VAProfileAV1Profile0, VAEntrypointEncSlice, {noRc}, &offered), VAConfigAttribRateControl,
               VA_ATTRIB_NOT_SUPPORTED, "no rate-control attribute without a mode");

    // Two bit depths with different limits: the entry takes what both meet.
    std::vector<VkVaEncodeProbe> both = av18;
    both.push_back(VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR, STD_VIDEO_AV1_PROFILE_MAIN,
                                          VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR));
    both.back().capabilities.maxCodedExtent = {4096, 2304};
    both.back().encodeCapabilities.maxQualityLevels = 4;
    const VkVaProfileCaps merged = CapsOf(VAProfileAV1Profile0, VAEntrypointEncSlice, both, &offered);
    Check((merged.maxWidth == 4096) && (merged.maxHeight == 2304), "the smaller maximum size of two bit depths");
    CheckValue(merged, VAConfigAttribEncQualityRange, 4, "the fewer quality levels of two bit depths");
}

void TestProfiles() {
    VkVaEncodeProfile profile;
    Check(VkVaEncodeProfileOf(VAProfileH264High, VAEntrypointEncSlice, VA_RT_FORMAT_YUV420, &profile) &&
              (profile.codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) &&
              (profile.stdProfile == STD_VIDEO_H264_PROFILE_IDC_HIGH) &&
              (profile.tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR),
          "EncSlice is the high-quality tuning");
    Check(VkVaEncodeProfileOf(VAProfileH264ConstrainedBaseline, VAEntrypointEncSliceLP, VA_RT_FORMAT_YUV420, &profile) &&
              (profile.stdProfile == STD_VIDEO_H264_PROFILE_IDC_BASELINE) &&
              (profile.tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR),
          "EncSliceLP is the low-latency tuning");
    Check(VkVaEncodeProfileOf(VAProfileAV1Profile0, VAEntrypointEncSlice, VA_RT_FORMAT_YUV420_10, &profile) &&
              (profile.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR),
          "AV1 Profile 0 at 10 bits");
    Check(!VkVaEncodeProfileOf(VAProfileH264High, VAEntrypointVLD, VA_RT_FORMAT_YUV420, &profile),
          "decode is not an encode profile");
    Check(!VkVaEncodeProfileOf(VAProfileHEVCMain, VAEntrypointEncSlice, VA_RT_FORMAT_YUV420_10, &profile), "HEVC Main is 8-bit");
    Check(!VkVaEncodeProfileOf(VAProfileAV1Profile0, VAEntrypointEncSlice, VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10, &profile),
          "one RT format at a time");
    Check(!VkVaEncodeProfileOf(VAProfileVP9Profile0, VAEntrypointEncSlice, VA_RT_FORMAT_YUV420, &profile), "no VP9 encode");
    const struct {
        VAProfile profile;
        uint32_t rtFormat;
        uint32_t stdProfile;
        VkVideoChromaSubsamplingFlagBitsKHR chroma;
        VkVideoComponentBitDepthFlagBitsKHR bitDepth;
    } formats[] = {
        {VkVaProfileH264High10, VA_RT_FORMAT_YUV420_10, STD_VIDEO_H264_PROFILE_IDC_HIGH_10, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
         VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR},
        {VkVaProfileH264High422, VA_RT_FORMAT_YUV422, STD_VIDEO_H264_PROFILE_IDC_HIGH_422, VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR,
         VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR},
        {VkVaProfileH264High422, VA_RT_FORMAT_YUV422_10, STD_VIDEO_H264_PROFILE_IDC_HIGH_422,
         VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR},
        {VkVaProfileH264High444Predictive, VA_RT_FORMAT_YUV444, STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE,
         VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR},
        {VAProfileHEVCMain422_10, VA_RT_FORMAT_YUV422_10, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS,
         VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR},
        {VAProfileHEVCMain444, VA_RT_FORMAT_YUV444, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS,
         VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR},
        {VAProfileHEVCMain444_10, VA_RT_FORMAT_YUV444_10, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS,
         VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR},
    };
    for (const auto& f : formats) {
        Check(VkVaEncodeProfileOf(f.profile, VAEntrypointEncSlice, f.rtFormat, &profile) && (profile.stdProfile == f.stdProfile) &&
                  (profile.chromaSubsampling == f.chroma) && (profile.bitDepth == f.bitDepth),
              "the Vulkan profile of VA profile " + std::to_string(f.profile) + " at RT format " + std::to_string(f.rtFormat));
    }
    Check(!VkVaEncodeProfileOf(VkVaProfileH264High10, VAEntrypointEncSlice, VA_RT_FORMAT_YUV420, &profile),
          "H.264 High 10 is 10-bit");
    Check(!VkVaEncodeProfileOf(VAProfileHEVCMain444, VAEntrypointEncSlice, VA_RT_FORMAT_YUV444_10, &profile),
          "HEVC Main 4:4:4 is 8-bit");
    Check(!VkVaEncodeProfileOf(VAProfileHEVCMain444_12, VAEntrypointEncSlice, VA_RT_FORMAT_YUV444_12, &profile),
          "no 12-bit encode");
}

}  // namespace

// The H.265 transform depth bound: RADV's largest CTB and smallest transform block; none elsewhere.
void TestH265TransformDepth() {
    VkVideoEncodeH265CapabilitiesKHR caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    caps.ctbSizes = VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR;
    caps.transformBlockSizes =
        VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR |
        VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR;
    Check(VkVaH265MinTransformDepth(VK_DRIVER_ID_MESA_RADV, caps) == 4, "transform depth: RADV, CTB 64, 4x4 transforms: 4");
    Check(VkVaH265MinTransformDepth(VK_DRIVER_ID_NVIDIA_PROPRIETARY, caps) == 0, "transform depth: NVIDIA: no bound");
    Check(VkVaH265MinTransformDepth(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, caps) == 0, "transform depth: ANV: no bound");
    caps.ctbSizes = VK_VIDEO_ENCODE_H265_CTB_SIZE_16_BIT_KHR | VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR;
    caps.transformBlockSizes =
        VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR;
    Check(VkVaH265MinTransformDepth(VK_DRIVER_ID_MESA_RADV, caps) == 2, "transform depth: RADV, CTB 32, 8x8 transforms: 2");
    caps.ctbSizes = 0;
    Check(VkVaH265MinTransformDepth(VK_DRIVER_ID_MESA_RADV, caps) == 0, "transform depth: no CTB sizes: no bound");
}

// VAConfigAttribEncRateControlExt: none with one rate control layer (the recorded RTX 5080); with more, the
// fewer of the rate control layers and the codec's temporal layers, at most 4, with the per-layer flag.
void TestRateControlExt() {
    bool offered = true;
    for (const bool h265 : {false, true}) {
        VkVaEncodeProbe probe =
            h265 ? VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN,
                                          VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR)
                 : VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                                          VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
        const VAProfile profile = h265 ? VAProfileHEVCMain : VAProfileH264High;
        const std::string codec = h265 ? "H.265" : "H.264";
        const auto layersOf = [&](uint32_t rateControlLayers, uint32_t codecLayers) {
            VkVaEncodeProbe p = probe;
            p.encodeCapabilities.maxRateControlLayers = rateControlLayers;
            (h265 ? p.codec.h265.maxSubLayerCount : p.codec.h264.maxTemporalLayerCount) = codecLayers;
            return CapsOf(profile, VAEntrypointEncSlice, {p}, &offered).AttributeOf(VAConfigAttribEncRateControlExt);
        };
        Check(CapsOf(profile, VAEntrypointEncSlice, {probe}, &offered).AttributeOf(VAConfigAttribEncRateControlExt) ==
                  VA_ATTRIB_NOT_SUPPORTED,
              codec + " RateControlExt: none on the recorded RTX 5080");
        Check(layersOf(1, 4) == VA_ATTRIB_NOT_SUPPORTED, codec + " RateControlExt: none with one rate control layer");
        Check(layersOf(4, 4) == 0x103u, codec + " RateControlExt: RADV's four layers");
        Check(layersOf(4, 2) == 0x101u, codec + " RateControlExt: the codec's two layers");
        Check(layersOf(8, 8) == 0x103u, codec + " RateControlExt: at most four layers");
    }
}

// H.265 slice segments: the device's count, and one on Mesa ANV, which hangs the GPU on a picture of several; the
// H.264 slice count is the device's on every driver.
void TestH265SliceSegments() {
    VkVideoEncodeH265CapabilitiesKHR caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    caps.maxSliceSegmentCount = 16;
    Check(VkVaH265MaxSliceSegments(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, caps) == 1, "slice segments: ANV: one");
    Check(VkVaH265MaxSliceSegments(VK_DRIVER_ID_NVIDIA_PROPRIETARY, caps) == 16, "slice segments: NVIDIA: the device's");
    Check(VkVaH265MaxSliceSegments(VK_DRIVER_ID_MESA_RADV, caps) == 16, "slice segments: RADV: the device's");
    Check(VkVaH265MaxSliceSegments(VK_DRIVER_ID_MAX_ENUM, caps) == 16, "slice segments: no driver named: the device's");
    caps.maxSliceSegmentCount = 0;
    Check(VkVaH265MaxSliceSegments(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, caps) == 0, "slice segments: ANV: none stays none");

    bool offered = true;
    for (const VkDriverId driver : {VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV}) {
        const bool anv = (driver == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA);
        const std::string name = anv ? "ANV" : (driver == VK_DRIVER_ID_MESA_RADV) ? "RADV" : "NVIDIA";
        VkVaEncodeProbe hevc =
            VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN,
                                   VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
        VkVaEncodeProbe avc =
            VkVaRtx5080EncodeProbe(VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                                   VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR);
        hevc.driverID = driver;
        avc.driverID = driver;
        const VkVaProfileCaps hevcCaps = CapsOf(VAProfileHEVCMain, VAEntrypointEncSlice, {hevc}, &offered);
        const VkVaProfileCaps avcCaps = CapsOf(VAProfileH264High, VAEntrypointEncSlice, {avc}, &offered);
        CheckValue(hevcCaps, VAConfigAttribEncMaxSlices, anv ? 1 : 64, name + ": H.265 VAConfigAttribEncMaxSlices");
        CheckValue(hevcCaps, VAConfigAttribEncSliceStructure, VA_ENC_SLICE_STRUCTURE_ARBITRARY_ROWS,
                   name + ": H.265 slice structure");
        CheckValue(avcCaps, VAConfigAttribEncMaxSlices, 64, name + ": H.264 VAConfigAttribEncMaxSlices, the device's");
    }
    Check(offered, "slice segments: every probe offers its configuration");
}

int main() {
    TestH265SliceSegments();
    TestRateControlExt();
    TestH265TransformDepth();
    TestRtx5080();
    TestChromaFormats();
    TestEncodeProfiles();
    TestH264Cabac();
    TestUncheckedDepth();
    TestNarrowerDevices();
    TestProfiles();
    if (g_failures) {
        fprintf(stderr, "vkva-encode-caps-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-encode-caps-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
