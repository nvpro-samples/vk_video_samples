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
 * VkVideoEncodeContext.cpp: the encode context of VkVideoEncodeContext.h on a VulkanDeviceContext.
 *
 * One picture is one command buffer on the encode queue:
 *   the reset of the picture's feedback query;
 *   one barrier: the DPB writes of earlier encodes before this encode's DPB accesses, the input to
 *   the layout the encode reads it in (VIDEO_ENCODE_SRC, or GENERAL with unified image layouts), the
 *   setup slot's image from UNDEFINED to VIDEO_ENCODE_DPB, and the picture's
 *   quantization delta map image to VIDEO_ENCODE_QUANTIZATION_MAP;
 *   vkCmdBeginVideoCodingKHR with the active references, the setup picture (slot -1) and the
 *   session's rate control before the picture;
 *   vkCmdControlVideoCodingKHR when the packet asks for one, and with a reset on a new session;
 *   the encode inside the feedback query;
 *   vkCmdEndVideoCodingKHR, and a barrier that makes the bitstream visible to the host and moves the
 *   map image to GENERAL.
 * The command buffer with its fence and query, and the bitstream buffer, belong to the picture until
 * its feedback is read. At most kPicturesInFlight pictures hold them: a submit beyond that completes
 * the oldest picture in flight, whose output then waits on the host for GetFeedback.
 *
 * Each DPB slot has its own picture: an image, or a layer of the DPB image array when the device
 * keeps all reference pictures in one image. The slot mapper chooses the slots, so a picture keeps
 * its slot and its image while the packets' reference states list it.
 *
 * The session takes quantization delta maps when the device offers them with a linear map format, and
 * every parameters object is created compatible with them. A picture with a map takes a map image of
 * the context's pool, one per picture in flight, until it completes. The host writes the image: it is
 * PREINITIALIZED until its first encode, which moves it to VIDEO_ENCODE_QUANTIZATION_MAP, and GENERAL
 * after each encode, the layouts in which the host may write a linear image.
 *
 * Sessions take per-picture-partition intra refresh when the device offers it: H.264 slices, H.265 slice
 * segments, AV1 tiles (which the implementation lays out). A picture with intra refresh names, for each
 * reference coded at the previous index of the same cycle,
 * the reference's dirty regions: the cycle duration less the picture's index (VUID 10843), which
 * limits its prediction to the regions the cycle has refreshed. Other references carry no dirty
 * regions, and predict from the whole picture.
 *
 * The rate-control state the context tracks is the one its control commands set: the begin-coding
 * information of each picture states it, as the session has it before the picture's control command,
 * and the session parameters of a picture are those of the quality level the session has after it.
 */

#include "vkvideo_encoder/VkVideoEncodeContext.h"
#include "vkvideo_encoder/VkVideoEncodeDeltaMap.h"
#include "vkvideo_encoder/VkVideoEncodeFiller.h"
#include "vkvideo_encoder/VkVideoEncodePictureSize.h"
#include "vkvideo_encoder/VkVideoEncodeRangeExtensions.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "VkCodecUtils/VulkanBistreamBufferImpl.h"
#include "VkCodecUtils/VulkanCommandBufferPool.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkCodecUtils/VulkanVideoImagePool.h"
#include "VkCodecUtils/VulkanVideoSession.h"
#include "VkVideoCore/VkVideoCoreProfile.h"
#include "vkvideo_dpb/vvs_dpb_map.h"

namespace vk {
namespace video {
namespace enc {
namespace {

// Pictures whose command buffer, query and bitstream buffer are in use.
constexpr uint32_t kPicturesInFlight = 8;
// Session parameters objects a context keeps: past this, it completes its pictures and keeps only
// the object it needs.
constexpr size_t kMaxParameterObjects = 16;
// The most slots a session has: the slot mapper's.
constexpr uint32_t kMaxSlots = VVS_DPB_MAX_SLOTS;

uint32_t AlignUp(uint32_t value, uint32_t alignment) {
    return (alignment > 1) ? (((value + alignment - 1) / alignment) * alignment) : value;
}

VkDeviceSize AlignUp(VkDeviceSize value, VkDeviceSize alignment) {
    return (alignment > 1) ? (((value + alignment - 1) / alignment) * alignment) : value;
}

// The input format of a VA surface of the format: two planes, 8 bits or 10 bits in the high bits of 16.
VkFormat SurfaceFormatOf(const EncodeFormat& format) {
    const bool tenBit = (format.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR);
    if (!tenBit && (format.bitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR)) {
        return VK_FORMAT_UNDEFINED;
    }
    switch (format.chromaSubsampling) {
        case VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR:
            return tenBit ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        case VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR:
            return tenBit ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_422_UNORM;
        case VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR:
            return tenBit ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_444_UNORM;
        default:
            return VK_FORMAT_UNDEFINED;
    }
}

// A width or height less offset units of unit samples at its end.
uint32_t Cropped(uint32_t size, uint32_t unit, uint32_t offset) {
    return size - static_cast<uint32_t>(std::min<uint64_t>(size, static_cast<uint64_t>(unit) * offset));
}

// The size of a picture's image data: the coded size less the right and bottom cropping (H.264
// 7.4.2.1.1, H.265 7.4.3.2.1), the frame size for AV1.
VkExtent2D PictureExtentOf(const EncodePacket& p) {
    if (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        const StdVideoH264SequenceParameterSet& sps = p.parameterSets->h264.sps;
        const uint32_t frameMbsOnly = sps.flags.frame_mbs_only_flag ? 1 : 0;
        uint32_t width = (sps.pic_width_in_mbs_minus1 + 1u) * 16u;
        uint32_t height = (sps.pic_height_in_map_units_minus1 + 1u) * 16u * (2u - frameMbsOnly);
        if (sps.flags.frame_cropping_flag) {
            const uint32_t chromaFormat = static_cast<uint32_t>(sps.chroma_format_idc);
            const bool chroma = (chromaFormat != 0) && !sps.flags.separate_colour_plane_flag;
            const uint32_t subWidth = (chroma && (chromaFormat != 3)) ? 2u : 1u;
            const uint32_t subHeight = (chroma && (chromaFormat == 1)) ? 2u : 1u;
            const uint32_t cropX = subWidth;
            const uint32_t cropY = subHeight * (2u - frameMbsOnly);
            width = Cropped(width, cropX, sps.frame_crop_right_offset);
            height = Cropped(height, cropY, sps.frame_crop_bottom_offset);
        }
        return {width, height};
    }
    if (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        const StdVideoH265SequenceParameterSet& sps = p.parameterSets->h265.sps;
        uint32_t width = sps.pic_width_in_luma_samples;
        uint32_t height = sps.pic_height_in_luma_samples;
        if (sps.flags.conformance_window_flag) {
            const uint32_t chromaFormat = static_cast<uint32_t>(sps.chroma_format_idc);
            const bool chroma = (chromaFormat != 0) && !sps.flags.separate_colour_plane_flag;
            const uint32_t subWidth = (chroma && (chromaFormat != 3)) ? 2u : 1u;
            const uint32_t subHeight = (chroma && (chromaFormat == 1)) ? 2u : 1u;
            width = Cropped(width, subWidth, sps.conf_win_right_offset);
            height = Cropped(height, subHeight, sps.conf_win_bottom_offset);
        }
        return {width, height};
    }
    return p.av1.frameExtent;
}

// The device's limits the rate-control structures are kept within.
struct RateLimits {
    uint64_t maxBitrate = 0;
    // The rate control layers: maxRateControlLayers within the codec's temporal layers.
    uint32_t maxLayers = 1;
    // The codec's temporal layers (H.264 maxTemporalLayerCount, H.265 maxSubLayerCount).
    uint32_t maxTemporalLayers = 1;
    uint32_t maxQualityLevels = 1;
    int32_t minQp = 0;
    int32_t maxQp = 0;
};

// A rate-control state as Vulkan structures: info heads the chain. Not copyable: the chain points
// into it.
struct RateControlChain {
    static constexpr uint32_t MaxLayers = 8;
    VkVideoEncodeRateControlInfoKHR info = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeRateControlLayerInfoKHR layers[MaxLayers] = {};
    VkVideoEncodeH264RateControlInfoKHR h264 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeH265RateControlInfoKHR h265 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeAV1RateControlInfoKHR av1 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeH264RateControlLayerInfoKHR h264Layers[MaxLayers] = {};
    VkVideoEncodeH265RateControlLayerInfoKHR h265Layers[MaxLayers] = {};
    VkVideoEncodeAV1RateControlLayerInfoKHR av1Layer = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeQualityLevelInfoKHR quality = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR};

    RateControlChain() = default;
    RateControlChain(const RateControlChain&) = delete;
    RateControlChain& operator=(const RateControlChain&) = delete;

    // The default state: the begin-coding information of a session that has no rate control set.
    void SetDefault() {
        info = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};
        info.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
    }

    // rc as Vulkan states it, within the limits: CBR and VBR with one layer, or one per temporal layer
    // (rc.layers, within the device's layers), and the codec's GOP hints and QP bounds; DISABLED and
    // DEFAULT with no layer. withQuality chains the quality level.
    void Set(VkVideoCodecOperationFlagBitsKHR codec, const EncodeRateControl& rc, const RateLimits& limits, bool withQuality) {
        SetDefault();
        info.rateControlMode = rc.mode;
        const void** tail = const_cast<const void**>(&info.pNext);
        if ((rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) ||
            (rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR)) {
            // A layer's bitrates within the device's, the average at least 1 and, under CBR, the maximum.
            auto setLayer = [&](uint64_t averageBitrate, uint64_t maxBitrate, uint32_t numerator, uint32_t denominator,
                                VkVideoEncodeRateControlLayerInfoKHR* layer) {
                uint64_t average = std::max<uint64_t>(averageBitrate, 1);
                if (limits.maxBitrate != 0) {
                    average = std::min(average, limits.maxBitrate);
                }
                uint64_t maximum =
                    (rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) ? average : std::max(maxBitrate, average);
                if (limits.maxBitrate != 0) {
                    maximum = std::min(maximum, limits.maxBitrate);
                }
                *layer = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR};
                layer->averageBitrate = average;
                layer->maxBitrate = maximum;
                layer->frameRateNumerator = std::max<uint32_t>(numerator, 1);
                layer->frameRateDenominator = std::max<uint32_t>(denominator, 1);
            };
            const uint32_t layerCount =
                (rc.layers.size() > 1)
                    ? std::min({static_cast<uint32_t>(rc.layers.size()), std::max<uint32_t>(limits.maxLayers, 1), MaxLayers})
                    : 1u;
            if (layerCount > 1) {
                for (uint32_t i = 0; i < layerCount; i++) {
                    const EncodeRateControl::Layer& l = rc.layers[i];
                    setLayer(l.averageBitrate, l.maxBitrate, l.frameRateNumerator, l.frameRateDenominator, &layers[i]);
                }
            } else {
                setLayer(rc.averageBitrate, rc.maxBitrate, rc.frameRateNumerator, rc.frameRateDenominator, &layers[0]);
            }
            info.layerCount = layerCount;
            info.pLayers = layers;
            info.virtualBufferSizeInMs = std::max<uint32_t>(rc.virtualBufferSizeInMs, 1);
            info.initialVirtualBufferSizeInMs = std::min(rc.initialVirtualBufferSizeInMs, info.virtualBufferSizeInMs - 1);

            // The GOP hints, kept valid: an IDR period at least the GOP, B pictures fewer than it.
            const uint32_t gop = rc.gopFrameCount;
            const uint32_t idr = ((rc.idrPeriod != 0) && (gop != 0)) ? std::max(rc.idrPeriod, gop) : rc.idrPeriod;
            const uint32_t bFrames = ((gop != 0) && (rc.consecutiveBFrameCount < gop)) ? rc.consecutiveBFrameCount : 0;
            const bool useMinQp = rc.useMinQp;
            const bool useMaxQp = rc.useMaxQp;
            int32_t maxQp = std::clamp(rc.maxQp, limits.minQp, limits.maxQp);
            int32_t minQp = std::clamp(rc.minQp, limits.minQp, limits.maxQp);
            if (useMinQp && useMaxQp && (minQp > maxQp)) {
                minQp = maxQp;
            }
            const bool dyadic = (layerCount > 1) && rc.dyadicLayers;
            if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
                h264 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR};
                h264.flags = dyadic ? VK_VIDEO_ENCODE_H264_RATE_CONTROL_TEMPORAL_LAYER_PATTERN_DYADIC_BIT_KHR : 0;
                h264.gopFrameCount = gop;
                h264.idrPeriod = idr;
                h264.consecutiveBFrameCount = bFrames;
                h264.temporalLayerCount = layerCount;
                for (uint32_t i = 0; i < layerCount; i++) {
                    VkVideoEncodeH264RateControlLayerInfoKHR& h264Layer = h264Layers[i];
                    h264Layer = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_LAYER_INFO_KHR};
                    h264Layer.useMinQp = useMinQp ? VK_TRUE : VK_FALSE;
                    h264Layer.minQp = {minQp, minQp, minQp};
                    h264Layer.useMaxQp = useMaxQp ? VK_TRUE : VK_FALSE;
                    h264Layer.maxQp = {maxQp, maxQp, maxQp};
                    h264Layer.useMaxFrameSize = (rc.maxFrameSize != 0) ? VK_TRUE : VK_FALSE;
                    h264Layer.maxFrameSize = {rc.maxFrameSize, rc.maxFrameSize, rc.maxFrameSize};
                    layers[i].pNext = &h264Layer;
                }
                *tail = &h264;
                tail = const_cast<const void**>(&h264.pNext);
            } else if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
                h265 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR};
                h265.flags = dyadic ? VK_VIDEO_ENCODE_H265_RATE_CONTROL_TEMPORAL_SUB_LAYER_PATTERN_DYADIC_BIT_KHR : 0;
                h265.gopFrameCount = gop;
                h265.idrPeriod = idr;
                h265.consecutiveBFrameCount = bFrames;
                h265.subLayerCount = layerCount;
                for (uint32_t i = 0; i < layerCount; i++) {
                    VkVideoEncodeH265RateControlLayerInfoKHR& h265Layer = h265Layers[i];
                    h265Layer = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_LAYER_INFO_KHR};
                    h265Layer.useMinQp = useMinQp ? VK_TRUE : VK_FALSE;
                    h265Layer.minQp = {minQp, minQp, minQp};
                    h265Layer.useMaxQp = useMaxQp ? VK_TRUE : VK_FALSE;
                    h265Layer.maxQp = {maxQp, maxQp, maxQp};
                    h265Layer.useMaxFrameSize = (rc.maxFrameSize != 0) ? VK_TRUE : VK_FALSE;
                    h265Layer.maxFrameSize = {rc.maxFrameSize, rc.maxFrameSize, rc.maxFrameSize};
                    layers[i].pNext = &h265Layer;
                }
                *tail = &h265;
                tail = const_cast<const void**>(&h265.pNext);
            } else {
                av1 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_INFO_KHR};
                av1.gopFrameCount = gop;
                av1.keyFramePeriod = idr;
                av1.consecutiveBipredictiveFrameCount = bFrames;
                av1.temporalLayerCount = 1;
                av1Layer = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_LAYER_INFO_KHR};
                const uint32_t minQIndex = static_cast<uint32_t>(minQp);
                const uint32_t maxQIndex = static_cast<uint32_t>(maxQp);
                av1Layer.useMinQIndex = useMinQp ? VK_TRUE : VK_FALSE;
                av1Layer.minQIndex = {minQIndex, minQIndex, minQIndex};
                av1Layer.useMaxQIndex = useMaxQp ? VK_TRUE : VK_FALSE;
                av1Layer.maxQIndex = {maxQIndex, maxQIndex, maxQIndex};
                av1Layer.useMaxFrameSize = (rc.maxFrameSize != 0) ? VK_TRUE : VK_FALSE;
                av1Layer.maxFrameSize = {rc.maxFrameSize, rc.maxFrameSize, rc.maxFrameSize};
                info.layerCount = 1;
                layers[0].pNext = &av1Layer;
                *tail = &av1;
                tail = const_cast<const void**>(&av1.pNext);
            }
        }
        // A constant QP over temporal layers: the codec's rate control information states the layers, with no
        // rate control layer (VUID-VkVideoEncodeRateControlInfoKHR-rateControlMode-08248).
        if ((rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) && (rc.temporalLayers > 1)) {
            const uint32_t count = std::min(rc.temporalLayers, std::max<uint32_t>(limits.maxTemporalLayers, 1));
            if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
                h264 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR};
                h264.temporalLayerCount = count;
                *tail = &h264;
                tail = const_cast<const void**>(&h264.pNext);
            } else if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
                h265 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR};
                h265.subLayerCount = count;
                *tail = &h265;
                tail = const_cast<const void**>(&h265.pNext);
            }
        }
        if (withQuality) {
            quality = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR};
            quality.qualityLevel = std::min(rc.qualityLevel, std::max<uint32_t>(limits.maxQualityLevels, 1) - 1);
            *tail = &quality;
        }
    }
};

// A session parameters object: the packets' parameter sets of one identity at one quality level,
// and the implementation's encoding of them for each combination of sets a unit asks for.
struct ParametersObject {
    uint64_t identity = 0;
    uint32_t qualityLevel = 0;
    VkVideoSessionParametersKHR handle = VK_NULL_HANDLE;
    bool hasOverrides = false;
    std::map<uint32_t, std::vector<uint8_t>> encoded;
};

// A picture from its submit to its feedback.
struct Picture {
    uint64_t id = 0;
    // Null once the picture is complete.
    VkSharedBaseObj<VulkanCommandBufferPool::PoolNode> commands;
    // The input's holder (EncodeInputPicture::holder); null once the picture is complete.
    std::shared_ptr<const void> input;
    // The picture's quantization delta map image; null without a map, and once the picture is complete.
    VkSharedBaseObj<VulkanVideoImagePoolNode> deltaMap;
    VkSharedBaseObj<VulkanBitstreamBufferImpl> bitstream;
    std::vector<uint8_t> prefix;
    std::vector<uint8_t> suffix;
    // H.265: the leading-picture nal_unit_type (RADL or RASL) the implementation's slice segments
    // take; 0 for none.
    uint8_t leadingNalUnitType = 0;
    // The rate control the picture was coded under, with the reset the encode issued, for its filler.
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    EncodeRateControl rate;
    uint64_t maxBytes = 0;
    bool shown = true;  // AV1: show_frame
    bool complete = false;
    EncodeFeedback feedback;
};

// The H.265 leading-picture NAL unit types: RADL_N, RADL_R, RASL_N, RASL_R (Table 7-1).
bool IsLeadingNalUnitType(uint8_t type) { return (type >= 6) && (type <= 9); }

// Sets the nal_unit_type of every TRAIL_N and TRAIL_R NAL unit of an H.265 byte stream to type: the
// slice segments of a leading picture, which Vulkan cannot ask the implementation for. A
// leading picture's slice segment header has the syntax of a trailing picture's, so only the NAL
// unit header changes.
void SetLeadingNalUnitType(uint8_t* bytes, size_t size, uint8_t type) {
    for (size_t i = 0; i + 3 < size; i++) {
        if ((bytes[i] != 0) || (bytes[i + 1] != 0) || (bytes[i + 2] != 1)) {
            continue;
        }
        uint8_t& header = bytes[i + 3];
        const uint8_t current = (header >> 1) & 0x3f;
        if (current <= 1) {
            header = static_cast<uint8_t>((header & 0x81) | (type << 1));
        }
        i += 3;
    }
}

// The slot of a reference-state entry, -1 for NoEntry.
int32_t SlotOf(const EncodePacket& p, const int32_t* entrySlots, uint8_t entry) {
    return (entry < p.referenceCount) ? entrySlots[entry] : -1;
}

// The reference-state entries a picture uses, each once: those its lists name (H.264, H.265) or its
// reference names select (AV1). av1Names gets the AV1 reference names, with the primary reference
// frame's entry for the primary reference name when the frame does not predict from it: that name
// needs a slot (VUID-VkVideoEncodeAV1PictureInfoKHR-pStdPictureInfo-10291), for the CDFs, and
// *av1PrimaryAdded says so. false for a primary reference frame that holds no picture.
bool ActiveEntries(const EncodePacket& p, bool used[MaxReferenceEntries], uint8_t av1Names[STD_VIDEO_AV1_REFS_PER_FRAME],
                   bool* av1PrimaryAdded) {
    auto use = [&](uint8_t entry) {
        if (entry < p.referenceCount) {
            used[entry] = true;
        }
    };
    *av1PrimaryAdded = false;
    if (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        const StdVideoEncodeH264ReferenceListsInfo& lists = p.h264.lists;
        for (uint32_t i = 0; (i <= lists.num_ref_idx_l0_active_minus1) && (i < STD_VIDEO_H264_MAX_NUM_LIST_REF); i++) {
            use(lists.RefPicList0[i]);
        }
        for (uint32_t i = 0; (i <= lists.num_ref_idx_l1_active_minus1) && (i < STD_VIDEO_H264_MAX_NUM_LIST_REF); i++) {
            use(lists.RefPicList1[i]);
        }
        return true;
    }
    if (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        const StdVideoEncodeH265ReferenceListsInfo& lists = p.h265.lists;
        for (uint32_t i = 0; (i <= lists.num_ref_idx_l0_active_minus1) && (i < STD_VIDEO_H265_MAX_NUM_LIST_REF); i++) {
            use(lists.RefPicList0[i]);
        }
        for (uint32_t i = 0; (i <= lists.num_ref_idx_l1_active_minus1) && (i < STD_VIDEO_H265_MAX_NUM_LIST_REF); i++) {
            use(lists.RefPicList1[i]);
        }
        return true;
    }
    std::copy(std::begin(p.av1.referenceNames), std::end(p.av1.referenceNames), av1Names);
    const uint32_t primary = p.av1.info.primary_ref_frame;
    if ((primary < STD_VIDEO_AV1_REFS_PER_FRAME) && (av1Names[primary] == NoEntry)) {
        const uint32_t frame = p.av1.info.ref_frame_idx[primary];
        av1Names[primary] = (frame < STD_VIDEO_AV1_NUM_REF_FRAMES) ? p.av1.referenceFrames[frame] : NoEntry;
        if (av1Names[primary] >= p.referenceCount) {
            return false;
        }
        *av1PrimaryAdded = true;
    }
    for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
        use(av1Names[i]);
    }
    return true;
}

class EncodeContext : public IEncodeContext {
   public:
    explicit EncodeContext(const VulkanDeviceContext* dev) : m_dev(dev) {}
    ~EncodeContext() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        Teardown();
        m_pictures.clear();
        if (m_timeline != VK_NULL_HANDLE) {
            m_dev->DestroySemaphore(*m_dev, m_timeline, nullptr);
        }
    }

    // The timeline each picture's encode signals at its completion.
    VkResult CreateTimeline() {
        VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type.initialValue = 0;
        const VkSemaphoreCreateInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type, 0};
        return m_dev->CreateSemaphore(*m_dev, &info, nullptr, &m_timeline);
    }

    VkResult Configure(const EncodeFormat& format, EncodeConfiguration* configuration) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        const VkResult result = ConfigureLocked(format);
        if ((result == VK_SUCCESS) && (configuration != nullptr)) {
            configuration->inputFormat = m_inputFormat;
            configuration->pProfile = m_profile.GetProfile();
            configuration->inputExtent = m_imageExtent;
            configuration->deltaMap = m_deltaMaps;
            configuration->minDelta = m_deltaMaps ? m_minDelta : 0;
            configuration->maxDelta = m_deltaMaps ? m_maxDelta : 0;
            configuration->intraRefreshMode =
                m_intraRefresh ? m_refreshCreate.intraRefreshMode : VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_NONE_KHR;
            configuration->maxIntraRefreshCycle = m_intraRefresh ? m_refreshCaps.maxIntraRefreshCycleDuration : 0;
            configuration->intraRefreshRowHeight =
                (m_intraRefresh && PartitionRefresh() && !m_refreshCaps.nonRectangularIntraRefreshRegions) ? RefreshRowHeight() : 0;
        }
        return result;
    }

    VkResult SubmitPicture(const EncodePacket& packet, const EncodeInputPicture& input, EncodeSubmission* submission) override;
    VkResult GetFeedback(uint64_t pictureId, uint64_t timeoutNs, EncodeFeedback* feedback) override;

   private:
    VkResult ConfigureLocked(const EncodeFormat& format);
    void Teardown();
    VkResult Complete(Picture& picture, uint64_t timeoutNs);
    VkResult CompleteAll();
    VkResult ParametersFor(const EncodeParameterSets& sets, uint32_t qualityLevel, ParametersObject** object);
    VkResult CreateParameters(const EncodeParameterSets& sets, uint32_t qualityLevel, ParametersObject* object);
    VkResult EncodedParameters(const EncodeParameterSets& sets, ParametersObject* object, const EncodeUnit& unit,
                               std::vector<uint8_t>* out);
    VkResult AppendUnits(const EncodeParameterSets& sets, ParametersObject* object, const std::vector<EncodeUnit>& units,
                         std::vector<uint8_t>* out);
    RateLimits Limits() const;
    // The height of the codec's largest coding block: a macroblock, or the device's largest H.265 CTB.
    uint32_t RefreshRowHeight() const;
    // The session refreshes per picture partition (the translator lays out one partition per region).
    bool PartitionRefresh() const {
        return m_refreshCreate.intraRefreshMode == VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
    }
    // The checks of a packet's map and intra refresh against the session's.
    VkResult CheckMapAndRefresh(const EncodePacket& packet, VkExtent2D pictureExtent, uint32_t activeCount) const;
    // A map image holding the packet's map, written by the host.
    VkResult WriteDeltaMap(const EncodePacket& packet, VkExtent2D pictureExtent, VkSharedBaseObj<VulkanVideoImagePoolNode>* node,
                           VkExtent2D* mapExtent);

    const VulkanDeviceContext* m_dev;
    std::mutex m_mutex;

    bool m_configured = false;
    EncodeFormat m_format;
    VkVideoCoreProfile m_profile;
    VkVideoCapabilitiesKHR m_caps = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    VkVideoEncodeCapabilitiesKHR m_encodeCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR};
    VkVideoEncodeH264CapabilitiesKHR m_h264Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
    VkVideoEncodeH265CapabilitiesKHR m_h265Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    VkVideoEncodeAV1CapabilitiesKHR m_av1Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR};
    VkVideoEncodeQuantizationMapCapabilitiesKHR m_mapCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUANTIZATION_MAP_CAPABILITIES_KHR};
    VkVideoEncodeIntraRefreshCapabilitiesKHR m_refreshCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_INTRA_REFRESH_CAPABILITIES_KHR};
    VkFormat m_inputFormat = VK_FORMAT_UNDEFINED;
    VkFormat m_dpbFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D m_imageExtent = {};
    uint32_t m_maxActiveReferences = 0;
    VkDeviceSize m_bitstreamSize = 0;

    VkSharedBaseObj<VulkanVideoSession> m_session;
    VkSharedBaseObj<VulkanVideoImagePool> m_dpbPool;
    uint32_t m_slotCount = 0;
    VkSharedBaseObj<VulkanVideoImagePoolNode> m_slotImages[kMaxSlots];
    VkExtent2D m_slotExtents[kMaxSlots] = {};
    VvsDpbMap m_map = nullptr;
    // The intra refresh each slot's picture was coded with; cycleDuration 0 for none.
    EncodeIntraRefresh m_slotRefresh[kMaxSlots] = {};
    VkSharedBaseObj<VulkanCommandBufferPool> m_commandPool;

    // Quantization delta maps: whether the session takes them, the map format and texel size, the
    // delta range, the pool of map images and the layout each image is in.
    bool m_deltaMaps = false;
    VkFormat m_mapFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D m_mapTexel = {};
    int32_t m_minDelta = 0;
    int32_t m_maxDelta = 0;
    VkSharedBaseObj<VulkanVideoImagePool> m_mapPool;
    std::map<VkImage, VkImageLayout> m_mapLayouts;
    // Intra refresh per picture partition: whether the session takes it, and its create information,
    // which the session keeps a pointer to.
    bool m_intraRefresh = false;
    VkVideoEncodeSessionIntraRefreshCreateInfoKHR m_refreshCreate = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_INTRA_REFRESH_CREATE_INFO_KHR};
    std::vector<VkSharedBaseObj<VulkanBitstreamBufferImpl>> m_freeBitstreams;
    std::vector<std::unique_ptr<ParametersObject>> m_parameters;

    // The session's state: whether it has had an encode, its rate control (default unless
    // m_rateControlSet) and its quality level.
    bool m_sessionStarted = false;
    bool m_rateControlSet = false;
    EncodeRateControl m_rateControl;
    uint32_t m_qualityLevel = 0;
    // The coded picture buffer the filler keeps from overflowing, in coding order; a session's first
    // encode resets it with the session's rate control.
    CbrFiller m_filler;

    std::deque<Picture> m_pictures;
    uint64_t m_nextPictureId = 1;
    VkSemaphore m_timeline = VK_NULL_HANDLE;
    uint64_t m_timelineValue = 0;
};

RateLimits EncodeContext::Limits() const {
    RateLimits limits;
    limits.maxBitrate = m_encodeCaps.maxBitrate;
    limits.maxQualityLevels = m_encodeCaps.maxQualityLevels;
    if (m_format.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        limits.minQp = m_h264Caps.minQp;
        limits.maxQp = m_h264Caps.maxQp;
        limits.maxLayers = std::min(m_encodeCaps.maxRateControlLayers, m_h264Caps.maxTemporalLayerCount);
        limits.maxTemporalLayers = m_h264Caps.maxTemporalLayerCount;
    } else if (m_format.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        limits.minQp = m_h265Caps.minQp;
        limits.maxQp = m_h265Caps.maxQp;
        limits.maxLayers = std::min(m_encodeCaps.maxRateControlLayers, m_h265Caps.maxSubLayerCount);
        limits.maxTemporalLayers = m_h265Caps.maxSubLayerCount;
    } else {
        limits.minQp = static_cast<int32_t>(m_av1Caps.minQIndex);
        limits.maxQp = static_cast<int32_t>(m_av1Caps.maxQIndex);
    }
    return limits;
}

uint32_t EncodeContext::RefreshRowHeight() const {
    if (m_format.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        return (m_av1Caps.superblockSizes & VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_128_BIT_KHR) ? 128 : 64;
    }
    if (m_format.codec != VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        return 16;
    }
    return (m_h265Caps.ctbSizes & VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR)   ? 64
           : (m_h265Caps.ctbSizes & VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR) ? 32
                                                                              : 16;
}

VkResult EncodeContext::CheckMapAndRefresh(const EncodePacket& packet, VkExtent2D pictureExtent, uint32_t activeCount) const {
    if (!packet.deltaMap.Empty() && !m_deltaMaps) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const EncodeIntraRefresh& refresh = packet.intraRefresh;
    if (refresh.cycleDuration == 0) {
        return VK_SUCCESS;
    }
    if (!m_intraRefresh) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const bool h264 = (packet.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
    // The cycle (VUIDs 10840, 10841, 10844) and the picture's references (10838).
    if ((refresh.cycleDuration < 2) || (refresh.cycleDuration > m_refreshCaps.maxIntraRefreshCycleDuration) ||
        (refresh.index >= refresh.cycleDuration) || (activeCount > m_refreshCaps.maxIntraRefreshActiveReferencePictures)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    // AV1: the implementation lays out the tiles; a compound prediction mode needs the device's
    // capability (10857).
    if (packet.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
        const bool compound = (packet.av1.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_UNIDIRECTIONAL_COMPOUND_KHR) ||
                              (packet.av1.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR);
        return (compound && !(m_av1Caps.flags & VK_VIDEO_ENCODE_AV1_CAPABILITY_COMPOUND_PREDICTION_INTRA_REFRESH_BIT_KHR))
                   ? VK_ERROR_VALIDATION_FAILED
                   : VK_SUCCESS;
    }
    // A B picture only where the device refreshes one (10849, 10855).
    if ((h264 && (packet.h264.info.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_B) &&
         !(m_h264Caps.flags & VK_VIDEO_ENCODE_H264_CAPABILITY_B_PICTURE_INTRA_REFRESH_BIT_KHR)) ||
        (!h264 && (packet.h265.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_B) &&
         !(m_h265Caps.flags & VK_VIDEO_ENCODE_H265_CAPABILITY_B_PICTURE_INTRA_REFRESH_BIT_KHR))) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    // By rows of blocks the implementation lays out the regions; the picture's slices are the client's.
    if (!PartitionRefresh()) {
        return VK_SUCCESS;
    }
    // Per picture partition: one partition per region (10846, 10852), whole rows of the largest coding
    // blocks when the regions are rectangular (10848, 10854), the refreshed one intra (10847, 10853).
    const size_t partitions = h264 ? packet.h264.slices.size() : packet.h265.slices.size();
    const uint32_t rowHeight = m_refreshCaps.nonRectangularIntraRefreshRegions ? 0 : RefreshRowHeight();
    if ((partitions != refresh.cycleDuration) ||
        ((rowHeight != 0) && (refresh.cycleDuration > (pictureExtent.height + rowHeight - 1) / rowHeight))) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    const bool intra = h264 ? (packet.h264.slices[refresh.index].slice_type == STD_VIDEO_H264_SLICE_TYPE_I)
                            : (packet.h265.slices[refresh.index].slice_type == STD_VIDEO_H265_SLICE_TYPE_I);
    return intra ? VK_SUCCESS : VK_ERROR_VALIDATION_FAILED;
}

VkResult EncodeContext::WriteDeltaMap(const EncodePacket& packet, VkExtent2D pictureExtent,
                                      VkSharedBaseObj<VulkanVideoImagePoolNode>* node, VkExtent2D* mapExtent) {
    *mapExtent = {(pictureExtent.width + m_mapTexel.width - 1) / m_mapTexel.width,
                  (pictureExtent.height + m_mapTexel.height - 1) / m_mapTexel.height};
    // The layout the pool records is not used: m_mapLayouts holds each image's.
    if (!m_mapPool->GetAvailableImage(*node, VK_IMAGE_LAYOUT_GENERAL)) {
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    VkSharedBaseObj<VkImageResourceView> view;
    (*node)->GetImageView(view);
    const VkSharedBaseObj<VkImageResource>& image = view->GetImageResource();
    VkDeviceSize available = 0;
    uint8_t* const data = image->GetMemory()->GetDataPtr(image->GetImageDeviceMemoryOffset(), available);
    const VkSubresourceLayout* const layout = image->GetSubresourceLayout();
    const VkDeviceSize rowBytes = static_cast<VkDeviceSize>(mapExtent->width) * DeltaMapTexelBytes(m_mapFormat);
    if ((data == nullptr) || (layout == nullptr) ||
        (layout->offset + (mapExtent->height - 1) * layout->rowPitch + rowBytes > available)) {
        node->reset();
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    const std::vector<int32_t> deltas =
        DeltaMapValues(packet.deltaMap, pictureExtent, m_mapTexel, *mapExtent, m_minDelta, m_maxDelta);
    for (uint32_t y = 0; y < mapExtent->height; y++) {
        WriteDeltaMapRow(deltas.data() + static_cast<size_t>(y) * mapExtent->width, mapExtent->width, m_mapFormat,
                         data + layout->offset + y * layout->rowPitch);
    }
    return VK_SUCCESS;
}

void EncodeContext::Teardown() {
    // The pictures complete; their output stays for GetFeedback.
    CompleteAll();
    for (const std::unique_ptr<ParametersObject>& object : m_parameters) {
        if (object->handle != VK_NULL_HANDLE) {
            m_dev->DestroyVideoSessionParametersKHR(*m_dev, object->handle, nullptr);
        }
    }
    m_parameters.clear();
    m_freeBitstreams.clear();
    for (VkSharedBaseObj<VulkanVideoImagePoolNode>& image : m_slotImages) {
        image.reset();
    }
    m_dpbPool.reset();
    m_mapPool.reset();
    m_mapLayouts.clear();
    m_commandPool.reset();
    m_session.reset();
    m_deltaMaps = false;
    m_intraRefresh = false;
    for (EncodeIntraRefresh& refresh : m_slotRefresh) {
        refresh = EncodeIntraRefresh();
    }
    if (m_map != nullptr) {
        vvsDpbMapDestroy(m_map, nullptr);
        m_map = nullptr;
    }
    m_configured = false;
    m_sessionStarted = false;
    m_rateControlSet = false;
    m_qualityLevel = 0;
}

VkResult EncodeContext::ConfigureLocked(const EncodeFormat& format) {
    if (m_configured && (format == m_format)) {
        return VK_SUCCESS;
    }
    Teardown();
    if ((format.codec != VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) &&
        (format.codec != VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) &&
        (format.codec != VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR)) {
        return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }
    if (m_dev->GetVideoEncodeQueueFamilyIdx() < 0) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    // The input is a VA surface: a two-plane image, whatever else the device encodes.
    const VkFormat surfaceFormat = SurfaceFormatOf(format);
    if (surfaceFormat == VK_FORMAT_UNDEFINED) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    m_format = format;

    VkVideoEncodeUsageInfoKHR usage = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR};
    usage.videoUsageHints = VK_VIDEO_ENCODE_USAGE_DEFAULT_KHR;
    usage.videoContentHints = VK_VIDEO_ENCODE_CONTENT_DEFAULT_KHR;
    usage.tuningMode = format.tuningMode;
    m_profile = VkVideoCoreProfile(format.codec, format.chromaSubsampling, format.bitDepth, format.bitDepth, format.stdProfile,
                                   VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, usage);

    m_h264Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
    m_h265Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    m_av1Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR};
    m_encodeCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR};
    m_caps = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    m_mapCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUANTIZATION_MAP_CAPABILITIES_KHR};
    m_refreshCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_INTRA_REFRESH_CAPABILITIES_KHR};
    VkVideoEncodeH264QuantizationMapCapabilitiesKHR h264MapCaps = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_QUANTIZATION_MAP_CAPABILITIES_KHR};
    VkVideoEncodeH265QuantizationMapCapabilitiesKHR h265MapCaps = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_QUANTIZATION_MAP_CAPABILITIES_KHR};
    VkVideoEncodeAV1QuantizationMapCapabilitiesKHR av1MapCaps = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_QUANTIZATION_MAP_CAPABILITIES_KHR};
    const bool h264 = (format.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
    const bool h265 = (format.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR);
    // The quantization map and intra refresh structures go into the query when the device context
    // enabled their extensions.
    const bool mapExtension = m_dev->FindRequiredDeviceExtension(VK_KHR_VIDEO_ENCODE_QUANTIZATION_MAP_EXTENSION_NAME) != nullptr;
    const bool refreshExtension = m_dev->FindRequiredDeviceExtension(VK_KHR_VIDEO_ENCODE_INTRA_REFRESH_EXTENSION_NAME) != nullptr;
    VkBaseOutStructure* const codecCaps = h264   ? reinterpret_cast<VkBaseOutStructure*>(&m_h264Caps)
                                          : h265 ? reinterpret_cast<VkBaseOutStructure*>(&m_h265Caps)
                                                 : reinterpret_cast<VkBaseOutStructure*>(&m_av1Caps);
    VkBaseOutStructure* const codecMapCaps = h264   ? reinterpret_cast<VkBaseOutStructure*>(&h264MapCaps)
                                             : h265 ? reinterpret_cast<VkBaseOutStructure*>(&h265MapCaps)
                                                    : reinterpret_cast<VkBaseOutStructure*>(&av1MapCaps);
    m_caps.pNext = &m_encodeCaps;
    m_encodeCaps.pNext = codecCaps;
    VkBaseOutStructure* tail = codecCaps;
    if (mapExtension) {
        tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&m_mapCaps);
        m_mapCaps.pNext = codecMapCaps;
        tail = codecMapCaps;
    }
    if (refreshExtension) {
        tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&m_refreshCaps);
    }
    VkResult result = m_dev->GetPhysicalDeviceVideoCapabilitiesKHR(m_dev->getPhysicalDevice(), m_profile.GetProfile(), &m_caps);
    m_caps.pNext = nullptr;
    m_encodeCaps.pNext = nullptr;
    codecCaps->pNext = nullptr;
    codecMapCaps->pNext = nullptr;
    m_mapCaps.pNext = nullptr;
    m_refreshCaps.pNext = nullptr;
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkExtent2D extent = format.codedExtent;
    if ((extent.width < m_caps.minCodedExtent.width) || (extent.height < m_caps.minCodedExtent.height) ||
        (extent.width > m_caps.maxCodedExtent.width) || (extent.height > m_caps.maxCodedExtent.height) ||
        (format.dpbSlotCount == 0) || (format.dpbSlotCount > m_caps.maxDpbSlots) || (format.dpbSlotCount > kMaxSlots)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    m_maxActiveReferences = std::min(format.maxActiveReferences, m_caps.maxActiveReferencePictures);

    // The input format is the VA surface's; the DPB format is the device's first, the input format
    // when the device lists it.
    const VkVideoProfileListInfoKHR profiles = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, m_profile.GetProfile()};
    auto formatsFor = [&](VkImageUsageFlags imageUsage) {
        std::vector<VkFormat> formats;
        VkPhysicalDeviceVideoFormatInfoKHR info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &profiles, imageUsage};
        uint32_t count = 0;
        if ((m_dev->GetPhysicalDeviceVideoFormatPropertiesKHR(m_dev->getPhysicalDevice(), &info, &count, nullptr) != VK_SUCCESS) ||
            (count == 0)) {
            return formats;
        }
        std::vector<VkVideoFormatPropertiesKHR> properties(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
        if (m_dev->GetPhysicalDeviceVideoFormatPropertiesKHR(m_dev->getPhysicalDevice(), &info, &count, properties.data()) ==
            VK_SUCCESS) {
            for (uint32_t i = 0; i < count; i++) {
                formats.push_back(properties[i].format);
            }
        }
        return formats;
    };
    const std::vector<VkFormat> inputFormats = formatsFor(VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR);
    const std::vector<VkFormat> dpbFormats = formatsFor(VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR);
    if (dpbFormats.empty() || (std::find(inputFormats.begin(), inputFormats.end(), surfaceFormat) == inputFormats.end())) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    m_inputFormat = surfaceFormat;
    m_dpbFormat =
        (std::find(dpbFormats.begin(), dpbFormats.end(), surfaceFormat) != dpbFormats.end()) ? surfaceFormat : dpbFormats[0];
    m_imageExtent = {AlignUp(extent.width, m_caps.pictureAccessGranularity.width),
                     AlignUp(extent.height, m_caps.pictureAccessGranularity.height)};

    // Quantization delta maps: a linear map format the context writes (R8_SINT, R16_SINT or R32_SINT,
    // DeltaMapTexelBytes) with its texel size, whose map of the format's coded extent the device takes.
    m_deltaMaps = false;
    VkExtent2D mapExtent = {};
    if (mapExtension && (m_encodeCaps.flags & VK_VIDEO_ENCODE_CAPABILITY_QUANTIZATION_DELTA_MAP_BIT_KHR)) {
        const VkPhysicalDeviceVideoFormatInfoKHR info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &profiles,
                                                         VK_IMAGE_USAGE_VIDEO_ENCODE_QUANTIZATION_DELTA_MAP_BIT_KHR};
        uint32_t count = 0;
        if ((m_dev->GetPhysicalDeviceVideoFormatPropertiesKHR(m_dev->getPhysicalDevice(), &info, &count, nullptr) == VK_SUCCESS) &&
            (count > 0)) {
            std::vector<VkVideoFormatQuantizationMapPropertiesKHR> texels(
                count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_QUANTIZATION_MAP_PROPERTIES_KHR});
            std::vector<VkVideoFormatPropertiesKHR> properties(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
            for (uint32_t i = 0; i < count; i++) {
                properties[i].pNext = &texels[i];
            }
            if (m_dev->GetPhysicalDeviceVideoFormatPropertiesKHR(m_dev->getPhysicalDevice(), &info, &count, properties.data()) ==
                VK_SUCCESS) {
                for (uint32_t i = 0; (i < count) && !m_deltaMaps; i++) {
                    const VkExtent2D texel = texels[i].quantizationMapTexelSize;
                    if ((DeltaMapTexelBytes(properties[i].format) == 0) || (properties[i].imageTiling != VK_IMAGE_TILING_LINEAR) ||
                        (texel.width == 0) || (texel.height == 0)) {
                        continue;
                    }
                    mapExtent = {(extent.width + texel.width - 1) / texel.width, (extent.height + texel.height - 1) / texel.height};
                    if ((mapExtent.width <= m_mapCaps.maxQuantizationMapExtent.width) &&
                        (mapExtent.height <= m_mapCaps.maxQuantizationMapExtent.height)) {
                        m_deltaMaps = true;
                        m_mapFormat = properties[i].format;
                        m_mapTexel = texel;
                    }
                }
            }
        }
        m_minDelta = h264 ? h264MapCaps.minQpDelta : h265 ? h265MapCaps.minQpDelta : av1MapCaps.minQIndexDelta;
        m_maxDelta = h264 ? h264MapCaps.maxQpDelta : h265 ? h265MapCaps.maxQpDelta : av1MapCaps.maxQIndexDelta;
    }
    // Intra refresh per picture partition where the device offers it, else by rows of blocks (a VA
    // rolling refresh by rows either way).
    m_refreshCreate = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_INTRA_REFRESH_CREATE_INFO_KHR};
    m_refreshCreate.intraRefreshMode =
        (m_refreshCaps.intraRefreshModes & VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR)
            ? VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR
        : (m_refreshCaps.intraRefreshModes & VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_ROW_BASED_BIT_KHR)
            ? VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_ROW_BASED_BIT_KHR
            : VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_NONE_KHR;
    m_intraRefresh = refreshExtension && (m_refreshCreate.intraRefreshMode != VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_NONE_KHR) &&
                     (m_refreshCaps.maxIntraRefreshCycleDuration >= 2);

    const uint32_t family = static_cast<uint32_t>(m_dev->GetVideoEncodeQueueFamilyIdx());
    const VkVideoSessionCreateFlagsKHR sessionFlags =
        m_deltaMaps ? VK_VIDEO_SESSION_CREATE_ALLOW_ENCODE_QUANTIZATION_DELTA_MAP_BIT_KHR : 0;
    result =
        VulkanVideoSession::Create(m_dev, sessionFlags, family, &m_profile, m_inputFormat, extent, m_dpbFormat, format.dpbSlotCount,
                                   m_maxActiveReferences, m_intraRefresh ? &m_refreshCreate : nullptr, m_session);
    if (result != VK_SUCCESS) {
        return result;
    }

    // One picture per slot: separate images, or the layers of one image when the device needs all
    // reference pictures in one.
    m_slotCount = format.dpbSlotCount;
    const bool imageArray = (m_caps.flags & VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR) == 0;
    result = VulkanVideoImagePool::Create(m_dev, m_dpbPool);
    if (result == VK_SUCCESS) {
        result = m_dpbPool->Configure(m_dev, m_slotCount, m_dpbFormat, m_imageExtent, VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR,
                                      family, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, m_profile.GetProfile(),
                                      VK_IMAGE_ASPECT_COLOR_BIT, imageArray, false, false);
    }
    for (uint32_t slot = 0; (result == VK_SUCCESS) && (slot < m_slotCount); slot++) {
        if (!m_dpbPool->GetAvailableImage(m_slotImages[slot], VK_IMAGE_LAYOUT_UNDEFINED)) {
            result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        m_slotExtents[slot] = {};
    }
    // The map images: linear, written by the host, PREINITIALIZED until their first encode.
    if ((result == VK_SUCCESS) && m_deltaMaps) {
        result = VulkanVideoImagePool::Create(m_dev, m_mapPool);
        if (result == VK_SUCCESS) {
            result = m_mapPool->Configure(
                m_dev, kPicturesInFlight, m_mapFormat, mapExtent, VK_IMAGE_USAGE_VIDEO_ENCODE_QUANTIZATION_DELTA_MAP_BIT_KHR,
                family, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, m_profile.GetProfile(),
                VK_IMAGE_ASPECT_COLOR_BIT, false, false, true, 0, VK_IMAGE_LAYOUT_PREINITIALIZED);
        }
    }
    if (result != VK_SUCCESS) {
        Teardown();
        return result;
    }

    VvsDpbMapCreateInfo mapInfo = {};
    mapInfo.codecOperation = format.codec;
    mapInfo.maxSlots = m_slotCount;
    uint32_t configured = 0;
    result = vvsDpbMapCreate(&mapInfo, nullptr, &m_map);
    if (result == VK_SUCCESS) {
        result = vvsDpbMapConfigure(m_map, m_slotCount, VK_FALSE, &configured);
    }
    if (result != VK_SUCCESS) {
        Teardown();
        return result;
    }

    // The feedback of each picture: the offset and size of its bitstream, and the status.
    VkQueryPoolVideoEncodeFeedbackCreateInfoKHR feedbackInfo = {VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR};
    feedbackInfo.pNext = m_profile.GetProfile();
    feedbackInfo.encodeFeedbackFlags =
        VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR;
    result = VulkanCommandBufferPool::Create(m_dev, m_commandPool);
    if (result == VK_SUCCESS) {
        result = m_commandPool->Configure(m_dev, kPicturesInFlight, family, true, &feedbackInfo, false, true);
    }
    if (result != VK_SUCCESS) {
        Teardown();
        return result;
    }

    // The largest coded picture, and 1 MiB for the units and headers around its blocks.
    m_bitstreamSize = AlignUp(MaxPictureBytes(format, m_imageExtent) + (1u << 20),
                              std::max<VkDeviceSize>(m_caps.minBitstreamBufferSizeAlignment, 1));

    m_configured = true;
    m_sessionStarted = false;
    m_rateControlSet = false;
    m_qualityLevel = 0;
    return VK_SUCCESS;
}

VkResult EncodeContext::Complete(Picture& picture, uint64_t timeoutNs) {
    if (picture.complete) {
        return VK_SUCCESS;
    }
    const VkFence fence = picture.commands->GetFence();
    VkResult result = m_dev->WaitForFences(*m_dev, 1, &fence, VK_TRUE, timeoutNs);
    if (result == VK_TIMEOUT) {
        return result;
    }
    EncodeFeedback& feedback = picture.feedback;
    feedback = EncodeFeedback();
    if (result == VK_SUCCESS) {
        struct {
            uint32_t offset;
            uint32_t bytes;
            int32_t status;
        } query = {};
        uint32_t queryIndex = 0;
        const VkQueryPool pool = picture.commands->GetQueryPool(queryIndex);
        result = m_dev->GetQueryPoolResults(*m_dev, pool, queryIndex, 1, sizeof(query), &query, sizeof(query),
                                            VK_QUERY_RESULT_WITH_STATUS_BIT_KHR | VK_QUERY_RESULT_WAIT_BIT);
        feedback.status =
            (result == VK_SUCCESS) ? static_cast<VkQueryResultStatusKHR>(query.status) : VK_QUERY_RESULT_STATUS_ERROR_KHR;
        VkDeviceSize available = 0;
        const uint8_t* data = (feedback.status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR)
                                  ? picture.bitstream->GetReadOnlyDataPtr(query.offset, available)
                                  : nullptr;
        if ((data != nullptr) && (available >= query.bytes)) {
            // Filler after the implementation's output, in coding order (GetFeedback completes the
            // pictures before this one first), within the producer's bound.
            const uint64_t pictureBytes = picture.prefix.size() + query.bytes + picture.suffix.size();
            uint64_t room = UINT32_MAX;
            if (picture.maxBytes != 0) {
                room = (picture.maxBytes > pictureBytes) ? picture.maxBytes - pictureBytes : 0;
            }
            const uint32_t fillerBytes = m_filler.After(picture.codec, picture.rate, pictureBytes, room, picture.shown);
            const std::vector<uint8_t> filler =
                (fillerBytes != 0) ? FillerUnit(picture.codec, fillerBytes) : std::vector<uint8_t>();
            feedback.bytes.reserve(pictureBytes + filler.size());
            feedback.bytes.insert(feedback.bytes.end(), picture.prefix.begin(), picture.prefix.end());
            feedback.bytes.insert(feedback.bytes.end(), data, data + query.bytes);
            if (picture.leadingNalUnitType != 0) {
                SetLeadingNalUnitType(feedback.bytes.data() + picture.prefix.size(), query.bytes, picture.leadingNalUnitType);
            }
            feedback.bytes.insert(feedback.bytes.end(), filler.begin(), filler.end());
            feedback.bytes.insert(feedback.bytes.end(), picture.suffix.begin(), picture.suffix.end());
            feedback.prefixBytes = static_cast<uint32_t>(picture.prefix.size());
            feedback.codedBytes = query.bytes;
            feedback.fillerBytes = static_cast<uint32_t>(filler.size());
        } else if (feedback.status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR) {
            feedback.status = VK_QUERY_RESULT_STATUS_ERROR_KHR;
        }
        // The fence is signaled: this resets it.
        picture.commands->SyncHostOnCmdBuffComplete(true, "VkVideoEncodeContext");
        picture.commands->ResetCommandBuffer(false);
        m_freeBitstreams.push_back(std::move(picture.bitstream));
    } else {
        // A device error: the buffer is not reused.
        feedback.status = VK_QUERY_RESULT_STATUS_ERROR_KHR;
        picture.commands->ResetCommandBuffer(false);
        picture.bitstream.reset();
    }
    picture.commands.reset();
    picture.input.reset();
    picture.deltaMap.reset();
    picture.prefix.clear();
    picture.suffix.clear();
    picture.complete = true;
    return result;
}

VkResult EncodeContext::CompleteAll() {
    VkResult result = VK_SUCCESS;
    for (Picture& picture : m_pictures) {
        const VkResult completed = Complete(picture, UINT64_MAX);
        if (completed != VK_SUCCESS) {
            result = completed;
        }
    }
    return result;
}

VkResult EncodeContext::CreateParameters(const EncodeParameterSets& sets, uint32_t qualityLevel, ParametersObject* object) {
    VkVideoEncodeQualityLevelInfoKHR quality = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR};
    quality.qualityLevel = qualityLevel;
    VkVideoSessionParametersCreateInfoKHR create = {VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR};
    create.videoSession = m_session->GetVideoSession();

    // Copies of the Std structures with their pointers set.
    StdVideoH264SequenceParameterSet h264Sps = sets.h264.sps;
    StdVideoH264SequenceParameterSetVui h264Vui = sets.h264.vui;
    StdVideoH264HrdParameters h264Hrd = sets.h264.hrd;
    StdVideoH264PictureParameterSet h264Pps = sets.h264.pps;
    VkVideoEncodeH264SessionParametersAddInfoKHR h264Add = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR};
    VkVideoEncodeH264SessionParametersCreateInfoKHR h264Create = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR};

    const EncodeParameterSetsH265& h265 = sets.h265;
    StdVideoH265VideoParameterSet vps = h265.vps;
    StdVideoH265ProfileTierLevel vpsProfileTierLevel = h265.vpsProfileTierLevel;
    StdVideoH265DecPicBufMgr vpsDecPicBufMgr = h265.vpsDecPicBufMgr;
    StdVideoH265HrdParameters vpsHrd = h265.vpsHrd.hrd;
    StdVideoH265SequenceParameterSet h265Sps = h265.sps;
    StdVideoH265ProfileTierLevel spsProfileTierLevel = h265.spsProfileTierLevel;
    StdVideoH265DecPicBufMgr spsDecPicBufMgr = h265.spsDecPicBufMgr;
    StdVideoH265SequenceParameterSetVui h265Vui = h265.vui;
    StdVideoH265HrdParameters vuiHrd = h265.vuiHrd.hrd;
    StdVideoH265LongTermRefPicsSps longTermRefPicsSps = h265.longTermRefPicsSps;
    StdVideoH265PictureParameterSet h265Pps = h265.pps;
    VkVideoEncodeH265SessionParametersAddInfoKHR h265Add = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR};
    VkVideoEncodeH265SessionParametersCreateInfoKHR h265Create = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR};

    StdVideoAV1SequenceHeader sequenceHeader = sets.av1.sequenceHeader;
    StdVideoAV1ColorConfig colorConfig = sets.av1.colorConfig;
    StdVideoAV1TimingInfo timingInfo = sets.av1.timingInfo;
    StdVideoEncodeAV1OperatingPointInfo operatingPoint = sets.av1.operatingPoint;
    VkVideoEncodeAV1SessionParametersCreateInfoKHR av1Create = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR};

    if (sets.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        h264Vui.pHrdParameters =
            (h264Vui.flags.nal_hrd_parameters_present_flag || h264Vui.flags.vcl_hrd_parameters_present_flag) ? &h264Hrd : nullptr;
        h264Sps.pSequenceParameterSetVui = h264Sps.flags.vui_parameters_present_flag ? &h264Vui : nullptr;
        h264Sps.pOffsetForRefFrame = sets.h264.offsetForRefFrame.empty() ? nullptr : sets.h264.offsetForRefFrame.data();
        h264Sps.pScalingLists = nullptr;
        h264Pps.pScalingLists = nullptr;
        h264Add.stdSPSCount = 1;
        h264Add.pStdSPSs = &h264Sps;
        h264Add.stdPPSCount = 1;
        h264Add.pStdPPSs = &h264Pps;
        h264Create.pNext = &quality;
        h264Create.maxStdSPSCount = 1;
        h264Create.maxStdPPSCount = 1;
        h264Create.pParametersAddInfo = &h264Add;
        create.pNext = &h264Create;
    } else if (sets.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
        vpsHrd.pSubLayerHrdParametersNal = h265.vpsHrd.nal.empty() ? nullptr : h265.vpsHrd.nal.data();
        vpsHrd.pSubLayerHrdParametersVcl = h265.vpsHrd.vcl.empty() ? nullptr : h265.vpsHrd.vcl.data();
        vps.pDecPicBufMgr = &vpsDecPicBufMgr;
        vps.pHrdParameters = h265.vpsHasHrd ? &vpsHrd : nullptr;
        vps.pProfileTierLevel = &vpsProfileTierLevel;
        vuiHrd.pSubLayerHrdParametersNal = h265.vuiHrd.nal.empty() ? nullptr : h265.vuiHrd.nal.data();
        vuiHrd.pSubLayerHrdParametersVcl = h265.vuiHrd.vcl.empty() ? nullptr : h265.vuiHrd.vcl.data();
        h265Vui.pHrdParameters = h265Vui.flags.vui_hrd_parameters_present_flag ? &vuiHrd : nullptr;
        h265Sps.pProfileTierLevel = &spsProfileTierLevel;
        h265Sps.pDecPicBufMgr = &spsDecPicBufMgr;
        h265Sps.pScalingLists = nullptr;
        h265Sps.pShortTermRefPicSet = h265.shortTermRefPicSets.empty() ? nullptr : h265.shortTermRefPicSets.data();
        h265Sps.pLongTermRefPicsSps = h265Sps.flags.long_term_ref_pics_present_flag ? &longTermRefPicsSps : nullptr;
        h265Sps.pSequenceParameterSetVui = h265Sps.flags.vui_parameters_present_flag ? &h265Vui : nullptr;
        h265Sps.pPredictorPaletteEntries = nullptr;
        h265Pps.pScalingLists = nullptr;
        h265Pps.pPredictorPaletteEntries = nullptr;
        h265Add.stdVPSCount = 1;
        h265Add.pStdVPSs = &vps;
        h265Add.stdSPSCount = 1;
        h265Add.pStdSPSs = &h265Sps;
        h265Add.stdPPSCount = 1;
        h265Add.pStdPPSs = &h265Pps;
        h265Create.pNext = &quality;
        h265Create.maxStdVPSCount = 1;
        h265Create.maxStdSPSCount = 1;
        h265Create.maxStdPPSCount = 1;
        h265Create.pParametersAddInfo = &h265Add;
        create.pNext = &h265Create;
    } else {
        sequenceHeader.pColorConfig = &colorConfig;
        sequenceHeader.pTimingInfo = sequenceHeader.flags.timing_info_present_flag ? &timingInfo : nullptr;
        av1Create.pNext = &quality;
        av1Create.pStdSequenceHeader = &sequenceHeader;
        av1Create.pStdDecoderModelInfo = nullptr;
        av1Create.stdOperatingPointCount = 1;
        av1Create.pStdOperatingPoints = &operatingPoint;
        create.pNext = &av1Create;
    }
    // Parameters a picture with a quantization delta map binds: compatible with the session's map texel size
    // (VUID-vkCmdEncodeVideoKHR-pNext-10315). The implementation may override parameters for the texel size
    // (H.265 coding block sizes, AV1 superblock size); the context writes the implementation's encoded sets.
    VkVideoEncodeQuantizationMapSessionParametersCreateInfoKHR mapCompatible = {
        VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUANTIZATION_MAP_SESSION_PARAMETERS_CREATE_INFO_KHR};
    if (m_deltaMaps) {
        create.flags |= VK_VIDEO_SESSION_PARAMETERS_CREATE_QUANTIZATION_MAP_COMPATIBLE_BIT_KHR;
        mapCompatible.quantizationMapTexelSize = m_mapTexel;
        mapCompatible.pNext = create.pNext;
        create.pNext = &mapCompatible;
    }
    object->identity = sets.identity;
    object->qualityLevel = qualityLevel;
    return m_dev->CreateVideoSessionParametersKHR(*m_dev, &create, nullptr, &object->handle);
}

VkResult EncodeContext::ParametersFor(const EncodeParameterSets& sets, uint32_t qualityLevel, ParametersObject** object) {
    for (const std::unique_ptr<ParametersObject>& candidate : m_parameters) {
        if ((candidate->identity == sets.identity) && (candidate->qualityLevel == qualityLevel)) {
            *object = candidate.get();
            return VK_SUCCESS;
        }
    }
    if (m_parameters.size() >= kMaxParameterObjects) {
        // Every picture that may use an object completes before the objects go.
        CompleteAll();
        for (const std::unique_ptr<ParametersObject>& old : m_parameters) {
            m_dev->DestroyVideoSessionParametersKHR(*m_dev, old->handle, nullptr);
        }
        m_parameters.clear();
    }
    std::unique_ptr<ParametersObject> created = std::make_unique<ParametersObject>();
    const VkResult result = CreateParameters(sets, qualityLevel, created.get());
    if (result != VK_SUCCESS) {
        return result;
    }
    *object = created.get();
    m_parameters.push_back(std::move(created));
    return VK_SUCCESS;
}

VkResult EncodeContext::EncodedParameters(const EncodeParameterSets& sets, ParametersObject* object, const EncodeUnit& unit,
                                          std::vector<uint8_t>* out) {
    const uint32_t which = (unit.writeSps ? 1u : 0u) | (unit.writePps ? 2u : 0u) | (unit.writeVps ? 4u : 0u);
    auto cached = object->encoded.find(which);
    if (cached == object->encoded.end()) {
        VkVideoEncodeSessionParametersGetInfoKHR get = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR};
        get.videoSessionParameters = object->handle;
        VkVideoEncodeH264SessionParametersGetInfoKHR h264Get = {
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR};
        VkVideoEncodeH265SessionParametersGetInfoKHR h265Get = {
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR};
        if (sets.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
            if (!unit.writeSps && !unit.writePps) {
                return VK_ERROR_VALIDATION_FAILED;
            }
            h264Get.writeStdSPS = unit.writeSps ? VK_TRUE : VK_FALSE;
            h264Get.writeStdPPS = unit.writePps ? VK_TRUE : VK_FALSE;
            h264Get.stdSPSId = sets.h264.sps.seq_parameter_set_id;
            h264Get.stdPPSId = sets.h264.pps.pic_parameter_set_id;
            get.pNext = &h264Get;
        } else if (sets.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
            if (!unit.writeVps && !unit.writeSps && !unit.writePps) {
                return VK_ERROR_VALIDATION_FAILED;
            }
            h265Get.writeStdVPS = unit.writeVps ? VK_TRUE : VK_FALSE;
            h265Get.writeStdSPS = unit.writeSps ? VK_TRUE : VK_FALSE;
            h265Get.writeStdPPS = unit.writePps ? VK_TRUE : VK_FALSE;
            h265Get.stdVPSId = sets.h265.vps.vps_video_parameter_set_id;
            h265Get.stdSPSId = sets.h265.sps.sps_seq_parameter_set_id;
            h265Get.stdPPSId = sets.h265.pps.pps_pic_parameter_set_id;
            get.pNext = &h265Get;
        }
        VkVideoEncodeSessionParametersFeedbackInfoKHR feedback = {
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_FEEDBACK_INFO_KHR};
        size_t size = 0;
        VkResult result = m_dev->GetEncodedVideoSessionParametersKHR(*m_dev, &get, &feedback, &size, nullptr);
        if (result != VK_SUCCESS) {
            return result;
        }
        std::vector<uint8_t> bytes(size);
        result = m_dev->GetEncodedVideoSessionParametersKHR(*m_dev, &get, nullptr, &size, bytes.data());
        if (result != VK_SUCCESS) {
            return result;
        }
        bytes.resize(size);
        // The Std structures have no members for the flags that name a range extensions profile.
        if (sets.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
            const uint32_t flags = RangeExtensionsFlags(sets.h265.sps, sets.h265.spsProfileTierLevel.general_profile_idc);
            if (flags != 0) {
                bytes = WithRangeExtensionsFlags(bytes, flags);
            }
        }
        object->hasOverrides = object->hasOverrides || (feedback.hasOverrides == VK_TRUE);
        cached = object->encoded.emplace(which, std::move(bytes)).first;
    }
    out->insert(out->end(), cached->second.begin(), cached->second.end());
    return VK_SUCCESS;
}

VkResult EncodeContext::AppendUnits(const EncodeParameterSets& sets, ParametersObject* object, const std::vector<EncodeUnit>& units,
                                    std::vector<uint8_t>* out) {
    for (const EncodeUnit& unit : units) {
        if (unit.kind == EncodeUnit::Kind::Bytes) {
            out->insert(out->end(), unit.bytes.begin(), unit.bytes.end());
            continue;
        }
        const VkResult result = EncodedParameters(sets, object, unit, out);
        if (result != VK_SUCCESS) {
            return result;
        }
    }
    return VK_SUCCESS;
}

// The Vulkan structures of one encode: alive while it is recorded.
struct EncodeRecord {
    // References in [0, referenceCount), the setup picture at referenceCount.
    uint32_t referenceCount = 0;
    VkVideoPictureResourceInfoKHR resources[MaxReferenceEntries + 1] = {};
    VkVideoReferenceSlotInfoKHR slots[MaxReferenceEntries + 1] = {};
    VkVideoReferenceSlotInfoKHR beginSlots[MaxReferenceEntries + 1] = {};
    VkVideoEncodeH264DpbSlotInfoKHR h264Slots[MaxReferenceEntries + 1] = {};
    VkVideoEncodeH265DpbSlotInfoKHR h265Slots[MaxReferenceEntries + 1] = {};
    VkVideoEncodeAV1DpbSlotInfoKHR av1Slots[MaxReferenceEntries + 1] = {};
    // AV1 reference information as the implementation takes it: coded without segmentation (FillAV1).
    StdVideoEncodeAV1ReferenceInfo av1References[MaxReferenceEntries + 1] = {};
    // The dirty regions of references coded at the previous index of the picture's refresh cycle.
    VkVideoReferenceIntraRefreshInfoKHR refreshSlots[MaxReferenceEntries + 1] = {};

    StdVideoEncodeH264PictureInfo h264Info = {};
    StdVideoEncodeH264ReferenceListsInfo h264Lists = {};
    std::vector<StdVideoEncodeH264RefListModEntry> h264Modifications[2];
    std::vector<StdVideoEncodeH264RefPicMarkingEntry> h264Marking;
    std::vector<StdVideoEncodeH264SliceHeader> h264Slices;
    std::vector<VkVideoEncodeH264NaluSliceInfoKHR> h264Nalus;
    VkVideoEncodeH264PictureInfoKHR h264Picture = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR};

    StdVideoEncodeH265PictureInfo h265Info = {};
    StdVideoEncodeH265ReferenceListsInfo h265Lists = {};
    std::vector<StdVideoEncodeH265SliceSegmentHeader> h265Segments;
    std::vector<VkVideoEncodeH265NaluSliceSegmentInfoKHR> h265Nalus;
    VkVideoEncodeH265PictureInfoKHR h265Picture = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR};

    StdVideoEncodeAV1PictureInfo av1Info = {};
    StdVideoAV1TileInfo av1Tiles = {};
    StdVideoAV1Quantization av1Quantization = {};
    StdVideoAV1LoopFilter av1LoopFilter = {};
    StdVideoAV1CDEF av1Cdef = {};
    StdVideoAV1LoopRestoration av1LoopRestoration = {};
    StdVideoAV1GlobalMotion av1GlobalMotion = {};
    VkVideoEncodeAV1PictureInfoKHR av1Picture = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR};
};

// The H.264 picture information of a packet as the implementation takes it, in r: the lists name
// slots, and each list of operations ends with the operation that ends it, as
// ref_pic_list_modification() and dec_ref_pic_marking() code them (the NVIDIA implementation writes
// the entries it is given and nothing after them). The setup is r's slot referenceCount.
const void* FillH264(const EncodePacket& p, const int32_t* entrySlots, const VkVideoEncodeH264CapabilitiesKHR& caps,
                     bool constantQp, EncodeRecord* r) {
    const uint32_t n = r->referenceCount;
    r->h264Slots[n] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR, nullptr, &p.h264.setup};
    r->slots[n].pNext = &r->h264Slots[n];
    r->h264Lists = p.h264.lists;
    for (uint32_t i = 0; i < STD_VIDEO_H264_MAX_NUM_LIST_REF; i++) {
        const int32_t slot0 = SlotOf(p, entrySlots, p.h264.lists.RefPicList0[i]);
        const int32_t slot1 = SlotOf(p, entrySlots, p.h264.lists.RefPicList1[i]);
        r->h264Lists.RefPicList0[i] = (slot0 < 0) ? STD_VIDEO_H264_NO_REFERENCE_PICTURE : static_cast<uint8_t>(slot0);
        r->h264Lists.RefPicList1[i] = (slot1 < 0) ? STD_VIDEO_H264_NO_REFERENCE_PICTURE : static_cast<uint8_t>(slot1);
    }
    for (uint32_t list = 0; list < 2; list++) {
        const bool modified = (list == 0) ? p.h264.lists.flags.ref_pic_list_modification_flag_l0
                                          : p.h264.lists.flags.ref_pic_list_modification_flag_l1;
        if (modified) {
            r->h264Modifications[list] = p.h264.modifications[list];
            StdVideoEncodeH264RefListModEntry end = {};
            end.modification_of_pic_nums_idc = STD_VIDEO_H264_MODIFICATION_OF_PIC_NUMS_IDC_END;
            r->h264Modifications[list].push_back(end);
        }
    }
    if (p.h264.info.flags.adaptive_ref_pic_marking_mode_flag) {
        r->h264Marking = p.h264.marking;
        StdVideoEncodeH264RefPicMarkingEntry end = {};
        end.memory_management_control_operation = STD_VIDEO_H264_MEM_MGMT_CONTROL_OP_END;
        r->h264Marking.push_back(end);
    }
    r->h264Lists.refList0ModOpCount = static_cast<uint8_t>(r->h264Modifications[0].size());
    r->h264Lists.refList1ModOpCount = static_cast<uint8_t>(r->h264Modifications[1].size());
    r->h264Lists.refPicMarkingOpCount = static_cast<uint8_t>(r->h264Marking.size());
    r->h264Lists.pRefList0ModOperations = r->h264Modifications[0].empty() ? nullptr : r->h264Modifications[0].data();
    r->h264Lists.pRefList1ModOperations = r->h264Modifications[1].empty() ? nullptr : r->h264Modifications[1].data();
    r->h264Lists.pRefPicMarkingOperations = r->h264Marking.empty() ? nullptr : r->h264Marking.data();
    r->h264Info = p.h264.info;
    r->h264Info.pRefLists = &r->h264Lists;
    r->h264Slices = p.h264.slices;
    r->h264Nalus.resize(r->h264Slices.size());
    for (size_t i = 0; i < r->h264Slices.size(); i++) {
        r->h264Slices[i].pWeightTable = nullptr;
        const int32_t qp = (i < p.h264.constantQp.size()) ? p.h264.constantQp[i] : 0;
        r->h264Nalus[i] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR, nullptr,
                           constantQp ? std::clamp(qp, caps.minQp, caps.maxQp) : 0, &r->h264Slices[i]};
    }
    r->h264Picture.naluSliceEntryCount = static_cast<uint32_t>(r->h264Nalus.size());
    r->h264Picture.pNaluSliceEntries = r->h264Nalus.data();
    r->h264Picture.pStdPictureInfo = &r->h264Info;
    r->h264Picture.generatePrefixNalu = VK_FALSE;
    return &r->h264Picture;
}

// The H.265 picture information of a packet as the implementation takes it, in r: the lists name
// slots. The setup is r's slot referenceCount.
const void* FillH265(const EncodePacket& p, const int32_t* entrySlots, const VkVideoEncodeH265CapabilitiesKHR& caps,
                     bool constantQp, EncodeRecord* r) {
    const uint32_t n = r->referenceCount;
    r->h265Slots[n] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR, nullptr, &p.h265.setup};
    r->slots[n].pNext = &r->h265Slots[n];
    r->h265Lists = p.h265.lists;
    for (uint32_t i = 0; i < STD_VIDEO_H265_MAX_NUM_LIST_REF; i++) {
        const int32_t slot0 = SlotOf(p, entrySlots, p.h265.lists.RefPicList0[i]);
        const int32_t slot1 = SlotOf(p, entrySlots, p.h265.lists.RefPicList1[i]);
        r->h265Lists.RefPicList0[i] = (slot0 < 0) ? STD_VIDEO_H265_NO_REFERENCE_PICTURE : static_cast<uint8_t>(slot0);
        r->h265Lists.RefPicList1[i] = (slot1 < 0) ? STD_VIDEO_H265_NO_REFERENCE_PICTURE : static_cast<uint8_t>(slot1);
    }
    r->h265Info = p.h265.info;
    r->h265Info.pRefLists = &r->h265Lists;
    // The set even when the slice headers select one of the SPS's (short_term_ref_pic_set_sps_flag
    // 1), where the pointer is optional: NVIDIA's H.265 encoder reads it for every P and B picture.
    const bool idr = (r->h265Info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_IDR);
    r->h265Info.pShortTermRefPicSet = idr ? nullptr : &p.h265.shortTermRefPicSet;
    const StdVideoEncodeH265LongTermRefPics& longTerm = p.h265.longTermRefPics;
    r->h265Info.pLongTermRefPics = ((longTerm.num_long_term_sps + longTerm.num_long_term_pics) != 0) ? &longTerm : nullptr;
    r->h265Segments = p.h265.slices;
    r->h265Nalus.resize(r->h265Segments.size());
    for (size_t i = 0; i < r->h265Segments.size(); i++) {
        r->h265Segments[i].pWeightTable = nullptr;
        const int32_t qp = (i < p.h265.constantQp.size()) ? p.h265.constantQp[i] : 0;
        r->h265Nalus[i] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR, nullptr,
                           constantQp ? std::clamp(qp, caps.minQp, caps.maxQp) : 0, &r->h265Segments[i]};
    }
    r->h265Picture.naluSliceSegmentEntryCount = static_cast<uint32_t>(r->h265Nalus.size());
    r->h265Picture.pNaluSliceSegmentEntries = r->h265Nalus.data();
    r->h265Picture.pStdPictureInfo = &r->h265Info;
    return &r->h265Picture;
}

// An AV1 picture's reference information as the implementation takes it: coded without segmentation,
// as FillAV1 codes every frame.
StdVideoEncodeAV1ReferenceInfo AV1ReferenceInfoOf(const StdVideoEncodeAV1ReferenceInfo& info) {
    StdVideoEncodeAV1ReferenceInfo out = info;
    out.flags.segmentation_enabled = 0;
    return out;
}

// The AV1 picture information of a packet as the implementation takes it, in r: the reference names
// (names, ActiveEntries') name slots, the optional syntax structures point into r when the frame
// codes them, and the producer's tiles go when the device encodes them (the tile rules of
// vkCmdEncodeVideoKHR, VUID-vkCmdEncodeVideoKHR-pTileInfo-10343 to -10348); else the implementation
// chooses them: tiles are the encoder's choice, and the frame header the implementation writes states
// them. Vulkan's AV1 encode codes no segmentation (VUID-vkCmdEncodeVideoKHR-pStdPictureInfo-10349 and
// -10350): the frame is coded without the producer's, and its reference information, like that of
// every reference (AV1ReferenceInfoOf), says so. The setup is r's slot referenceCount.
const void* FillAV1(const EncodePacket& p, const int32_t* entrySlots, const uint8_t names[STD_VIDEO_AV1_REFS_PER_FRAME],
                    bool cdfOnly, const VkVideoEncodeAV1CapabilitiesKHR& caps, VkExtent2D pictureExtent, bool constantQp,
                    EncodeRecord* r) {
    const EncodePictureAV1& a = p.av1;
    const uint32_t n = r->referenceCount;
    r->av1References[n] = AV1ReferenceInfoOf(a.setup);
    r->av1Slots[n] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR, nullptr, &r->av1References[n]};
    r->slots[n].pNext = &r->av1Slots[n];
    r->av1Info = a.info;
    r->av1Info.flags.segmentation_enabled = 0;
    r->av1Info.flags.segmentation_update_map = 0;
    r->av1Info.flags.segmentation_temporal_update = 0;
    r->av1Info.flags.segmentation_update_data = 0;
    r->av1Tiles = a.tileInfo;
    r->av1Tiles.pMiColStarts = a.miColStarts.empty() ? nullptr : a.miColStarts.data();
    r->av1Tiles.pMiRowStarts = a.miRowStarts.empty() ? nullptr : a.miRowStarts.data();
    r->av1Tiles.pWidthInSbsMinus1 = a.widthInSbsMinus1.empty() ? nullptr : a.widthInSbsMinus1.data();
    r->av1Tiles.pHeightInSbsMinus1 = a.heightInSbsMinus1.empty() ? nullptr : a.heightInSbsMinus1.data();
    r->av1Quantization = a.quantization;
    r->av1LoopFilter = a.loopFilter;
    r->av1Cdef = a.cdef;
    r->av1LoopRestoration = a.loopRestoration;
    r->av1GlobalMotion = a.globalMotion;
    const uint32_t tileCols = a.tileInfo.TileCols;
    const uint32_t tileRows = a.tileInfo.TileRows;
    bool tilesFit = (tileCols > 0) && (tileRows > 0) && (tileCols <= caps.maxTiles.width) && (tileRows <= caps.maxTiles.height);
    if (tilesFit) {
        const uint32_t tileWidth = (pictureExtent.width + tileCols - 1) / tileCols;
        const uint32_t tileHeight = (pictureExtent.height + tileRows - 1) / tileRows;
        tilesFit = (tileWidth >= caps.minTileSize.width) && (tileWidth <= caps.maxTileSize.width) &&
                   (tileHeight >= caps.minTileSize.height) && (tileHeight <= caps.maxTileSize.height);
    }
    const bool intraBc = r->av1Info.flags.allow_intrabc;
    r->av1Info.pTileInfo = tilesFit ? &r->av1Tiles : nullptr;
    r->av1Info.pQuantization = &r->av1Quantization;
    r->av1Info.pSegmentation = nullptr;
    r->av1Info.pLoopFilter = intraBc ? nullptr : &r->av1LoopFilter;
    r->av1Info.pCDEF = (intraBc || !p.parameterSets->av1.sequenceHeader.flags.enable_cdef) ? nullptr : &r->av1Cdef;
    r->av1Info.pLoopRestoration = r->av1Info.flags.UsesLr ? &r->av1LoopRestoration : nullptr;
    r->av1Info.pGlobalMotion =
        (a.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR) ? nullptr : &r->av1GlobalMotion;
    r->av1Info.pExtensionHeader = nullptr;
    r->av1Info.pBufferRemovalTimes = nullptr;
    r->av1Picture.predictionMode = a.predictionMode;
    r->av1Picture.rateControlGroup = a.rateControlGroup;
    r->av1Picture.constantQIndex = constantQp ? std::clamp(a.constantQIndex, caps.minQIndex, caps.maxQIndex) : 0;
    r->av1Picture.pStdPictureInfo = &r->av1Info;
    for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
        r->av1Picture.referenceNameSlotIndices[i] = SlotOf(p, entrySlots, names[i]);
    }
    r->av1Picture.primaryReferenceCdfOnly = cdfOnly ? VK_TRUE : VK_FALSE;
    r->av1Picture.generateObuExtensionHeader = VK_FALSE;
    return &r->av1Picture;
}

VkResult EncodeContext::SubmitPicture(const EncodePacket& packet, const EncodeInputPicture& input, EncodeSubmission* submission) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if ((packet.parameterSets == nullptr) || (packet.parameterSets->codec != packet.codec) ||
        (packet.format.codec != packet.codec) || (submission == nullptr) || (input.view == VK_NULL_HANDLE) ||
        (input.image == VK_NULL_HANDLE) || (packet.referenceCount > MaxReferenceEntries)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    // The picture's size comes before the configuration, which ends the session of another format.
    const VkExtent2D pictureExtent = PictureExtentOf(packet);
    if ((pictureExtent.width == 0) || (pictureExtent.height == 0) || (pictureExtent.width > packet.format.codedExtent.width) ||
        (pictureExtent.height > packet.format.codedExtent.height)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    // The encode reads all of the picture from the input.
    if ((pictureExtent.width > input.extent.width) || (pictureExtent.height > input.extent.height)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    VkResult result = ConfigureLocked(packet.format);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkVideoCodecOperationFlagBitsKHR codec = packet.codec;
    const bool h264 = (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
    const bool h265 = (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR);
    if (!h264 && !h265 && ((m_av1Caps.flags & VK_VIDEO_ENCODE_AV1_CAPABILITY_FRAME_SIZE_OVERRIDE_BIT_KHR) == 0) &&
        ((pictureExtent.width != m_format.codedExtent.width) || (pictureExtent.height != m_format.codedExtent.height))) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    bool used[MaxReferenceEntries] = {};
    uint8_t av1Names[STD_VIDEO_AV1_REFS_PER_FRAME] = {};
    bool av1PrimaryAdded = false;
    if (!ActiveEntries(packet, used, av1Names, &av1PrimaryAdded)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    const bool cdfOnly = av1PrimaryAdded && (m_av1Caps.flags & VK_VIDEO_ENCODE_AV1_CAPABILITY_PRIMARY_REFERENCE_CDF_ONLY_BIT_KHR);
    uint32_t activeCount = 0;
    for (bool u : used) {
        activeCount += u ? 1 : 0;
    }
    if (activeCount > m_maxActiveReferences) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    result = CheckMapAndRefresh(packet, pictureExtent, activeCount);
    if (result != VK_SUCCESS) {
        return result;
    }

    // The rate control around the picture: the session's before its control command, for begin
    // coding, and after it.
    VkVideoCodingControlFlagsKHR control = packet.rateControl.control;
    if (!m_sessionStarted) {
        control |= VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR |
                   VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR;
    }
    const bool reset = (control & VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR) != 0;
    const bool setRate = (control & VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR) != 0;
    const bool setQuality = (control & VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR) != 0;
    const RateLimits limits = Limits();
    const VkVideoEncodeRateControlModeFlagBitsKHR modeAfter = setRate ? packet.rateControl.mode
                                                              : (!reset && m_rateControlSet)
                                                                  ? m_rateControl.mode
                                                                  : VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
    const uint32_t qualityAfter =
        setQuality ? std::min(packet.rateControl.qualityLevel, std::max<uint32_t>(limits.maxQualityLevels, 1) - 1)
        : reset    ? 0
                   : m_qualityLevel;
    const bool constantQp = (modeAfter == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);

    ParametersObject* parameters = nullptr;
    result = ParametersFor(*packet.parameterSets, qualityAfter, &parameters);
    if (result != VK_SUCCESS) {
        return result;
    }
    std::vector<uint8_t> prefix;
    std::vector<uint8_t> suffix;
    result = AppendUnits(*packet.parameterSets, parameters, packet.prefix, &prefix);
    if (result == VK_SUCCESS) {
        result = AppendUnits(*packet.parameterSets, parameters, packet.suffix, &suffix);
    }
    if (result != VK_SUCCESS) {
        return result;
    }

    // A command buffer and a bitstream buffer: a picture in flight completes when every command
    // buffer is in use.
    size_t inFlight = 0;
    for (const Picture& picture : m_pictures) {
        inFlight += picture.complete ? 0 : 1;
    }
    if (inFlight >= kPicturesInFlight) {
        for (Picture& picture : m_pictures) {
            if (!picture.complete) {
                result = Complete(picture, UINT64_MAX);
                break;
            }
        }
        if (result != VK_SUCCESS) {
            return result;
        }
    }
    VkSharedBaseObj<VulkanCommandBufferPool::PoolNode> commands;
    if (!m_commandPool->GetAvailablePoolNode(commands)) {
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    // Configure created the command pool with its query pool: each node has its query.
    uint32_t queryIndex = 0;
    const VkQueryPool queryPool = commands->GetQueryPool(queryIndex);
    VkSharedBaseObj<VulkanBitstreamBufferImpl> bitstream;
    if (!m_freeBitstreams.empty()) {
        bitstream = std::move(m_freeBitstreams.back());
        m_freeBitstreams.pop_back();
    } else {
        result = VulkanBitstreamBufferImpl::Create(m_dev, static_cast<uint32_t>(m_dev->GetVideoEncodeQueueFamilyIdx()),
                                                   VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR, m_bitstreamSize,
                                                   m_caps.minBitstreamBufferOffsetAlignment, m_caps.minBitstreamBufferSizeAlignment,
                                                   nullptr, 0, bitstream);
        if (result != VK_SUCCESS) {
            return result;
        }
    }

    // The picture's quantization delta map.
    VkSharedBaseObj<VulkanVideoImagePoolNode> mapNode;
    VkExtent2D mapExtent = {};
    if (!packet.deltaMap.Empty()) {
        result = WriteDeltaMap(packet, pictureExtent, &mapNode, &mapExtent);
        if (result != VK_SUCCESS) {
            m_freeBitstreams.push_back(std::move(bitstream));
            return result;
        }
    }

    // The slots. The map changes only when the picture is accepted: every later step is a device
    // failure, after which the context starts a new session.
    VvsDpbMapEntry entries[MaxReferenceEntries] = {};
    for (uint32_t i = 0; i < packet.referenceCount; i++) {
        entries[i].surface = packet.references[i].picture;
        const bool longTerm = (h264 && packet.references[i].info.h264.flags.used_for_long_term_reference) ||
                              (h265 && packet.references[i].info.h265.flags.used_for_long_term_reference);
        entries[i].flags = longTerm ? VVS_DPB_MAP_ENTRY_LONG_TERM_BIT : 0;
    }
    VvsDpbMapEncodeInfo mapInfo = {};
    mapInfo.setupSurface = packet.setup;
    mapInfo.entryCount = packet.referenceCount;
    mapInfo.pEntries = entries;
    VvsDpbMapEncodeResult mapped = {};
    result = vvsDpbMapEncodePicture(m_map, &mapInfo, &mapped);
    if (result != VK_SUCCESS) {
        m_freeBitstreams.push_back(std::move(bitstream));
        return result;
    }
    const int32_t setupSlot = mapped.setupSlotIndex;

    EncodeRecord r;
    for (uint32_t entry = 0; entry < packet.referenceCount; entry++) {
        if (!used[entry]) {
            continue;
        }
        const int32_t slot = mapped.entrySlotIndices[entry];
        const uint32_t k = r.referenceCount++;
        r.resources[k] = *m_slotImages[slot]->GetPictureResourceInfo();
        r.resources[k].codedExtent = m_slotExtents[slot];
        r.slots[k] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, slot, &r.resources[k]};
        if (h264) {
            r.h264Slots[k] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR, nullptr, &packet.references[entry].info.h264};
            r.slots[k].pNext = &r.h264Slots[k];
        } else if (h265) {
            r.h265Slots[k] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR, nullptr, &packet.references[entry].info.h265};
            r.slots[k].pNext = &r.h265Slots[k];
        } else {
            r.av1References[k] = AV1ReferenceInfoOf(packet.references[entry].info.av1);
            r.av1Slots[k] = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR, nullptr, &r.av1References[k]};
            r.slots[k].pNext = &r.av1Slots[k];
        }
        const EncodeIntraRefresh& refresh = packet.intraRefresh;
        if ((refresh.cycleDuration != 0) && (refresh.index != 0) && (m_slotRefresh[slot].cycleDuration == refresh.cycleDuration) &&
            (m_slotRefresh[slot].index + 1 == refresh.index)) {
            r.refreshSlots[k] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_INTRA_REFRESH_INFO_KHR, r.slots[k].pNext,
                                 refresh.cycleDuration - refresh.index};
            r.slots[k].pNext = &r.refreshSlots[k];
        }
        r.beginSlots[k] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, slot, &r.resources[k]};
    }
    const uint32_t n = r.referenceCount;
    r.resources[n] = *m_slotImages[setupSlot]->GetPictureResourceInfo();
    r.resources[n].codedExtent = pictureExtent;
    r.slots[n] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, setupSlot, &r.resources[n]};
    r.beginSlots[n] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, -1, &r.resources[n]};

    VkVideoEncodeInfoKHR encode = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR};
    const int32_t* entrySlots = mapped.entrySlotIndices;
    if (h264) {
        encode.pNext = FillH264(packet, entrySlots, m_h264Caps, constantQp, &r);
    } else if (h265) {
        encode.pNext = FillH265(packet, entrySlots, m_h265Caps, constantQp, &r);
    } else {
        encode.pNext = FillAV1(packet, entrySlots, av1Names, cdfOnly, m_av1Caps, pictureExtent, constantQp, &r);
    }

    VkVideoEncodeQuantizationMapInfoKHR quantizationMap = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUANTIZATION_MAP_INFO_KHR};
    VkSharedBaseObj<VkImageResourceView> mapView;
    if (mapNode) {
        mapNode->GetImageView(mapView);
        quantizationMap.pNext = encode.pNext;
        quantizationMap.quantizationMap = mapView->GetImageView();
        quantizationMap.quantizationMapExtent = mapExtent;
        encode.pNext = &quantizationMap;
        encode.flags |= VK_VIDEO_ENCODE_WITH_QUANTIZATION_DELTA_MAP_BIT_KHR;
    }
    VkVideoEncodeIntraRefreshInfoKHR refreshInfo = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_INTRA_REFRESH_INFO_KHR};
    if (packet.intraRefresh.cycleDuration != 0) {
        refreshInfo.pNext = encode.pNext;
        refreshInfo.intraRefreshCycleDuration = packet.intraRefresh.cycleDuration;
        refreshInfo.intraRefreshIndex = packet.intraRefresh.index;
        encode.pNext = &refreshInfo;
        encode.flags |= VK_VIDEO_ENCODE_INTRA_REFRESH_BIT_KHR;
    }

    VkVideoPictureResourceInfoKHR source = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    source.codedExtent = pictureExtent;
    source.baseArrayLayer = 0;
    source.imageViewBinding = input.view;
    const VkDeviceSize sizeAlignment = std::max<VkDeviceSize>(m_caps.minBitstreamBufferSizeAlignment, 1);
    encode.dstBuffer = bitstream->GetBuffer();
    encode.dstBufferOffset = 0;
    encode.dstBufferRange = (bitstream->GetMaxSize() / sizeAlignment) * sizeAlignment;
    encode.srcPictureResource = source;
    encode.pSetupReferenceSlot = &r.slots[n];
    encode.referenceSlotCount = n;
    encode.pReferenceSlots = (n != 0) ? r.slots : nullptr;
    if ((m_encodeCaps.flags & VK_VIDEO_ENCODE_CAPABILITY_PRECEDING_EXTERNALLY_ENCODED_BYTES_BIT_KHR) && !constantQp &&
        (modeAfter != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR)) {
        encode.precedingExternallyEncodedBytes = static_cast<uint32_t>(prefix.size());
    }

    // The rate control before the picture's control command, which begin coding states: the
    // session's, as the previous picture left it (a reset in this picture's control command comes
    // after begin coding), and the one the control command sets.
    RateControlChain before;
    if (!m_rateControlSet) {
        before.SetDefault();
    } else {
        before.Set(codec, m_rateControl, limits, false);
    }
    EncodeRateControl requested = packet.rateControl;
    requested.qualityLevel = qualityAfter;
    RateControlChain after;
    if (setRate) {
        after.Set(codec, requested, limits, setQuality);
    } else {
        after.SetDefault();
        after.quality.qualityLevel = qualityAfter;
    }

    // From here on a failure is the device's: the context starts over with a new session.
    auto deviceFailure = [&](VkResult failure) {
        commands->ResetCommandBuffer(false);
        m_freeBitstreams.push_back(std::move(bitstream));
        m_configured = false;
        return failure;
    };
    const VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    const VkCommandBuffer cmd = commands->BeginCommandBufferRecording(beginInfo);
    if (cmd == VK_NULL_HANDLE) {
        return deviceFailure(VK_ERROR_INITIALIZATION_FAILED);
    }
    m_dev->CmdResetQueryPool(cmd, queryPool, queryIndex, 1);

    VkMemoryBarrier2KHR dpbOrder = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2_KHR};
    dpbOrder.srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
    dpbOrder.srcAccessMask = VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR;
    dpbOrder.dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
    dpbOrder.dstAccessMask = VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR;
    VkImageMemoryBarrier2KHR images[3] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR},
                                          {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR},
                                          {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR}};
    images[0].srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
    images[0].srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
    images[0].dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
    images[0].dstAccessMask = VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR;
    images[0].oldLayout = input.layout;
    images[0].newLayout = input.readLayout;
    images[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    images[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    images[0].image = input.image;
    images[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, input.baseArrayLayer, 1};
    VkSharedBaseObj<VkImageResourceView> setupView;
    m_slotImages[setupSlot]->GetImageView(setupView);
    images[1].srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
    images[1].srcAccessMask = VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR;
    images[1].dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
    images[1].dstAccessMask = VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR;
    images[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    images[1].newLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR;
    images[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    images[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    images[1].image = setupView->GetImageResource()->GetImage();
    images[1].subresourceRange = setupView->GetImageSubresourceRange();
    // The map image, which the host wrote before the submission: the submission orders the host's
    // writes before the transition.
    const VkImage mapImage = mapNode ? mapView->GetImageResource()->GetImage() : VK_NULL_HANDLE;
    if (mapNode) {
        const auto known = m_mapLayouts.find(mapImage);
        images[2].srcStageMask = VK_PIPELINE_STAGE_2_NONE_KHR;
        images[2].srcAccessMask = VK_ACCESS_2_NONE_KHR;
        images[2].dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
        images[2].dstAccessMask = VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR;
        images[2].oldLayout = (known != m_mapLayouts.end()) ? known->second : VK_IMAGE_LAYOUT_PREINITIALIZED;
        images[2].newLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_QUANTIZATION_MAP_KHR;
        images[2].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        images[2].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        images[2].image = mapImage;
        images[2].subresourceRange = mapView->GetImageSubresourceRange();
    }
    VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &dpbOrder;
    dependency.imageMemoryBarrierCount = mapNode ? 3 : 2;
    dependency.pImageMemoryBarriers = images;
    m_dev->CmdPipelineBarrier2KHR(cmd, &dependency);

    VkVideoBeginCodingInfoKHR begin = {VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
    begin.pNext = &before.info;
    begin.videoSession = m_session->GetVideoSession();
    begin.videoSessionParameters = parameters->handle;
    begin.referenceSlotCount = n + 1;
    begin.pReferenceSlots = r.beginSlots;
    m_dev->CmdBeginVideoCodingKHR(cmd, &begin);
    if (control != 0) {
        VkVideoCodingControlInfoKHR controlInfo = {VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR};
        controlInfo.flags = control;
        controlInfo.pNext =
            setRate ? static_cast<const void*>(&after.info) : (setQuality ? static_cast<const void*>(&after.quality) : nullptr);
        m_dev->CmdControlVideoCodingKHR(cmd, &controlInfo);
    }
    m_dev->CmdBeginQuery(cmd, queryPool, queryIndex, 0);
    m_dev->CmdEncodeVideoKHR(cmd, &encode);
    m_dev->CmdEndQuery(cmd, queryPool, queryIndex);
    const VkVideoEndCodingInfoKHR end = {VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
    m_dev->CmdEndVideoCodingKHR(cmd, &end);

    VkBufferMemoryBarrier2KHR toHost = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR};
    toHost.srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
    toHost.srcAccessMask = VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR;
    toHost.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT_KHR;
    toHost.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT_KHR;
    toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.buffer = encode.dstBuffer;
    toHost.offset = 0;
    toHost.size = VK_WHOLE_SIZE;
    // The map image back to GENERAL, where the host writes it for a later picture.
    VkImageMemoryBarrier2KHR mapToHost = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
    if (mapNode) {
        mapToHost.srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
        mapToHost.srcAccessMask = VK_ACCESS_2_NONE_KHR;
        mapToHost.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT_KHR;
        mapToHost.dstAccessMask = VK_ACCESS_2_HOST_WRITE_BIT_KHR;
        mapToHost.oldLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_QUANTIZATION_MAP_KHR;
        mapToHost.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        mapToHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mapToHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mapToHost.image = mapImage;
        mapToHost.subresourceRange = mapView->GetImageSubresourceRange();
    }
    VkDependencyInfoKHR hostDependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
    hostDependency.bufferMemoryBarrierCount = 1;
    hostDependency.pBufferMemoryBarriers = &toHost;
    hostDependency.imageMemoryBarrierCount = mapNode ? 1 : 0;
    hostDependency.pImageMemoryBarriers = &mapToHost;
    m_dev->CmdPipelineBarrier2KHR(cmd, &hostDependency);
    result = commands->EndCommandBufferRecording(cmd);
    if (result != VK_SUCCESS) {
        return deviceFailure(result);
    }

    VkCommandBufferSubmitInfoKHR commandInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR};
    commandInfo.commandBuffer = cmd;
    // The input's waits, at the video encode stage: the input barrier's source scope is every stage,
    // so its layout transition comes after them.
    std::vector<VkSemaphoreSubmitInfoKHR> waits;
    waits.reserve(input.waits.size());
    for (const EncodeInputWait& inputWait : input.waits) {
        if (inputWait.semaphore == VK_NULL_HANDLE) {
            continue;
        }
        VkSemaphoreSubmitInfoKHR wait = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        wait.semaphore = inputWait.semaphore;
        wait.value = inputWait.value;
        wait.stageMask = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
        waits.push_back(wait);
    }
    // The context's timeline, then the input's signal semaphore.
    VkSemaphoreSubmitInfoKHR signals[2] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR},
                                           {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR}};
    signals[0].semaphore = m_timeline;
    signals[0].value = m_timelineValue + 1;
    signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
    signals[1].semaphore = input.signalSemaphore;
    signals[1].value = input.signalValue;
    signals[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
    VkSubmitInfo2KHR submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
    submit.waitSemaphoreInfoCount = static_cast<uint32_t>(waits.size());
    submit.pWaitSemaphoreInfos = waits.data();
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &commandInfo;
    submit.signalSemaphoreInfoCount = (input.signalSemaphore != VK_NULL_HANDLE) ? 2 : 1;
    submit.pSignalSemaphoreInfos = signals;
    result =
        m_dev->MultiThreadedQueueSubmit(VulkanDeviceContext::ENCODE, 0, 1, &submit, commands->GetFence(), "VkVideoEncodeContext");
    if (result != VK_SUCCESS) {
        return deviceFailure(result);
    }
    commands->SetCommandBufferSubmitted();
    m_timelineValue = signals[0].value;

    m_sessionStarted = true;
    if (setRate) {
        m_rateControl = requested;
        m_rateControlSet = true;
    } else if (reset) {
        m_rateControlSet = false;
    }
    m_qualityLevel = qualityAfter;
    m_slotExtents[setupSlot] = pictureExtent;
    m_slotRefresh[setupSlot] = packet.intraRefresh;
    if (mapNode) {
        m_mapLayouts[mapImage] = VK_IMAGE_LAYOUT_GENERAL;
    }

    Picture picture;
    picture.id = m_nextPictureId++;
    picture.commands = std::move(commands);
    picture.input = input.holder;
    picture.deltaMap = std::move(mapNode);
    picture.bitstream = std::move(bitstream);
    picture.prefix = std::move(prefix);
    picture.suffix = std::move(suffix);
    picture.leadingNalUnitType = (h265 && IsLeadingNalUnitType(packet.h265.nalUnitType)) ? packet.h265.nalUnitType : 0;
    picture.codec = packet.codec;
    picture.rate = packet.rateControl;
    picture.rate.control = control;
    picture.maxBytes = packet.maxBytes;
    picture.shown = (packet.codec != VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) || packet.av1.info.flags.show_frame;
    m_pictures.push_back(std::move(picture));
    submission->pictureId = m_pictures.back().id;
    return VK_SUCCESS;
}

VkResult EncodeContext::GetFeedback(uint64_t pictureId, uint64_t timeoutNs, EncodeFeedback* feedback) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = std::find_if(m_pictures.begin(), m_pictures.end(), [&](const Picture& p) { return p.id == pictureId; });
    if ((it == m_pictures.end()) || (feedback == nullptr)) {
        return VK_ERROR_UNKNOWN;
    }
    // The pictures before it first: filler follows coding order. The queue runs the encodes in order,
    // so they are complete when this one is.
    for (auto earlier = m_pictures.begin(); earlier != it; ++earlier) {
        if (Complete(*earlier, timeoutNs) == VK_TIMEOUT) {
            return VK_TIMEOUT;
        }
    }
    const VkResult result = Complete(*it, timeoutNs);
    if (result == VK_TIMEOUT) {
        return result;
    }
    *feedback = std::move(it->feedback);
    m_pictures.erase(it);
    return result;
}

}  // namespace

VkResult CreateEncodeContext(const VulkanDeviceContext* deviceContext, VkSharedBaseObj<IEncodeContext>& context) {
    if (deviceContext == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto created = std::make_shared<EncodeContext>(deviceContext);
    const VkResult result = created->CreateTimeline();
    if (result != VK_SUCCESS) {
        return result;
    }
    context = std::move(created);
    return VK_SUCCESS;
}

}  // namespace enc
}  // namespace video
}  // namespace vk
