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

#include "VkVaHeaderBits.h"
#include "VkVaReferences.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

constexpr uint8_t kNoListEntry = 0xFF;
constexpr uint32_t kHevcSliceB = 0;
constexpr uint32_t kHevcSliceP = 1;
constexpr uint32_t kNalBlaWLp = 16;
constexpr uint32_t kNalIdrWRadl = 19;
constexpr uint32_t kNalIdrNLp = 20;
constexpr uint32_t kNalIrapReserved23 = 23;
constexpr uint32_t kNalCraNut = 21;
constexpr uint32_t kNalSliceLast = 9;  // TRAIL_N .. RASL_R are 0 to 9

uint32_t CeilLog2(uint32_t value) {
    uint32_t bits = 0;
    while ((1ull << bits) < value) {
        bits++;
    }
    return bits;
}

// One long-term entry of a slice segment header (7.3.6.1, 7.4.7.1).
struct LongTermEntry {
    bool fromSps = false;  // lt_idx_sps: its POC LSBs and use are the SPS candidate's
    uint32_t pocLsb = 0;   // PocLsbLt
    bool usedByCurrPic = false;
    bool msbPresent = false;
    uint32_t msbCycle = 0;  // DeltaPocMsbCycleLt
};

// Reads the slice_pic_order_cnt_lsb and the long-term entries of a slice's header, with the PPS and
// SPS values VA's picture parameters carry. False for a dependent slice segment, which repeats no
// header, and for a header that does not read.
bool ReadLongTermEntries(const VAPictureParameterBufferHEVC& picture, const uint8_t* nal, size_t size, uint32_t* pocLsb,
                         std::vector<LongTermEntry>* entries) {
    VkVaHeaderBits bits(nal, size);
    uint32_t nalType = 0;
    uint32_t value = 0;
    // nal_unit_header(): forbidden_zero_bit, nal_unit_type, nuh_layer_id, nuh_temporal_id_plus1.
    if (!bits.Read(1, &value) || value || !bits.Read(6, &nalType) || !bits.Skip(9)) {
        return false;
    }
    if ((nalType > kNalSliceLast) && ((nalType < kNalBlaWLp) || (nalType > kNalCraNut))) {
        return false;
    }
    uint32_t firstSliceSegment = 0;
    if (!bits.Read(1, &firstSliceSegment)) {
        return false;
    }
    if ((nalType >= kNalBlaWLp) && (nalType <= kNalIrapReserved23) && !bits.Skip(1)) {  // no_output_of_prior_pics_flag
        return false;
    }
    if (!bits.ReadUe(&value)) {  // slice_pic_parameter_set_id
        return false;
    }
    if (!firstSliceSegment) {
        uint32_t dependent = 0;
        if (picture.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag && !bits.Read(1, &dependent)) {
            return false;
        }
        if (dependent) {
            return false;
        }
        const uint32_t ctbLog2 =
            picture.log2_min_luma_coding_block_size_minus3 + 3u + picture.log2_diff_max_min_luma_coding_block_size;
        const uint32_t ctb = 1u << ctbLog2;
        const uint32_t ctbs = ((picture.pic_width_in_luma_samples + ctb - 1) >> ctbLog2) *
                              ((picture.pic_height_in_luma_samples + ctb - 1) >> ctbLog2);
        if (!bits.Skip(CeilLog2(ctbs))) {  // slice_segment_address
            return false;
        }
    }
    // slice_reserved_flag[], slice_type, pic_output_flag, colour_plane_id.
    if (!bits.Skip(picture.num_extra_slice_header_bits) || !bits.ReadUe(&value)) {
        return false;
    }
    if (picture.slice_parsing_fields.bits.output_flag_present_flag && !bits.Skip(1)) {
        return false;
    }
    if (picture.pic_fields.bits.separate_colour_plane_flag && !bits.Skip(2)) {
        return false;
    }
    entries->clear();
    if ((nalType == kNalIdrWRadl) || (nalType == kNalIdrNLp)) {
        *pocLsb = 0;
        return true;
    }
    const uint32_t lsbBits = picture.log2_max_pic_order_cnt_lsb_minus4 + 4u;
    uint32_t shortTermFromSps = 0;
    if (!bits.Read(lsbBits, pocLsb) || !bits.Read(1, &shortTermFromSps)) {
        return false;
    }
    // A short-term set the slice codes is st_rps_bits long; one from the SPS is an index.
    if (!shortTermFromSps) {
        if (!bits.Skip(picture.st_rps_bits)) {
            return false;
        }
    } else if ((picture.num_short_term_ref_pic_sets > 1) && !bits.Skip(CeilLog2(picture.num_short_term_ref_pic_sets))) {
        return false;
    }
    if (!picture.slice_parsing_fields.bits.long_term_ref_pics_present_flag) {
        return true;
    }
    uint32_t spsEntries = 0;
    uint32_t sliceEntries = 0;
    if ((picture.num_long_term_ref_pic_sps > 0) && !bits.ReadUe(&spsEntries)) {
        return false;
    }
    if (!bits.ReadUe(&sliceEntries) || (spsEntries > picture.num_long_term_ref_pic_sps) || (spsEntries + sliceEntries > 32)) {
        return false;
    }
    for (uint32_t i = 0; i < spsEntries + sliceEntries; i++) {
        LongTermEntry entry;
        if (i < spsEntries) {
            entry.fromSps = true;
            if ((picture.num_long_term_ref_pic_sps > 1) && !bits.Skip(CeilLog2(picture.num_long_term_ref_pic_sps))) {
                return false;  // lt_idx_sps
            }
        } else {
            uint32_t used = 0;
            if (!bits.Read(lsbBits, &entry.pocLsb) || !bits.Read(1, &used)) {
                return false;
            }
            entry.usedByCurrPic = used;
        }
        uint32_t msbPresent = 0;
        uint32_t cycle = 0;
        if (!bits.Read(1, &msbPresent) || (msbPresent && !bits.ReadUe(&cycle))) {
            return false;
        }
        entry.msbPresent = msbPresent;
        // 7-52: the cycles accumulate over the SPS entries, and again over the slice's own.
        entry.msbCycle = ((i == 0) || (i == spsEntries)) ? cycle : cycle + entries->back().msbCycle;
        entries->push_back(entry);
    }
    return true;
}

// RefPicSetLtCurr in the order of a slice header's long-term entries (8-5): each entry the slice
// codes names its picture by POC, an SPS candidate's picture is the one the slice's entries leave.
// False when the header does not read or its entries do not account for the LtCurr pictures.
bool LongTermOrderFromHeader(const VAPictureParameterBufferHEVC& picture, const VkVaH265Slice& slice,
                             const VkVaReferenceState& state, std::vector<uint8_t>* lt) {
    if ((slice.parameters == nullptr) || (slice.data == nullptr)) {
        return false;
    }
    const VASliceParameterBufferHEVC& parameters = *slice.parameters;
    if ((parameters.slice_data_offset > slice.dataSize) ||
        (parameters.slice_data_size > slice.dataSize - parameters.slice_data_offset)) {
        return false;
    }
    uint32_t pocLsb = 0;
    std::vector<LongTermEntry> entries;
    if (!ReadLongTermEntries(picture, slice.data + parameters.slice_data_offset, parameters.slice_data_size, &pocLsb, &entries)) {
        return false;
    }
    const int32_t maxPocLsb = 1 << (picture.log2_max_pic_order_cnt_lsb_minus4 + 4);
    const int32_t poc = picture.CurrPic.pic_order_cnt;
    if (static_cast<int32_t>(pocLsb) != (poc & (maxPocLsb - 1))) {
        return false;  // the header read out of step with VA's parameters
    }
    std::vector<uint8_t> remaining = *lt;
    std::vector<uint8_t> order;
    size_t spsEntries = 0;
    for (const LongTermEntry& entry : entries) {
        if (entry.fromSps) {
            spsEntries++;
            continue;
        }
        if (!entry.usedByCurrPic) {
            continue;
        }
        int64_t pocLt = entry.pocLsb;
        if (entry.msbPresent) {
            pocLt += poc - static_cast<int64_t>(entry.msbCycle) * maxPocLsb - (poc & (maxPocLsb - 1));
        }
        auto match = std::find_if(remaining.begin(), remaining.end(), [&](uint8_t index) {
            const int32_t candidate = state.entries[index].picOrderCnt[0];
            return entry.msbPresent ? (candidate == pocLt) : ((candidate & (maxPocLsb - 1)) == pocLt);
        });
        if (match == remaining.end()) {
            return false;
        }
        order.push_back(*match);
        remaining.erase(match);
    }
    // The SPS entries come first (7.3.6.1). One picture left is theirs; with more, their order is
    // in the SPS.
    if ((remaining.size() > 1) || (remaining.size() > spsEntries)) {
        return false;
    }
    order.insert(order.begin(), remaining.begin(), remaining.end());
    *lt = order;
    return true;
}

// RefPicSetLtCurr in the order of a P or B slice's initial RefPicList0 (8-8): StCurrBefore,
// StCurrAfter, then LtCurr, when the slice does not modify its lists and its active entries reach
// the long-term ones.
bool LongTermOrderFromList(const VAPictureParameterBufferHEVC& picture, const VkVaH265Slice& slice, const int8_t* vaIndex,
                           size_t shortTerm, std::vector<uint8_t>* lt) {
    if (slice.parameters == nullptr) {
        return false;
    }
    const VASliceParameterBufferHEVC& parameters = *slice.parameters;
    const uint32_t type = parameters.LongSliceFlags.fields.slice_type;
    if (picture.slice_parsing_fields.bits.lists_modification_present_flag || ((type != kHevcSliceB) && (type != kHevcSliceP)) ||
        (parameters.num_ref_idx_l0_active_minus1 + 1u < shortTerm + lt->size())) {
        return false;
    }
    std::vector<uint8_t> order;
    for (size_t k = shortTerm; k < shortTerm + lt->size(); k++) {
        const uint8_t entry = parameters.RefPicList[0][k];
        if ((entry == kNoListEntry) || (entry >= 15) || (vaIndex[entry] < 0)) {
            return false;
        }
        order.push_back(static_cast<uint8_t>(vaIndex[entry]));
    }
    std::vector<uint8_t> sortedOrder = order;
    std::vector<uint8_t> sortedLt = *lt;
    std::sort(sortedOrder.begin(), sortedOrder.end());
    std::sort(sortedLt.begin(), sortedLt.end());
    if (sortedOrder != sortedLt) {
        return false;
    }
    *lt = order;
    return true;
}

}  // namespace

VAStatus VkVaH265References::Build(VASurfaceID target, const VAPictureParameterBufferHEVC& picture, const VkVaH265Slice* slices,
                                   size_t sliceCount, VkVaReferenceState* state) {
    *state = VkVaReferenceState();
    if (target == VA_INVALID_SURFACE) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    // ReferenceFrames lists every picture of the DPB still marked as a reference, "Foll" ones too.
    // vaIndex maps each ReferenceFrames index to its entry, for the slices' lists.
    int8_t vaIndex[15];
    std::fill(vaIndex, vaIndex + 15, -1);
    std::vector<uint8_t> before, after, lt;
    for (int i = 0; i < 15; i++) {
        const VAPictureHEVC& p = picture.ReferenceFrames[i];
        if ((p.flags & VA_PICTURE_HEVC_INVALID) || (p.picture_id == VA_INVALID_SURFACE)) {
            continue;
        }
        const uint8_t index = static_cast<uint8_t>(state->entryCount);
        VvsDpbMapEntry& entry = state->entries[state->entryCount++];  // VA lists at most 15 references
        // A picture this context never decoded: one FFmpeg generated for a missing reference, or a
        // reference lost to a seek. It has no content to bind.
        if (m_decoded.count(p.picture_id)) {
            entry.surface = p.picture_id;
        } else {
            entry.surface = VVS_DPB_MAP_NO_SURFACE;
            entry.flags |= VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT;
        }
        if (p.flags & VA_PICTURE_HEVC_LONG_TERM_REFERENCE) {
            entry.flags |= VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
        }
        entry.picOrderCnt[0] = p.pic_order_cnt;
        vaIndex[i] = static_cast<int8_t>(index);
        if (p.flags & VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE) {
            before.push_back(index);
        } else if (p.flags & VA_PICTURE_HEVC_RPS_ST_CURR_AFTER) {
            after.push_back(index);
        } else if (p.flags & VA_PICTURE_HEVC_RPS_LT_CURR) {
            lt.push_back(index);
        }
    }

    // 8.3.2: PocStCurrBefore runs from the closest preceding picture back, PocStCurrAfter from the
    // closest following one on.
    auto poc = [state](uint8_t index) { return state->entries[index].picOrderCnt[0]; };
    std::stable_sort(before.begin(), before.end(), [&poc](uint8_t a, uint8_t b) { return poc(a) > poc(b); });
    std::stable_sort(after.begin(), after.end(), [&poc](uint8_t a, uint8_t b) { return poc(a) < poc(b); });

    // PocLtCurr follows the slice header's long-term entries, which VA does not list. Every slice of
    // a picture carries the same ones (7.4.7.1), so the first header that accounts for the LtCurr
    // pictures gives the order; a slice's initial RefPicList0 is the other source.
    if (lt.size() > 1) {
        bool ordered = false;
        for (size_t s = 0; !ordered && (s < sliceCount); s++) {
            ordered = LongTermOrderFromHeader(picture, slices[s], *state, &lt);
        }
        for (size_t s = 0; !ordered && (s < sliceCount); s++) {
            ordered = LongTermOrderFromList(picture, slices[s], vaIndex, before.size() + after.size(), &lt);
        }
        if (!ordered) {
            state->notes.emplace_back("lt-curr order unknown: kept in ReferenceFrames order");
        }
    }

    // Vulkan's RefPicSet lists hold eight entries each: a picture that lists more cannot be decoded.
    if ((before.size() > STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) ||
        (after.size() > STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) || (lt.size() > STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    std::copy(before.begin(), before.end(), state->h265StCurrBefore);
    std::copy(after.begin(), after.end(), state->h265StCurrAfter);
    std::copy(lt.begin(), lt.end(), state->h265LtCurr);

    state->setup.h265.PicOrderCntVal = picture.CurrPic.pic_order_cnt;
    m_decoded[target] = picture.CurrPic.pic_order_cnt;
    return VA_STATUS_SUCCESS;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
