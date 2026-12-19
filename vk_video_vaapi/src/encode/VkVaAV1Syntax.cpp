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

#include "VkVaAV1Syntax.h"

#include <algorithm>

#include "VkVaEncodeBits.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

using Reader = VkVaSyntaxReader;

bool Fail(std::string* error, const char* reason) {
    *error = reason;
    return false;
}

// uvlc(): 4.10.3.
uint32_t Uvlc(Reader& r) {
    uint32_t leadingZeros = 0;
    while (r.Ok() && !r.F()) {
        if (++leadingZeros >= 32) {
            return 0xffffffffu;
        }
    }
    const uint32_t value = r.U(leadingZeros);
    return value + ((1u << leadingZeros) - 1);
}

// su(n): 4.10.6.
int32_t Su(Reader& r, uint32_t n) {
    int32_t value = static_cast<int32_t>(r.U(n));
    const int32_t signMask = 1 << (n - 1);
    if (value & signMask) {
        value -= 2 * signMask;
    }
    return value;
}

// ns(n): 4.10.7.
uint32_t Ns(Reader& r, uint32_t n) {
    uint32_t w = 0;
    for (uint32_t x = n; x != 0; x >>= 1) {
        w++;
    }
    const uint32_t m = (1u << w) - n;
    const uint32_t v = r.U(w - 1);
    if (v < m) {
        return v;
    }
    const uint32_t extraBit = r.U(1);
    return (v << 1) - m + extraBit;
}

uint32_t TileLog2(uint32_t blkSize, uint32_t target) {
    uint32_t k = 0;
    while ((blkSize << k) < target) {
        k++;
    }
    return k;
}

// color_config(): 5.5.2.
void ParseColorConfig(Reader& r, VkVaAV1SequenceHeader* s) {
    StdVideoAV1ColorConfig& c = s->color;
    const uint32_t profile = s->std.seq_profile;
    const bool highBitdepth = r.F();
    if ((profile == STD_VIDEO_AV1_PROFILE_PROFESSIONAL) && highBitdepth) {
        c.BitDepth = r.F() ? 12 : 10;
    } else {
        c.BitDepth = highBitdepth ? 10 : 8;
    }
    c.flags.mono_chrome = (profile == STD_VIDEO_AV1_PROFILE_HIGH) ? 0 : r.U(1);
    s->numPlanes = c.flags.mono_chrome ? 1 : 3;
    c.flags.color_description_present_flag = r.U(1);
    c.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
    c.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
    c.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
    if (c.flags.color_description_present_flag) {
        c.color_primaries = static_cast<StdVideoAV1ColorPrimaries>(r.U(8));
        c.transfer_characteristics = static_cast<StdVideoAV1TransferCharacteristics>(r.U(8));
        c.matrix_coefficients = static_cast<StdVideoAV1MatrixCoefficients>(r.U(8));
    }
    if (c.flags.mono_chrome) {
        c.flags.color_range = r.U(1);
        c.subsampling_x = 1;
        c.subsampling_y = 1;
        c.chroma_sample_position = STD_VIDEO_AV1_CHROMA_SAMPLE_POSITION_UNKNOWN;
        return;
    }
    if ((c.color_primaries == STD_VIDEO_AV1_COLOR_PRIMARIES_BT_709) &&
        (c.transfer_characteristics == STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_SRGB) &&
        (c.matrix_coefficients == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_IDENTITY)) {
        c.flags.color_range = 1;
        c.subsampling_x = 0;
        c.subsampling_y = 0;
    } else {
        c.flags.color_range = r.U(1);
        if (profile == STD_VIDEO_AV1_PROFILE_MAIN) {
            c.subsampling_x = 1;
            c.subsampling_y = 1;
        } else if (profile == STD_VIDEO_AV1_PROFILE_HIGH) {
            c.subsampling_x = 0;
            c.subsampling_y = 0;
        } else if (c.BitDepth == 12) {
            c.subsampling_x = static_cast<uint8_t>(r.U(1));
            c.subsampling_y = c.subsampling_x ? static_cast<uint8_t>(r.U(1)) : 0;
        } else {
            c.subsampling_x = 1;
            c.subsampling_y = 0;
        }
        if (c.subsampling_x && c.subsampling_y) {
            c.chroma_sample_position = static_cast<StdVideoAV1ChromaSamplePosition>(r.U(2));
        }
    }
    c.flags.separate_uv_delta_q = r.U(1);
}

// read_delta_q(): 5.9.13.
int8_t ReadDeltaQ(Reader& r) { return r.F() ? static_cast<int8_t>(Su(r, 7)) : 0; }

}  // namespace

int32_t VkVaAV1RelativeDistance(const VkVaAV1SequenceHeader& sequence, uint32_t a, uint32_t b) {
    if (sequence.orderHintBits == 0) {
        return 0;
    }
    const int32_t diff = static_cast<int32_t>(a) - static_cast<int32_t>(b);
    const int32_t m = 1 << (sequence.orderHintBits - 1);
    return (diff & (m - 1)) - (diff & m);
}

bool VkVaParseAV1SequenceHeader(const uint8_t* payload, size_t size, VkVaAV1SequenceHeader* s, std::string* error) {
    Reader r(payload, size);
    *s = VkVaAV1SequenceHeader();
    StdVideoAV1SequenceHeader& h = s->std;
    h.seq_profile = static_cast<StdVideoAV1Profile>(r.U(3));
    h.flags.still_picture = r.U(1);
    h.flags.reduced_still_picture_header = r.U(1);
    if (h.flags.reduced_still_picture_header) {
        return Fail(error, "sequence header: the reduced still-picture header is not encoded");
    }
    h.flags.timing_info_present_flag = r.U(1);
    bool decoderModelInfoPresent = false;
    if (h.flags.timing_info_present_flag) {
        s->timing.num_units_in_display_tick = r.U(32);
        s->timing.time_scale = r.U(32);
        // 6.4.3: both greater than 0.
        r.Require((s->timing.num_units_in_display_tick > 0) && (s->timing.time_scale > 0));
        s->timing.flags.equal_picture_interval = r.U(1);
        if (s->timing.flags.equal_picture_interval) {
            s->timing.num_ticks_per_picture_minus_1 = Uvlc(r);
        }
        decoderModelInfoPresent = r.F();
    }
    if (decoderModelInfoPresent) {
        return Fail(error, "sequence header: the decoder model is not encoded");
    }
    h.flags.initial_display_delay_present_flag = r.U(1);
    s->operatingPointsCntMinus1 = r.U(5);
    if (r.Ok() && (s->operatingPointsCntMinus1 != 0)) {
        return Fail(error, "sequence header: more than one operating point is not encoded");
    }
    StdVideoEncodeAV1OperatingPointInfo& op = s->operatingPoint;
    op.operating_point_idc = static_cast<uint16_t>(r.U(12));
    op.seq_level_idx = static_cast<uint8_t>(r.U(5));
    op.seq_tier = (op.seq_level_idx > 7) ? static_cast<uint8_t>(r.U(1)) : 0;
    if (h.flags.initial_display_delay_present_flag) {
        op.flags.initial_display_delay_present_for_this_op = r.U(1);
        if (op.flags.initial_display_delay_present_for_this_op) {
            op.initial_display_delay_minus_1 = static_cast<uint8_t>(r.U(4));
        }
    }
    if (r.Ok() && (op.operating_point_idc != 0)) {
        return Fail(error, "sequence header: scalable operating points are not encoded");
    }
    h.frame_width_bits_minus_1 = static_cast<uint8_t>(r.U(4));
    h.frame_height_bits_minus_1 = static_cast<uint8_t>(r.U(4));
    h.max_frame_width_minus_1 = static_cast<uint16_t>(r.U(h.frame_width_bits_minus_1 + 1u));
    h.max_frame_height_minus_1 = static_cast<uint16_t>(r.U(h.frame_height_bits_minus_1 + 1u));
    h.flags.frame_id_numbers_present_flag = r.U(1);
    if (h.flags.frame_id_numbers_present_flag) {
        return Fail(error, "sequence header: frame ids are not encoded");
    }
    h.flags.use_128x128_superblock = r.U(1);
    h.flags.enable_filter_intra = r.U(1);
    h.flags.enable_intra_edge_filter = r.U(1);
    h.flags.enable_interintra_compound = r.U(1);
    h.flags.enable_masked_compound = r.U(1);
    h.flags.enable_warped_motion = r.U(1);
    h.flags.enable_dual_filter = r.U(1);
    h.flags.enable_order_hint = r.U(1);
    if (h.flags.enable_order_hint) {
        h.flags.enable_jnt_comp = r.U(1);
        h.flags.enable_ref_frame_mvs = r.U(1);
    }
    const bool chooseScreenContentTools = r.F();
    h.seq_force_screen_content_tools =
        chooseScreenContentTools ? STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS : static_cast<uint8_t>(r.U(1));
    if (h.seq_force_screen_content_tools > 0) {
        const bool chooseIntegerMv = r.F();
        h.seq_force_integer_mv = chooseIntegerMv ? STD_VIDEO_AV1_SELECT_INTEGER_MV : static_cast<uint8_t>(r.U(1));
    } else {
        h.seq_force_integer_mv = STD_VIDEO_AV1_SELECT_INTEGER_MV;
    }
    if (h.flags.enable_order_hint) {
        h.order_hint_bits_minus_1 = static_cast<uint8_t>(r.U(3));
        s->orderHintBits = h.order_hint_bits_minus_1 + 1u;
    }
    h.flags.enable_superres = r.U(1);
    h.flags.enable_cdef = r.U(1);
    h.flags.enable_restoration = r.U(1);
    ParseColorConfig(r, s);
    h.flags.film_grain_params_present = r.U(1);
    if (!r.Ok()) {
        return Fail(error, "sequence header: cut short, or a value out of range");
    }
    if (h.seq_profile > STD_VIDEO_AV1_PROFILE_PROFESSIONAL) {
        return Fail(error, "sequence header: a reserved seq_profile");
    }
    return true;
}

bool VkVaParseAV1FrameHeader(const uint8_t* payload, size_t size, const VkVaAV1SequenceHeader& sequence,
                             const VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES], VkVaAV1FrameHeader* f, std::string* error) {
    const StdVideoAV1SequenceHeader& s = sequence.std;
    Reader r(payload, size);
    *f = VkVaAV1FrameHeader();
    const uint32_t allFrames = (1u << STD_VIDEO_AV1_NUM_REF_FRAMES) - 1;
    f->showExistingFrame = r.F();
    if (f->showExistingFrame) {
        // frame_to_show_map_idx is in the byte that holds show_existing_frame: a payload that holds the
        // flag holds it.
        f->frameToShowMapIdx = r.U(3);
        const VkVaAV1RefFrame& shown = refs[f->frameToShowMapIdx];
        if (!shown.valid) {
            return Fail(error, "frame header: show_existing_frame of an empty reference frame");
        }
        f->frameType = shown.frameType;
        f->refreshFrameFlags = (f->frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) ? allFrames : 0;
        f->bits = r.Position();
        return true;
    }
    f->frameType = r.U(2);
    f->showFrame = r.F();
    f->showableFrame = f->showFrame ? (f->frameType != STD_VIDEO_AV1_FRAME_TYPE_KEY) : r.F();
    const bool shownKey = (f->frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) && f->showFrame;
    if (f->frameType == STD_VIDEO_AV1_FRAME_TYPE_SWITCH) {
        return Fail(error, "frame header: switch frames are not encoded");
    }
    f->errorResilientMode = shownKey ? true : r.F();
    // A shown key frame starts over: no reference frame is valid (5.9.2).
    VkVaAV1RefFrame state[STD_VIDEO_AV1_NUM_REF_FRAMES];
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        state[i] = shownKey ? VkVaAV1RefFrame() : refs[i];
    }
    f->disableCdfUpdate = r.F();
    f->allowScreenContentTools = (s.seq_force_screen_content_tools == STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS)
                                     ? r.F()
                                     : (s.seq_force_screen_content_tools != 0);
    if (f->allowScreenContentTools) {
        f->forceIntegerMv = (s.seq_force_integer_mv == STD_VIDEO_AV1_SELECT_INTEGER_MV) ? r.F() : (s.seq_force_integer_mv != 0);
    }
    if (f->IsIntra()) {
        f->forceIntegerMv = true;
    }
    f->frameSizeOverride = r.F();
    f->orderHint = r.U(sequence.orderHintBits);
    if (!f->IsIntra() && !f->errorResilientMode) {
        f->primaryRefFrame = r.U(3);
    }
    f->refreshFrameFlags = shownKey ? allFrames : r.U(8);
    if ((!f->IsIntra() || (f->refreshFrameFlags != allFrames)) && f->errorResilientMode && s.flags.enable_order_hint) {
        f->refOrderHintCoded = true;
        for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
            f->refOrderHint[i] = r.U(sequence.orderHintBits);
            if (!state[i].valid || (f->refOrderHint[i] != state[i].orderHint)) {
                // 7.20: a reference frame the header gives another order hint is not valid.
                state[i] = VkVaAV1RefFrame();
                state[i].orderHint = f->refOrderHint[i];
            }
        }
    }
    if (!r.Ok()) {
        return Fail(error, "frame header: cut short");
    }
    auto frameSize = [&]() {
        if (f->frameSizeOverride) {
            f->frameWidth = r.U(s.frame_width_bits_minus_1 + 1u) + 1;
            f->frameHeight = r.U(s.frame_height_bits_minus_1 + 1u) + 1;
        } else {
            f->frameWidth = s.max_frame_width_minus_1 + 1u;
            f->frameHeight = s.max_frame_height_minus_1 + 1u;
        }
    };
    // superres_params(): use_superres and its coded_denom.
    auto superres = [&]() {
        const bool use = s.flags.enable_superres ? r.F() : false;
        if (use) {
            r.U(3);
        }
        return use;
    };
    auto renderSize = [&]() {
        f->renderAndFrameSizeDifferent = r.F();
        if (f->renderAndFrameSizeDifferent) {
            f->renderWidth = r.U(16) + 1;
            f->renderHeight = r.U(16) + 1;
        } else {
            f->renderWidth = f->frameWidth;
            f->renderHeight = f->frameHeight;
        }
    };
    bool useSuperres = false;
    if (f->IsIntra()) {
        frameSize();
        useSuperres = superres();
        renderSize();
        if (f->allowScreenContentTools && !useSuperres && r.F()) {
            return Fail(error, "frame header: intra block copy is not encoded");
        }
    } else {
        if (s.flags.enable_order_hint && r.F()) {
            return Fail(error, "frame header: short reference signaling is not encoded");
        }
        for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
            f->refFrameIdx[i] = static_cast<int32_t>(r.U(3));
            if (r.Ok() && !state[f->refFrameIdx[i]].valid) {
                return Fail(error, "frame header: a reference name selects an empty reference frame");
            }
        }
        if (f->frameSizeOverride && !f->errorResilientMode) {
            for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
                if (r.F()) {
                    const VkVaAV1RefFrame& ref = state[f->refFrameIdx[i]];
                    f->foundRef = true;
                    f->foundRefIndex = i;
                    f->frameWidth = ref.upscaledWidth;
                    f->frameHeight = ref.frameHeight;
                    f->renderWidth = ref.renderWidth;
                    f->renderHeight = ref.renderHeight;
                    f->renderAndFrameSizeDifferent = (f->renderWidth != f->frameWidth) || (f->renderHeight != f->frameHeight);
                    break;
                }
            }
            if (!f->foundRef) {
                frameSize();
                useSuperres = superres();
                renderSize();
            } else {
                useSuperres = superres();
            }
        } else {
            frameSize();
            useSuperres = superres();
            renderSize();
        }
        f->allowHighPrecisionMv = f->forceIntegerMv ? false : r.F();
        f->isFilterSwitchable = r.F();
        f->interpolationFilter =
            f->isFilterSwitchable ? static_cast<uint32_t>(STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE) : r.U(2);
        f->isMotionModeSwitchable = r.F();
        f->useRefFrameMvs = (f->errorResilientMode || !s.flags.enable_ref_frame_mvs) ? false : r.F();
    }
    if (useSuperres) {
        return Fail(error, "frame header: superres is not encoded");
    }
    f->disableFrameEndUpdateCdf = f->disableCdfUpdate ? true : r.F();
    if (!r.Ok()) {
        return Fail(error, "frame header: cut short");
    }

    // tile_info(): 5.9.15.
    const uint32_t miCols = 2 * ((f->frameWidth + 7) >> 3);
    const uint32_t miRows = 2 * ((f->frameHeight + 7) >> 3);
    const bool sb128 = s.flags.use_128x128_superblock;
    const uint32_t sbCols = sb128 ? ((miCols + 31) >> 5) : ((miCols + 15) >> 4);
    const uint32_t sbRows = sb128 ? ((miRows + 31) >> 5) : ((miRows + 15) >> 4);
    const uint32_t sbShift = sb128 ? 5 : 4;
    const uint32_t sbSize = sbShift + 2;
    const uint32_t maxTileWidthSb = 4096 >> sbSize;
    uint32_t maxTileAreaSb = (4096 * 2304) >> (2 * sbSize);
    const uint32_t minLog2TileCols = TileLog2(maxTileWidthSb, sbCols);
    const uint32_t maxLog2TileCols = TileLog2(1, std::min<uint32_t>(sbCols, STD_VIDEO_AV1_MAX_TILE_COLS));
    const uint32_t maxLog2TileRows = TileLog2(1, std::min<uint32_t>(sbRows, STD_VIDEO_AV1_MAX_TILE_ROWS));
    const uint32_t minLog2Tiles = std::max(minLog2TileCols, TileLog2(maxTileAreaSb, sbRows * sbCols));
    StdVideoAV1TileInfo& t = f->tileInfo;
    t.flags.uniform_tile_spacing_flag = r.U(1);
    if (t.flags.uniform_tile_spacing_flag) {
        f->tileColsLog2 = minLog2TileCols;
        while (r.Ok() && (f->tileColsLog2 < maxLog2TileCols) && r.F()) {
            f->tileColsLog2++;
        }
        const uint32_t tileWidthSb = (sbCols + (1u << f->tileColsLog2) - 1) >> f->tileColsLog2;
        for (uint32_t startSb = 0; startSb < sbCols; startSb += tileWidthSb) {
            f->miColStarts.push_back(static_cast<uint16_t>(startSb << sbShift));
            f->widthInSbsMinus1.push_back(static_cast<uint16_t>(std::min(tileWidthSb, sbCols - startSb) - 1));
        }
        const uint32_t minLog2TileRows = (minLog2Tiles > f->tileColsLog2) ? minLog2Tiles - f->tileColsLog2 : 0;
        f->tileRowsLog2 = minLog2TileRows;
        while (r.Ok() && (f->tileRowsLog2 < maxLog2TileRows) && r.F()) {
            f->tileRowsLog2++;
        }
        const uint32_t tileHeightSb = (sbRows + (1u << f->tileRowsLog2) - 1) >> f->tileRowsLog2;
        for (uint32_t startSb = 0; startSb < sbRows; startSb += tileHeightSb) {
            f->miRowStarts.push_back(static_cast<uint16_t>(startSb << sbShift));
            f->heightInSbsMinus1.push_back(static_cast<uint16_t>(std::min(tileHeightSb, sbRows - startSb) - 1));
        }
    } else {
        uint32_t widestTileSb = 0;
        for (uint32_t startSb = 0; r.Ok() && (startSb < sbCols);) {
            f->miColStarts.push_back(static_cast<uint16_t>(startSb << sbShift));
            const uint32_t maxWidth = std::min(sbCols - startSb, maxTileWidthSb);
            const uint32_t sizeSb = Ns(r, maxWidth) + 1;
            f->widthInSbsMinus1.push_back(static_cast<uint16_t>(sizeSb - 1));
            widestTileSb = std::max(sizeSb, widestTileSb);
            startSb += sizeSb;
        }
        f->tileColsLog2 = TileLog2(1, static_cast<uint32_t>(f->miColStarts.size()));
        maxTileAreaSb = (minLog2Tiles > 0) ? ((sbRows * sbCols) >> (minLog2Tiles + 1)) : (sbRows * sbCols);
        const uint32_t maxTileHeightSb = std::max<uint32_t>(maxTileAreaSb / std::max<uint32_t>(widestTileSb, 1), 1);
        for (uint32_t startSb = 0; r.Ok() && (startSb < sbRows);) {
            f->miRowStarts.push_back(static_cast<uint16_t>(startSb << sbShift));
            const uint32_t maxHeight = std::min(sbRows - startSb, maxTileHeightSb);
            const uint32_t sizeSb = Ns(r, maxHeight) + 1;
            f->heightInSbsMinus1.push_back(static_cast<uint16_t>(sizeSb - 1));
            startSb += sizeSb;
        }
        f->tileRowsLog2 = TileLog2(1, static_cast<uint32_t>(f->miRowStarts.size()));
    }
    t.TileCols = static_cast<uint8_t>(f->miColStarts.size());
    t.TileRows = static_cast<uint8_t>(f->miRowStarts.size());
    f->miColStarts.push_back(static_cast<uint16_t>(miCols));
    f->miRowStarts.push_back(static_cast<uint16_t>(miRows));
    if ((f->tileColsLog2 > 0) || (f->tileRowsLog2 > 0)) {
        t.context_update_tile_id = static_cast<uint16_t>(r.U(f->tileRowsLog2 + f->tileColsLog2));
        t.tile_size_bytes_minus_1 = static_cast<uint8_t>(r.U(2));
    }

    // quantization_params(): 5.9.12.
    StdVideoAV1Quantization& q = f->quantization;
    q.base_q_idx = static_cast<uint8_t>(r.U(8));
    q.DeltaQYDc = ReadDeltaQ(r);
    if (sequence.numPlanes > 1) {
        q.flags.diff_uv_delta = sequence.color.flags.separate_uv_delta_q ? r.U(1) : 0;
        q.DeltaQUDc = ReadDeltaQ(r);
        q.DeltaQUAc = ReadDeltaQ(r);
        if (q.flags.diff_uv_delta) {
            q.DeltaQVDc = ReadDeltaQ(r);
            q.DeltaQVAc = ReadDeltaQ(r);
        } else {
            q.DeltaQVDc = q.DeltaQUDc;
            q.DeltaQVAc = q.DeltaQUAc;
        }
    }
    q.flags.using_qmatrix = r.U(1);
    if (q.flags.using_qmatrix) {
        return Fail(error, "frame header: quantizer matrices are not encoded");
    }

    // segmentation_params(): 5.9.14.
    f->segmentationEnabled = r.F();
    if (f->segmentationEnabled) {
        if (f->primaryRefFrame == STD_VIDEO_AV1_PRIMARY_REF_NONE) {
            f->segmentationUpdateMap = true;
            f->segmentationUpdateData = true;
        } else {
            f->segmentationUpdateMap = r.F();
            if (f->segmentationUpdateMap) {
                f->segmentationTemporalUpdate = r.F();
            }
            f->segmentationUpdateData = r.F();
        }
        if (f->segmentationUpdateData) {
            static const uint32_t kBits[STD_VIDEO_AV1_SEG_LVL_MAX] = {8, 6, 6, 6, 6, 3, 0, 0};
            static const bool kSigned[STD_VIDEO_AV1_SEG_LVL_MAX] = {true, true, true, true, true, false, false, false};
            static const int32_t kMax[STD_VIDEO_AV1_SEG_LVL_MAX] = {255, 63, 63, 63, 63, 7, 0, 0};
            for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_SEGMENTS; i++) {
                for (uint32_t j = 0; j < STD_VIDEO_AV1_SEG_LVL_MAX; j++) {
                    const bool enabled = r.F();
                    int32_t value = 0;
                    if (enabled) {
                        value = kSigned[j] ? std::clamp(Su(r, 1 + kBits[j]), -kMax[j], kMax[j])
                                           : std::clamp(static_cast<int32_t>(r.U(kBits[j])), 0, kMax[j]);
                        f->segmentation.FeatureEnabled[i] = static_cast<uint8_t>(f->segmentation.FeatureEnabled[i] | (1u << j));
                    }
                    f->segmentation.FeatureData[i][j] = static_cast<int16_t>(value);
                }
            }
        }
    }

    // delta_q_params() and delta_lf_params(): 5.9.17, 5.9.18.
    if (q.base_q_idx > 0) {
        f->deltaQPresent = r.F();
    }
    if (f->deltaQPresent) {
        f->deltaQRes = r.U(2);
        f->deltaLfPresent = r.F();
        if (f->deltaLfPresent) {
            f->deltaLfRes = r.U(2);
            f->deltaLfMulti = r.F();
        }
    }
    if (!r.Ok()) {
        return Fail(error, "frame header: cut short");
    }
    // CodedLossless: every segment's qindex 0 with no DC or AC delta (5.9.2). Segment features can
    // raise a segment's qindex; a frame with qindex 0 and no delta anywhere is lossless.
    bool codedLossless = (q.DeltaQYDc == 0) && (q.DeltaQUDc == 0) && (q.DeltaQUAc == 0) && (q.DeltaQVDc == 0) && (q.DeltaQVAc == 0);
    for (uint32_t segment = 0; codedLossless && (segment < STD_VIDEO_AV1_MAX_SEGMENTS); segment++) {
        int32_t qindex = q.base_q_idx;
        if (f->segmentationEnabled && (f->segmentation.FeatureEnabled[segment] & 1u)) {
            qindex = std::clamp(qindex + f->segmentation.FeatureData[segment][0], 0, 255);
        }
        codedLossless = (qindex == 0);
    }
    if (codedLossless) {
        return Fail(error, "frame header: lossless frames are not encoded");
    }

    // loop_filter_params(): 5.9.11. The deltas a frame does not code keep the defaults of
    // setup_past_independence() (7.20 load_previous carries a reference's otherwise).
    StdVideoAV1LoopFilter& lf = f->loopFilter;
    static const int8_t kRefDeltas[STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME] = {1, 0, 0, 0, -1, 0, -1, -1};
    std::copy(kRefDeltas, kRefDeltas + STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME, lf.loop_filter_ref_deltas);
    lf.loop_filter_level[0] = static_cast<uint8_t>(r.U(6));
    lf.loop_filter_level[1] = static_cast<uint8_t>(r.U(6));
    if ((sequence.numPlanes > 1) && (lf.loop_filter_level[0] || lf.loop_filter_level[1])) {
        lf.loop_filter_level[2] = static_cast<uint8_t>(r.U(6));
        lf.loop_filter_level[3] = static_cast<uint8_t>(r.U(6));
    }
    lf.loop_filter_sharpness = static_cast<uint8_t>(r.U(3));
    lf.flags.loop_filter_delta_enabled = r.U(1);
    if (lf.flags.loop_filter_delta_enabled) {
        lf.flags.loop_filter_delta_update = r.U(1);
        if (lf.flags.loop_filter_delta_update) {
            for (uint32_t i = 0; i < STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME; i++) {
                if (r.F()) {
                    lf.update_ref_delta = static_cast<uint8_t>(lf.update_ref_delta | (1u << i));
                    lf.loop_filter_ref_deltas[i] = static_cast<int8_t>(Su(r, 7));
                }
            }
            for (uint32_t i = 0; i < STD_VIDEO_AV1_LOOP_FILTER_ADJUSTMENTS; i++) {
                if (r.F()) {
                    lf.update_mode_delta = static_cast<uint8_t>(lf.update_mode_delta | (1u << i));
                    lf.loop_filter_mode_deltas[i] = static_cast<int8_t>(Su(r, 7));
                }
            }
        }
    }

    // cdef_params(): 5.9.19.
    StdVideoAV1CDEF& cdef = f->cdef;
    if (s.flags.enable_cdef) {
        cdef.cdef_damping_minus_3 = static_cast<uint8_t>(r.U(2));
        cdef.cdef_bits = static_cast<uint8_t>(r.U(2));
        for (uint32_t i = 0; i < (1u << cdef.cdef_bits); i++) {
            cdef.cdef_y_pri_strength[i] = static_cast<uint8_t>(r.U(4));
            cdef.cdef_y_sec_strength[i] = static_cast<uint8_t>(r.U(2));
            if (sequence.numPlanes > 1) {
                cdef.cdef_uv_pri_strength[i] = static_cast<uint8_t>(r.U(4));
                cdef.cdef_uv_sec_strength[i] = static_cast<uint8_t>(r.U(2));
            }
        }
    }

    // lr_params(): 5.9.20.
    if (s.flags.enable_restoration) {
        static const StdVideoAV1FrameRestorationType kRemap[4] = {
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SWITCHABLE,
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_WIENER, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SGRPROJ};
        for (uint32_t i = 0; i < sequence.numPlanes; i++) {
            f->loopRestoration.FrameRestorationType[i] = kRemap[r.U(2)];
            if (f->loopRestoration.FrameRestorationType[i] != STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE) {
                f->usesLr = true;
                f->usesChromaLr = f->usesChromaLr || (i > 0);
            }
        }
        if (f->usesLr) {
            if (sb128) {
                f->lrUnitShift = r.U(1) + 1;
            } else {
                f->lrUnitShift = r.U(1);
                if (f->lrUnitShift) {
                    f->lrUnitShift += r.U(1);
                }
            }
            const uint16_t size = static_cast<uint16_t>(256 >> (2 - f->lrUnitShift));
            if (sequence.color.subsampling_x && sequence.color.subsampling_y && f->usesChromaLr) {
                f->lrUvShift = r.U(1);
            }
            f->loopRestoration.LoopRestorationSize[0] = size;
            f->loopRestoration.LoopRestorationSize[1] = static_cast<uint16_t>(size >> f->lrUvShift);
            f->loopRestoration.LoopRestorationSize[2] = static_cast<uint16_t>(size >> f->lrUvShift);
        }
    }

    // read_tx_mode(), frame_reference_mode(), skip_mode_params(): 5.9.21 to 5.9.23.
    f->txMode = r.F() ? STD_VIDEO_AV1_TX_MODE_SELECT : STD_VIDEO_AV1_TX_MODE_LARGEST;
    f->referenceSelect = f->IsIntra() ? false : r.F();
    bool skipModeAllowed = false;
    if (!f->IsIntra() && f->referenceSelect && s.flags.enable_order_hint) {
        int32_t forwardIdx = -1;
        int32_t backwardIdx = -1;
        uint32_t forwardHint = 0;
        uint32_t backwardHint = 0;
        for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
            const uint32_t refHint = state[f->refFrameIdx[i]].orderHint;
            if (VkVaAV1RelativeDistance(sequence, refHint, f->orderHint) < 0) {
                if ((forwardIdx < 0) || (VkVaAV1RelativeDistance(sequence, refHint, forwardHint) > 0)) {
                    forwardIdx = static_cast<int32_t>(i);
                    forwardHint = refHint;
                }
            } else if (VkVaAV1RelativeDistance(sequence, refHint, f->orderHint) > 0) {
                if ((backwardIdx < 0) || (VkVaAV1RelativeDistance(sequence, refHint, backwardHint) < 0)) {
                    backwardIdx = static_cast<int32_t>(i);
                    backwardHint = refHint;
                }
            }
        }
        if (forwardIdx >= 0) {
            if (backwardIdx >= 0) {
                skipModeAllowed = true;
            } else {
                for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
                    if (VkVaAV1RelativeDistance(sequence, state[f->refFrameIdx[i]].orderHint, forwardHint) < 0) {
                        skipModeAllowed = true;
                    }
                }
            }
        }
    }
    f->skipModePresent = skipModeAllowed ? r.F() : false;
    f->allowWarpedMotion = (f->IsIntra() || f->errorResilientMode || !s.flags.enable_warped_motion) ? false : r.F();
    f->reducedTxSet = r.F();

    // global_motion_params(): 5.9.24.
    if (!f->IsIntra()) {
        for (uint32_t ref = 0; ref < STD_VIDEO_AV1_REFS_PER_FRAME; ref++) {
            if (r.F()) {
                return Fail(error, "frame header: global motion is not encoded");
            }
        }
    }
    // film_grain_params(): 5.9.30.
    if (s.flags.film_grain_params_present && (f->showFrame || f->showableFrame) && r.F()) {
        return Fail(error, "frame header: film grain is not encoded");
    }
    if (!r.Ok()) {
        return Fail(error, "frame header: cut short or a value out of range");
    }
    f->bits = r.Position();
    return true;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
