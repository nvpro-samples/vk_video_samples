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
 * VkVaReferences.h: the reference state of one VA picture, as the entries of a decode packet.
 *
 * VA names every reference by surface and lists the whole reference state with each picture. A
 * builder, one per context and codec, turns those lists into the decode packet's reference entries
 * (VvsDpbMapEntry: a surface or none, flags, H.264 frame_idx and field order counts, the H.265
 * PicOrderCntVal) and names. It keeps a record of what each surface last decoded in its context, for
 * what VA does not resend and to tell a real reference from a gap. DPB slots and the H.264 Std
 * reference flags are not chosen here: the slot mapper (vvs_dpb_map.h) derives them.
 *
 * Forms of a reference with no decoded picture, all reported as VVS_DPB_MAP_NO_SURFACE with
 * VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT:
 *  - H.264 VA_PICTURE_H264_NON_EXISTING (libva 2.24 and later; GStreamer sets it with any libva);
 *  - a reference entry naming VA_INVALID_SURFACE (Chromium's frame_num gap frames);
 *  - a surface this context never decoded (FFmpeg's frame_num gap frames on a fresh surface, H.265
 *    pictures FFmpeg generates for missing references);
 *  - H.264: an entry on a decoded surface that does not describe the picture the surface holds
 *    (FFmpeg 7.1 and later list gap frames on the surface of the reference before the gap).
 *
 * H.264 MMCO5 (8.2.1): FFmpeg lists a picture that carried memory_management_control_operation 5
 * with frame_idx 0 and its POCs from before the reset. The builder recognises it by its surface's
 * record and gives the reset POCs, which NvVideoParser and the specification use.
 *
 * H.264 LongTermFrameIdx: va.h does not define VAPictureH264::frame_idx. For a long-term reference
 * FFmpeg sends its LongTermFrameIdx, Chromium its frame_num. The builder reads the index from the
 * dec_ref_pic_marking() that assigns it (8.2.5): an IDR picture's long_term_reference_flag, and
 * memory_management_control_operation 6 for the current picture or 3 for a short-term one. It keeps
 * the index with the surface's record and gives it to every long-term entry of the surface; a
 * client's frame_idx counts only for a picture whose marking the builder never read.
 *
 * H.265 RefPicSetLtCurr follows the order of the slice header's long-term entries (8.3.2), which VA
 * does not list. The builder reads those entries from a slice's header, skipping a short-term set
 * the slice codes by VA's st_rps_bits. An entry that names an SPS candidate (lt_idx_sps) has its POC
 * in the SPS, which VA does not send: the builder places such a picture when it is the only one the
 * slice's own entries leave. Otherwise the order comes from a P or B slice's RefPicList0 when the
 * slice does not modify its lists.
 *
 * AV1 and VP9 list the eight reference frames (ref_frame_map, reference_frames) before the picture
 * refreshes them, and select the references by index: the builder lists the eight as entries 0 to 7
 * and names them by those indices. An AV1 reference keeps the reference information its own decode
 * set up (VVS_DPB_MAP_ENTRY_INHERIT_BIT). An intra frame's SavedOrderHints are written as zeros:
 * the motion field projection (AV1 7.9.2) never reads an intra reference's, and VA does not show
 * the show_existing_frame headers that decide what the decoding process leaves in them.
 */

#ifndef VK_VA_REFERENCES_H_
#define VK_VA_REFERENCES_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_dec_av1.h>
#include <va/va_dec_hevc.h>
#include <va/va_dec_vp9.h>
#include <vk_video/vulkan_video_codec_av1std_decode.h>
#include <vk_video/vulkan_video_codec_h264std_decode.h>
#include <vk_video/vulkan_video_codec_h265std_decode.h>
#include <vk_video/vulkan_video_codec_vp9std_decode.h>

#include "vkvideo_dpb/vvs_dpb_map.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

// One picture's reference state, in the decode packet's form: entries are
// vk::video::dec::PacketReference (a VvsDpbMapEntry), and the names follow PacketNames.
struct VkVaReferenceState {
    uint32_t entryCount = 0;
    VvsDpbMapEntry entries[VVS_DPB_MAP_MAX_ENTRIES] = {};

    // H.265 RefPicSetStCurrBefore, StCurrAfter and LtCurr in specification order, as entry indices;
    // VVS_DPB_MAP_NO_ENTRY past the end of each list.
    uint8_t h265StCurrBefore[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265StCurrAfter[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265LtCurr[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    // AV1 LAST_FRAME .. ALTREF_FRAME, VP9 LAST, GOLDEN, ALTREF: the entry each name selects, -1 for none.
    int8_t referenceNameEntries[VVS_DPB_MAP_MAX_REFERENCE_NAMES];

    // The picture's own reference information: DecodePacket::setup.pStdReferenceInfo points here.
    union {
        StdVideoDecodeH264ReferenceInfo h264;
        StdVideoDecodeH265ReferenceInfo h265;
        StdVideoDecodeAV1ReferenceInfo av1;
    } setup = {};
    bool secondField = false;         // H.264: the second field of the frame its target holds
    VkExtent2D codedExtent = {0, 0};  // AV1, VP9: the size the picture is coded at

    // What the builder derived rather than read, for the traces.
    std::vector<std::string> notes;

    VkVaReferenceState() {
        memset(h265StCurrBefore, VVS_DPB_MAP_NO_ENTRY, sizeof(h265StCurrBefore));
        memset(h265StCurrAfter, VVS_DPB_MAP_NO_ENTRY, sizeof(h265StCurrAfter));
        memset(h265LtCurr, VVS_DPB_MAP_NO_ENTRY, sizeof(h265LtCurr));
        memset(referenceNameEntries, -1, sizeof(referenceNameEntries));
    }
};

// An H.264 slice as the application renders it: its parameters and the slice data buffer that
// carries its NAL unit, at parameters->slice_data_offset.
struct VkVaH264Slice {
    const VASliceParameterBufferH264* parameters = nullptr;
    const uint8_t* data = nullptr;  // nullptr when the application rendered no slice data
    size_t dataSize = 0;
};

class VkVaH264References {
   public:
    // The references of the picture the context decodes into target. Records the picture as its
    // target's last decode, and the LongTermFrameIdx its slices' dec_ref_pic_marking() assigns.
    // Returns VA_STATUS_ERROR_INVALID_PARAMETER for a picture VA cannot describe (no target).
    VAStatus Build(VASurfaceID target, const VAPictureParameterBufferH264& picture, const VkVaH264Slice* slices, size_t sliceCount,
                   VkVaReferenceState* state);

    // The application destroyed the surface, or the session restarts: forget its decodes.
    void Forget(VASurfaceID surface) { m_records.erase(surface); }
    void Reset() { m_records.clear(); }

   private:
    struct Record {
        uint32_t frameNum = 0;  // 0 once a listing shows the picture's MMCO5
        int32_t poc[2] = {0, 0};
        int32_t resetPoc[2] = {0, 0};  // its POCs after an MMCO5 (8.2.1)
        bool reset = false;            // a listing showed its MMCO5
        uint32_t fields = 0;           // VA_PICTURE_H264_TOP_FIELD | _BOTTOM_FIELD decoded into the surface
        bool reference = false;
        int32_t longTermFrameIdx = -1;  // the LongTermFrameIdx its marking assigned, -1 for none read
    };
    std::unordered_map<uint32_t, Record> m_records;
    VASurfaceID m_lastTarget = VA_INVALID_SURFACE;
    uint32_t m_lastParity = 0;  // the field the last picture decoded, 0 for a frame
};

// An H.265 slice as the application renders it: its parameters and the slice data buffer that
// carries its NAL unit, at parameters->slice_data_offset.
struct VkVaH265Slice {
    const VASliceParameterBufferHEVC* parameters = nullptr;
    const uint8_t* data = nullptr;  // nullptr when the application rendered no slice data
    size_t dataSize = 0;
};

class VkVaH265References {
   public:
    // The references of the picture the context decodes into target, and its RefPicSet names.
    // Returns VA_STATUS_ERROR_INVALID_PARAMETER when a RefPicSet list exceeds its eight entries.
    VAStatus Build(VASurfaceID target, const VAPictureParameterBufferHEVC& picture, const VkVaH265Slice* slices, size_t sliceCount,
                   VkVaReferenceState* state);

    void Forget(VASurfaceID surface) { m_decoded.erase(surface); }
    void Reset() { m_decoded.clear(); }

   private:
    std::unordered_map<uint32_t, int32_t> m_decoded;  // surface -> PicOrderCntVal of its last decode
};

class VkVaAV1References {
   public:
    // The references of the picture the context decodes into target, VA's current_frame: the
    // picture before film grain, which later pictures reference. Returns
    // VA_STATUS_ERROR_INVALID_PARAMETER for a ref_frame_idx out of range.
    VAStatus Build(VASurfaceID target, const VADecPictureParameterBufferAV1& picture, VkVaReferenceState* state);

    void Forget(VASurfaceID surface) { m_orderHints.erase(surface); }
    void Reset() { m_orderHints.clear(); }

   private:
    std::unordered_map<uint32_t, uint8_t> m_orderHints;  // surface -> OrderHint of its last decode (RefOrderHint)
};

class VkVaVP9References {
   public:
    // The references of the picture the context decodes into target. The slot mapper keeps each
    // reference's coded size, so VP9 needs no record of its own.
    VAStatus Build(VASurfaceID target, const VADecPictureParameterBufferVP9& picture, VkVaReferenceState* state);
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_REFERENCES_H_
