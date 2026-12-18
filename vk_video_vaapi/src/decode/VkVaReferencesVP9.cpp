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

#include "VkVaReferences.h"

namespace vk {
namespace video {
namespace vaapi {

VAStatus VkVaVP9References::Build(VASurfaceID target, const VADecPictureParameterBufferVP9& picture, VkVaReferenceState* state) {
    *state = VkVaReferenceState();
    if (target == VA_INVALID_SURFACE) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // The eight reference frames before this picture refreshes them, entry i for reference_frames[i].
    for (uint32_t i = 0; i < STD_VIDEO_VP9_NUM_REF_FRAMES; i++) {
        const VASurfaceID surface = picture.reference_frames[i];
        state->entries[i].surface = (surface == VA_INVALID_SURFACE) ? VVS_DPB_MAP_NO_SURFACE : surface;
    }
    state->entryCount = STD_VIDEO_VP9_NUM_REF_FRAMES;

    // An inter frame names LAST, GOLDEN and ALTREF by their reference_frames index; a key frame and
    // an intra-only frame name none.
    const bool intra = (picture.pic_fields.bits.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY) || picture.pic_fields.bits.intra_only;
    if (!intra) {
        state->referenceNameEntries[0] = static_cast<int8_t>(picture.pic_fields.bits.last_ref_frame);
        state->referenceNameEntries[1] = static_cast<int8_t>(picture.pic_fields.bits.golden_ref_frame);
        state->referenceNameEntries[2] = static_cast<int8_t>(picture.pic_fields.bits.alt_ref_frame);
    }
    state->codedExtent = {picture.frame_width, picture.frame_height};
    return VA_STATUS_SUCCESS;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
