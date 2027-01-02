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
 * VkVaH264Syntax.h: an H.264 encode client's packed SPS, PPS and slice headers, parsed into the
 * Vulkan Std structures and the syntax VA's parameter buffers do not carry.
 *
 * The parsers read the RBSP of a NAL unit after its one-byte header (VkVaEncodeBits.h). They parse
 * what the H.264 specification allows (7.3.2.1.1, 7.3.2.2, 7.3.3, Annex E) for progressive frames
 * and refuse, with the reason, what the driver cannot encode: scaling matrices, field pictures,
 * slice groups and the extended and multiview NAL units. The Std structures' pointer members are
 * null; the members beside them hold what they would point at.
 */

#ifndef VK_VA_H264_SYNTAX_H_
#define VK_VA_H264_SYNTAX_H_

#if VA_API_SUPPORT

#include <vk_video/vulkan_video_codec_h264std.h>
#include <vk_video/vulkan_video_codec_h264std_encode.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

// H.264 nal_unit_type values the translator handles (Table 7-1).
enum VkVaH264NalType : uint32_t {
    kVkVaH264NalSlice = 1,
    kVkVaH264NalIdr = 5,
    kVkVaH264NalSei = 6,
    kVkVaH264NalSps = 7,
    kVkVaH264NalPps = 8,
    kVkVaH264NalAud = 9,
    kVkVaH264NalEndOfSequence = 10,
    kVkVaH264NalEndOfStream = 11,
    kVkVaH264NalFiller = 12,
    kVkVaH264NalPrefix = 14,
};

struct VkVaH264Sps {
    StdVideoH264SequenceParameterSet std = {};
    StdVideoH264SequenceParameterSetVui vui = {};  // valid with std.flags.vui_parameters_present_flag
    StdVideoH264HrdParameters hrd = {};            // the NAL HRD, valid with vui.flags.nal_hrd_parameters_present_flag
    std::vector<int32_t> offsetForRefFrame;        // pic_order_cnt_type 1
    // VUI syntax the Std VUI does not carry.
    bool lowDelayHrd = false;
    bool picStructPresent = false;
    bool motionVectorsOverPicBoundaries = true;
    uint32_t maxBytesPerPicDenom = 2;
    uint32_t maxBitsPerMbDenom = 1;
    uint32_t log2MaxMvLengthHorizontal = 15;
    uint32_t log2MaxMvLengthVertical = 15;
    // A hash of what the SPS was read from, which the translator sets: equal sources, equal SPS.
    uint64_t sourceHash = 0;
};

struct VkVaH264Pps {
    StdVideoH264PictureParameterSet std = {};
    uint32_t numSliceGroupsMinus1 = 0;
    // A hash of what the PPS was read from, which the translator sets.
    uint64_t sourceHash = 0;
};

struct VkVaH264SliceHeader {
    // The picture's temporal layer: not slice header syntax, but the client's prefix NAL unit's temporal_id
    // or the layer structure's layer (VkVaTemporalLayers), which the translator sets.
    uint32_t temporalId = 0;
    uint32_t nalRefIdc = 0;
    uint32_t nalUnitType = 0;
    uint32_t firstMbInSlice = 0;
    uint32_t sliceType = 0;  // 0..9 as coded; the type is sliceType % 5
    uint32_t ppsId = 0;
    uint32_t frameNum = 0;
    uint32_t idrPicId = 0;
    uint32_t picOrderCntLsb = 0;
    int32_t deltaPicOrderCntBottom = 0;
    int32_t deltaPicOrderCnt[2] = {};
    bool directSpatialMvPred = false;
    bool numRefIdxActiveOverride = false;
    uint32_t numRefIdxActiveMinus1[2] = {};  // the active counts, the PPS defaults when not overridden
    bool modificationFlag[2] = {};
    std::vector<StdVideoEncodeH264RefListModEntry> modifications[2];  // without the closing idc 3
    bool weightTable = false;                                         // pred_weight_table() is present
    bool noOutputOfPriorPics = false;
    bool longTermReference = false;
    bool adaptiveMarking = false;
    std::vector<StdVideoEncodeH264RefPicMarkingEntry> marking;  // without the closing operation 0
    uint32_t cabacInitIdc = 0;
    int32_t sliceQpDelta = 0;
    uint32_t disableDeblockingFilterIdc = 0;
    int32_t sliceAlphaC0OffsetDiv2 = 0;
    int32_t sliceBetaOffsetDiv2 = 0;
    // The slice header's length in bits within the RBSP, for the trace.
    size_t bits = 0;

    bool IsIdr() const { return nalUnitType == kVkVaH264NalIdr; }
    // The slice type modulo 5: P 0, B 1, I 2, SP 3, SI 4.
    uint32_t Type() const { return sliceType % 5; }
};

// The parsers return false, with a reason in *error, for a unit they cannot read or a feature the
// driver does not encode. rbsp is the unit's payload after the NAL header byte.
bool VkVaParseH264Sps(const uint8_t* rbsp, size_t size, VkVaH264Sps* sps, std::string* error);
bool VkVaParseH264Pps(const uint8_t* rbsp, size_t size, VkVaH264Pps* pps, std::string* error);
bool VkVaParseH264SliceHeader(const uint8_t* rbsp, size_t size, uint32_t nalRefIdc, uint32_t nalUnitType, const VkVaH264Sps& sps,
                              const VkVaH264Pps& pps, VkVaH264SliceHeader* header, std::string* error);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_H264_SYNTAX_H_
