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
 * vkva-references-test: the reference-state builders on VA parameters written here, device-free.
 *
 *  - H.264: the forms of a frame_num gap reference, a field pair, an MMCO5 picture, long-term and
 *    single-field references.
 *  - H.265: the RefPicSet lists; LtCurr in the order of the slice header's long-term entries (with
 *    and without MSB cycles, a slice-coded short-term set, an emulation prevention byte, an SPS
 *    candidate placed by elimination); from RefPicList0 when the header does not settle it; unknown
 *    when nothing does.
 *  - AV1: the eight entries, the names, saved order hints and sign bias (across an order hint
 *    wrap), intra frames, a name on a picture the context never decoded, a bad ref_frame_idx,
 *    nonuniform tile dimensions and MI boundaries.
 *  - VP9: the eight entries and the names.
 *  - The formats of H.264 and H.265 pictures: the Vulkan profile, chroma subsampling and bit depths of each VA
 *    profile's streams, the range extension's coding tools, and the tools no profile of the driver has.
 *  - Slice data pairing (VkVaCollectSlices): the k-th parameter buffer with the k-th data buffer, and
 *    every element with the only data buffer of a picture that has one (Chromium's AV1 tiles).
 */

#if VA_API_SUPPORT

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "VkVaDecode.h"
#include "VkVaReferences.h"
#include "VkVaVideoFormat.h"

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

bool HasNote(const VkVaReferenceState& state, const char* text) {
    for (const std::string& note : state.notes) {
        if (note.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// ---- H.264 ----

VAPictureH264 H264Picture(VASurfaceID surface, uint32_t frameIdx, int32_t top, int32_t bottom, uint32_t flags) {
    VAPictureH264 p = {};
    p.picture_id = surface;
    p.frame_idx = frameIdx;
    p.flags = flags;
    p.TopFieldOrderCnt = top;
    p.BottomFieldOrderCnt = bottom;
    return p;
}

VAPictureParameterBufferH264 H264Parameters(VASurfaceID target, uint32_t frameNum, int32_t top, int32_t bottom,
                                            uint32_t fieldFlags = 0) {
    VAPictureParameterBufferH264 p = {};
    p.CurrPic = H264Picture(target, frameNum, top, bottom, fieldFlags);
    for (VAPictureH264& r : p.ReferenceFrames) {
        r = H264Picture(VA_INVALID_SURFACE, 0, 0, 0, VA_PICTURE_H264_INVALID);
    }
    p.frame_num = static_cast<uint16_t>(frameNum);
    p.pic_fields.bits.reference_pic_flag = 1;
    p.pic_fields.bits.field_pic_flag = (fieldFlags != 0) ? 1 : 0;
    return p;
}

void TestH264() {
    const uint32_t shortTerm = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    const uint32_t nonExisting = 0x20;  // VA_PICTURE_H264_NON_EXISTING, libva 2.24
    VkVaH264References builder;
    VkVaReferenceState state;

    Check(builder.Build(VA_INVALID_SURFACE, H264Parameters(1, 0, 0, 0), nullptr, 0, &state) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "h264: a picture with no target is refused");
    Check(builder.Build(1, H264Parameters(1, 0, 0, 0), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: S1 decodes");
    Check(builder.Build(2, H264Parameters(2, 1, 4, 4), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: S2 decodes");

    // Six entries: two decoded pictures and the four forms of a gap frame.
    VAPictureParameterBufferH264 p = H264Parameters(3, 6, 24, 24);
    p.ReferenceFrames[0] = H264Picture(1, 0, 0, 0, shortTerm);
    p.ReferenceFrames[1] = H264Picture(2, 1, 4, 4, shortTerm);
    p.ReferenceFrames[2] = H264Picture(VA_INVALID_SURFACE, 2, 8, 8, shortTerm);  // Chromium
    p.ReferenceFrames[3] = H264Picture(7, 3, 12, 12, shortTerm);                 // a surface never decoded
    p.ReferenceFrames[4] = H264Picture(2, 4, 16, 16, shortTerm);                 // FFmpeg 7.1: on S2, not S2's picture
    p.ReferenceFrames[5] = H264Picture(1, 5, 20, 20, shortTerm | nonExisting);   // libva 2.24
    Check(builder.Build(3, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: gap picture builds");
    Check(state.entryCount == 6, "h264: six entries");
    Check((state.entries[0].surface == 1) && (state.entries[0].flags == 0), "h264: S1 is a reference picture");
    Check((state.entries[1].surface == 2) && (state.entries[1].frameIdx == 1), "h264: S2 is a reference picture");
    for (uint32_t i = 2; i < 6; i++) {
        Check((state.entries[i].surface == VVS_DPB_MAP_NO_SURFACE) && (state.entries[i].flags & VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT),
              "h264: gap form " + std::to_string(i) + " is a non-existing frame");
        Check(state.entries[i].frameIdx == i, "h264: gap form " + std::to_string(i) + " keeps its frame_num");
    }
    Check(HasNote(state, "a gap frame"), "h264: the shared-surface gap is noted");
    Check((state.setup.h264.FrameNum == 6) && (state.setup.h264.PicOrderCnt[0] == 24), "h264: setup FrameNum and POC");

    // A field pair: the second field of S4 follows its first; a repeated parity is not a pair.
    const uint32_t top = VA_PICTURE_H264_TOP_FIELD;
    const uint32_t bottom = VA_PICTURE_H264_BOTTOM_FIELD;
    Check(builder.Build(4, H264Parameters(4, 7, 28, 0, top), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: top field");
    Check(!state.secondField && state.setup.h264.flags.top_field_flag, "h264: a first field");
    Check(builder.Build(4, H264Parameters(4, 7, 0, 29, bottom), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: bottom field");
    Check(state.secondField && state.setup.h264.flags.bottom_field_flag, "h264: the second field of S4");
    Check(builder.Build(5, H264Parameters(5, 8, 32, 0, top), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: top field S5");
    Check(builder.Build(5, H264Parameters(5, 9, 36, 0, top), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: top field S5 again");
    Check(!state.secondField, "h264: two fields of one parity are no pair");

    // Single-field and long-term references.
    p = H264Parameters(6, 10, 40, 40);
    p.ReferenceFrames[0] = H264Picture(4, 7, 28, 0, shortTerm | top);
    p.ReferenceFrames[1] = H264Picture(1, 0, 0, 0, VA_PICTURE_H264_LONG_TERM_REFERENCE);  // LongTermFrameIdx 0
    Check(builder.Build(6, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: field and long-term references");
    Check((state.entries[0].surface == 4) && (state.entries[0].flags == VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT),
          "h264: only the top field of S4 is a reference");
    Check((state.entries[1].surface == 1) && (state.entries[1].flags == VVS_DPB_MAP_ENTRY_LONG_TERM_BIT),
          "h264: S1 is a long-term reference");

    // MMCO5 (8.2.1): FFmpeg lists the picture with frame_idx 0 and its POCs from before the reset.
    Check(builder.Build(8, H264Parameters(8, 11, 50, 51), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: S8 decodes");
    p = H264Parameters(9, 1, 2, 3);
    p.ReferenceFrames[0] = H264Picture(8, 0, 50, 51, shortTerm);
    Check(builder.Build(9, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: picture after MMCO5");
    Check((state.entries[0].surface == 8) && (state.entries[0].picOrderCnt[0] == 0) && (state.entries[0].picOrderCnt[1] == 1),
          "h264: the MMCO5 picture has its reset POCs");
    Check(HasNote(state, "MMCO5"), "h264: the reset is noted");

    // A destroyed surface is forgotten: its next listing is a gap.
    builder.Forget(2);
    p = H264Parameters(10, 12, 60, 60);
    p.ReferenceFrames[0] = H264Picture(2, 1, 4, 4, shortTerm);
    Check(builder.Build(10, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264: picture after Forget");
    Check(state.entries[0].surface == VVS_DPB_MAP_NO_SURFACE, "h264: a forgotten surface holds no picture");
}

// ---- H.265 ----

class Bits {
   public:
    void Put(uint32_t value, uint32_t count) {
        for (uint32_t i = count; i > 0; i--) {
            PutBit((value >> (i - 1)) & 1u);
        }
    }
    void Ue(uint32_t value) {
        const uint64_t code = static_cast<uint64_t>(value) + 1;
        uint32_t length = 0;
        while ((code >> (length + 1)) != 0) {
            length++;
        }
        Put(0, length);
        Put(static_cast<uint32_t>(code), length + 1);
    }
    void Se(int32_t value) { Ue((value > 0) ? static_cast<uint32_t>(2 * value - 1) : static_cast<uint32_t>(-2 * value)); }
    // The RBSP: the bits, a stop bit, zeros to the byte, then slice data.
    std::vector<uint8_t> Rbsp() {
        PutBit(1);
        while (m_count % 8) {
            PutBit(0);
        }
        std::vector<uint8_t> bytes = m_bytes;
        bytes.insert(bytes.end(), {0x80, 0x42, 0x17});
        return bytes;
    }

   private:
    void PutBit(uint32_t bit) {
        if (m_count % 8 == 0) {
            m_bytes.push_back(0);
        }
        m_bytes.back() |= static_cast<uint8_t>(bit << (7 - m_count % 8));
        m_count++;
    }
    std::vector<uint8_t> m_bytes;
    size_t m_count = 0;
};

// 7.4.2: an encoder inserts 0x03 after two zero bytes that a byte up to 0x03 follows.
std::vector<uint8_t> Escape(const std::vector<uint8_t>& rbsp, size_t* inserted) {
    std::vector<uint8_t> out;
    size_t zeros = 0;
    for (uint8_t byte : rbsp) {
        if ((zeros >= 2) && (byte <= 3)) {
            out.push_back(3);
            zeros = 0;
            (*inserted)++;
        }
        out.push_back(byte);
        zeros = (byte == 0) ? zeros + 1 : 0;
    }
    return out;
}

uint32_t CeilLog2(uint32_t value) {
    uint32_t bits = 0;
    while ((1u << bits) < value) {
        bits++;
    }
    return bits;
}

// ---- H.264 LongTermFrameIdx from dec_ref_pic_marking() ----

// The parts of an H.264 slice header the builder reads past, and its marking (7.3.3).
struct H264Header {
    bool idr = false;
    uint32_t sliceType = 0;  // 0 P, 2 I
    uint32_t frameNum = 0;
    bool field = false;
    bool bottom = false;
    bool overrideCount = false;
    uint32_t l0Count = 1;
    std::vector<std::pair<uint32_t, uint32_t>> listModification;  // modification_of_pic_nums_idc, its value
    bool longTermReferenceFlag = false;                           // IDR
    std::vector<std::vector<uint32_t>> operations;                // memory_management_control_operation, its values
};

// SPS and PPS values the slice headers of these tests are written with: MaxFrameNum 16, POC type 2,
// 4:2:0.
VAPictureParameterBufferH264 MarkingParameters(VASurfaceID target, uint32_t frameNum, int32_t poc, uint32_t fieldFlags = 0) {
    VAPictureParameterBufferH264 p = H264Parameters(target, frameNum, poc, poc + 1, fieldFlags);
    p.seq_fields.bits.chroma_format_idc = 1;
    p.seq_fields.bits.frame_mbs_only_flag = (fieldFlags == 0) ? 1 : 0;
    p.seq_fields.bits.log2_max_frame_num_minus4 = 0;
    p.seq_fields.bits.pic_order_cnt_type = 2;
    return p;
}

std::vector<uint8_t> H264Nal(const VAPictureParameterBufferH264& p, const H264Header& h) {
    Bits b;
    b.Put(0, 1);                // forbidden_zero_bit
    b.Put(3, 2);                // nal_ref_idc
    b.Put(h.idr ? 5u : 1u, 5);  // nal_unit_type
    b.Ue(0);                    // first_mb_in_slice
    b.Ue(h.sliceType);
    b.Ue(0);  // pic_parameter_set_id
    b.Put(h.frameNum, p.seq_fields.bits.log2_max_frame_num_minus4 + 4u);
    if (!p.seq_fields.bits.frame_mbs_only_flag) {
        b.Put(h.field ? 1u : 0u, 1);
        if (h.field) {
            b.Put(h.bottom ? 1u : 0u, 1);
        }
    }
    if (h.idr) {
        b.Ue(0);  // idr_pic_id; POC type 2 codes no POC
    }
    if (h.sliceType == 0) {
        b.Put(h.overrideCount ? 1u : 0u, 1);
        if (h.overrideCount) {
            b.Ue(h.l0Count - 1);
        }
        b.Put(h.listModification.empty() ? 0u : 1u, 1);
        for (const auto& [idc, value] : h.listModification) {
            b.Ue(idc);
            b.Ue(value);
        }
        if (!h.listModification.empty()) {
            b.Ue(3);
        }
        if (p.pic_fields.bits.weighted_pred_flag) {
            b.Ue(5);  // luma_log2_weight_denom
            b.Ue(4);  // chroma_log2_weight_denom
            for (uint32_t i = 0; i < h.l0Count; i++) {
                b.Put(1, 1);
                b.Se(-3);
                b.Se(2);
                b.Put(1, 1);
                for (int32_t j = 0; j < 4; j++) {
                    b.Se(j - 2);
                }
            }
        }
    }
    if (h.idr) {
        b.Put(0, 1);  // no_output_of_prior_pics_flag
        b.Put(h.longTermReferenceFlag ? 1u : 0u, 1);
    } else {
        b.Put(h.operations.empty() ? 0u : 1u, 1);
        for (const std::vector<uint32_t>& operation : h.operations) {
            for (uint32_t value : operation) {
                b.Ue(value);
            }
        }
        if (!h.operations.empty()) {
            b.Ue(0);
        }
    }
    size_t inserted = 0;
    return Escape(b.Rbsp(), &inserted);
}

VAStatus BuildMarked(VkVaH264References& builder, VASurfaceID target, const VAPictureParameterBufferH264& p, const H264Header& h,
                     VkVaReferenceState* state) {
    const std::vector<uint8_t> nal = H264Nal(p, h);
    VASliceParameterBufferH264 parameters = {};
    parameters.slice_data_size = static_cast<uint32_t>(nal.size());
    parameters.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(h.l0Count - 1);
    const VkVaH264Slice slice = {&parameters, nal.data(), nal.size()};
    return builder.Build(target, p, &slice, 1, state);
}

void TestH264LongTerm() {
    const uint32_t shortTerm = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    const uint32_t longTerm = VA_PICTURE_H264_LONG_TERM_REFERENCE;
    VkVaH264References builder;
    VkVaReferenceState state;

    // MMCO 6 makes the current picture long-term: Chromium lists it with its frame_num, FFmpeg with
    // its LongTermFrameIdx; either way the entry has the index.
    H264Header idr;
    idr.idr = true;
    idr.sliceType = 2;
    Check(BuildMarked(builder, 1, MarkingParameters(1, 0, 0), idr, &state) == VA_STATUS_SUCCESS, "h264 lt: IDR S1");
    H264Header h;
    h.frameNum = 1;
    h.operations = {{6, 2}};
    VAPictureParameterBufferH264 p = MarkingParameters(2, 1, 2);
    p.ReferenceFrames[0] = H264Picture(1, 0, 0, 1, shortTerm);
    Check(BuildMarked(builder, 2, p, h, &state) == VA_STATUS_SUCCESS, "h264 lt: S2 marks itself long-term (MMCO 6)");
    for (uint32_t clientIdx : {1u, 2u, 7u}) {  // Chromium's frame_num, FFmpeg's index, neither
        p = MarkingParameters(3, 2, 4);
        p.ReferenceFrames[0] = H264Picture(1, 0, 0, 1, shortTerm);
        p.ReferenceFrames[1] = H264Picture(2, clientIdx, 2, 3, longTerm);
        Check(builder.Build(3, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264 lt: S3 references S2");
        Check((state.entries[1].surface == 2) && (state.entries[1].frameIdx == 2),
              "h264 lt: S2's LongTermFrameIdx is 2 with frame_idx " + std::to_string(clientIdx));
        Check(HasNote(state, "from the client") == (clientIdx == 7), "h264 lt: only a frame_idx that is neither form is noted");
    }

    // MMCO 3 names a short-term picture by picNumX, across a frame_num wrap: S4 has frame_num 15,
    // S5 frame_num 0, so S4's FrameNumWrap is -1 and difference_of_pic_nums_minus1 0 names it.
    h = H264Header();
    h.frameNum = 15;
    p = MarkingParameters(4, 15, 6);
    Check(BuildMarked(builder, 4, p, h, &state) == VA_STATUS_SUCCESS, "h264 lt: S4 with frame_num 15");
    h.frameNum = 0;
    h.operations = {{3, 0, 1}};
    p = MarkingParameters(5, 0, 8);
    p.ReferenceFrames[0] = H264Picture(4, 15, 6, 7, shortTerm);
    Check(BuildMarked(builder, 5, p, h, &state) == VA_STATUS_SUCCESS, "h264 lt: S5 marks S4 long-term (MMCO 3)");
    p = MarkingParameters(6, 1, 10);
    p.ReferenceFrames[0] = H264Picture(4, 15, 6, 7, longTerm);  // Chromium: S4's frame_num
    Check(builder.Build(6, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264 lt: S6 references S4");
    Check((state.entries[0].surface == 4) && (state.entries[0].frameIdx == 1),
          "h264 lt: S4's LongTermFrameIdx is 1 across the wrap");

    // An IDR picture with long_term_reference_flag has LongTermFrameIdx 0; the header before the
    // marking (count override, list modification, weight tables) is read past.
    idr.longTermReferenceFlag = true;
    Check(BuildMarked(builder, 7, MarkingParameters(7, 0, 0), idr, &state) == VA_STATUS_SUCCESS, "h264 lt: IDR S7, long-term");
    h = H264Header();
    h.frameNum = 1;
    h.overrideCount = true;
    h.l0Count = 2;
    h.listModification = {{0, 0}, {2, 0}};
    h.operations = {{1, 0}, {6, 3}};
    p = MarkingParameters(8, 1, 2);
    p.pic_fields.bits.weighted_pred_flag = 1;
    p.ReferenceFrames[0] = H264Picture(7, 0, 0, 1, longTerm);
    Check(BuildMarked(builder, 8, p, h, &state) == VA_STATUS_SUCCESS, "h264 lt: S8 with a full P header (MMCO 1, 6)");
    Check(!HasNote(state, "no marking read"), "h264 lt: S7's marking was read");
    p = MarkingParameters(9, 2, 4);
    p.ReferenceFrames[0] = H264Picture(7, 0, 0, 1, longTerm);
    p.ReferenceFrames[1] = H264Picture(8, 1, 2, 3, longTerm);  // Chromium: S8's frame_num
    Check(builder.Build(9, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264 lt: S9 references S7 and S8");
    Check((state.entries[0].frameIdx == 0) && (state.entries[1].frameIdx == 3), "h264 lt: S7 index 0, S8 index 3 past the weights");

    // Fields: the second field marks the first field of its own frame long-term. With CurrPicNum
    // 2 * 3 + 1, difference_of_pic_nums_minus1 0 gives picNumX 6, the other parity of FrameNumWrap 3.
    const uint32_t top = VA_PICTURE_H264_TOP_FIELD;
    const uint32_t bottom = VA_PICTURE_H264_BOTTOM_FIELD;
    h = H264Header();
    h.frameNum = 3;
    h.field = true;
    Check(BuildMarked(builder, 10, MarkingParameters(10, 3, 20, top), h, &state) == VA_STATUS_SUCCESS, "h264 lt: S10 top field");
    h.bottom = true;
    h.operations = {{3, 0, 4}};
    Check(BuildMarked(builder, 10, MarkingParameters(10, 3, 21, bottom), h, &state) == VA_STATUS_SUCCESS,
          "h264 lt: S10 bottom field marks its top field (MMCO 3)");
    Check(state.secondField, "h264 lt: the bottom field is S10's second field");
    p = MarkingParameters(11, 4, 24);
    p.seq_fields.bits.frame_mbs_only_flag = 0;
    p.ReferenceFrames[0] = H264Picture(10, 3, 20, 21, longTerm | top);  // Chromium-like frame_num
    Check(builder.Build(11, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264 lt: S11 references S10's top field");
    Check((state.entries[0].surface == 10) && (state.entries[0].frameIdx == 4), "h264 lt: S10's LongTermFrameIdx is 4");

    // A picture whose marking was never read keeps the client's frame_idx, and says so.
    p = MarkingParameters(12, 5, 26);
    p.ReferenceFrames[0] = H264Picture(11, 9, 24, 25, longTerm);
    Check(builder.Build(12, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h264 lt: S12 references unmarked S11");
    Check((state.entries[0].frameIdx == 9) && HasNote(state, "no marking read"),
          "h264 lt: an unread marking falls back to frame_idx");
}

struct LtEntry {
    bool sps;
    uint32_t value;  // lt_idx_sps or poc_lsb_lt
    bool used;
    bool msb;
    uint32_t cycle;
};

struct SliceHeader {
    uint32_t nalType = 1;  // TRAIL_R
    bool first = true;
    uint32_t address = 0;
    uint32_t sliceType = 1;  // P
    uint32_t pocLsb = 0;
    uint32_t stRpsPattern = 0;  // st_rps_bits bits, when the slice codes its short-term set
    bool stFromSps = true;
    uint32_t spsEntries = 0;
    std::vector<LtEntry> entries;
};

std::vector<uint8_t> WriteSlice(const VAPictureParameterBufferHEVC& p, const SliceHeader& h, size_t* inserted) {
    Bits b;
    b.Put(0, 1);
    b.Put(h.nalType, 6);
    b.Put(0, 6);
    b.Put(1, 3);
    b.Put(h.first, 1);
    if ((h.nalType >= 16) && (h.nalType <= 23)) {
        b.Put(0, 1);
    }
    b.Ue(0);  // slice_pic_parameter_set_id
    if (!h.first) {
        if (p.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag) {
            b.Put(0, 1);
        }
        b.Put(h.address, CeilLog2(16));  // 64x64 in 16x16 CTBs
    }
    b.Put(0, p.num_extra_slice_header_bits);
    b.Ue(h.sliceType);
    if (p.slice_parsing_fields.bits.output_flag_present_flag) {
        b.Put(1, 1);
    }
    const uint32_t lsbBits = p.log2_max_pic_order_cnt_lsb_minus4 + 4u;
    b.Put(h.pocLsb, lsbBits);
    b.Put(h.stFromSps, 1);
    if (!h.stFromSps) {
        b.Put(h.stRpsPattern, p.st_rps_bits);
    } else if (p.num_short_term_ref_pic_sets > 1) {
        b.Put(0, CeilLog2(p.num_short_term_ref_pic_sets));
    }
    if (p.num_long_term_ref_pic_sps > 0) {
        b.Ue(h.spsEntries);
    }
    b.Ue(static_cast<uint32_t>(h.entries.size()) - h.spsEntries);
    for (const LtEntry& e : h.entries) {
        if (e.sps) {
            if (p.num_long_term_ref_pic_sps > 1) {
                b.Put(e.value, CeilLog2(p.num_long_term_ref_pic_sps));
            }
        } else {
            b.Put(e.value, lsbBits);
            b.Put(e.used, 1);
        }
        b.Put(e.msb, 1);
        if (e.msb) {
            b.Ue(e.cycle);
        }
    }
    return Escape(b.Rbsp(), inserted);
}

VAPictureParameterBufferHEVC HevcParameters(int32_t poc, uint32_t lsbBits) {
    VAPictureParameterBufferHEVC p = {};
    p.CurrPic.pic_order_cnt = poc;
    for (VAPictureHEVC& r : p.ReferenceFrames) {
        r.picture_id = VA_INVALID_SURFACE;
        r.flags = VA_PICTURE_HEVC_INVALID;
    }
    p.pic_width_in_luma_samples = 64;
    p.pic_height_in_luma_samples = 64;
    p.log2_min_luma_coding_block_size_minus3 = 0;
    p.log2_diff_max_min_luma_coding_block_size = 1;  // 16x16 CTBs
    p.log2_max_pic_order_cnt_lsb_minus4 = static_cast<uint8_t>(lsbBits - 4);
    p.num_short_term_ref_pic_sets = 1;
    p.slice_parsing_fields.bits.long_term_ref_pics_present_flag = 1;
    return p;
}

VAPictureHEVC HevcReference(VASurfaceID surface, int32_t poc, uint32_t flags) {
    VAPictureHEVC r = {};
    r.picture_id = surface;
    r.pic_order_cnt = poc;
    r.flags = flags;
    return r;
}

// The POCs of a list of entry indices.
std::vector<int32_t> Pocs(const VkVaReferenceState& state, const uint8_t* list) {
    std::vector<int32_t> pocs;
    for (size_t i = 0; (i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) && (list[i] != VVS_DPB_MAP_NO_ENTRY); i++) {
        pocs.push_back(state.entries[list[i]].picOrderCnt[0]);
    }
    return pocs;
}

void TestH265() {
    const uint32_t lt = VA_PICTURE_HEVC_LONG_TERM_REFERENCE | VA_PICTURE_HEVC_RPS_LT_CURR;
    VkVaH265References builder;
    VkVaReferenceState state;
    const int32_t decoded[][2] = {{11, 5}, {12, 10}, {13, 20}, {14, 65535}, {15, 65537}};
    for (const auto& d : decoded) {
        Check(builder.Build(d[0], HevcParameters(d[1], 16), nullptr, 0, &state) == VA_STATUS_SUCCESS, "h265: reference decodes");
    }

    // LtCurr from the header: entries the slice codes, one with an MSB cycle, after a slice-coded
    // short-term set; POC 65536 has 16 zero LSBs, which puts an emulation prevention byte in the
    // header.
    VAPictureParameterBufferHEVC p = HevcParameters(65536, 16);
    p.ReferenceFrames[0] = HevcReference(12, 10, lt);
    p.ReferenceFrames[1] = HevcReference(15, 65537, VA_PICTURE_HEVC_RPS_ST_CURR_AFTER);
    p.ReferenceFrames[2] = HevcReference(13, 20, lt);
    p.ReferenceFrames[3] = HevcReference(14, 65535, VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE);
    p.ReferenceFrames[4] = HevcReference(11, 5, lt);
    p.st_rps_bits = 12;
    SliceHeader h;
    h.pocLsb = 0;
    h.stFromSps = false;
    h.stRpsPattern = 0x003;
    h.entries = {{false, 20, true, false, 0}, {false, 5, true, false, 0}, {false, 10, true, true, 1}};
    size_t inserted = 0;
    std::vector<uint8_t> nal = WriteSlice(p, h, &inserted);
    Check(inserted > 0, "h265: the header holds an emulation prevention byte");
    VASliceParameterBufferHEVC slice = {};
    slice.slice_data_size = static_cast<uint32_t>(nal.size());
    slice.LongSliceFlags.fields.slice_type = 1;
    VkVaH265Slice s = {&slice, nal.data(), nal.size()};
    Check(builder.Build(1, p, &s, 1, &state) == VA_STATUS_SUCCESS, "h265: header picture builds");
    Check(Pocs(state, state.h265LtCurr) == std::vector<int32_t>({20, 5, 10}), "h265: LtCurr in header order");
    Check(Pocs(state, state.h265StCurrBefore) == std::vector<int32_t>({65535}), "h265: StCurrBefore");
    Check(Pocs(state, state.h265StCurrAfter) == std::vector<int32_t>({65537}), "h265: StCurrAfter");
    Check(state.notes.empty(), "h265: nothing derived for a header that settles the order");

    // An SPS candidate first, placed by elimination, in a later slice segment of the picture with
    // extra header bits and pic_output_flag.
    p = HevcParameters(30, 8);
    p.ReferenceFrames[0] = HevcReference(13, 20, lt);
    p.ReferenceFrames[1] = HevcReference(11, 5, lt);
    p.num_long_term_ref_pic_sps = 2;
    p.num_extra_slice_header_bits = 2;
    p.slice_parsing_fields.bits.output_flag_present_flag = 1;
    p.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag = 1;
    h = SliceHeader();
    h.first = false;
    h.address = 5;
    h.pocLsb = 30;
    h.spsEntries = 1;
    h.entries = {{true, 1, false, false, 0}, {false, 20, true, false, 0}};
    nal = WriteSlice(p, h, &inserted);
    slice.slice_data_size = static_cast<uint32_t>(nal.size());
    s = {&slice, nal.data(), nal.size()};
    Check(builder.Build(2, p, &s, 1, &state) == VA_STATUS_SUCCESS, "h265: SPS candidate picture builds");
    Check(Pocs(state, state.h265LtCurr) == std::vector<int32_t>({5, 20}), "h265: the SPS candidate's picture comes first");

    // Two SPS candidates: the header does not settle the order, the slice's RefPicList0 does.
    p.ReferenceFrames[2] = HevcReference(14, 25, VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE);
    h.spsEntries = 2;
    h.entries = {{true, 0, false, false, 0}, {true, 1, false, false, 0}};
    nal = WriteSlice(p, h, &inserted);
    slice.slice_data_size = static_cast<uint32_t>(nal.size());
    slice.num_ref_idx_l0_active_minus1 = 2;
    memset(slice.RefPicList, 0xFF, sizeof(slice.RefPicList));
    slice.RefPicList[0][0] = 2;
    slice.RefPicList[0][1] = 1;
    slice.RefPicList[0][2] = 0;
    s = {&slice, nal.data(), nal.size()};
    Check(builder.Build(3, p, &s, 1, &state) == VA_STATUS_SUCCESS, "h265: list-order picture builds");
    Check(Pocs(state, state.h265LtCurr) == std::vector<int32_t>({5, 20}), "h265: LtCurr in RefPicList0 order");

    // A header out of step with VA's parameters (another POC LSB) is not read; nothing else tells.
    p.slice_parsing_fields.bits.lists_modification_present_flag = 1;
    h.spsEntries = 0;
    h.pocLsb = 31;
    h.entries = {{false, 5, true, false, 0}, {false, 20, true, false, 0}};
    nal = WriteSlice(p, h, &inserted);
    slice.slice_data_size = static_cast<uint32_t>(nal.size());
    s = {&slice, nal.data(), nal.size()};
    Check(builder.Build(4, p, &s, 1, &state) == VA_STATUS_SUCCESS, "h265: unknown-order picture builds");
    Check(Pocs(state, state.h265LtCurr) == std::vector<int32_t>({20, 5}), "h265: LtCurr kept in ReferenceFrames order");
    Check(HasNote(state, "lt-curr order unknown"), "h265: the unknown order is noted");

    // A reference this context never decoded has no picture.
    p = HevcParameters(40, 8);
    p.ReferenceFrames[0] = HevcReference(99, 36, VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE);
    Check(builder.Build(5, p, nullptr, 0, &state) == VA_STATUS_SUCCESS, "h265: missing-reference picture builds");
    Check((state.entries[0].surface == VVS_DPB_MAP_NO_SURFACE) && (state.entries[0].flags & VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT),
          "h265: a never-decoded reference is non-existing");
}

// ---- AV1 ----

VADecPictureParameterBufferAV1 AV1Parameters(uint32_t frameType, uint8_t orderHint) {
    VADecPictureParameterBufferAV1 p = {};
    p.seq_info_fields.fields.enable_order_hint = 1;
    p.order_hint_bits_minus_1 = 6;  // 7-bit order hints
    p.pic_info_fields.bits.frame_type = frameType;
    p.pic_info_fields.bits.show_frame = 1;
    p.order_hint = orderHint;
    p.frame_width_minus1 = 175;
    p.frame_height_minus1 = 143;
    for (VASurfaceID& surface : p.ref_frame_map) {
        surface = VA_INVALID_SURFACE;
    }
    return p;
}

void TestAV1() {
    VkVaAV1References builder;
    VkVaReferenceState state;

    // A shown key frame: FFmpeg lists no reference frame.
    VADecPictureParameterBufferAV1 p = AV1Parameters(STD_VIDEO_AV1_FRAME_TYPE_KEY, 120);
    p.seg_info.segment_info_fields.bits.enabled = 1;
    Check(builder.Build(1, p, &state) == VA_STATUS_SUCCESS, "av1: key frame builds");
    Check(state.entryCount == 8, "av1: eight entries");
    bool none = true;
    for (uint32_t i = 0; i < 8; i++) {
        none = none && (state.entries[i].surface == VVS_DPB_MAP_NO_SURFACE);
    }
    Check(none, "av1: a shown key frame lists no picture");
    Check(state.referenceNameEntries[0] == -1, "av1: a key frame names nothing");
    Check((state.setup.av1.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) && (state.setup.av1.OrderHint == 120) &&
              state.setup.av1.flags.segmentation_enabled,
          "av1: key frame setup information");
    Check((state.codedExtent.width == 176) && (state.codedExtent.height == 144), "av1: coded size");

    // An inter frame on the key frame, and a hidden frame from the future (order hint 4, past the wrap).
    p = AV1Parameters(STD_VIDEO_AV1_FRAME_TYPE_INTER, 126);
    for (VASurfaceID& surface : p.ref_frame_map) {
        surface = 1;
    }
    for (uint8_t j = 0; j < 7; j++) {
        p.ref_frame_idx[j] = j;
    }
    p.pic_info_fields.bits.disable_frame_end_update_cdf = 1;
    Check(builder.Build(2, p, &state) == VA_STATUS_SUCCESS, "av1: inter frame builds");
    Check((state.entries[3].surface == 1) && (state.entries[3].flags == VVS_DPB_MAP_ENTRY_INHERIT_BIT),
          "av1: a reference inherits its own setup information");
    Check((state.referenceNameEntries[0] == 0) && (state.referenceNameEntries[6] == 6), "av1: names are ref_frame_idx");
    Check((state.setup.av1.SavedOrderHints[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME] == 120) &&
              (state.setup.av1.SavedOrderHints[STD_VIDEO_AV1_REFERENCE_NAME_ALTREF_FRAME] == 120),
          "av1: saved order hints are the references'");
    Check((state.setup.av1.RefFrameSignBias == 0) && state.setup.av1.flags.disable_frame_end_update_cdf,
          "av1: past references, no sign bias");
    p.order_hint = 4;
    p.pic_info_fields.bits.show_frame = 0;
    Check(builder.Build(3, p, &state) == VA_STATUS_SUCCESS, "av1: hidden frame builds");

    // Order hint 2 references 126 (four back, across the wrap) and 4 (two ahead).
    p = AV1Parameters(STD_VIDEO_AV1_FRAME_TYPE_INTER, 2);
    p.ref_frame_map[0] = 1;
    p.ref_frame_map[1] = 2;
    p.ref_frame_map[2] = 3;
    const uint8_t idx[7] = {1, 1, 1, 0, 2, 2, 2};
    memcpy(p.ref_frame_idx, idx, sizeof(idx));
    Check(builder.Build(4, p, &state) == VA_STATUS_SUCCESS, "av1: wrap frame builds");
    Check(state.setup.av1.SavedOrderHints[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME] == 126, "av1: LAST is order hint 126");
    Check(state.setup.av1.SavedOrderHints[STD_VIDEO_AV1_REFERENCE_NAME_BWDREF_FRAME] == 4, "av1: BWDREF is order hint 4");
    const uint8_t future = (1u << STD_VIDEO_AV1_REFERENCE_NAME_BWDREF_FRAME) | (1u << STD_VIDEO_AV1_REFERENCE_NAME_ALTREF2_FRAME) |
                           (1u << STD_VIDEO_AV1_REFERENCE_NAME_ALTREF_FRAME);
    Check(state.setup.av1.RefFrameSignBias == future, "av1: the sign bias marks the references ahead, across the wrap");
    p.seq_info_fields.fields.enable_order_hint = 0;
    Check(builder.Build(4, p, &state) == VA_STATUS_SUCCESS, "av1: no-order-hint frame builds");
    Check(state.setup.av1.RefFrameSignBias == 0, "av1: no sign bias without order hints");

    // An intra-only frame saves no order hints; the frames stay listed, and every name selects a reference
    // frame that holds a picture (Mesa ANV crashes on a name of -1 in a frame other than a key frame): the
    // one ref_frame_idx selects, else the first in ref_frame_map.
    p = AV1Parameters(STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY, 5);
    for (VASurfaceID& surface : p.ref_frame_map) {
        surface = VA_INVALID_SURFACE;
    }
    p.ref_frame_map[2] = 1;
    p.ref_frame_map[4] = 7;
    p.ref_frame_idx[0] = 4;  // a frame that holds a picture
    p.ref_frame_idx[1] = 0;  // a frame that holds none
    p.ref_frame_idx[2] = 9;  // no frame
    Check(builder.Build(5, p, &state) == VA_STATUS_SUCCESS, "av1: intra-only frame builds");
    Check((state.entries[2].surface == 1) && (state.entries[4].surface == 7), "av1: intra-only keeps the frames listed");
    Check(state.referenceNameEntries[0] == 4, "av1: intra-only: ref_frame_idx's frame when it holds a picture");
    Check((state.referenceNameEntries[1] == 2) && (state.referenceNameEntries[2] == 2) && (state.referenceNameEntries[6] == 2),
          "av1: intra-only: else the first frame that holds a picture");
    Check(state.notes.empty(), "av1: intra-only names note nothing");
    for (VASurfaceID& surface : p.ref_frame_map) {
        surface = VA_INVALID_SURFACE;
    }
    Check(builder.Build(5, p, &state) == VA_STATUS_SUCCESS, "av1: intra-only frame with no frames builds");
    Check(state.referenceNameEntries[0] == -1, "av1: intra-only with no frame that holds a picture names nothing");
    Check(
        (state.setup.av1.SavedOrderHints[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME] == 0) && (state.setup.av1.RefFrameSignBias == 0),
        "av1: an intra frame saves zeros");

    // A name on a picture the context never decoded, or forgot, is noted; a bad index is refused.
    builder.Forget(3);
    p = AV1Parameters(STD_VIDEO_AV1_FRAME_TYPE_INTER, 6);
    p.ref_frame_map[0] = 9;
    p.ref_frame_map[1] = 3;
    p.ref_frame_idx[1] = 1;
    Check(builder.Build(6, p, &state) == VA_STATUS_SUCCESS, "av1: unknown-reference frame builds");
    Check(HasNote(state, "reference name 1 selects") && HasNote(state, "reference name 2 selects"),
          "av1: names on unknown pictures are noted");
    p.ref_frame_idx[3] = 8;
    Check(builder.Build(6, p, &state) == VA_STATUS_ERROR_INVALID_PARAMETER, "av1: ref_frame_idx 8 is refused");
}

void TestAV1TileGeometry() {
    auto decoder = VkVaDecodeTranslator::Create(VAProfileAV1Profile0);
    VADecPictureParameterBufferAV1 p = AV1Parameters(STD_VIDEO_AV1_FRAME_TYPE_KEY, 12);
    p.current_frame = 1;
    p.seq_info_fields.fields.subsampling_x = 1;
    p.seq_info_fields.fields.subsampling_y = 1;
    p.pic_info_fields.bits.error_resilient_mode = 1;
    p.primary_ref_frame = 7;
    p.superres_scale_denominator = 8;
    p.frame_width_minus1 = 639;
    p.frame_height_minus1 = 383;
    p.tile_cols = 2;
    p.tile_rows = 1;
    p.width_in_sbs_minus_1[0] = 3;

    // One opaque byte per tile. The translator only needs its location in the frame.
    auto translate = [&](VkVaDecodeJob* job) {
        const uint32_t count = p.tile_cols * p.tile_rows;
        std::vector<VASliceParameterBufferAV1> tiles(count);
        std::vector<uint8_t> data(count);
        for (uint32_t i = 0; i < count; i++) {
            tiles[i].tile_column = i % p.tile_cols;
            tiles[i].tile_row = i / p.tile_cols;
            tiles[i].slice_data_offset = i;
            tiles[i].slice_data_size = 1;
            tiles[i].slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        }
        const std::vector<VkVaBufferView> buffers = {
            {VAPictureParameterBufferType, sizeof(p), 1, reinterpret_cast<const uint8_t*>(&p), sizeof(p)},
            {VASliceParameterBufferType, sizeof(tiles[0]), count, reinterpret_cast<const uint8_t*>(tiles.data()),
             tiles.size() * sizeof(tiles[0])},
            {VASliceDataBufferType, count, 1, data.data(), data.size()}};
        return decoder->Translate(p.current_frame, {p.frame_width_minus1 + 1u, p.frame_height_minus1 + 1u}, buffers, job);
    };

    VkVaDecodeJob key;
    Check(translate(&key) == VA_STATUS_SUCCESS, "av1: translate a nonuniform 10 by 6 superblock frame");
    const auto& grid = key.av1.tileInfo;
    Check(grid.pWidthInSbsMinus1 && grid.pWidthInSbsMinus1[0] == 3 && grid.pWidthInSbsMinus1[1] == 5,
          "av1: the last column covers the remaining six superblocks");
    Check(grid.pHeightInSbsMinus1 && grid.pHeightInSbsMinus1[0] == 5, "av1: one row covers the whole frame");

    p.order_hint = 13;
    p.width_in_sbs_minus_1[0] = 9;
    VkVaDecodeJob invalid;
    Check(translate(&invalid) == VA_STATUS_ERROR_INVALID_PARAMETER, "av1: reject a zero-width final column");

    p.current_frame = 2;
    p.pic_info_fields.bits.frame_type = STD_VIDEO_AV1_FRAME_TYPE_INTER;
    p.ref_frame_map[0] = 1;
    p.width_in_sbs_minus_1[0] = 3;
    VkVaDecodeJob inter;
    Check(translate(&inter) == VA_STATUS_SUCCESS &&
              inter.references.setup.av1.SavedOrderHints[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME] == 12,
          "av1: a rejected frame preserves the last decoded order hint");

    // At 64 columns or rows VA supplies exactly 63 sizes. Each is one superblock here.
    p.pic_info_fields.bits.frame_type = STD_VIDEO_AV1_FRAME_TYPE_KEY;
    p.ref_frame_map[0] = VA_INVALID_SURFACE;
    p.frame_width_minus1 = 65 * 64 - 1;
    p.tile_cols = 64;
    p.width_in_sbs_minus_1[0] = 0;
    VkVaDecodeJob wide;
    Check(translate(&wide) == VA_STATUS_SUCCESS && wide.av1.tileInfo.pWidthInSbsMinus1[63] == 1,
          "av1: derive the 64th width without a 64th VA entry");

    p.frame_width_minus1 = 383;
    p.frame_height_minus1 = 65 * 64 - 1;
    p.tile_cols = 1;
    p.tile_rows = 64;
    VkVaDecodeJob tall;
    Check(translate(&tall) == VA_STATUS_SUCCESS && tall.av1.tileInfo.pHeightInSbsMinus1[63] == 1,
          "av1: derive the 64th height without a 64th VA entry");

    // The coded width is 320 pixels before upscaling. With 128-pixel superblocks, both axes
    // need three superblocks, and their MI boundaries end inside the last superblock.
    p.frame_width_minus1 = 639;
    p.frame_height_minus1 = 375;
    p.seq_info_fields.fields.use_128x128_superblock = 1;
    p.pic_info_fields.bits.use_superres = 1;
    p.superres_scale_denominator = 16;
    p.tile_cols = 2;
    p.tile_rows = 2;
    VkVaDecodeJob scaled;
    const auto& scaledGrid = scaled.av1.tileInfo;
    Check(translate(&scaled) == VA_STATUS_SUCCESS && scaledGrid.pWidthInSbsMinus1[1] == 1 &&
              scaledGrid.pHeightInSbsMinus1[1] == 1 && scaledGrid.pMiColStarts[1] == 32 && scaledGrid.pMiColStarts[2] == 80 &&
              scaledGrid.pMiRowStarts[1] == 32 && scaledGrid.pMiRowStarts[2] == 94,
          "av1: derive edge tiles from coded dimensions and clip MI boundaries to the frame");

    p.superres_scale_denominator = 17;
    VkVaDecodeJob badScale;
    Check(translate(&badScale) == VA_STATUS_ERROR_INVALID_PARAMETER, "av1: reject an invalid superres denominator");
}

// ---- VP9 ----

void TestVP9() {
    VkVaVP9References builder;
    VkVaReferenceState state;
    VADecPictureParameterBufferVP9 p = {};
    for (VASurfaceID& surface : p.reference_frames) {
        surface = VA_INVALID_SURFACE;
    }
    p.frame_width = 352;
    p.frame_height = 288;
    Check(builder.Build(1, p, &state) == VA_STATUS_SUCCESS, "vp9: key frame builds");
    Check((state.entryCount == 8) && (state.entries[0].surface == VVS_DPB_MAP_NO_SURFACE) && (state.referenceNameEntries[0] == -1),
          "vp9: a key frame names nothing");
    Check((state.codedExtent.width == 352) && (state.codedExtent.height == 288), "vp9: coded size");

    p.pic_fields.bits.frame_type = 1;
    p.reference_frames[0] = 1;
    p.reference_frames[5] = 2;
    p.pic_fields.bits.last_ref_frame = 5;
    p.pic_fields.bits.golden_ref_frame = 0;
    p.pic_fields.bits.alt_ref_frame = 5;
    Check(builder.Build(3, p, &state) == VA_STATUS_SUCCESS, "vp9: inter frame builds");
    Check((state.referenceNameEntries[0] == 5) && (state.referenceNameEntries[1] == 0) && (state.referenceNameEntries[2] == 5),
          "vp9: LAST, GOLDEN and ALTREF are reference_frames indices");
    Check((state.entries[5].surface == 2) && (state.entries[1].surface == VVS_DPB_MAP_NO_SURFACE), "vp9: the eight entries");

    p.pic_fields.bits.intra_only = 1;
    Check(builder.Build(4, p, &state) == VA_STATUS_SUCCESS, "vp9: intra-only frame builds");
    Check(state.referenceNameEntries[0] == -1, "vp9: an intra-only frame names nothing");
}

// Translates a picture of a configuration's first stream: its parameters, one slice and a byte of data.
template <typename Slice, typename Picture>
VAStatus TranslateOne(VAProfile profile, const Picture& picture, size_t pictureSize, VkVaDecodeJob* job) {
    Slice slice = {};
    slice.slice_data_size = 1;
    const uint8_t data = 0;
    const std::vector<VkVaBufferView> buffers = {
        {VAPictureParameterBufferType, static_cast<uint32_t>(pictureSize), 1, reinterpret_cast<const uint8_t*>(&picture),
         pictureSize},
        {VASliceParameterBufferType, sizeof(slice), 1, reinterpret_cast<const uint8_t*>(&slice), sizeof(slice)},
        {VASliceDataBufferType, 1, 1, &data, 1}};
    return VkVaDecodeTranslator::Create(profile)->Translate(1, {64, 64}, buffers, job);
}

// chroma_format_idc (Table 6-1) and the bit depths as Vulkan's flags, by which the format checks below go.
void TestFormatFlags() {
    Check((VkVaChromaOfFormatIdc(0) == VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR) &&
              (VkVaChromaOfFormatIdc(1) == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR) &&
              (VkVaChromaOfFormatIdc(2) == VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR) &&
              (VkVaChromaOfFormatIdc(3) == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR),
          "the chroma subsampling of each chroma_format_idc");
    Check((VkVaSurfaceChroma(VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR) == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR) &&
              (VkVaSurfaceChroma(VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR) == VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR) &&
              (VkVaSurfaceChroma(VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR) == VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR) &&
              (VkVaSurfaceChroma(VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR) == VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR),
          "the surfaces of monochrome pictures are 4:2:0, those of the others have their own subsampling");
    Check((VkVaBitDepthFlag(8) == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR) &&
              (VkVaBitDepthFlag(10) == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR) &&
              (VkVaBitDepthFlag(12) == VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR) &&
              (VkVaBitDepthFlag(9) == VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR),
          "the flag of each bit depth");
}

void TestH264Formats() {
    const struct {
        VAProfile profile;
        uint32_t chromaFormatIdc;
        uint32_t bits;
        StdVideoH264ProfileIdc std;
    } formats[] = {
        {VAProfileH264High, 1, 8, STD_VIDEO_H264_PROFILE_IDC_HIGH},
        {VkVaProfileH264High10, 1, 8, STD_VIDEO_H264_PROFILE_IDC_HIGH_10},
        {VkVaProfileH264High10, 1, 10, STD_VIDEO_H264_PROFILE_IDC_HIGH_10},
        {VkVaProfileH264High422, 2, 8, STD_VIDEO_H264_PROFILE_IDC_HIGH_422},
        {VkVaProfileH264High422, 2, 10, STD_VIDEO_H264_PROFILE_IDC_HIGH_422},
        {VAProfileH264High, 0, 8, STD_VIDEO_H264_PROFILE_IDC_HIGH},
    };
    for (const auto& f : formats) {
        VAPictureParameterBufferH264 p = MarkingParameters(1, 0, 0);
        p.seq_fields.bits.chroma_format_idc = f.chromaFormatIdc;
        p.bit_depth_luma_minus8 = static_cast<uint8_t>(f.bits - 8);
        p.bit_depth_chroma_minus8 = static_cast<uint8_t>(f.bits - 8);
        VkVaDecodeJob job;
        const std::string what = "h264 profile " + std::to_string(static_cast<int>(f.profile)) + ", chroma_format_idc " +
                                 std::to_string(f.chromaFormatIdc) + ", " + std::to_string(f.bits) + " bits: ";
        Check(TranslateOne<VASliceParameterBufferH264>(f.profile, p, sizeof(p), &job) == VA_STATUS_SUCCESS, what + "translates");
        Check((job.format.codecProfile == static_cast<uint32_t>(f.std)) && (job.h264.sps.profile_idc == f.std), what + "profile");
        Check((job.format.chromaSubsampling == VkVaChromaOfFormatIdc(f.chromaFormatIdc)) &&
                  (job.format.lumaBitDepth == VkVaBitDepthFlag(f.bits)) && (job.format.chromaBitDepth == VkVaBitDepthFlag(f.bits)),
              what + "format");
    }
    // VA-API has no field for its lossless macroblocks and no 8x8 scaling lists for its Cb and Cr.
    Check(VkVaDecodeTranslator::Create(VkVaProfileH264High444Predictive) == nullptr,
          "h264: High 4:4:4 Predictive has no decode translator");
}

// The initial QPs reach Vulkan as the PPS codes them, from a client that copies the coded values and from one
// that adds QpBdOffsetY, 12 at 10 bits.
void TestH264InitialQps() {
    const struct {
        uint32_t bits;
        int32_t sentQp;
        int32_t sentQs;
        int32_t codedQp;
        int32_t codedQs;
    } pictures[] = {
        {10, 0, 0, 0, 0},       {10, 12, 12, 0, 0},      // the values most encoders code
        {10, -6, 0, -6, 0},     {10, 6, 12, -6, 0},      //
        {10, 2, -10, 2, -10},   {10, 14, 2, 2, -10},     // the conformance stream Hi422FR6_SONY_A
        {10, -38, 0, -38, 0},   {10, -26, 12, -38, 0},   // the lowest initial QP
        {10, 25, 0, 25, 0},     {10, 37, 12, 25, 0},     // the highest
        {10, 25, -12, 25, -12}, {10, 37, 0, 25, -12},    // told by the upper limit of pic_init_qp_minus26
        {10, -27, 5, -27, 5},   {10, -38, 25, -38, 25},  // told by what libavcodec's least value is
        {8, 25, 25, 25, 25},    {8, -26, -26, -26, -26}  // no offset at 8 bits
    };
    for (const auto& t : pictures) {
        VAPictureParameterBufferH264 p = MarkingParameters(1, 0, 0);
        p.seq_fields.bits.chroma_format_idc = 2;
        p.bit_depth_luma_minus8 = static_cast<uint8_t>(t.bits - 8);
        p.bit_depth_chroma_minus8 = static_cast<uint8_t>(t.bits - 8);
        p.pic_init_qp_minus26 = static_cast<int8_t>(t.sentQp);
        p.pic_init_qs_minus26 = static_cast<int8_t>(t.sentQs);
        VkVaDecodeJob job;
        const VAStatus status = TranslateOne<VASliceParameterBufferH264>(VkVaProfileH264High422, p, sizeof(p), &job);
        Check((status == VA_STATUS_SUCCESS) && (job.h264.pps.pic_init_qp_minus26 == t.codedQp) &&
                  (job.h264.pps.pic_init_qs_minus26 == t.codedQs),
              "h264: initial QPs " + std::to_string(t.sentQp) + ", " + std::to_string(t.sentQs) + " at " + std::to_string(t.bits) +
                  " bits");
    }
}

void TestH265Formats() {
    // A 4:2:0 picture of a range extensions profile keeps that profile, whose coding tools it may use.
    const struct {
        VAProfile profile;
        uint32_t chromaFormatIdc;
        uint32_t bits;
        StdVideoH265ProfileIdc std;
    } formats[] = {
        {VAProfileHEVCMain, 1, 8, STD_VIDEO_H265_PROFILE_IDC_MAIN},
        {VAProfileHEVCMain10, 1, 8, STD_VIDEO_H265_PROFILE_IDC_MAIN},
        {VAProfileHEVCMain10, 1, 10, STD_VIDEO_H265_PROFILE_IDC_MAIN_10},
        {VAProfileHEVCMain12, 1, 8, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
        {VAProfileHEVCMain12, 1, 12, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
        {VAProfileHEVCMain422_10, 1, 10, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
        {VAProfileHEVCMain422_10, 2, 8, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
        {VAProfileHEVCMain422_12, 2, 12, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
        {VAProfileHEVCMain444, 3, 8, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
        {VAProfileHEVCMain444_10, 3, 10, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
        {VAProfileHEVCMain444_12, 3, 12, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS},
    };
    const auto parameters = [](uint32_t chromaFormatIdc, uint32_t lumaBits, uint32_t chromaBits) {
        VAPictureParameterBufferHEVCExtension p = {};
        p.base = HevcParameters(0, 16);
        p.base.pic_fields.bits.chroma_format_idc = chromaFormatIdc;
        p.base.bit_depth_luma_minus8 = static_cast<uint8_t>(lumaBits - 8);
        p.base.bit_depth_chroma_minus8 = static_cast<uint8_t>(chromaBits - 8);
        return p;
    };
    const auto translate = [](VAProfile profile, const VAPictureParameterBufferHEVCExtension& p, size_t size, VkVaDecodeJob* job) {
        return TranslateOne<VASliceParameterBufferHEVC>(profile, p, size, job);
    };
    for (const auto& f : formats) {
        const VAPictureParameterBufferHEVCExtension p = parameters(f.chromaFormatIdc, f.bits, f.bits);
        VkVaDecodeJob job;
        const std::string what = "h265 profile " + std::to_string(static_cast<int>(f.profile)) + ", chroma_format_idc " +
                                 std::to_string(f.chromaFormatIdc) + ", " + std::to_string(f.bits) + " bits: ";
        Check(translate(f.profile, p, sizeof(p), &job) == VA_STATUS_SUCCESS, what + "translates");
        Check((job.format.codecProfile == static_cast<uint32_t>(f.std)) && (job.h265.profileTierLevel.general_profile_idc == f.std),
              what + "profile");
        Check((job.format.chromaSubsampling == VkVaChromaOfFormatIdc(f.chromaFormatIdc)) &&
                  (job.format.lumaBitDepth == VkVaBitDepthFlag(f.bits)) && (job.format.chromaBitDepth == VkVaBitDepthFlag(f.bits)),
              what + "format");
    }

    // The range extension of a client that sends it, and of one that sends the base structure alone.
    VAPictureParameterBufferHEVCExtension p = parameters(3, 8, 8);
    auto& range = p.rext.range_extension_pic_fields.bits;
    range.transform_skip_rotation_enabled_flag = 1;
    range.implicit_rdpcm_enabled_flag = 1;
    range.high_precision_offsets_enabled_flag = 1;
    range.cross_component_prediction_enabled_flag = 1;
    p.rext.log2_max_transform_skip_block_size_minus2 = 3;
    for (const size_t size : {sizeof(p), sizeof(p.base)}) {
        VkVaDecodeJob job;
        const std::string what = "h265: a picture buffer of " + std::to_string(size) + " bytes: ";
        Check(translate(VAProfileHEVCMain444, p, size, &job) == VA_STATUS_SUCCESS, what + "translates");
        const uint32_t sent = (size == sizeof(p)) ? 1 : 0;
        const StdVideoH265SpsFlags& sps = job.h265.sps.flags;
        Check((sps.transform_skip_rotation_enabled_flag == sent) && (sps.implicit_rdpcm_enabled_flag == sent) &&
                  (sps.high_precision_offsets_enabled_flag == sent) && !sps.transform_skip_context_enabled_flag &&
                  !sps.explicit_rdpcm_enabled_flag && !sps.intra_smoothing_disabled_flag &&
                  !sps.persistent_rice_adaptation_enabled_flag && (sps.sps_range_extension_flag == sent),
              what + "the SPS's range extension");
        Check((job.h265.pps.flags.cross_component_prediction_enabled_flag == sent) &&
                  (job.h265.pps.log2_max_transform_skip_block_size_minus2 == 3 * sent),
              what + "the PPS's range extension");
    }

    // Table A.1 and A.3.5: what none of the profiles allows.
    for (uint32_t tool = 0; tool < 3; tool++) {
        p = parameters(3, 10, 10);
        p.base.pic_fields.bits.separate_colour_plane_flag = (tool == 0) ? 1 : 0;
        range.extended_precision_processing_flag = (tool == 1) ? 1 : 0;
        range.cabac_bypass_alignment_enabled_flag = (tool == 2) ? 1 : 0;
        VkVaDecodeJob job;
        Check(translate(VAProfileHEVCMain444_10, p, sizeof(p), &job) == VA_STATUS_ERROR_UNIMPLEMENTED,
              "h265: refused coding tool " + std::to_string(tool));
    }

    // Different depths of luma and chroma reach the backend, which has no surface for them.
    VkVaDecodeJob mixed;
    Check((translate(VAProfileHEVCMain444_12, parameters(3, 8, 12), sizeof(p), &mixed) == VA_STATUS_SUCCESS) &&
              (mixed.format.lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR) &&
              (mixed.format.chromaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR),
          "h265: 8-bit luma with 12-bit chroma");
}

// AV1 tiles as Chromium renders them, one parameter buffer per tile and one data buffer for the frame,
// and H.265 slices as FFmpeg does, a parameter buffer and a data buffer per slice.
void TestSlicePairing() {
    std::vector<uint8_t> frame(100, 0);
    VASliceParameterBufferAV1 tiles[4] = {};
    std::vector<VkVaBufferView> buffers;
    buffers.push_back({VASliceDataBufferType, 100, 1, frame.data(), frame.size()});
    for (VASliceParameterBufferAV1& tile : tiles) {
        buffers.push_back({VASliceParameterBufferType, sizeof(tile), 1, reinterpret_cast<const uint8_t*>(&tile), sizeof(tile)});
    }
    std::vector<VASliceParameterBufferAV1> storage;
    const auto av1 = VkVaCollectSlices(buffers, sizeof(VASliceParameterBufferAV1), &storage);
    Check(av1.size() == 4, "slices: four AV1 tiles");
    for (const auto& tile : av1) {
        Check(tile.data == &buffers[0], "slices: every AV1 tile in the frame's data buffer");
    }

    std::vector<uint8_t> data[2] = {std::vector<uint8_t>(10, 0), std::vector<uint8_t>(20, 0)};
    VASliceParameterBufferHEVC slices[2] = {};
    buffers.clear();
    for (int i = 0; i < 2; i++) {
        buffers.push_back(
            {VASliceParameterBufferType, sizeof(slices[i]), 1, reinterpret_cast<const uint8_t*>(&slices[i]), sizeof(slices[i])});
        buffers.push_back({VASliceDataBufferType, static_cast<uint32_t>(data[i].size()), 1, data[i].data(), data[i].size()});
    }
    std::vector<VASliceParameterBufferHEVC> hevcStorage;
    const auto hevc = VkVaCollectSlices(buffers, sizeof(VASliceParameterBufferHEVC), &hevcStorage);
    Check((hevc.size() == 2) && (hevc[0].data == &buffers[1]) && (hevc[1].data == &buffers[3]),
          "slices: H.265 slice k with data buffer k");
}

}  // namespace

int main() {
    TestH264();
    TestH264LongTerm();
    TestH265();
    TestAV1();
    TestAV1TileGeometry();
    TestVP9();
    TestFormatFlags();
    TestH264Formats();
    TestH264InitialQps();
    TestH265Formats();
    TestSlicePairing();
    if (g_failures) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    printf("vkva-references-test: all checks passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
