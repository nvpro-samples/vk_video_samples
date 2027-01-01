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
 * VkVaH265Syntax.h: an H.265 encode client's packed VPS, SPS, PPS and slice segment headers, parsed
 * into the Vulkan Std structures and the syntax VA's parameter buffers do not carry.
 *
 * The parsers read the RBSP of a NAL unit after its two-byte header (VkVaEncodeBits.h). They parse
 * what the H.265 specification allows for one layer (7.3.2.1 to 7.3.2.3, 7.3.3, 7.3.6, 7.3.7, Annex
 * E) and refuse, with the reason, what the driver cannot encode: scaling lists,
 * PCM, tiles, wavefront parallel processing, weighted prediction, long-term reference pictures in a
 * slice, extra slice header bits, the coding tools of the range extension (a range extension that
 * turns none on is read past) and the multilayer, 3D and screen content extensions. A
 * short-term reference picture set coded by inter prediction is derived into the pictures it lists
 * (7.4.8). The Std structures' pointer members are null; the members beside them hold what they
 * would point at.
 */

#ifndef VK_VA_H265_SYNTAX_H_
#define VK_VA_H265_SYNTAX_H_

#if VA_API_SUPPORT

#include <vk_video/vulkan_video_codec_h265std.h>
#include <vk_video/vulkan_video_codec_h265std_encode.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

// H.265 nal_unit_type values (Table 7-1).
enum VkVaH265NalType : uint32_t {
    kVkVaH265NalTrailN = 0,
    kVkVaH265NalTrailR = 1,
    kVkVaH265NalTsaN = 2,
    kVkVaH265NalTsaR = 3,
    kVkVaH265NalStsaN = 4,
    kVkVaH265NalStsaR = 5,
    kVkVaH265NalRadlN = 6,
    kVkVaH265NalRadlR = 7,
    kVkVaH265NalRaslN = 8,
    kVkVaH265NalRaslR = 9,
    kVkVaH265NalBlaWLp = 16,
    kVkVaH265NalBlaWRadl = 17,
    kVkVaH265NalBlaNLp = 18,
    kVkVaH265NalIdrWRadl = 19,
    kVkVaH265NalIdrNLp = 20,
    kVkVaH265NalCra = 21,
    kVkVaH265NalVps = 32,
    kVkVaH265NalSps = 33,
    kVkVaH265NalPps = 34,
    kVkVaH265NalAud = 35,
    kVkVaH265NalEndOfSequence = 36,
    kVkVaH265NalEndOfBitstream = 37,
    kVkVaH265NalFiller = 38,
    kVkVaH265NalPrefixSei = 39,
    kVkVaH265NalSuffixSei = 40,
};

// A VCL NAL unit type: a coded slice segment (0 to 31).
inline bool VkVaH265IsVcl(uint32_t type) { return type < 32; }
// An IRAP picture: BLA, IDR or CRA (16 to 23).
inline bool VkVaH265IsIrap(uint32_t type) { return (type >= kVkVaH265NalBlaWLp) && (type <= 23); }
inline bool VkVaH265IsIdr(uint32_t type) { return (type == kVkVaH265NalIdrWRadl) || (type == kVkVaH265NalIdrNLp); }
// A sub-layer non-reference picture (7.4.2.2): TRAIL_N, TSA_N, STSA_N, RADL_N, RASL_N, RSV_VCL_N10/12/14.
inline bool VkVaH265IsSubLayerNonReference(uint32_t type) { return (type <= 14) && ((type & 1u) == 0); }
inline bool VkVaH265IsRasl(uint32_t type) { return (type == kVkVaH265NalRaslN) || (type == kVkVaH265NalRaslR); }
inline bool VkVaH265IsRadl(uint32_t type) { return (type == kVkVaH265NalRadlN) || (type == kVkVaH265NalRadlR); }

// The Std profile, tier and level with the syntax around them the Std structure does not carry.
struct VkVaH265ProfileTierLevel {
    StdVideoH265ProfileTierLevel std = {};
    uint32_t profileSpace = 0;
    uint32_t compatibilityFlags = 0;  // general_profile_compatibility_flag[j] at bit 31 - j
    uint32_t levelIdc = 0;            // general_level_idc as coded: 30 times the level
};

struct VkVaH265Hrd {
    StdVideoH265HrdParameters std = {};
    std::vector<StdVideoH265SubLayerHrdParameters> nal;  // one per sub-layer, with nal_hrd_parameters_present_flag
    std::vector<StdVideoH265SubLayerHrdParameters> vcl;  // one per sub-layer, with vcl_hrd_parameters_present_flag
};

// A short-term reference picture set as coded, and the pictures it lists (7.4.8): DeltaPocS0 in
// decreasing order, DeltaPocS1 in increasing order.
struct VkVaH265Rps {
    StdVideoH265ShortTermRefPicSet coded = {};
    // The coded inter-prediction syntax: used_by_curr_pic_flag and use_delta_flag for each of the
    // reference set's pictures and the reference set's own picture.
    std::vector<bool> usedByCurrPicFlag;
    std::vector<bool> useDeltaFlag;
    uint32_t numNegative = 0;
    uint32_t numPositive = 0;
    int32_t deltaPocS0[STD_VIDEO_H265_MAX_DPB_SIZE] = {};
    int32_t deltaPocS1[STD_VIDEO_H265_MAX_DPB_SIZE] = {};
    bool usedS0[STD_VIDEO_H265_MAX_DPB_SIZE] = {};
    bool usedS1[STD_VIDEO_H265_MAX_DPB_SIZE] = {};

    uint32_t NumDeltaPocs() const { return numNegative + numPositive; }
    // NumPicTotalCurr's short-term part (7-55).
    uint32_t NumUsed() const;
    // The set in explicit form, the form the implementation codes.
    StdVideoH265ShortTermRefPicSet Explicit() const;
};

struct VkVaH265Vps {
    StdVideoH265VideoParameterSet std = {};
    VkVaH265ProfileTierLevel ptl;
    StdVideoH265DecPicBufMgr dpbMgr = {};
    bool baseLayerInternal = true;
    bool baseLayerAvailable = true;
    uint32_t maxLayersMinus1 = 0;
    uint32_t maxLayerId = 0;
    uint32_t numLayerSetsMinus1 = 0;
    uint32_t numHrdParameters = 0;
    std::vector<VkVaH265Hrd> hrd;
    uint64_t sourceHash = 0;
};

struct VkVaH265Sps {
    StdVideoH265SequenceParameterSet std = {};
    VkVaH265ProfileTierLevel ptl;
    StdVideoH265DecPicBufMgr dpbMgr = {};
    StdVideoH265SequenceParameterSetVui vui = {};  // valid with std.flags.vui_parameters_present_flag
    VkVaH265Hrd hrd;                               // valid with vui.flags.vui_hrd_parameters_present_flag
    std::vector<VkVaH265Rps> rps;                  // num_short_term_ref_pic_sets
    StdVideoH265LongTermRefPicsSps longTerm = {};
    uint32_t minSpatialSegmentationIdc = 0;
    uint64_t sourceHash = 0;

    uint32_t MaxPocLsb() const { return 1u << (std.log2_max_pic_order_cnt_lsb_minus4 + 4); }
    uint32_t CtbLog2() const {
        return std.log2_min_luma_coding_block_size_minus3 + 3 + std.log2_diff_max_min_luma_coding_block_size;
    }
    uint32_t PicSizeInCtbs() const;
};

struct VkVaH265Pps {
    StdVideoH265PictureParameterSet std = {};
    uint64_t sourceHash = 0;
};

struct VkVaH265SliceHeader {
    uint32_t nalUnitType = 0;
    uint32_t temporalId = 0;
    bool firstSliceSegmentInPic = false;
    bool noOutputOfPriorPics = false;
    uint32_t ppsId = 0;
    bool dependentSliceSegment = false;
    uint32_t sliceSegmentAddress = 0;
    uint32_t sliceType = STD_VIDEO_H265_SLICE_TYPE_I;  // B 0, P 1, I 2
    bool picOutput = true;
    uint32_t picOrderCntLsb = 0;
    bool shortTermRefPicSetSps = false;
    uint32_t shortTermRefPicSetIdx = 0;
    // The picture's short-term set: the slice header's own, or the SPS set it selects.
    VkVaH265Rps rps;
    // The bits of the slice header's own st_ref_pic_set(), 0 when it selects an SPS set.
    uint32_t rpsBits = 0;
    bool sliceTemporalMvpEnabled = false;
    bool saoLuma = false;
    bool saoChroma = false;
    bool numRefIdxActiveOverride = false;
    uint32_t numRefIdxActiveMinus1[2] = {};  // the active counts, the PPS defaults when not overridden
    bool modificationFlag[2] = {};
    std::vector<uint32_t> listEntry[2];
    bool mvdL1Zero = false;
    bool cabacInit = false;
    bool collocatedFromL0 = true;
    uint32_t collocatedRefIdx = 0;
    uint32_t fiveMinusMaxNumMergeCand = 0;
    int32_t sliceQpDelta = 0;
    int32_t sliceCbQpOffset = 0;
    int32_t sliceCrQpOffset = 0;
    bool deblockingFilterOverride = false;
    bool deblockingFilterDisabled = false;
    int32_t betaOffsetDiv2 = 0;
    int32_t tcOffsetDiv2 = 0;
    bool loopFilterAcrossSlices = false;
    // The slice segment header's length in bits within the RBSP, byte_alignment() included.
    size_t bits = 0;

    bool IsIdr() const { return VkVaH265IsIdr(nalUnitType); }
    bool IsIrap() const { return VkVaH265IsIrap(nalUnitType); }
    // NumPicTotalCurr (7-55), without long-term pictures, which the parser refuses.
    uint32_t NumPicTotalCurr() const { return rps.NumUsed(); }
};

// The parsers return false, with a reason in *error, for a unit they cannot read or a feature the
// driver does not encode. rbsp is the unit's payload after the two-byte NAL unit header.
bool VkVaParseH265Vps(const uint8_t* rbsp, size_t size, VkVaH265Vps* vps, std::string* error);
bool VkVaParseH265Sps(const uint8_t* rbsp, size_t size, VkVaH265Sps* sps, std::string* error);
bool VkVaParseH265Pps(const uint8_t* rbsp, size_t size, VkVaH265Pps* pps, std::string* error);
bool VkVaParseH265SliceHeader(const uint8_t* rbsp, size_t size, uint32_t nalUnitType, uint32_t temporalId, const VkVaH265Sps& sps,
                              const VkVaH265Pps& pps, VkVaH265SliceHeader* header, std::string* error);

// The Std level of a general_level_idc; false for a value Table A.8 does not list.
bool VkVaH265LevelOf(uint32_t levelIdc, StdVideoH265LevelIdc* level);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_H265_SYNTAX_H_
