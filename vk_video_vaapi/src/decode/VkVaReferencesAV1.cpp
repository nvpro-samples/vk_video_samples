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

#if VA_API_SUPPORT

#include <string>

#include "VkVaReferences.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

// get_relative_dist (AV1 7.12.2): 0 when the sequence does not code order hints.
int32_t RelativeDistance(const VADecPictureParameterBufferAV1& picture, uint32_t a, uint32_t b) {
    if (!picture.seq_info_fields.fields.enable_order_hint) {
        return 0;
    }
    const int32_t m = 1 << picture.order_hint_bits_minus_1;
    const int32_t diff = static_cast<int32_t>(a) - static_cast<int32_t>(b);
    return (diff & (m - 1)) - (diff & m);
}

}  // namespace

VAStatus VkVaAV1References::Build(VASurfaceID target, const VADecPictureParameterBufferAV1& picture, VkVaReferenceState* state) {
    *state = VkVaReferenceState();
    if (target == VA_INVALID_SURFACE) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const uint32_t frameType = picture.pic_info_fields.bits.frame_type;
    const bool intra = (frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) || (frameType == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY);
    for (uint32_t j = 0; !intra && (j < STD_VIDEO_AV1_REFS_PER_FRAME); j++) {
        if (picture.ref_frame_idx[j] >= STD_VIDEO_AV1_NUM_REF_FRAMES) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }

    // The eight reference frames before this picture refreshes them, entry i for ref_frame_map[i].
    // FFmpeg lists none for a shown key frame, which refreshes them all.
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        VvsDpbMapEntry& entry = state->entries[i];
        const VASurfaceID surface = picture.ref_frame_map[i];
        entry.surface = (surface == VA_INVALID_SURFACE) ? VVS_DPB_MAP_NO_SURFACE : surface;
        entry.flags = VVS_DPB_MAP_ENTRY_INHERIT_BIT;
    }
    state->entryCount = STD_VIDEO_AV1_NUM_REF_FRAMES;

    // The picture's own reference information (7.20): its frame type, order hint and the order
    // hints and sign bias of the references it names (5.9.2).
    StdVideoDecodeAV1ReferenceInfo& setup = state->setup.av1;
    setup.flags.disable_frame_end_update_cdf = picture.pic_info_fields.bits.disable_frame_end_update_cdf;
    setup.flags.segmentation_enabled = picture.seg_info.segment_info_fields.bits.enabled;
    setup.frame_type = static_cast<uint8_t>(frameType);
    setup.OrderHint = picture.order_hint;
    for (uint32_t j = 0; !intra && (j < STD_VIDEO_AV1_REFS_PER_FRAME); j++) {
        const uint8_t index = picture.ref_frame_idx[j];
        const uint32_t name = STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + j;
        state->referenceNameEntries[j] = static_cast<int8_t>(index);
        auto record = m_orderHints.find(picture.ref_frame_map[index]);
        if (record == m_orderHints.end()) {
            state->notes.emplace_back("reference name " + std::to_string(name) + " selects a picture this context never decoded");
            continue;
        }
        setup.SavedOrderHints[name] = record->second;
        if (RelativeDistance(picture, record->second, picture.order_hint) > 0) {
            setup.RefFrameSignBias |= static_cast<uint8_t>(1u << name);
        }
    }

    // An intra-only frame predicts from no reference, and still names each one with a reference frame that
    // holds a picture: the one its ref_frame_idx selects, else the first in ref_frame_map, as the samples'
    // parser does. Mesa ANV (26.2.4) reads the reference picture of every name of a frame other than a key
    // frame, and dereferences a name of -1 (no picture) while it does (genX_cmd_video.c, the AVP buffer
    // addresses): the decode crashes. The names change nothing in the picture's decode.
    if (frameType == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY) {
        int8_t first = -1;
        for (uint32_t i = 0; (first < 0) && (i < STD_VIDEO_AV1_NUM_REF_FRAMES); i++) {
            if (state->entries[i].surface != VVS_DPB_MAP_NO_SURFACE) {
                first = static_cast<int8_t>(i);
            }
        }
        for (uint32_t j = 0; (first >= 0) && (j < STD_VIDEO_AV1_REFS_PER_FRAME); j++) {
            const uint8_t index = picture.ref_frame_idx[j];
            const bool held = (index < STD_VIDEO_AV1_NUM_REF_FRAMES) && (state->entries[index].surface != VVS_DPB_MAP_NO_SURFACE);
            state->referenceNameEntries[j] = held ? static_cast<int8_t>(index) : first;
        }
    }

    // VA's frame size is the upscaled one (UpscaledWidth with superres), which the picture's
    // resources hold.
    state->codedExtent = {picture.frame_width_minus1 + 1u, picture.frame_height_minus1 + 1u};
    m_orderHints[target] = picture.order_hint;
    return VA_STATUS_SUCCESS;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
