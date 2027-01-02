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
 * VkVaH264Encode.h: the H.264 encode translator, from VA buffers to encode packets, and the decoder
 * model it runs.
 *
 * A VA encode client chooses the picture types and references and, with packed headers, writes the
 * SPS, PPS and slice headers itself. VA's parameter buffers list only the references of the current
 * picture (FFmpeg fills RefPicList0[0] and RefPicList1[0] alone), so which pictures stay in the DPB is
 * known from the slice headers' syntax: the sliding window and the memory management control
 * operations. The translator therefore runs an H.264 decoder's reference process on the client's
 * headers (VkVaH264DecoderModel) and gives the encode packet the whole reference state before each
 * picture, and the final reference lists by list initialisation and modification. It makes no Vulkan
 * call.
 *
 * Sources, in order of authority: the packed headers for every syntax element they carry (the
 * implementation writes its own parameter sets and slice headers, from the Std structures parsed out
 * of them); VA's parameter buffers for what only they carry (the input and reconstructed surfaces,
 * the coded buffer, rate control) and for every header the client does not pack.
 */

#ifndef VK_VA_H264_ENCODE_H_
#define VK_VA_H264_ENCODE_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_h264.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkVaEncodeInput.h"
#include "VkVaEncodeRate.h"
#include "VkVaH264Syntax.h"
#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

// A frame the decoder model holds as a reference.
struct VkVaH264DpbPicture {
    // The picture's key (VkVaPictureKey), and the surface the client reconstructed it into, by which VA
    // names it, until the client reuses or destroys that surface.
    uint32_t key = 0;
    uint32_t surface = VA_INVALID_SURFACE;
    uint32_t frameNum = 0;
    int32_t topPoc = 0;
    int32_t bottomPoc = 0;
    bool longTerm = false;
    uint32_t longTermFrameIdx = 0;
    StdVideoH264PictureType type = STD_VIDEO_H264_PICTURE_TYPE_P;
    uint32_t temporalId = 0;

    // PicOrderCnt() of a frame (8.2.1): the smaller field order count.
    int32_t Poc() const { return (topPoc < bottomPoc) ? topPoc : bottomPoc; }
};

// The parts of the H.264 decoding process that decide references, for frames: picture order counts
// (8.2.1, types 0 and 2), reference list initialisation and modification (8.2.4) and reference
// picture marking (8.2.5).
class VkVaH264DecoderModel {
   public:
    // A coded video sequence starts over, or a context starts: no reference and no history.
    void Reset();

    // 8.2.1: the field order counts of the picture the slice header begins.
    bool OrderCounts(const VkVaH264Sps& sps, const VkVaH264SliceHeader& header, int32_t* top, int32_t* bottom,
                     std::string* error) const;

    // The reference frames before the picture is coded, in the order they entered the DPB.
    const std::vector<VkVaH264DpbPicture>& Dpb() const { return m_dpb; }

    // 8.2.4: the slice's reference lists, num_ref_idx_lX_active_minus1 + 1 long, as indices into Dpb();
    // NoEntry where a list has fewer pictures than its active count.
    bool Lists(const VkVaH264Sps& sps, const VkVaH264SliceHeader& header, int32_t currPoc, std::vector<uint8_t> lists[2],
               std::string* error) const;

    // After the picture: its order count history, then 8.2.5 marking, which adds it to the DPB when it
    // is a reference. *marked is the picture as later pictures see it: long-term after MMCO 6, frame_num
    // and order counts reset after MMCO 5.
    bool Finish(const VkVaH264Sps& sps, const VkVaH264SliceHeader& header, uint32_t key, uint32_t surface, int32_t top,
                int32_t bottom, StdVideoH264PictureType type, VkVaH264DpbPicture* marked, std::string* error);

    // The client reuses or destroys the surface: VA no longer names the picture in it, which stays a
    // reference under its key. true when a reference was in it.
    bool ReleaseSurface(uint32_t surface);

   private:
    std::vector<VkVaH264DpbPicture> m_dpb;
    // 8.2.1.1: the previous reference picture's PicOrderCntMsb and pic_order_cnt_lsb.
    int32_t m_prevPocMsb = 0;
    int32_t m_prevPocLsb = 0;
    // 8.2.1.3: the previous picture's frame_num and FrameNumOffset, and whether it carried MMCO 5.
    uint32_t m_prevFrameNum = 0;
    uint32_t m_prevFrameNumOffset = 0;
    bool m_prevMmco5 = false;
    // MaxLongTermFrameIdx; -1 for "no long-term frame indices".
    int32_t m_maxLongTermFrameIdx = -1;
};

class VkVaH264EncodeTranslator {
   public:
    explicit VkVaH264EncodeTranslator(const VkVaEncodeConfig& config);

    // The encode packet of one picture. VA_STATUS_ERROR_INVALID_PARAMETER, with the reason in
    // *error, for a picture the driver cannot encode or whose buffers contradict each other; the
    // translator's state is then as it was before the picture.
    VAStatus Translate(const VkVaEncodeInput& input, enc::EncodePacket* packet, std::string* error);

    // A surface the client destroyed: VA no longer names the reference in it.
    void Forget(VASurfaceID surface);

    // What the translator derived rather than read, for the traces: one line per note, cleared by
    // each Translate.
    const std::vector<std::string>& Notes() const { return m_notes; }

   private:
    VkVaEncodeConfig m_config;
    std::map<uint32_t, VkVaH264Sps> m_sps;
    std::map<uint32_t, VkVaH264Pps> m_pps;
    VkVaH264DecoderModel m_model;
    std::shared_ptr<const enc::EncodeParameterSets> m_parameterSets;
    VkVaEncodeRate m_rate;
    VkVaEncodeRate m_rateSent;
    bool m_sessionStarted = false;
    bool m_haveSequence = false;
    VAEncSequenceParameterBufferH264 m_sequence = {};
    // The coded sequence's temporal layers, and the pictures coded since its IDR picture.
    VkVaTemporalLayers m_layers;
    uint64_t m_sinceIdr = 0;
    uint32_t m_pictureCount = 0;
    std::vector<std::string> m_notes;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_H264_ENCODE_H_
