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

#include <algorithm>
#include <cstdio>

#include "VkVaHeaderBits.h"
#include "VkVaReferences.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

constexpr uint32_t kFieldMask = VA_PICTURE_H264_TOP_FIELD | VA_PICTURE_H264_BOTTOM_FIELD;
constexpr uint32_t kReferenceMask = VA_PICTURE_H264_SHORT_TERM_REFERENCE | VA_PICTURE_H264_LONG_TERM_REFERENCE;
// VA_PICTURE_H264_NON_EXISTING, defined here for libva headers older than 2.24.
constexpr uint32_t kNonExisting = 0x00000020;

// An entry that names a reference picture. Unused entries carry VA_PICTURE_H264_INVALID, or no
// reference flag at all.
bool NamesReference(const VAPictureH264& p) {
    return !(p.flags & VA_PICTURE_H264_INVALID) && (p.flags & (kReferenceMask | kNonExisting));
}

// Whether an entry's POCs equal poc, on the fields the entry references.
bool SamePoc(const VAPictureH264& p, const int32_t poc[2]) {
    const uint32_t onlyField = p.flags & kFieldMask;
    const bool top = (onlyField != VA_PICTURE_H264_BOTTOM_FIELD);
    const bool bottom = (onlyField != VA_PICTURE_H264_TOP_FIELD);
    return (!top || (p.TopFieldOrderCnt == poc[0])) && (!bottom || (p.BottomFieldOrderCnt == poc[1]));
}

constexpr uint32_t kNalSlice = 1;
constexpr uint32_t kNalIdrSlice = 5;
constexpr uint32_t kSliceP = 0;
constexpr uint32_t kSliceB = 1;
constexpr uint32_t kSliceI = 2;
constexpr uint32_t kSliceSP = 3;
constexpr uint32_t kSliceSI = 4;
// Loop bounds well above what a header holds: 32 references per list, and per picture at most one
// operation for each reference and the current picture plus the last ones (7.4.3.1, 7.4.3.3).
constexpr uint32_t kMaxListModifications = 66;
constexpr uint32_t kMaxMarkingOperations = 70;

// A memory_management_control_operation that assigns a LongTermFrameIdx: 3 to the short-term
// picture picNumX names (8.2.5.4.3), 6 to the current picture (8.2.5.4.6).
struct Assignment {
    uint32_t operation = 0;
    uint32_t differenceOfPicNumsMinus1 = 0;
    uint32_t longTermFrameIdx = 0;
};

// What a picture's dec_ref_pic_marking() assigns (7.3.3.3).
struct Marking {
    bool idr = false;
    bool longTermReferenceFlag = false;  // an IDR picture becomes long-term with LongTermFrameIdx 0
    std::vector<Assignment> assignments;
};

// Skips the ref_pic_list_modification() entries of one list (7.3.3.1).
bool SkipListModification(VkVaHeaderBits& bits) {
    uint32_t flag = 0;
    if (!bits.Read(1, &flag)) {
        return false;
    }
    for (uint32_t i = 0; flag && (i < kMaxListModifications); i++) {
        uint32_t idc = 0;
        uint32_t value = 0;
        if (!bits.ReadUe(&idc) || (idc > 3)) {
            return false;
        }
        if (idc == 3) {
            return true;
        }
        if (!bits.ReadUe(&value)) {  // abs_diff_pic_num_minus1 or long_term_pic_num
            return false;
        }
    }
    return !flag;
}

// Skips the entries of one list in pred_weight_table() (7.3.3.2).
bool SkipWeights(VkVaHeaderBits& bits, uint32_t count, bool chroma) {
    for (uint32_t i = 0; i < count; i++) {
        uint32_t flag = 0;
        int32_t value = 0;
        if (!bits.Read(1, &flag) || (flag && (!bits.ReadSe(&value) || !bits.ReadSe(&value)))) {
            return false;
        }
        if (chroma && !bits.Read(1, &flag)) {
            return false;
        }
        for (uint32_t j = 0; chroma && flag && (j < 4); j++) {
            if (!bits.ReadSe(&value)) {
                return false;
            }
        }
    }
    return true;
}

// Reads the dec_ref_pic_marking() of a slice's header (7.3.3) with the SPS and PPS values VA's
// picture parameters carry. False for a non-reference picture, which marks nothing, for a NAL unit
// that is not a coded slice, and for a header that does not read.
bool ReadMarking(const VAPictureParameterBufferH264& picture, const VkVaH264Slice& slice, Marking* marking) {
    if ((slice.parameters == nullptr) || (slice.data == nullptr) || (slice.parameters->slice_data_offset >= slice.dataSize)) {
        return false;
    }
    const uint8_t* nal = slice.data + slice.parameters->slice_data_offset;
    size_t size = std::min<size_t>(slice.parameters->slice_data_size, slice.dataSize - slice.parameters->slice_data_offset);
    // A client may keep the Annex B start code in front of the NAL unit.
    if ((size >= 4) && (nal[0] == 0) && (nal[1] == 0) && (nal[2] == 0) && (nal[3] == 1)) {
        nal += 4;
        size -= 4;
    } else if ((size >= 3) && (nal[0] == 0) && (nal[1] == 0) && (nal[2] == 1)) {
        nal += 3;
        size -= 3;
    }
    VkVaHeaderBits bits(nal, size);
    uint32_t value = 0;
    uint32_t nalRefIdc = 0;
    uint32_t nalType = 0;
    if (!bits.Read(1, &value) || value || !bits.Read(2, &nalRefIdc) || !bits.Read(5, &nalType)) {
        return false;
    }
    if (((nalType != kNalSlice) && (nalType != kNalIdrSlice)) || (nalRefIdc == 0)) {
        return false;
    }
    *marking = Marking();
    marking->idr = (nalType == kNalIdrSlice);
    const auto& seq = picture.seq_fields.bits;
    const auto& pps = picture.pic_fields.bits;
    uint32_t sliceType = 0;
    // first_mb_in_slice, slice_type, pic_parameter_set_id.
    if (!bits.ReadUe(&value) || !bits.ReadUe(&sliceType) || !bits.ReadUe(&value)) {
        return false;
    }
    sliceType %= 5;
    // colour_plane_id when separate_colour_plane_flag, which VA calls residual_colour_transform_flag;
    // then frame_num.
    if ((seq.residual_colour_transform_flag && !bits.Skip(2)) || !bits.Skip(seq.log2_max_frame_num_minus4 + 4u)) {
        return false;
    }
    // field_pic_flag, bottom_field_flag.
    uint32_t fieldPic = 0;
    if (!seq.frame_mbs_only_flag && (!bits.Read(1, &fieldPic) || (fieldPic && !bits.Skip(1)))) {
        return false;
    }
    if (marking->idr && !bits.ReadUe(&value)) {  // idr_pic_id
        return false;
    }
    int32_t delta = 0;
    if (seq.pic_order_cnt_type == 0) {
        // pic_order_cnt_lsb, delta_pic_order_cnt_bottom.
        if (!bits.Skip(seq.log2_max_pic_order_cnt_lsb_minus4 + 4u) ||
            (pps.pic_order_present_flag && !fieldPic && !bits.ReadSe(&delta))) {
            return false;
        }
    } else if ((seq.pic_order_cnt_type == 1) && !seq.delta_pic_order_always_zero_flag) {
        // delta_pic_order_cnt[0] and [1].
        if (!bits.ReadSe(&delta) || (pps.pic_order_present_flag && !fieldPic && !bits.ReadSe(&delta))) {
            return false;
        }
    }
    if (pps.redundant_pic_cnt_present_flag && !bits.ReadUe(&value)) {  // redundant_pic_cnt
        return false;
    }
    const bool b = (sliceType == kSliceB);
    const bool p = (sliceType == kSliceP) || (sliceType == kSliceSP);
    if (b && !bits.Skip(1)) {  // direct_spatial_mv_pred_flag
        return false;
    }
    // The active list sizes: the slice's own when it overrides them, else the PPS defaults, which VA
    // does not carry but its slice parameters do as the active sizes.
    uint32_t l0 = slice.parameters->num_ref_idx_l0_active_minus1 + 1u;
    uint32_t l1 = slice.parameters->num_ref_idx_l1_active_minus1 + 1u;
    uint32_t override = 0;
    if ((p || b) && !bits.Read(1, &override)) {
        return false;
    }
    if (override) {
        if (!bits.ReadUe(&value)) {
            return false;
        }
        l0 = value + 1;
        if (b) {
            if (!bits.ReadUe(&value)) {
                return false;
            }
            l1 = value + 1;
        }
    }
    if (((sliceType != kSliceI) && (sliceType != kSliceSI) && !SkipListModification(bits)) || (b && !SkipListModification(bits))) {
        return false;
    }
    if ((pps.weighted_pred_flag && p) || ((pps.weighted_bipred_idc == 1) && b)) {
        // ChromaArrayType is 0 for monochrome and for separately coded colour planes.
        const bool chroma = !seq.residual_colour_transform_flag && (seq.chroma_format_idc != 0);
        // luma_log2_weight_denom, chroma_log2_weight_denom, then the lists.
        if (!bits.ReadUe(&value) || (chroma && !bits.ReadUe(&value)) || !SkipWeights(bits, l0, chroma) ||
            (b && !SkipWeights(bits, l1, chroma))) {
            return false;
        }
    }
    // dec_ref_pic_marking().
    if (marking->idr) {
        uint32_t longTerm = 0;
        if (!bits.Skip(1) || !bits.Read(1, &longTerm)) {  // no_output_of_prior_pics_flag, long_term_reference_flag
            return false;
        }
        marking->longTermReferenceFlag = (longTerm != 0);
        return true;
    }
    uint32_t adaptive = 0;
    if (!bits.Read(1, &adaptive)) {
        return false;
    }
    for (uint32_t i = 0; adaptive && (i < kMaxMarkingOperations); i++) {
        Assignment assignment;
        if (!bits.ReadUe(&assignment.operation) || (assignment.operation > 6)) {
            return false;
        }
        if (assignment.operation == 0) {
            return true;
        }
        const uint32_t operation = assignment.operation;
        if (((operation == 1) || (operation == 3)) && !bits.ReadUe(&assignment.differenceOfPicNumsMinus1)) {
            return false;
        }
        if ((operation == 2) && !bits.ReadUe(&value)) {  // long_term_pic_num
            return false;
        }
        if (((operation == 3) || (operation == 6)) && !bits.ReadUe(&assignment.longTermFrameIdx)) {
            return false;
        }
        if ((operation == 4) && !bits.ReadUe(&value)) {  // max_long_term_frame_idx_plus1
            return false;
        }
        if ((operation == 3) || (operation == 6)) {
            marking->assignments.push_back(assignment);
        }
    }
    return !adaptive;
}

}  // namespace

VAStatus VkVaH264References::Build(VASurfaceID target, const VAPictureParameterBufferH264& picture, const VkVaH264Slice* slices,
                                   size_t sliceCount, VkVaReferenceState* state) {
    *state = VkVaReferenceState();
    if (target == VA_INVALID_SURFACE) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const VAPictureH264& current = picture.CurrPic;
    const bool field = picture.pic_fields.bits.field_pic_flag;
    const uint32_t parity = field ? (current.flags & kFieldMask) : 0;
    if (field && (parity != VA_PICTURE_H264_TOP_FIELD) && (parity != VA_PICTURE_H264_BOTTOM_FIELD)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    // The second field of a frame follows its first field in decoding order, into the same surface,
    // with the same frame_num and the other parity.
    const auto targetRecord = m_records.find(target);
    state->secondField = field && (targetRecord != m_records.end()) && (m_lastTarget == target) && (m_lastParity != 0) &&
                         (m_lastParity != parity) && (targetRecord->second.fields == m_lastParity) &&
                         (targetRecord->second.frameNum == picture.frame_num);

    // The sixteen entries are all scanned: a client may leave unused entries between used ones.
    struct Candidate {
        const VAPictureH264* va;
        bool nonExisting;
        bool reset;  // the picture had MMCO5; the entry carries its POCs from before the reset
    };
    std::vector<Candidate> candidates;
    for (const VAPictureH264& p : picture.ReferenceFrames) {
        if (!NamesReference(p)) {
            continue;
        }
        Candidate candidate = {&p, true, false};
        const auto record = m_records.find(p.picture_id);
        if (!(p.flags & kNonExisting) && (p.picture_id != VA_INVALID_SURFACE) && (record != m_records.end())) {
            // An entry is the picture its surface holds when it describes that picture. A short-term
            // entry has the picture's frame_num, or 0 after the picture's MMCO5 (8.2.1), with the POCs
            // from before the reset or after it; a long-term entry's frame_idx is its
            // LongTermFrameIdx, so its POCs decide. Any other entry on the surface is a frame_num gap
            // frame that shares it.
            const Record& r = record->second;
            const bool longTerm = (p.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) != 0;
            if (!longTerm && (p.frame_idx == r.frameNum) && (r.frameNum != 0 || SamePoc(p, r.poc) || SamePoc(p, r.resetPoc))) {
                candidate.nonExisting = false;
                candidate.reset = r.reset && SamePoc(p, r.poc) && !SamePoc(p, r.resetPoc);
            } else if ((longTerm || (p.frame_idx == 0)) && SamePoc(p, r.poc)) {
                candidate.nonExisting = false;
                candidate.reset = longTerm ? r.reset : (r.frameNum != 0);
            } else if ((longTerm || (p.frame_idx == 0)) && SamePoc(p, r.resetPoc)) {
                candidate.nonExisting = false;
            }
            if (candidate.reset && !r.reset) {
                record->second.reset = true;
                record->second.frameNum = 0;
            }
            if (candidate.nonExisting) {
                char note[160];
                snprintf(note, sizeof(note), "frame_num %u on surface 0x%x, which holds frame_num %u: a gap frame", p.frame_idx,
                         p.picture_id, r.frameNum);
                state->notes.emplace_back(note);
            } else if (candidate.reset) {
                char note[128];
                snprintf(note, sizeof(note), "surface 0x%x: MMCO5 picture, its POCs reset (8.2.1)", p.picture_id);
                state->notes.emplace_back(note);
            }
        }
        candidates.push_back(candidate);
    }

    for (const Candidate& candidate : candidates) {
        const VAPictureH264& p = *candidate.va;
        VvsDpbMapEntry& entry = state->entries[state->entryCount++];  // VA lists at most 16 references
        entry.surface = candidate.nonExisting ? VVS_DPB_MAP_NO_SURFACE : p.picture_id;
        entry.frameIdx = p.frame_idx;  // FrameNum of a short-term reference
        if ((p.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) && !candidate.nonExisting) {
            // A long-term reference gets the LongTermFrameIdx its marking assigned, whatever the
            // client's frame_idx means (FFmpeg: that index; Chromium: frame_num).
            const Record& r = m_records.at(p.picture_id);
            if (r.longTermFrameIdx >= 0) {
                entry.frameIdx = static_cast<uint32_t>(r.longTermFrameIdx);
                if ((p.frame_idx != entry.frameIdx) && (p.frame_idx != r.frameNum)) {
                    char note[160];
                    snprintf(
                        note, sizeof(note),
                        "long-term reference on surface 0x%x: frame_idx %u from the client, LongTermFrameIdx %u from the marking",
                        p.picture_id, p.frame_idx, entry.frameIdx);
                    state->notes.emplace_back(note);
                }
            } else {
                char note[128];
                snprintf(note, sizeof(note),
                         "long-term reference on surface 0x%x: no marking read, frame_idx %u taken as LongTermFrameIdx",
                         p.picture_id, p.frame_idx);
                state->notes.emplace_back(note);
            }
        }
        entry.picOrderCnt[0] = p.TopFieldOrderCnt;
        entry.picOrderCnt[1] = p.BottomFieldOrderCnt;
        if (candidate.reset) {
            const Record& r = m_records.at(p.picture_id);
            entry.picOrderCnt[0] = r.resetPoc[0];
            entry.picOrderCnt[1] = r.resetPoc[1];
        }
        if (p.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) {
            entry.flags |= VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
        }
        if (candidate.nonExisting) {
            entry.flags |= VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT;
        } else {
            // VA marks a field only when that field alone is a reference; so does the entry.
            const uint32_t onlyField = p.flags & kFieldMask;
            if (onlyField == VA_PICTURE_H264_TOP_FIELD) {
                entry.flags |= VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT;
            } else if (onlyField == VA_PICTURE_H264_BOTTOM_FIELD) {
                entry.flags |= VVS_DPB_MAP_ENTRY_BOTTOM_FIELD_BIT;
            }
        }
    }

    StdVideoDecodeH264ReferenceInfo& setup = state->setup.h264;
    setup.FrameNum = picture.frame_num;
    setup.PicOrderCnt[0] = current.TopFieldOrderCnt;
    setup.PicOrderCnt[1] = current.BottomFieldOrderCnt;
    setup.flags.top_field_flag = (parity == VA_PICTURE_H264_TOP_FIELD) ? 1 : 0;
    setup.flags.bottom_field_flag = (parity == VA_PICTURE_H264_BOTTOM_FIELD) ? 1 : 0;
    setup.flags.used_for_long_term_reference = (current.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE) ? 1 : 0;

    const bool reference = picture.pic_fields.bits.reference_pic_flag;
    Record& record = m_records[target];
    if (state->secondField) {
        record.fields |= parity;
        record.poc[(parity == VA_PICTURE_H264_TOP_FIELD) ? 0 : 1] =
            (parity == VA_PICTURE_H264_TOP_FIELD) ? current.TopFieldOrderCnt : current.BottomFieldOrderCnt;
        record.reference = record.reference || reference;
    } else {
        record = Record();
        record.frameNum = picture.frame_num;
        record.poc[0] = current.TopFieldOrderCnt;
        record.poc[1] = current.BottomFieldOrderCnt;
        record.fields = field ? parity : kFieldMask;
        record.reference = reference;
    }
    // The POCs the picture has if it carries MMCO5: tempPicOrderCnt, the POC of the picture (the
    // smaller of a frame's two, a field's own), subtracted from those of its fields (8.2.1).
    const int32_t temp = (record.fields == kFieldMask)                  ? std::min(record.poc[0], record.poc[1])
                         : (record.fields == VA_PICTURE_H264_TOP_FIELD) ? record.poc[0]
                                                                        : record.poc[1];
    record.resetPoc[0] = record.poc[0] - temp;
    record.resetPoc[1] = record.poc[1] - temp;
    m_lastTarget = target;
    m_lastParity = parity;

    // The LongTermFrameIdx the picture's marking assigns, which takes effect after its decode
    // (8.2.5.1). Every slice of a picture carries the same dec_ref_pic_marking(); the first one that
    // reads is enough.
    Marking marking;
    bool marked = false;
    for (size_t i = 0; (i < sliceCount) && !marked; i++) {
        marked = ReadMarking(picture, slices[i], &marking);
    }
    if (!marked) {
        return VA_STATUS_SUCCESS;
    }
    if (marking.idr && marking.longTermReferenceFlag) {
        record.longTermFrameIdx = 0;
    }
    const uint32_t maxFrameNum = 1u << (picture.seq_fields.bits.log2_max_frame_num_minus4 + 4u);
    const int64_t currPicNum = field ? (2 * static_cast<int64_t>(picture.frame_num) + 1) : picture.frame_num;
    for (const Assignment& assignment : marking.assignments) {
        if (assignment.operation == 6) {
            record.longTermFrameIdx = static_cast<int32_t>(assignment.longTermFrameIdx);
            continue;
        }
        // picNumX names a short-term reference by PicNum (8.2.4.1): FrameNumWrap for a frame; for a
        // field, 2 * FrameNumWrap + 1 on the current parity and 2 * FrameNumWrap on the other.
        const int64_t picNumX = currPicNum - (static_cast<int64_t>(assignment.differenceOfPicNumsMinus1) + 1);
        VASurfaceID named = VA_INVALID_SURFACE;
        for (const Candidate& candidate : candidates) {
            const VAPictureH264& p = *candidate.va;
            if (candidate.nonExisting || !(p.flags & VA_PICTURE_H264_SHORT_TERM_REFERENCE)) {
                continue;
            }
            const int64_t wrap = (p.frame_idx > picture.frame_num) ? static_cast<int64_t>(p.frame_idx) - maxFrameNum : p.frame_idx;
            const uint32_t onlyField = p.flags & kFieldMask;  // 0: both fields, or a frame
            const bool sameParity = (onlyField != (parity ^ kFieldMask)) && ((2 * wrap + 1) == picNumX);
            const bool otherParity = (onlyField != parity) && ((2 * wrap) == picNumX);
            if (field ? (sameParity || otherParity) : (wrap == picNumX)) {
                named = p.picture_id;
                break;
            }
        }
        // The first field of the current frame, when a client does not list it.
        if ((named == VA_INVALID_SURFACE) && state->secondField && ((2 * static_cast<int64_t>(picture.frame_num)) == picNumX)) {
            named = target;
        }
        if (named != VA_INVALID_SURFACE) {
            m_records[named].longTermFrameIdx = static_cast<int32_t>(assignment.longTermFrameIdx);
        } else {
            char note[128];
            snprintf(note, sizeof(note),
                     "memory_management_control_operation 3 names picNum %lld, which no short-term reference has",
                     static_cast<long long>(picNumX));
            state->notes.emplace_back(note);
        }
    }
    return VA_STATUS_SUCCESS;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
