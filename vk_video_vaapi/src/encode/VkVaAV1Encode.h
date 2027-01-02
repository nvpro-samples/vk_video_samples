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
 * VkVaAV1Encode.h: the AV1 encode translator, from VA buffers to encode packets, and the reference
 * model it runs.
 *
 * A VA AV1 encode client chooses each frame's type, its refresh_frame_flags and the reference frame
 * each name selects, and with packed headers writes the sequence header and the frame header itself.
 * The translator keeps the eight reference frames as a decoder does (VkVaAV1DecoderModel: the
 * reference frame update process, 7.20, and show_existing_frame of a key frame, 7.21), gives the
 * encode packet the pictures they hold and the frame's reference names, and replaces the client's
 * sequence header by the implementation's in the output; the implementation writes the frame header
 * and the tile groups. It makes no Vulkan call.
 *
 * Sources, in order of authority: the packed headers for every syntax element they carry; VA's
 * parameter buffers for what only they carry (the input and reconstructed surfaces, the coded
 * buffer, the reference search controls, the tile groups, rate control) and for every header the
 * client does not pack. A packed OBU_FRAME that carries only a frame header, as Chromium writes it,
 * is a frame header.
 */

#ifndef VK_VA_AV1_ENCODE_H_
#define VK_VA_AV1_ENCODE_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_av1.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "VkVaAV1Syntax.h"
#include "VkVaEncodeInput.h"
#include "VkVaEncodeRate.h"
#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

// A frame's segment ids (SegmentIds, which a decoder saves with the frame, 7.20): one id from 0 to 7 per
// block of `block` pixels, `grid` blocks over the frame, row by row.
struct VkVaAV1SegmentIds {
    uint32_t block = 0;
    VkExtent2D grid = {};
    std::vector<uint8_t> ids;
};

// A frame one or more of the eight reference frames hold, with what its reference information records.
struct VkVaAV1Frame {
    // The frame's key (VkVaPictureKey), and the surface the client reconstructed it into, by which VA
    // names it, until the client reuses or destroys that surface.
    uint32_t key = 0;
    uint32_t surface = VA_INVALID_SURFACE;
    VkVaAV1RefFrame syntax;
    bool disableFrameEndUpdateCdf = false;
    bool segmentationEnabled = false;
    // The frame's segment ids; null when every block is segment 0.
    std::shared_ptr<const VkVaAV1SegmentIds> segmentIds;
    // The order hints of the references the frame named, by reference name, and its sign bias: what
    // a decoder saves with it (7.20).
    uint8_t savedOrderHints[STD_VIDEO_AV1_NUM_REF_FRAMES] = {};
    uint8_t refFrameSignBias = 0;
};

class VkVaAV1DecoderModel {
   public:
    // A context starts: no reference frame holds a frame.
    void Reset() { *this = VkVaAV1DecoderModel(); }

    const VkVaAV1Frame& Frame(uint32_t index) const { return m_frames[index]; }
    // The reference frames as the frame header syntax reads them.
    void RefFrames(VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES]) const;

    // 7.20: the reference frames refreshFrameFlags names hold the frame.
    void Refresh(uint32_t refreshFrameFlags, const VkVaAV1Frame& frame);

    // A frame header that only shows a reference frame: a key frame refreshes every reference frame
    // (7.21).
    void ShowExisting(uint32_t index);

    // The client reuses or destroys the surface: VA no longer names the frame in it, which the
    // reference frames keep under its key. true when a reference frame held it.
    bool ReleaseSurface(uint32_t surface);

   private:
    VkVaAV1Frame m_frames[STD_VIDEO_AV1_NUM_REF_FRAMES];
};

class VkVaAV1EncodeTranslator {
   public:
    explicit VkVaAV1EncodeTranslator(const VkVaEncodeConfig& config);

    // The encode packet of one frame. VA_STATUS_ERROR_INVALID_PARAMETER, with the reason in *error,
    // for a frame the driver cannot encode or whose buffers contradict each other; the translator's
    // state is then as it was before the frame.
    VAStatus Translate(const VkVaEncodeInput& input, enc::EncodePacket* packet, std::string* error);

    // A surface the client destroyed: VA no longer names the reference frame in it.
    void Forget(VASurfaceID surface);

    // What the translator derived rather than read, for the traces: one line per note, cleared by
    // each Translate.
    const std::vector<std::string>& Notes() const { return m_notes; }

   private:
    VkVaEncodeConfig m_config;
    bool m_haveSequenceHeader = false;
    VkVaAV1SequenceHeader m_sequenceHeader;
    VkVaAV1DecoderModel m_model;
    std::shared_ptr<const enc::EncodeParameterSets> m_parameterSets;
    VkVaEncodeRate m_rate;
    VkVaEncodeRate m_rateSent;
    bool m_sessionStarted = false;
    bool m_haveSequence = false;
    VAEncSequenceParameterBufferAV1 m_sequence = {};
    uint32_t m_pictureCount = 0;
    std::vector<std::string> m_notes;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_AV1_ENCODE_H_
