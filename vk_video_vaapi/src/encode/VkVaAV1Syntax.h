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
 * VkVaAV1Syntax.h: an AV1 encode client's packed sequence header and frame header OBUs, parsed into
 * the Vulkan Std structures and the syntax VA's parameter buffers do not carry.
 *
 * The parsers read an OBU's payload, after its header and size field (VkVaPackedUnit::payloadOffset).
 * They parse what the AV1 specification allows (5.5, 5.9) for one operating point without
 * scalability, and refuse, with the reason, what the driver does not encode: the reduced still-picture
 * header, the decoder model, frame ids, more than one operating point, superres, intra block copy,
 * quantizer matrices, coded lossless frames, global motion, film grain, short reference signaling and
 * switch frames. A frame header depends on the reference frames' state (RefValid, RefFrameType,
 * RefOrderHint and the sizes, 7.20), which the caller keeps.
 */

#ifndef VK_VA_AV1_SYNTAX_H_
#define VK_VA_AV1_SYNTAX_H_

#if VA_API_SUPPORT

#include <vk_video/vulkan_video_codec_av1std.h>
#include <vk_video/vulkan_video_codec_av1std_encode.h>

#include <cstdint>
#include <string>
#include <vector>

#include "VkVaEncodeInput.h"

namespace vk {
namespace video {
namespace vaapi {

// AV1 obu_type values (6.2.2).
enum VkVaAV1ObuType : uint32_t {
    kVkVaAV1ObuSequenceHeader = 1,
    kVkVaAV1ObuTemporalDelimiter = 2,
    kVkVaAV1ObuFrameHeader = 3,
    kVkVaAV1ObuTileGroup = 4,
    kVkVaAV1ObuMetadata = 5,
    kVkVaAV1ObuFrame = 6,
    kVkVaAV1ObuRedundantFrameHeader = 7,
    kVkVaAV1ObuTileList = 8,
    kVkVaAV1ObuPadding = 15,
};

struct VkVaAV1SequenceHeader {
    StdVideoAV1SequenceHeader std = {};
    StdVideoAV1ColorConfig color = {};
    StdVideoAV1TimingInfo timing = {};  // valid with std.flags.timing_info_present_flag
    StdVideoEncodeAV1OperatingPointInfo operatingPoint = {};
    uint32_t operatingPointsCntMinus1 = 0;
    uint32_t orderHintBits = 0;  // OrderHintBits: 0 without order hints
    uint32_t numPlanes = 3;
    uint64_t sourceHash = 0;
};

// What a frame header's syntax reads of a reference frame (7.20).
struct VkVaAV1RefFrame {
    bool valid = false;
    uint32_t frameType = STD_VIDEO_AV1_FRAME_TYPE_KEY;
    uint32_t orderHint = 0;
    uint32_t upscaledWidth = 0;
    uint32_t frameWidth = 0;
    uint32_t frameHeight = 0;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
};

struct VkVaAV1FrameHeader {
    bool showExistingFrame = false;
    uint32_t frameToShowMapIdx = 0;
    uint32_t frameType = STD_VIDEO_AV1_FRAME_TYPE_KEY;
    bool showFrame = true;
    bool showableFrame = false;
    bool errorResilientMode = false;
    bool disableCdfUpdate = false;
    bool allowScreenContentTools = false;
    bool forceIntegerMv = false;
    bool frameSizeOverride = false;
    uint32_t orderHint = 0;
    uint32_t primaryRefFrame = STD_VIDEO_AV1_PRIMARY_REF_NONE;
    uint32_t refreshFrameFlags = 0;
    uint32_t refOrderHint[STD_VIDEO_AV1_NUM_REF_FRAMES] = {};  // coded with error_resilient_mode
    bool refOrderHintCoded = false;
    uint32_t frameWidth = 0;  // FrameWidth, UpscaledWidth without superres
    uint32_t frameHeight = 0;
    bool renderAndFrameSizeDifferent = false;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    bool foundRef = false;  // frame_size_with_refs() took a reference's size
    uint32_t foundRefIndex = 0;
    int32_t refFrameIdx[STD_VIDEO_AV1_REFS_PER_FRAME] = {};
    bool allowHighPrecisionMv = false;
    bool isFilterSwitchable = false;
    uint32_t interpolationFilter = STD_VIDEO_AV1_INTERPOLATION_FILTER_EIGHTTAP;
    bool isMotionModeSwitchable = false;
    bool useRefFrameMvs = false;
    bool disableFrameEndUpdateCdf = true;
    StdVideoAV1TileInfo tileInfo = {};
    uint32_t tileColsLog2 = 0;
    uint32_t tileRowsLog2 = 0;
    std::vector<uint16_t> miColStarts;
    std::vector<uint16_t> miRowStarts;
    std::vector<uint16_t> widthInSbsMinus1;
    std::vector<uint16_t> heightInSbsMinus1;
    StdVideoAV1Quantization quantization = {};
    bool segmentationEnabled = false;
    bool segmentationUpdateMap = false;
    bool segmentationTemporalUpdate = false;
    bool segmentationUpdateData = false;
    StdVideoAV1Segmentation segmentation = {};
    bool deltaQPresent = false;
    uint32_t deltaQRes = 0;
    bool deltaLfPresent = false;
    uint32_t deltaLfRes = 0;
    bool deltaLfMulti = false;
    StdVideoAV1LoopFilter loopFilter = {};
    StdVideoAV1CDEF cdef = {};  // the secondary strengths as coded (0 to 3)
    StdVideoAV1LoopRestoration loopRestoration = {};
    bool usesLr = false;
    bool usesChromaLr = false;
    uint32_t lrUnitShift = 0;
    uint32_t lrUvShift = 0;
    uint32_t txMode = STD_VIDEO_AV1_TX_MODE_SELECT;
    bool referenceSelect = false;
    bool skipModePresent = false;
    bool allowWarpedMotion = false;
    bool reducedTxSet = false;
    // The header's length in bits within the payload, trailing bits excluded.
    size_t bits = 0;

    bool IsIntra() const {
        return (frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) || (frameType == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY);
    }
};

// get_relative_dist (7.12.2).
int32_t VkVaAV1RelativeDistance(const VkVaAV1SequenceHeader& sequence, uint32_t a, uint32_t b);

// The parsers return false, with a reason in *error, for an OBU they cannot read or a feature the
// driver does not encode. payload is the OBU's payload.
bool VkVaParseAV1SequenceHeader(const uint8_t* payload, size_t size, VkVaAV1SequenceHeader* sequence, std::string* error);
// refs: the eight reference frames before the frame. A shown key frame's header reads none of them.
bool VkVaParseAV1FrameHeader(const uint8_t* payload, size_t size, const VkVaAV1SequenceHeader& sequence,
                             const VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES], VkVaAV1FrameHeader* header,
                             std::string* error);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_AV1_SYNTAX_H_
