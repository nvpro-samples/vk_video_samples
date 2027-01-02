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
 * VkVaH265Encode.h: the H.265 encode translator, from VA buffers to encode packets, and the decoder
 * model it runs.
 *
 * A VA encode client chooses the picture types and references and, with packed headers, writes the
 * VPS, SPS, PPS and slice segment headers itself. Each slice segment header carries the picture's
 * reference picture set, which names every picture that stays a reference, those the picture uses
 * and those kept for later pictures. The translator runs an H.265 decoder's reference process on the
 * client's headers (VkVaH265DecoderModel: 8.3.1 order counts, 8.3.2 the reference picture set, 8.3.4
 * the reference lists) and gives the encode packet the reference state the set leaves, the final
 * reference lists and the nal_unit_type the client chose. It makes no Vulkan call.
 *
 * Sources, in order of authority: the packed headers for every syntax element they carry; VA's
 * parameter buffers for what only they carry (the input and reconstructed surfaces, the coded
 * buffer, rate control) and for every header the client does not pack. A client that packs no
 * slice header gets the reference picture set VA's reference_frames and reference lists imply.
 */

#ifndef VK_VA_H265_ENCODE_H_
#define VK_VA_H265_ENCODE_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_hevc.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkVaEncodeInput.h"
#include "VkVaEncodeRate.h"
#include "VkVaH265Syntax.h"
#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

// A picture the decoder model holds in its DPB as a short-term reference.
struct VkVaH265DpbPicture {
    // The picture's key (VkVaPictureKey), and the surface the client reconstructed it into, by which VA
    // names it, until the client reuses or destroys that surface.
    uint32_t key = 0;
    uint32_t surface = VA_INVALID_SURFACE;
    int32_t poc = 0;
    StdVideoH265PictureType type = STD_VIDEO_H265_PICTURE_TYPE_P;
    uint32_t temporalId = 0;
    uint32_t nalUnitType = 0;
};

// A picture's reference picture set applied to the DPB (8.3.2): indices into Dpb(), in the order
// the set lists them.
struct VkVaH265RefSets {
    std::vector<uint8_t> stCurrBefore;
    std::vector<uint8_t> stCurrAfter;
    std::vector<uint8_t> stFoll;
};

// The parts of the H.265 decoding process that decide references, for one layer without long-term
// pictures: picture order counts (8.3.1), the reference picture set (8.3.2) and the reference
// lists (8.3.4).
class VkVaH265DecoderModel {
   public:
    // An end of sequence: the next IRAP picture starts a coded video sequence (NoRaslOutputFlag 1).
    void EndOfSequence() { m_noRaslOutput = true; }

    // 8.3.1: PicOrderCntVal of the picture the slice segment header begins. Its
    // slice_pic_order_cnt_lsb is below MaxPicOrderCntLsb, as the parser reads it and as SliceFromVa
    // takes it from VA's order count.
    int32_t OrderCount(const VkVaH265Sps& sps, const VkVaH265SliceHeader& header) const;

    // 8.3.2: the picture's reference picture set applied to the DPB. A picture the set does not list
    // stops being a reference and leaves the DPB; *sets names those it lists. A picture the set
    // keeps for later that the DPB does not hold is noted, not refused (8.3.2 allows it).
    bool ApplyRps(const VkVaH265SliceHeader& header, int32_t poc, VkVaH265RefSets* sets, std::vector<std::string>* notes,
                  std::string* error);

    // The reference pictures after ApplyRps, in the order they entered the DPB.
    const std::vector<VkVaH265DpbPicture>& Dpb() const { return m_dpb; }

    // 8.3.4: the slice's final reference lists, num_ref_idx_lX_active_minus1 + 1 long, as indices into
    // Dpb().
    bool Lists(const VkVaH265SliceHeader& header, const VkVaH265RefSets& sets, std::vector<uint8_t> lists[2],
               std::string* error) const;

    // After the picture: it enters the DPB as a short-term reference, and its order count becomes the
    // history when it is a TemporalId 0 picture that is not a leading or sub-layer non-reference one.
    void Finish(const VkVaH265SliceHeader& header, uint32_t key, uint32_t surface, int32_t poc, StdVideoH265PictureType type);

    // The client reuses or destroys the surface: VA no longer names the picture in it, which stays a
    // reference under its key. true when a reference was in it.
    bool ReleaseSurface(uint32_t surface);

    // NoRaslOutputFlag (8.1.3) of an IRAP picture: an IDR or BLA picture, or a CRA picture that starts
    // the bitstream or follows an end of sequence. false for other pictures.
    bool NoRaslOutputFlag(const VkVaH265SliceHeader& header) const;

   private:
    std::vector<VkVaH265DpbPicture> m_dpb;
    // prevTid0Pic's PicOrderCntVal (8.3.1).
    int32_t m_prevTid0Poc = 0;
    // The next IRAP picture has NoRaslOutputFlag 1: the first picture, or the first after an end of
    // sequence.
    bool m_noRaslOutput = true;
};

class VkVaH265EncodeTranslator {
   public:
    explicit VkVaH265EncodeTranslator(const VkVaEncodeConfig& config);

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
    std::map<uint32_t, VkVaH265Vps> m_vps;
    std::map<uint32_t, VkVaH265Sps> m_sps;
    std::map<uint32_t, VkVaH265Pps> m_pps;
    VkVaH265DecoderModel m_model;
    std::shared_ptr<const enc::EncodeParameterSets> m_parameterSets;
    VkVaEncodeRate m_rate;
    VkVaEncodeRate m_rateSent;
    bool m_sessionStarted = false;
    bool m_haveSequence = false;
    VAEncSequenceParameterBufferHEVC m_sequence = {};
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

#endif  // VK_VA_H265_ENCODE_H_
