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
 * vkva-decode-lists <capture> [-o <lists>]: the final reference lists an H.264 or H.265 VA decode
 * client gave each picture, or the order hints of the frames an AV1 frame's reference names select,
 * device-free.
 *
 * A VA decode client builds the lists itself and hands them to the driver in each slice's
 * RefPicList0 and RefPicList1. For a header-only stream made from an encode capture
 * (vkva-encode-replay --header-stream), decoded by a client through the capture driver, these are
 * the lists that client's decoder derives from the encode client's slice headers: an oracle for the
 * encode translator's lists, which vkva-encode-replay --lists writes in the same form. One line per
 * picture, "pic <n> l0=[..] l1=[..]", each reference as its order count relative to the picture's,
 * "L" after a long-term one, "-" for an entry with no picture; the lists of the picture's first slice,
 * at its active counts. AV1: "pic <n> names=[..]", the order hints of LAST to ALTREF, empty for an
 * intra frame.
 */

#if VA_API_SUPPORT

#include <va/va.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "VkVaTrace.h"

using namespace vk::video::vaapi;

namespace {

bool IsHevc(int32_t profile) {
    return (profile == VAProfileHEVCMain) || (profile == VAProfileHEVCMain10) || (profile == VAProfileHEVCMain12) ||
           (profile == VAProfileHEVCMain422_10) || (profile == VAProfileHEVCMain444) || (profile == VAProfileHEVCMain444_10);
}

bool IsAV1(int32_t profile) { return (profile == VAProfileAV1Profile0) || (profile == VAProfileAV1Profile1); }

// An AV1 frame's reference names: ref_frame_idx selects the reference frame of each, ref_frame_map
// the surface it holds, whose order hint the frame that decoded into it had.
bool WriteAV1(FILE* out, uint32_t index, const VkVaTraceRecord& r, std::map<VASurfaceID, uint32_t>* orderHints) {
    VADecPictureParameterBufferAV1 picture = {};
    bool havePicture = false;
    for (const VkVaTraceBuffer& b : r.buffers) {
        if ((b.type == VAPictureParameterBufferType) && (b.bytes.size() >= sizeof(picture))) {
            memcpy(&picture, b.bytes.data(), sizeof(picture));
            havePicture = true;
        }
    }
    if (!havePicture) {
        return false;
    }
    const uint32_t frameType = picture.pic_info_fields.bits.frame_type;
    fprintf(out, "pic %u names=[", index);
    if ((frameType != 0) && (frameType != 2)) {
        for (uint32_t j = 0; j < 7; j++) {
            const VASurfaceID surface =
                (picture.ref_frame_idx[j] < 8) ? picture.ref_frame_map[picture.ref_frame_idx[j]] : VA_INVALID_SURFACE;
            const auto hint = orderHints->find(surface);
            if (hint == orderHints->end()) {
                fprintf(out, "%s-", j ? "," : "");
            } else {
                fprintf(out, "%s%u", j ? "," : "", hint->second);
            }
        }
    }
    fprintf(out, "]\n");
    (*orderHints)[r.target] = picture.order_hint;
    return true;
}

// An H.264 picture's lists: RefPicList0 and RefPicList1 of its first slice name the pictures.
bool WriteH264(FILE* out, uint32_t index, const VkVaTraceRecord& r) {
    VAPictureParameterBufferH264 picture = {};
    VASliceParameterBufferH264 slice = {};
    bool havePicture = false;
    bool haveSlice = false;
    for (const VkVaTraceBuffer& b : r.buffers) {
        if ((b.type == VAPictureParameterBufferType) && (b.bytes.size() >= sizeof(picture))) {
            memcpy(&picture, b.bytes.data(), sizeof(picture));
            havePicture = true;
        } else if ((b.type == VASliceParameterBufferType) && !haveSlice && (b.elementSize >= sizeof(slice))) {
            memcpy(&slice, b.bytes.data(), sizeof(slice));
            haveSlice = true;
        }
    }
    if (!havePicture || !haveSlice) {
        return false;
    }
    const int32_t poc = picture.CurrPic.TopFieldOrderCnt;
    // slice_type: 0 P, 1 B, 2 I (modulo 5).
    const uint32_t type = slice.slice_type % 5;
    const uint32_t counts[2] = {(type == 0 || type == 1) ? slice.num_ref_idx_l0_active_minus1 + 1u : 0u,
                                (type == 1) ? slice.num_ref_idx_l1_active_minus1 + 1u : 0u};
    fprintf(out, "pic %u", index);
    for (uint32_t x = 0; x < 2; x++) {
        const VAPictureH264* list = x ? slice.RefPicList1 : slice.RefPicList0;
        fprintf(out, " l%u=[", x);
        for (uint32_t i = 0; i < counts[x] && i < 32; i++) {
            const VAPictureH264& ref = list[i];
            if ((ref.picture_id == VA_INVALID_SURFACE) || (ref.flags & VA_PICTURE_H264_INVALID)) {
                fprintf(out, "%s-", i ? "," : "");
            } else {
                fprintf(out, "%s%d%s", i ? "," : "", ref.TopFieldOrderCnt - poc,
                        (ref.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) ? "L" : "");
            }
        }
        fprintf(out, "]");
    }
    fprintf(out, "\n");
    return true;
}

// An H.265 picture's lists: RefPicList[0] and RefPicList[1] of its first slice index ReferenceFrames.
bool WriteH265(FILE* out, uint32_t index, const VkVaTraceRecord& r) {
    VAPictureParameterBufferHEVC picture = {};
    VASliceParameterBufferHEVC slice = {};
    bool havePicture = false;
    bool haveSlice = false;
    for (const VkVaTraceBuffer& b : r.buffers) {
        if ((b.type == VAPictureParameterBufferType) && (b.bytes.size() >= sizeof(picture))) {
            memcpy(&picture, b.bytes.data(), sizeof(picture));
            havePicture = true;
        } else if ((b.type == VASliceParameterBufferType) && !haveSlice && (b.elementSize >= sizeof(slice))) {
            memcpy(&slice, b.bytes.data(), sizeof(slice));
            haveSlice = true;
        }
    }
    if (!havePicture || !haveSlice) {
        return false;
    }
    const int32_t poc = picture.CurrPic.pic_order_cnt;
    // slice_type: 0 B, 1 P, 2 I.
    const uint32_t type = slice.LongSliceFlags.fields.slice_type;
    const uint32_t counts[2] = {(type == 0 || type == 1) ? slice.num_ref_idx_l0_active_minus1 + 1u : 0u,
                                (type == 0) ? slice.num_ref_idx_l1_active_minus1 + 1u : 0u};
    fprintf(out, "pic %u", index);
    for (uint32_t x = 0; x < 2; x++) {
        fprintf(out, " l%u=[", x);
        for (uint32_t i = 0; i < counts[x] && i < 15; i++) {
            const uint8_t entry = slice.RefPicList[x][i];
            const VAPictureHEVC* ref = (entry < 15) ? &picture.ReferenceFrames[entry] : nullptr;
            if (!ref || (ref->picture_id == VA_INVALID_SURFACE) || (ref->flags & VA_PICTURE_HEVC_INVALID)) {
                fprintf(out, "%s-", i ? "," : "");
            } else {
                fprintf(out, "%s%d%s", i ? "," : "", ref->pic_order_cnt - poc,
                        (ref->flags & VA_PICTURE_HEVC_LONG_TERM_REFERENCE) ? "L" : "");
            }
        }
        fprintf(out, "]");
    }
    fprintf(out, "\n");
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const char* input = nullptr;
    const char* output = nullptr;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-o") == 0) && (i + 1 < argc)) {
            output = argv[++i];
        } else {
            input = argv[i];
        }
    }
    if (input == nullptr) {
        fprintf(stderr, "usage: %s <capture.vkvatrace> [-o <lists>]\n", argv[0]);
        return 2;
    }
    VkVaTraceReader reader;
    std::string error;
    if (!reader.Open(input, &error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    FILE* out = output ? fopen(output, "w") : stdout;
    if (out == nullptr) {
        fprintf(stderr, "cannot write %s\n", output);
        return 1;
    }
    std::map<uint32_t, int32_t> contextProfiles;
    std::map<VASurfaceID, uint32_t> orderHints;
    uint32_t pictures = 0;
    VkVaTraceRecord r;
    while (reader.Next(&r, &error)) {
        if (r.kind == VkVaTraceKind::Context) {
            contextProfiles[r.id] = r.profile;
            continue;
        }
        if (r.kind != VkVaTraceKind::Picture) {
            continue;
        }
        const auto profile = contextProfiles.find(r.id);
        const bool hevc = (profile != contextProfiles.end()) && IsHevc(profile->second);
        const bool av1 = (profile != contextProfiles.end()) && IsAV1(profile->second);
        if (av1 ? WriteAV1(out, pictures, r, &orderHints) : hevc ? WriteH265(out, pictures, r) : WriteH264(out, pictures, r)) {
            pictures++;
        }
    }
    if (out != stdout) {
        fclose(out);
    }
    if (!error.empty()) {
        fprintf(stderr, "%s: %s\n", input, error.c_str());
        return 1;
    }
    return pictures ? 0 : 1;
}

#endif  // VA_API_SUPPORT
