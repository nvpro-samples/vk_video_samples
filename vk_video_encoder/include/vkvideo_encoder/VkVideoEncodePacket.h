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
 * VkVideoEncodePacket.h: the input of one picture encode.
 *
 * A producer that chooses its own references, such as a VA-API translator, builds one EncodePacket
 * per picture. The packet holds the Vulkan data of the picture: its input surface and the key of its
 * reconstructed picture, its parameter sets, its codec picture information, the reference state and the
 * reference lists, the rate-control request, the quantization deltas and intra refresh, and the units of
 * the coded picture that surround the implementation's output. It holds no DPB slot and no Vulkan
 * handle: the encode context maps the reference state to slots and binds the images.
 *
 * The reference state lists every picture that is still a reference before the picture is coded,
 * as a decoder's DPB holds them, not only the references the picture uses. A picture the state stops
 * listing loses its slot. The lists name references by their index in the state.
 *
 * Pointer members of the Std structures are null in the packet. The members beside them hold what
 * they point at; the encode context sets the pointers in its own copies.
 */

#ifndef VK_VIDEO_ENCODE_PACKET_H_
#define VK_VIDEO_ENCODE_PACKET_H_

#include <vk_video/vulkan_video_codec_av1std.h>
#include <vk_video/vulkan_video_codec_av1std_encode.h>
#include <vk_video/vulkan_video_codec_h264std.h>
#include <vk_video/vulkan_video_codec_h264std_encode.h>
#include <vk_video/vulkan_video_codec_h265std.h>
#include <vk_video/vulkan_video_codec_h265std_encode.h>
#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace vk {
namespace video {
namespace enc {

// An input surface: a 32-bit id the size of a VASurfaceID.
using SurfaceId = uint32_t;
constexpr SurfaceId NoSurface = 0xFFFFFFFFu;
// A reconstructed picture: a 32-bit key the producer gives each picture it encodes, never reused in a
// context, so that a picture keeps its key, and its DPB slot, as long as it is a reference.
using PictureKey = uint32_t;
constexpr PictureKey NoPicture = 0xFFFFFFFFu;
// The pictures a reference state lists: the H.264 and H.265 DPB's 16.
constexpr uint32_t MaxReferenceEntries = 16;
// A list position that names no reference.
constexpr uint8_t NoEntry = 0xFF;

// The sequence a context encodes: what a change of recreates the session for.
struct EncodeFormat {
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    // StdVideoH264ProfileIdc, StdVideoH265ProfileIdc or StdVideoAV1Profile.
    uint32_t stdProfile = 0;
    VkVideoChromaSubsamplingFlagBitsKHR chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    VkVideoComponentBitDepthFlagBitsKHR bitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    VkVideoEncodeTuningModeKHR tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR;
    // The coded size of the sequence's pictures.
    VkExtent2D codedExtent = {};
    // The DPB slots the sequence needs: the references it keeps and the picture being coded.
    uint32_t dpbSlotCount = 0;
    // The most references one picture of the sequence uses.
    uint32_t maxActiveReferences = 0;

    bool operator==(const EncodeFormat& other) const {
        return (codec == other.codec) && (stdProfile == other.stdProfile) && (chromaSubsampling == other.chromaSubsampling) &&
               (bitDepth == other.bitDepth) && (tuningMode == other.tuningMode) && (codedExtent.width == other.codedExtent.width) &&
               (codedExtent.height == other.codedExtent.height) && (dpbSlotCount == other.dpbSlotCount) &&
               (maxActiveReferences == other.maxActiveReferences);
    }
    bool operator!=(const EncodeFormat& other) const { return !(*this == other); }
};

// H.264 parameter sets. The VUI and HRD are valid when the SPS flags say they are present.
struct EncodeParameterSetsH264 {
    StdVideoH264SequenceParameterSet sps = {};
    StdVideoH264SequenceParameterSetVui vui = {};
    StdVideoH264HrdParameters hrd = {};
    std::vector<int32_t> offsetForRefFrame;
    StdVideoH264PictureParameterSet pps = {};
};

// H.265 HRD parameters with their sub-layer parameters, one per sub-layer for each present kind.
struct EncodeHrdH265 {
    StdVideoH265HrdParameters hrd = {};
    std::vector<StdVideoH265SubLayerHrdParameters> nal;
    std::vector<StdVideoH265SubLayerHrdParameters> vcl;
};

// H.265 parameter sets. The short-term reference picture sets of the SPS are in explicit form: a set
// coded by inter prediction is given with the pictures it derives. The HRD parameters are valid when
// the flags that make them present are set.
struct EncodeParameterSetsH265 {
    StdVideoH265VideoParameterSet vps = {};
    StdVideoH265ProfileTierLevel vpsProfileTierLevel = {};
    StdVideoH265DecPicBufMgr vpsDecPicBufMgr = {};
    // The VPS's first HRD parameters, when it codes any.
    bool vpsHasHrd = false;
    EncodeHrdH265 vpsHrd;
    StdVideoH265SequenceParameterSet sps = {};
    StdVideoH265ProfileTierLevel spsProfileTierLevel = {};
    StdVideoH265DecPicBufMgr spsDecPicBufMgr = {};
    StdVideoH265SequenceParameterSetVui vui = {};
    EncodeHrdH265 vuiHrd;
    std::vector<StdVideoH265ShortTermRefPicSet> shortTermRefPicSets;
    StdVideoH265LongTermRefPicsSps longTermRefPicsSps = {};
    StdVideoH265PictureParameterSet pps = {};
};

// The AV1 sequence header with its color configuration, timing information and operating point.
struct EncodeParameterSetsAV1 {
    StdVideoAV1SequenceHeader sequenceHeader = {};
    StdVideoAV1ColorConfig colorConfig = {};
    StdVideoAV1TimingInfo timingInfo = {};  // valid with sequenceHeader.flags.timing_info_present_flag
    StdVideoEncodeAV1OperatingPointInfo operatingPoint = {};
};

// The parameter sets a packet's picture uses. They do not change once built: a producer that changes
// one builds a new object, with a new identity.
struct EncodeParameterSets {
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    // Equal for equal contents: a context that keeps session parameters keyed by it reuses them.
    uint64_t identity = 0;
    EncodeParameterSetsH264 h264;
    EncodeParameterSetsH265 h265;
    EncodeParameterSetsAV1 av1;
};

// One picture of the reference state, with the reference information of its own encode.
struct EncodeReference {
    PictureKey picture = NoPicture;
    union {
        StdVideoEncodeH264ReferenceInfo h264;
        StdVideoEncodeH265ReferenceInfo h265;
        StdVideoEncodeAV1ReferenceInfo av1;
    } info = {};
};

// The H.264 picture: its picture information, reference lists, marking and slices.
struct EncodePictureH264 {
    StdVideoEncodeH264PictureInfo info = {};
    // RefPicList0 and RefPicList1 hold indices into the packet's reference state, NoEntry past the
    // active counts: the final lists, after list modification.
    StdVideoEncodeH264ReferenceListsInfo lists = {};
    // The operations of ref_pic_list_modification() and dec_ref_pic_marking(), without the operation
    // that ends each list (modification_of_pic_nums_idc 3, memory_management_control_operation 0):
    // the encode context adds it.
    std::vector<StdVideoEncodeH264RefListModEntry> modifications[2];
    std::vector<StdVideoEncodeH264RefPicMarkingEntry> marking;
    std::vector<StdVideoEncodeH264SliceHeader> slices;
    // The constant QP of each slice without rate control; 0 with it.
    std::vector<int32_t> constantQp;
    // What the picture's DPB slot records about it.
    StdVideoEncodeH264ReferenceInfo setup = {};
};

// The H.265 picture: its picture information, reference lists, reference picture set and slice
// segments.
struct EncodePictureH265 {
    StdVideoEncodeH265PictureInfo info = {};
    // RefPicList0 and RefPicList1 hold indices into the packet's reference state, NoEntry past the
    // active counts: the final lists, after list modification. list_entry_l0 and list_entry_l1 are
    // as the client coded them.
    StdVideoEncodeH265ReferenceListsInfo lists = {};
    // The short-term reference picture set of a picture other than an IDR picture, in explicit
    // form: the one its slice headers code (short_term_ref_pic_set_sps_flag 0), or the SPS's set
    // they select (short_term_ref_pic_set_sps_flag 1).
    StdVideoH265ShortTermRefPicSet shortTermRefPicSet = {};
    StdVideoEncodeH265LongTermRefPics longTermRefPics = {};
    std::vector<StdVideoEncodeH265SliceSegmentHeader> slices;
    // The constant QP of each slice segment without rate control; 0 with it.
    std::vector<int32_t> constantQp;
    // What the picture's DPB slot records about it.
    StdVideoEncodeH265ReferenceInfo setup = {};
    // The nal_unit_type the producer chose (TRAIL, TSA, STSA, RADL, RASL, CRA, IDR), which the codec
    // picture information does not carry. The encode context writes RADL and RASL into the coded
    // picture's NAL unit headers.
    uint8_t nalUnitType = 0;
};

// The AV1 frame: its picture information and what it points at, the reference names and the tile
// groups. The reference state lists each picture the eight reference frames hold once.
struct EncodePictureAV1 {
    StdVideoEncodeAV1PictureInfo info = {};
    // The frame's coded size, at most the format's.
    VkExtent2D frameExtent = {};
    StdVideoAV1TileInfo tileInfo = {};
    // MiColStarts and MiRowStarts with their closing entries, and the tile sizes in superblocks.
    std::vector<uint16_t> miColStarts;
    std::vector<uint16_t> miRowStarts;
    std::vector<uint16_t> widthInSbsMinus1;
    std::vector<uint16_t> heightInSbsMinus1;
    StdVideoAV1Quantization quantization = {};
    StdVideoAV1Segmentation segmentation = {};
    StdVideoAV1LoopFilter loopFilter = {};
    StdVideoAV1CDEF cdef = {};
    StdVideoAV1LoopRestoration loopRestoration = {};
    StdVideoAV1GlobalMotion globalMotion = {};
    // The reference-state entry each of the eight reference frames holds, NoEntry for an empty one.
    uint8_t referenceFrames[STD_VIDEO_AV1_NUM_REF_FRAMES] = {};
    // The entry each reference name LAST to ALTREF predicts from, NoEntry for a name the frame does not
    // predict from.
    uint8_t referenceNames[STD_VIDEO_AV1_REFS_PER_FRAME] = {};
    VkVideoEncodeAV1PredictionModeKHR predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR;
    VkVideoEncodeAV1RateControlGroupKHR rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR;
    // The first and last tile of each tile group.
    std::vector<std::pair<uint32_t, uint32_t>> tileGroups;
    // The quantizer index without rate control; 0 with it.
    uint32_t constantQIndex = 0;
    // What the frame's DPB slot records about it.
    StdVideoEncodeAV1ReferenceInfo setup = {};
};

// The rate control the picture's encode runs under. control names a vkCmdControlVideoCodingKHR the
// encode issues first: 0 for none, else reset and rate control and quality level, or rate control
// and quality level, always together.
struct EncodeRateControl {
    VkVideoCodingControlFlagsKHR control = 0;
    VkVideoEncodeRateControlModeFlagBitsKHR mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    uint64_t averageBitrate = 0;
    uint64_t maxBitrate = 0;
    uint32_t frameRateNumerator = 0;
    uint32_t frameRateDenominator = 0;
    uint32_t virtualBufferSizeInMs = 0;
    uint32_t initialVirtualBufferSizeInMs = 0;
    uint32_t qualityLevel = 0;
    // The GOP hints of the codec rate-control structures.
    uint32_t gopFrameCount = 0;
    uint32_t idrPeriod = 0;
    uint32_t consecutiveBFrameCount = 0;
    // The QP bounds of every picture type, when the producer states them.
    bool useMinQp = false;
    bool useMaxQp = false;
    int32_t minQp = 0;
    int32_t maxQp = 0;
    // The largest coded picture of every type in bytes, which the implementation's rate control keeps
    // pictures under (useMaxFrameSize); 0 for no bound.
    uint32_t maxFrameSize = 0;
    // CBR: filler after each picture too small to keep the coded picture buffer from overflowing
    // (VkVideoEncodeFiller.h). Not part of the implementation's rate control state.
    bool fillerData = false;
    // CBR and VBR per temporal layer (H.264 temporal_id, H.265 TemporalId): two or more Vulkan rate
    // control layers, each applied to the pictures of its layer only, with the QP and frame size
    // bounds above. None for one layer, which the fields above describe.
    struct Layer {
        uint64_t averageBitrate = 0;
        uint64_t maxBitrate = 0;
        uint32_t frameRateNumerator = 0;
        uint32_t frameRateDenominator = 0;
    };
    std::vector<Layer> layers;
    // The layers follow the codec's dyadic temporal layer pattern.
    bool dyadicLayers = false;
    // The coded sequence's temporal layers, which the H.264 temporalLayerCount or H.265 subLayerCount
    // states as the layers the application intends to use, under every mode: with a constant QP too, an
    // implementation learns the layers whose pictures take the QP (RADV sets its per-layer QP state for
    // that many layers). 1 for none.
    uint32_t temporalLayers = 1;
};

// A region of a picture whose blocks take a quantization delta (H.264 and H.265 QP, AV1 quantizer index).
struct EncodeDeltaRegion {
    VkRect2D rect = {};  // in pixels
    int32_t delta = 0;
};

// The quantization deltas of a picture, which the encode context writes into a quantization delta map at
// the device's texel size: a delta per block of blockSize pixels over the picture, row by row, and regions
// over the blocks. A texel takes the mean delta of the blocks it covers, plus that of the first region
// that overlaps it, within the device's range (VkVideoEncodeDeltaMap.h). No block and no region: the
// picture is coded without a map.
struct EncodeDeltaMap {
    VkExtent2D blockSize = {};
    VkExtent2D blocks = {};
    std::vector<int8_t> blockDeltas;  // blocks.width * blocks.height, or none
    std::vector<EncodeDeltaRegion> regions;

    bool Empty() const { return blockDeltas.empty() && regions.empty(); }
};

// Intra refresh, per picture partition: the picture is the index-th of a cycle of cycleDuration pictures,
// and its index-th partition (H.264 slice, H.265 slice segment) is coded intra. cycleDuration 0: no
// refresh.
struct EncodeIntraRefresh {
    uint32_t cycleDuration = 0;
    uint32_t index = 0;
};

// A unit of the coded picture beside the implementation's output: bytes as they go into the stream,
// or the place of the implementation's parameter sets (vkGetEncodedVideoSessionParametersKHR).
struct EncodeUnit {
    enum class Kind : uint8_t { Bytes, ParameterSets };
    Kind kind = Kind::Bytes;
    std::vector<uint8_t> bytes;
    // Kind::ParameterSets: which sets, as the codec's session-parameters get structure names them. An
    // AV1 unit of this kind is the sequence header OBU.
    bool writeSps = false;
    bool writePps = false;
    bool writeVps = false;
};

struct EncodePacket {
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    SurfaceId input = NoSurface;
    // The reconstructed picture's key: later packets name the picture by it.
    PictureKey setup = NoPicture;
    EncodeFormat format;
    std::shared_ptr<const EncodeParameterSets> parameterSets;
    uint32_t referenceCount = 0;
    EncodeReference references[MaxReferenceEntries];
    EncodePictureH264 h264;
    EncodePictureH265 h265;
    EncodePictureAV1 av1;
    EncodeRateControl rateControl;
    EncodeDeltaMap deltaMap;
    EncodeIntraRefresh intraRefresh;
    // The units before and after the implementation's output, in stream order.
    std::vector<EncodeUnit> prefix;
    std::vector<EncodeUnit> suffix;
    // The most bytes the producer takes for the coded picture (a VA coded buffer's size): filler stops
    // there. 0: no bound.
    uint64_t maxBytes = 0;
};

}  // namespace enc
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_ENCODE_PACKET_H_
