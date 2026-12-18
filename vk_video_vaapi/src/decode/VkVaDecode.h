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
 * VkVaDecode.h: a VA decode picture as a decode packet.
 *
 * A translator, one per VA decode context, turns the buffers of each picture the application renders
 * into a VkVaDecodeJob: the decode packet (vkvideo_parser/VkVideoDecodePacket.h) with the Vulkan
 * structures it points at, the bytes the decode reads, and the format of the picture's sequence. It
 * makes no Vulkan call. The packet names VA surfaces; the backend replaces them with surfaces of its
 * decode device and copies the bytes into a bitstream buffer.
 *
 * The parameter sets go inline (VK_KHR_video_maintenance2): the translator builds the Std sequence
 * and picture parameter sets of every picture from its VA parameters and chains them to the codec
 * picture information, so the session needs no parameters object. VA has no parameter set ids; every
 * picture uses id 0. The H.264 and H.265 slice data carry their NAL units with no start code; the
 * bytes of the job put a three-byte start code before each slice, and the slice offsets point at it.
 *
 * What VA does not send, and how each value is found, is in the field tables of the design's
 * research/decode-h264-h265-mapping.md and research/decode-av1-vp9-mapping.md.
 */

#ifndef VK_VA_DECODE_H_
#define VK_VA_DECODE_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "VkVaReferences.h"
#include "vkvideo_parser/VkVideoDecodeDevice.h"
#include "vkvideo_parser/VkVideoDecodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

// One buffer of a VA picture: what the application created and rendered.
struct VkVaBufferView {
    VABufferType type = VAPictureParameterBufferType;
    uint32_t elementSize = 0;
    uint32_t numElements = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;  // elementSize * numElements, the bytes data holds
};

struct VkVaH264Picture {
    StdVideoH264SequenceParameterSet sps;
    StdVideoH264PictureParameterSet pps;
    StdVideoH264ScalingLists scalingLists;
    StdVideoDecodeH264PictureInfo std;
    VkVideoDecodeH264InlineSessionParametersInfoKHR inlineParameters;
    VkVideoDecodeH264PictureInfoKHR info;
};

struct VkVaH265Picture {
    StdVideoH265VideoParameterSet vps;
    StdVideoH265SequenceParameterSet sps;
    StdVideoH265PictureParameterSet pps;
    StdVideoH265ProfileTierLevel profileTierLevel;
    StdVideoH265DecPicBufMgr decPicBufMgr;
    StdVideoH265ScalingLists scalingLists;
    // VA resolves the short-term and long-term sets of the SPS into its reference flags and sends
    // only their count: the driver reads the count, and these hold zeros.
    StdVideoH265ShortTermRefPicSet shortTermRefPicSets[STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS];
    StdVideoH265LongTermRefPicsSps longTermRefPicsSps;
    StdVideoDecodeH265PictureInfo std;
    VkVideoDecodeH265InlineSessionParametersInfoKHR inlineParameters;
    VkVideoDecodeH265PictureInfoKHR info;
};

struct VkVaAV1Picture {
    StdVideoAV1SequenceHeader sequence;
    StdVideoAV1ColorConfig colorConfig;
    StdVideoAV1TimingInfo timingInfo;
    StdVideoDecodeAV1PictureInfo std;
    StdVideoAV1TileInfo tileInfo;
    uint16_t miColStarts[STD_VIDEO_AV1_MAX_TILE_COLS + 1];
    uint16_t miRowStarts[STD_VIDEO_AV1_MAX_TILE_ROWS + 1];
    uint16_t widthInSbsMinus1[STD_VIDEO_AV1_MAX_TILE_COLS];
    uint16_t heightInSbsMinus1[STD_VIDEO_AV1_MAX_TILE_ROWS];
    StdVideoAV1Quantization quantization;
    StdVideoAV1Segmentation segmentation;
    StdVideoAV1LoopFilter loopFilter;
    StdVideoAV1CDEF cdef;
    StdVideoAV1LoopRestoration loopRestoration;
    StdVideoAV1GlobalMotion globalMotion;
    StdVideoAV1FilmGrain filmGrain;
    VkVideoDecodeAV1InlineSessionParametersInfoKHR inlineParameters;
    VkVideoDecodeAV1PictureInfoKHR info;
};

struct VkVaVP9Picture {
    StdVideoDecodeVP9PictureInfo std;
    StdVideoVP9ColorConfig colorConfig;
    StdVideoVP9LoopFilter loopFilter;
    StdVideoVP9Segmentation segmentation;
    VkVideoDecodeVP9PictureInfoKHR info;
};

// The decode of one VA picture. The packet points into the job, so a job is never copied or moved.
struct VkVaDecodeJob {
    VkVaDecodeJob() = default;
    VkVaDecodeJob(const VkVaDecodeJob&) = delete;
    VkVaDecodeJob& operator=(const VkVaDecodeJob&) = delete;

    // The sequence the picture belongs to: a change recreates the decode context's session.
    vk::video::dec::DecodeFormat format;
    // Surfaces are VA surface ids. bitstream.buffer is empty: the backend fills it from bytes.
    vk::video::dec::DecodePacket packet;
    VkVaReferenceState references;
    // The bytes the decode reads, from offset 0; the backend pads them with zeros to the device's
    // bitstream size alignment.
    std::vector<uint8_t> bytes;
    // H.264 and H.265: the offset of each slice's start code. AV1: each tile's offset and size.
    std::vector<uint32_t> offsets;
    std::vector<uint32_t> sizes;

    VkVaH264Picture h264 = {};
    VkVaH265Picture h265 = {};
    VkVaAV1Picture av1 = {};
    VkVaVP9Picture vp9 = {};
};

class VkVaDecodeTranslator {
   public:
    // The translator of a VA decode profile; nullptr for a profile no translator decodes.
    static std::unique_ptr<VkVaDecodeTranslator> Create(VAProfile profile);

    virtual ~VkVaDecodeTranslator() = default;

    // The decode of the picture the application rendered into target, from its buffers in the
    // order it rendered them. targetExtent is the size the application created target with.
    // VA_STATUS_ERROR_INVALID_PARAMETER for buffers that describe no picture;
    // VA_STATUS_ERROR_UNIMPLEMENTED for a picture Vulkan cannot decode (H.264 slice groups).
    virtual VAStatus Translate(VASurfaceID target, VkExtent2D targetExtent, const std::vector<VkVaBufferView>& buffers,
                               VkVaDecodeJob* job) = 0;

    // The application destroyed the surface: what the translator kept for it goes.
    virtual void Forget(VASurfaceID surface) = 0;
};

// The elements of a slice parameter buffer of type Parameters, each with the slice data buffer that
// carries its bytes: the k-th slice parameter buffer goes with the k-th slice data buffer, as
// applications render them in pairs, except that a picture with a single slice data buffer has all its
// slices in it (Chromium's AV1 decoder renders one parameter buffer per tile and one data buffer for the
// frame).
template <typename Parameters>
struct VkVaSliceElement {
    const Parameters* parameters = nullptr;
    const VkVaBufferView* data = nullptr;  // nullptr when the application rendered no slice data
};

// Collects the slice parameter elements of buffers. minimumSize is the smallest element the
// translator reads (a base structure whose extension the application may send instead).
template <typename Parameters>
std::vector<VkVaSliceElement<Parameters>> VkVaCollectSlices(const std::vector<VkVaBufferView>& buffers, size_t minimumSize,
                                                            std::vector<Parameters>* storage) {
    std::vector<const VkVaBufferView*> parameterBuffers;
    std::vector<const VkVaBufferView*> dataBuffers;
    for (const VkVaBufferView& buffer : buffers) {
        if ((buffer.type == VASliceParameterBufferType) && (buffer.elementSize >= minimumSize)) {
            parameterBuffers.push_back(&buffer);
        } else if (buffer.type == VASliceDataBufferType) {
            dataBuffers.push_back(&buffer);
        }
    }
    std::vector<const VkVaBufferView*> dataOf;
    storage->clear();
    for (size_t k = 0; k < parameterBuffers.size(); k++) {
        const VkVaBufferView& buffer = *parameterBuffers[k];
        for (uint32_t i = 0; i < buffer.numElements; i++) {
            Parameters element = {};
            memcpy(&element, buffer.data + static_cast<size_t>(i) * buffer.elementSize,
                   std::min(sizeof(element), static_cast<size_t>(buffer.elementSize)));
            storage->push_back(element);
            dataOf.push_back((dataBuffers.size() == 1) ? dataBuffers[0] : (k < dataBuffers.size()) ? dataBuffers[k] : nullptr);
        }
    }
    std::vector<VkVaSliceElement<Parameters>> slices(storage->size());
    for (size_t i = 0; i < storage->size(); i++) {
        slices[i].parameters = &(*storage)[i];
        slices[i].data = dataOf[i];
    }
    return slices;
}

// The first buffer of a type whose element holds at least minimumSize bytes; nullptr for none.
const VkVaBufferView* VkVaFindBuffer(const std::vector<VkVaBufferView>& buffers, VABufferType type, size_t minimumSize);

// Appends a slice's NAL unit to bytes behind a three-byte start code, and its offset to offsets. A
// start code the application left in front of the NAL unit is dropped. sliceDataFlag is VA's: a
// slice in several parts (BEGIN, MIDDLE, END) gets one start code, before its first part.
// Returns false for a slice that lies outside its data buffer.
bool VkVaAppendSlice(const VkVaBufferView& data, uint32_t offset, uint32_t size, uint32_t sliceDataFlag,
                     std::vector<uint8_t>* bytes, std::vector<uint32_t>* offsets);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_DECODE_H_
