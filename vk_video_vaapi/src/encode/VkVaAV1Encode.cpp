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

#include "VkVaAV1Encode.h"
#include "VkVaEncodeValidate.h"
#include "VkVaObjects.h"

#include <algorithm>
#include <cstdio>

namespace vk {
namespace video {
namespace vaapi {

// ---- The reference model ----

void VkVaAV1DecoderModel::RefFrames(VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES]) const {
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        refs[i] = m_frames[i].syntax;
    }
}

void VkVaAV1DecoderModel::Refresh(uint32_t refreshFrameFlags, const VkVaAV1Frame& frame) {
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        if (refreshFrameFlags & (1u << i)) {
            m_frames[i] = frame;
        }
    }
}

void VkVaAV1DecoderModel::ShowExisting(uint32_t index) {
    if (m_frames[index].syntax.valid && (m_frames[index].syntax.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY)) {
        const VkVaAV1Frame frame = m_frames[index];
        Refresh((1u << STD_VIDEO_AV1_NUM_REF_FRAMES) - 1, frame);
    }
}

bool VkVaAV1DecoderModel::ReleaseSurface(uint32_t surface) {
    bool released = false;
    for (VkVaAV1Frame& frame : m_frames) {
        if (frame.syntax.valid && (frame.surface == surface)) {
            frame.surface = VA_INVALID_SURFACE;
            released = true;
        }
    }
    return released;
}

// ---- The translator ----

VkVaAV1EncodeTranslator::VkVaAV1EncodeTranslator(const VkVaEncodeConfig& config)
    : m_config(config), m_rate(VkVaInitialRate(config)) {}

void VkVaAV1EncodeTranslator::Forget(VASurfaceID surface) { m_model.ReleaseSurface(surface); }

namespace {

uint32_t BitsFor(uint32_t value) {
    uint32_t bits = 1;
    while ((value >> bits) != 0) {
        bits++;
    }
    return bits;
}

// The sequence header of a client that packs none: VA's sequence parameters, at the first frame's
// size, without timing information or color description.
VkVaAV1SequenceHeader SequenceFromVa(const VAEncSequenceParameterBufferAV1& seq, const VAEncPictureParameterBufferAV1& pic) {
    VkVaAV1SequenceHeader s;
    StdVideoAV1SequenceHeader& h = s.std;
    h.seq_profile = static_cast<StdVideoAV1Profile>(seq.seq_profile);
    h.flags.still_picture = seq.seq_fields.bits.still_picture;
    h.flags.use_128x128_superblock = seq.seq_fields.bits.use_128x128_superblock;
    h.flags.enable_filter_intra = seq.seq_fields.bits.enable_filter_intra;
    h.flags.enable_intra_edge_filter = seq.seq_fields.bits.enable_intra_edge_filter;
    h.flags.enable_interintra_compound = seq.seq_fields.bits.enable_interintra_compound;
    h.flags.enable_masked_compound = seq.seq_fields.bits.enable_masked_compound;
    h.flags.enable_warped_motion = seq.seq_fields.bits.enable_warped_motion;
    h.flags.enable_dual_filter = seq.seq_fields.bits.enable_dual_filter;
    h.flags.enable_order_hint = seq.seq_fields.bits.enable_order_hint;
    h.flags.enable_jnt_comp = seq.seq_fields.bits.enable_jnt_comp;
    h.flags.enable_ref_frame_mvs = seq.seq_fields.bits.enable_ref_frame_mvs;
    h.flags.enable_superres = seq.seq_fields.bits.enable_superres;
    h.flags.enable_cdef = seq.seq_fields.bits.enable_cdef;
    h.flags.enable_restoration = seq.seq_fields.bits.enable_restoration;
    h.order_hint_bits_minus_1 = seq.order_hint_bits_minus_1;
    s.orderHintBits = h.flags.enable_order_hint ? seq.order_hint_bits_minus_1 + 1u : 0u;
    h.max_frame_width_minus_1 = pic.frame_width_minus_1;
    h.max_frame_height_minus_1 = pic.frame_height_minus_1;
    h.frame_width_bits_minus_1 = static_cast<uint8_t>(BitsFor(pic.frame_width_minus_1) - 1);
    h.frame_height_bits_minus_1 = static_cast<uint8_t>(BitsFor(pic.frame_height_minus_1) - 1);
    h.seq_force_screen_content_tools = STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS;
    h.seq_force_integer_mv = STD_VIDEO_AV1_SELECT_INTEGER_MV;
    s.color.BitDepth = static_cast<uint8_t>(8 + seq.seq_fields.bits.bit_depth_minus8);
    // mono_chrome is bit 19 of seq_fields: a named bit from VA-API 1.20, a reserved one before it.
    // Read from the value, it builds against either header.
    s.color.flags.mono_chrome = (seq.seq_fields.value >> 19) & 1u;
    s.color.subsampling_x = static_cast<uint8_t>(seq.seq_fields.bits.subsampling_x);
    s.color.subsampling_y = static_cast<uint8_t>(seq.seq_fields.bits.subsampling_y);
    s.color.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
    s.color.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
    s.color.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
    s.numPlanes = s.color.flags.mono_chrome ? 1 : 3;
    s.operatingPoint.seq_level_idx = seq.seq_level_idx;
    s.operatingPoint.seq_tier = seq.seq_tier;
    return s;
}

// The frame header of a client that packs none: VA's picture parameters. VA has no show_frame: the
// frame is shown.
VkVaAV1FrameHeader FrameFromVa(const VAEncPictureParameterBufferAV1& pic, const VkVaAV1SequenceHeader& s) {
    VkVaAV1FrameHeader f;
    f.frameType = pic.picture_flags.bits.frame_type;
    f.showFrame = true;
    f.showableFrame = (f.frameType != STD_VIDEO_AV1_FRAME_TYPE_KEY);
    f.errorResilientMode = pic.picture_flags.bits.error_resilient_mode || (f.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY);
    f.disableCdfUpdate = pic.picture_flags.bits.disable_cdf_update;
    f.allowScreenContentTools = pic.picture_flags.bits.palette_mode_enable;
    f.forceIntegerMv = f.IsIntra();
    f.orderHint = pic.order_hint;
    f.primaryRefFrame = pic.primary_ref_frame;
    f.refreshFrameFlags = (f.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) ? 0xffu : pic.refresh_frame_flags;
    for (uint32_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; i++) {
        f.refFrameIdx[i] = pic.ref_frame_idx[i];
    }
    f.frameWidth = pic.frame_width_minus_1 + 1u;
    f.frameHeight = pic.frame_height_minus_1 + 1u;
    f.frameSizeOverride =
        (f.frameWidth != s.std.max_frame_width_minus_1 + 1u) || (f.frameHeight != s.std.max_frame_height_minus_1 + 1u);
    f.renderWidth = f.frameWidth;
    f.renderHeight = f.frameHeight;
    f.allowHighPrecisionMv = pic.picture_flags.bits.allow_high_precision_mv;
    f.interpolationFilter = pic.interpolation_filter;
    f.isFilterSwitchable = (pic.interpolation_filter == STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE);
    f.useRefFrameMvs = pic.picture_flags.bits.use_ref_frame_mvs;
    f.disableFrameEndUpdateCdf = pic.picture_flags.bits.disable_frame_end_update_cdf;
    f.reducedTxSet = pic.picture_flags.bits.reduced_tx_set;
    // Tiles: the sizes VA gives, in superblocks, for every column and row but the last, whose size is
    // what remains of the frame (va_enc_av1.h). The caller refused more than 64 columns or rows; a layout
    // past the frame stays past it, for the packet's validation to refuse.
    const bool sb128 = s.std.flags.use_128x128_superblock;
    const uint32_t sbShift = sb128 ? 5 : 4;
    const uint32_t miCols = 2 * ((f.frameWidth + 7) >> 3);
    const uint32_t miRows = 2 * ((f.frameHeight + 7) >> 3);
    const uint32_t sbCols = (miCols + (1u << sbShift) - 1) >> sbShift;
    const uint32_t sbRows = (miRows + (1u << sbShift) - 1) >> sbShift;
    const uint32_t tileCols = std::min<uint32_t>(std::max<uint32_t>(pic.tile_cols, 1), STD_VIDEO_AV1_MAX_TILE_COLS);
    const uint32_t tileRows = std::min<uint32_t>(std::max<uint32_t>(pic.tile_rows, 1), STD_VIDEO_AV1_MAX_TILE_ROWS);
    uint32_t start = 0;
    for (uint32_t i = 0; i < tileCols; i++) {
        const uint32_t width = (i + 1 < tileCols) ? pic.width_in_sbs_minus_1[i] + 1u : ((sbCols > start) ? sbCols - start : 1u);
        f.miColStarts.push_back(static_cast<uint16_t>(start << sbShift));
        f.widthInSbsMinus1.push_back(static_cast<uint16_t>(width - 1));
        start += width;
    }
    start = 0;
    for (uint32_t i = 0; i < tileRows; i++) {
        const uint32_t height = (i + 1 < tileRows) ? pic.height_in_sbs_minus_1[i] + 1u : ((sbRows > start) ? sbRows - start : 1u);
        f.miRowStarts.push_back(static_cast<uint16_t>(start << sbShift));
        f.heightInSbsMinus1.push_back(static_cast<uint16_t>(height - 1));
        start += height;
    }
    f.tileInfo.TileCols = static_cast<uint8_t>(f.miColStarts.size());
    f.tileInfo.TileRows = static_cast<uint8_t>(f.miRowStarts.size());
    f.miColStarts.push_back(static_cast<uint16_t>(miCols));
    f.miRowStarts.push_back(static_cast<uint16_t>(miRows));
    f.tileInfo.context_update_tile_id = pic.context_update_tile_id;
    if (f.tileInfo.TileCols * f.tileInfo.TileRows > 1) {
        f.tileInfo.tile_size_bytes_minus_1 = 3;
    }
    StdVideoAV1Quantization& q = f.quantization;
    q.base_q_idx = pic.base_qindex;
    q.DeltaQYDc = pic.y_dc_delta_q;
    q.DeltaQUDc = pic.u_dc_delta_q;
    q.DeltaQUAc = pic.u_ac_delta_q;
    q.DeltaQVDc = pic.v_dc_delta_q;
    q.DeltaQVAc = pic.v_ac_delta_q;
    q.flags.diff_uv_delta = (pic.u_dc_delta_q != pic.v_dc_delta_q) || (pic.u_ac_delta_q != pic.v_ac_delta_q);
    q.flags.using_qmatrix = pic.qmatrix_flags.bits.using_qmatrix;
    f.segmentationEnabled = pic.segments.seg_flags.bits.segmentation_enabled;
    f.segmentationUpdateMap = pic.segments.seg_flags.bits.segmentation_update_map;
    f.segmentationTemporalUpdate = pic.segments.seg_flags.bits.segmentation_temporal_update;
    f.segmentationUpdateData = f.segmentationEnabled;
    for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_SEGMENTS; i++) {
        f.segmentation.FeatureEnabled[i] = pic.segments.feature_mask[i];
        for (uint32_t j = 0; j < STD_VIDEO_AV1_SEG_LVL_MAX; j++) {
            f.segmentation.FeatureData[i][j] = pic.segments.feature_data[i][j];
        }
    }
    f.deltaQPresent = pic.mode_control_flags.bits.delta_q_present;
    f.deltaQRes = pic.mode_control_flags.bits.delta_q_res;
    f.deltaLfPresent = pic.mode_control_flags.bits.delta_lf_present;
    f.deltaLfRes = pic.mode_control_flags.bits.delta_lf_res;
    f.deltaLfMulti = pic.mode_control_flags.bits.delta_lf_multi;
    StdVideoAV1LoopFilter& lf = f.loopFilter;
    lf.loop_filter_level[0] = pic.filter_level[0];
    lf.loop_filter_level[1] = pic.filter_level[1];
    lf.loop_filter_level[2] = pic.filter_level_u;
    lf.loop_filter_level[3] = pic.filter_level_v;
    lf.loop_filter_sharpness = pic.loop_filter_flags.bits.sharpness_level;
    lf.flags.loop_filter_delta_enabled = pic.loop_filter_flags.bits.mode_ref_delta_enabled;
    lf.flags.loop_filter_delta_update = pic.loop_filter_flags.bits.mode_ref_delta_update;
    if (lf.flags.loop_filter_delta_update) {
        lf.update_ref_delta = 0xff;
        lf.update_mode_delta = 0x3;
    }
    std::copy(pic.ref_deltas, pic.ref_deltas + STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME, lf.loop_filter_ref_deltas);
    std::copy(pic.mode_deltas, pic.mode_deltas + STD_VIDEO_AV1_LOOP_FILTER_ADJUSTMENTS, lf.loop_filter_mode_deltas);
    StdVideoAV1CDEF& cdef = f.cdef;
    cdef.cdef_damping_minus_3 = pic.cdef_damping_minus_3;
    cdef.cdef_bits = pic.cdef_bits;
    for (uint32_t i = 0; i < STD_VIDEO_AV1_MAX_CDEF_FILTER_STRENGTHS; i++) {
        cdef.cdef_y_pri_strength[i] = static_cast<uint8_t>(pic.cdef_y_strengths[i] >> 2);
        cdef.cdef_y_sec_strength[i] = static_cast<uint8_t>(pic.cdef_y_strengths[i] & 3u);
        cdef.cdef_uv_pri_strength[i] = static_cast<uint8_t>(pic.cdef_uv_strengths[i] >> 2);
        cdef.cdef_uv_sec_strength[i] = static_cast<uint8_t>(pic.cdef_uv_strengths[i] & 3u);
    }
    const uint32_t lrTypes[3] = {pic.loop_restoration_flags.bits.yframe_restoration_type,
                                 pic.loop_restoration_flags.bits.cbframe_restoration_type,
                                 pic.loop_restoration_flags.bits.crframe_restoration_type};
    for (uint32_t i = 0; i < 3; i++) {
        f.loopRestoration.FrameRestorationType[i] = static_cast<StdVideoAV1FrameRestorationType>(lrTypes[i]);
        if (lrTypes[i] != STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE) {
            f.usesLr = true;
            f.usesChromaLr = f.usesChromaLr || (i > 0);
        }
    }
    if (f.usesLr) {
        f.lrUnitShift = pic.loop_restoration_flags.bits.lr_unit_shift;
        f.lrUvShift = pic.loop_restoration_flags.bits.lr_uv_shift;
        const uint16_t size = static_cast<uint16_t>(256 >> (2 - std::min<uint32_t>(f.lrUnitShift, 2)));
        f.loopRestoration.LoopRestorationSize[0] = size;
        f.loopRestoration.LoopRestorationSize[1] = static_cast<uint16_t>(size >> f.lrUvShift);
        f.loopRestoration.LoopRestorationSize[2] = static_cast<uint16_t>(size >> f.lrUvShift);
    }
    f.txMode = pic.mode_control_flags.bits.tx_mode;
    f.referenceSelect = !f.IsIntra() && (pic.mode_control_flags.bits.reference_mode != 0);
    f.skipModePresent = pic.mode_control_flags.bits.skip_mode_present;
    return f;
}

// The reference names a VA search control lists, as a mask of bits 1 (LAST) to 7 (ALTREF).
uint32_t SearchedNames(const VARefFrameCtrlAV1& ctrl) {
    const uint32_t indices[STD_VIDEO_AV1_REFS_PER_FRAME] = {
        ctrl.fields.search_idx0, ctrl.fields.search_idx1, ctrl.fields.search_idx2, ctrl.fields.search_idx3,
        ctrl.fields.search_idx4, ctrl.fields.search_idx5, ctrl.fields.search_idx6};
    uint32_t mask = 0;
    for (uint32_t index : indices) {
        if (index == 0) {
            break;
        }
        mask |= 1u << index;
    }
    return mask;
}

// The segment ids of a frame's segment map buffer (VAEncSegMapBufferAV1, as the core's snapshot holds it:
// its size, then the map from kSegmentMapSnapshotHeaderBytes on): one id per block of seg_id_block_size (0: 16 pixels, 1: 32, 2:
// 64, 3: 8), row by row. A client may count its blocks over a larger picture than the frame (Chromium's coded size): the row length
// is that of the frame's width, or of that width aligned to 8, 16, 32 or 64, whose rows the map's size holds whole, and the map has
// at most the rows of the frame's height aligned to 64. No buffer, or one without the map's bytes, leaves ids empty: the client
// gave no map. false, with the reason, for a map that covers no grid of the frame or more than it, or with an id past 7.
bool ReadSegmentMap(const VkVaEncodeBuffer* buffer, uint32_t segIdBlockSize, VkExtent2D frame, VkVaAV1SegmentIds* ids,
                    std::string* error) {
    static const uint32_t kBlocks[4] = {16, 32, 64, 8};
    *ids = VkVaAV1SegmentIds();
    if ((buffer == nullptr) || (buffer->data == nullptr) || (buffer->Size() < kSegmentMapSnapshotHeaderBytes)) {
        return true;
    }
    VAEncSegMapBufferAV1 map = {};
    memcpy(&map.segmentMapDataSize, buffer->data, sizeof(map.segmentMapDataSize));
    if ((map.segmentMapDataSize == 0) || (buffer->Size() - kSegmentMapSnapshotHeaderBytes < map.segmentMapDataSize)) {
        return true;
    }
    if (segIdBlockSize > 3) {
        *error = "segmentation: seg_id_block_size past 3";
        return false;
    }
    const uint32_t block = kBlocks[segIdBlockSize];
    const uint32_t columns = (frame.width + block - 1) / block;
    const uint32_t rows = (frame.height + block - 1) / block;
    const uint32_t maxRows = ((frame.height + 63) / 64 * 64 + block - 1) / block;
    uint32_t stride = 0;
    for (const uint32_t align : {1u, 8u, 16u, 32u, 64u}) {
        const uint32_t width = (frame.width + align - 1) / align * align;
        const uint32_t candidate = (width + block - 1) / block;
        if ((candidate > 0) && (map.segmentMapDataSize % candidate == 0) && (map.segmentMapDataSize / candidate >= rows) &&
            (map.segmentMapDataSize / candidate <= maxRows)) {
            stride = candidate;
            break;
        }
    }
    if ((columns == 0) || (rows == 0) || (stride == 0)) {
        *error = "segmentation: a segment map that covers no grid of the frame's blocks, or more than the frame";
        return false;
    }
    const uint8_t* bytes = buffer->data + kSegmentMapSnapshotHeaderBytes;
    ids->block = block;
    ids->grid = {columns, rows};
    ids->ids.resize(static_cast<size_t>(columns) * rows);
    for (uint32_t y = 0; y < rows; y++) {
        for (uint32_t x = 0; x < columns; x++) {
            const uint8_t id = bytes[static_cast<size_t>(y) * stride + x];
            if (id >= STD_VIDEO_AV1_MAX_SEGMENTS) {
                *error = "segmentation: a segment id past 7";
                return false;
            }
            ids->ids[static_cast<size_t>(y) * columns + x] = id;
        }
    }
    return true;
}

uint32_t PopCount(uint32_t value) {
    uint32_t count = 0;
    for (; value; value &= value - 1) {
        count++;
    }
    return count;
}

}  // namespace

VAStatus VkVaAV1EncodeTranslator::Translate(const VkVaEncodeInput& input, enc::EncodePacket* packet, std::string* error) {
    m_notes.clear();
    auto refuse = [error](const std::string& reason) {
        *error = reason;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    };

    // The parameter buffers, in call order.
    VAEncSequenceParameterBufferAV1 sequence = m_sequence;
    bool haveSequence = m_haveSequence;
    VAEncPictureParameterBufferAV1 picture = {};
    bool havePicture = false;
    std::vector<VAEncTileGroupBufferAV1> tileGroups;
    std::vector<const VkVaEncodeBuffer*> misc;
    const VkVaEncodeBuffer* segmentMap = nullptr;
    for (const VkVaEncodeBuffer& buffer : input.buffers) {
        switch (buffer.type) {
            case VAEncSequenceParameterBufferType:
                if (!buffer.As(&sequence)) {
                    return refuse("sequence parameters: the buffer is too short");
                }
                haveSequence = true;
                break;
            case VAEncPictureParameterBufferType:
                if (!buffer.As(&picture)) {
                    return refuse("picture parameters: the buffer is too short");
                }
                havePicture = true;
                break;
            case VAEncSliceParameterBufferType:
                for (uint32_t i = 0; i < buffer.numElements; i++) {
                    VAEncTileGroupBufferAV1 group = {};
                    memcpy(&group, buffer.data + static_cast<size_t>(i) * buffer.elementSize,
                           std::min<size_t>(sizeof(group), buffer.elementSize));
                    tileGroups.push_back(group);
                }
                break;
            case VAEncMiscParameterBufferType:
                misc.push_back(&buffer);
                break;
            case VAEncMacroblockMapBufferType:
                segmentMap = &buffer;
                break;
            default:
                break;
        }
    }
    if (!havePicture) {
        return refuse("no picture parameters");
    }
    VkVaEncodeRate rate = m_rate;
    bool resetRequested = false;
    if (haveSequence) {
        VkVaApplySequenceRate(sequence.intra_period, sequence.intra_period, sequence.ip_period, sequence.bits_per_second, &rate);
    }
    if (!VkVaApplyMiscRate(m_config, misc, &rate, &resetRequested, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    // The packed OBUs: a sequence header replaces the current one; the frame header is the first frame
    // header (or header-only frame) that codes a frame; a header that only shows a reference frame
    // passes through.
    std::vector<VkVaPackedUnit> units;
    if (!VkVaCollectPackedUnits(input, VkVaUnitSyntax::AV1, &units, error)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VkVaAV1DecoderModel model = m_model;
    VkVaAV1SequenceHeader sequenceHeader = m_sequenceHeader;
    bool haveSequenceHeader = m_haveSequenceHeader;
    bool sequenceHeaderPacked = false;
    size_t frameUnit = units.size();
    VkVaAV1FrameHeader header;
    std::vector<size_t> laterFrameHeaders;
    for (size_t i = 0; i < units.size(); i++) {
        const VkVaPackedUnit& unit = units[i];
        const uint8_t* payload = unit.bytes.data() + unit.payloadOffset;
        const size_t size = unit.bytes.size() - unit.payloadOffset;
        const bool extension = (unit.bytes[0] >> 2) & 1u;  // obu_extension_flag
        if (unit.nalUnitType == kVkVaAV1ObuSequenceHeader) {
            if (!VkVaParseAV1SequenceHeader(payload, size, &sequenceHeader, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            sequenceHeader.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, payload, size);
            haveSequenceHeader = true;
            sequenceHeaderPacked = true;
        } else if ((unit.nalUnitType == kVkVaAV1ObuFrameHeader) || (unit.nalUnitType == kVkVaAV1ObuFrame)) {
            if (frameUnit != units.size()) {
                laterFrameHeaders.push_back(i);
                continue;
            }
            if (!haveSequenceHeader) {
                return refuse("a frame header before any sequence header");
            }
            if (extension) {
                return refuse("a frame header with an extension header: temporal and spatial layers are not encoded");
            }
            VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES];
            model.RefFrames(refs);
            VkVaAV1FrameHeader parsed;
            if (!VkVaParseAV1FrameHeader(payload, size, sequenceHeader, refs, &parsed, error)) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (parsed.showExistingFrame) {
                model.ShowExisting(parsed.frameToShowMapIdx);
                m_notes.push_back("a frame header that shows a reference frame passes through");
                continue;
            }
            header = std::move(parsed);
            frameUnit = i;
        } else if (unit.nalUnitType == kVkVaAV1ObuTileGroup) {
            return refuse("a packed tile group: the implementation writes the tile data");
        }
    }
    if (!(m_config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE) && !sequenceHeaderPacked &&
        (picture.picture_flags.bits.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY)) {
        if (!haveSequence) {
            return refuse("a key frame without sequence parameters, and no packed sequence header");
        }
        // order_hint_bits_minus_1 is 3 bits in the syntax (5.5.1); VA's field holds up to 255, and the frame
        // header parser reads and shifts by the bits it gives.
        if (sequence.order_hint_bits_minus_1 > 7) {
            return refuse("sequence parameters: order_hint_bits_minus_1 above 7");
        }
        sequenceHeader = SequenceFromVa(sequence, picture);
        sequenceHeader.sourceHash = VkVaEncodeHash(kVkVaEncodeHashSeed, &sequence, sizeof(sequence));
        haveSequenceHeader = true;
    }
    if (!haveSequenceHeader) {
        return refuse("no sequence header");
    }
    // With enable_dual_filter a decoder reads an interpolation filter for each direction of a block. Vulkan does not
    // report whether an implementation codes both, and the NVIDIA one codes one for a block and keeps the flag in its
    // sequence header: its inter frames do not decode. The stream has one filter for a block.
    if (sequenceHeader.std.flags.enable_dual_filter) {
        sequenceHeader.std.flags.enable_dual_filter = 0;
        m_notes.push_back("the sequence header turns dual filters on: the stream is coded without them");
    }
    const VkVaAV1SequenceHeader& seq = sequenceHeader;
    if ((seq.color.subsampling_x != 1) || (seq.color.subsampling_y != 1) || seq.color.flags.mono_chrome) {
        return refuse("only 4:2:0 is encoded");
    }
    if (seq.color.BitDepth != ((m_config.rtFormat == VA_RT_FORMAT_YUV420_10) ? 10 : 8)) {
        return refuse("the sequence's bit depth is not the configuration's");
    }
    if (seq.std.flags.film_grain_params_present) {
        // VUID-VkVideoEncodeAV1SessionParametersCreateInfoKHR-pStdSequenceHeader-10288.
        return refuse("film grain is not encoded");
    }
    if (frameUnit == units.size()) {
        VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES];
        model.RefFrames(refs);
        if ((picture.tile_cols > STD_VIDEO_AV1_MAX_TILE_COLS) || (picture.tile_rows > STD_VIDEO_AV1_MAX_TILE_ROWS)) {
            return refuse("more than 64 tile columns or rows");
        }
        header = FrameFromVa(picture, seq);
        // primary_ref_frame is coded only in an inter frame without error resilience, and names one of its
        // seven references (5.9.2); the header holds only what the syntax codes, since the reference
        // frames' saved state is read through it before the packet is validated.
        if ((header.IsIntra() || header.errorResilientMode) ? (header.primaryRefFrame != STD_VIDEO_AV1_PRIMARY_REF_NONE)
                                                            : (header.primaryRefFrame > STD_VIDEO_AV1_PRIMARY_REF_NONE)) {
            return refuse("primary_ref_frame is not a value the frame header codes");
        }
        if (header.quantization.flags.using_qmatrix) {
            return refuse("quantizer matrices are not encoded");
        }
        if (picture.picture_flags.bits.use_superres || picture.picture_flags.bits.allow_intrabc) {
            return refuse("superres and intra block copy are not encoded");
        }
        for (uint32_t i = 0; !header.IsIntra() && (i < STD_VIDEO_AV1_REFS_PER_FRAME); i++) {
            if ((header.refFrameIdx[i] >= static_cast<int32_t>(STD_VIDEO_AV1_NUM_REF_FRAMES)) ||
                !refs[header.refFrameIdx[i]].valid) {
                return refuse("a reference name selects an empty reference frame");
            }
        }
        m_notes.push_back("no packed frame header: the frame header comes from the picture parameters");
    } else {
        // The packed header against VA's parameters: what decides references must agree.
        if ((header.frameType != picture.picture_flags.bits.frame_type) || (header.orderHint != picture.order_hint) ||
            (header.primaryRefFrame != picture.primary_ref_frame)) {
            return refuse("the frame header and the picture parameters disagree on frame_type, order_hint or primary_ref_frame");
        }
        if ((header.frameType != STD_VIDEO_AV1_FRAME_TYPE_KEY) && (header.refreshFrameFlags != picture.refresh_frame_flags)) {
            return refuse("the frame header and the picture parameters disagree on refresh_frame_flags");
        }
        for (uint32_t i = 0; !header.IsIntra() && (i < STD_VIDEO_AV1_REFS_PER_FRAME); i++) {
            if (header.refFrameIdx[i] != picture.ref_frame_idx[i]) {
                return refuse("the frame header and the picture parameters disagree on ref_frame_idx");
            }
        }
        if ((header.frameWidth != picture.frame_width_minus_1 + 1u) || (header.frameHeight != picture.frame_height_minus_1 + 1u)) {
            return refuse("the frame header and the picture parameters disagree on the frame size");
        }
        if (header.quantization.base_q_idx != picture.base_qindex) {
            m_notes.push_back("base_q_idx of the frame header and base_qindex of the picture parameters differ");
        }
    }
    if (header.frameWidth > seq.std.max_frame_width_minus_1 + 1u || header.frameHeight > seq.std.max_frame_height_minus_1 + 1u) {
        return refuse("a frame larger than the sequence header's maximum");
    }

    // A shown key frame starts over: no reference frame holds a frame before it.
    const bool shownKey = (header.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) && header.showFrame;
    if (shownKey) {
        model.Reset();
    }
    // VA's reference_frames name the frames the reference frames hold.
    for (uint32_t i = 0; !header.IsIntra() && (i < STD_VIDEO_AV1_NUM_REF_FRAMES); i++) {
        const VASurfaceID named = picture.reference_frames[i];
        if ((named == VA_INVALID_SURFACE) || (named == VA_INVALID_ID)) {
            continue;
        }
        if (!model.Frame(i).syntax.valid || (model.Frame(i).surface != named)) {
            return refuse("reference_frames[" + std::to_string(i) + "] is not the frame that reference frame holds");
        }
    }
    const VASurfaceID setupSurface = picture.reconstructed_frame;
    const uint32_t setupKey = VkVaPictureKey(m_pictureCount);
    if (model.ReleaseSurface(setupSurface)) {
        m_notes.push_back("the reconstructed surface held a frame a reference frame keeps: VA no longer names it");
    }

    // The reference state: each frame the reference frames hold, once, in reference frame order.
    enc::EncodePacket out;
    enc::EncodePictureAV1& av1 = out.av1;
    memset(av1.referenceFrames, enc::NoEntry, sizeof(av1.referenceFrames));
    memset(av1.referenceNames, enc::NoEntry, sizeof(av1.referenceNames));
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        const VkVaAV1Frame& frame = model.Frame(i);
        if (!frame.syntax.valid) {
            continue;
        }
        uint32_t entry = 0;
        while ((entry < out.referenceCount) && (out.references[entry].picture != frame.key)) {
            entry++;
        }
        if (entry == out.referenceCount) {
            enc::EncodeReference& ref = out.references[out.referenceCount++];
            ref.picture = frame.key;
            StdVideoEncodeAV1ReferenceInfo& info = ref.info.av1;
            info = {};
            info.flags.disable_frame_end_update_cdf = frame.disableFrameEndUpdateCdf ? 1 : 0;
            info.flags.segmentation_enabled = frame.segmentationEnabled ? 1 : 0;
            info.frame_type = static_cast<StdVideoAV1FrameType>(frame.syntax.frameType);
            info.OrderHint = static_cast<uint8_t>(frame.syntax.orderHint);
        }
        av1.referenceFrames[i] = static_cast<uint8_t>(entry);
    }

    // The names the frame predicts from, and how.
    uint32_t searched = 0;
    if (!header.IsIntra()) {
        searched = SearchedNames(picture.ref_frame_ctrl_l0) | SearchedNames(picture.ref_frame_ctrl_l1);
        if (searched == 0) {
            searched = 0xfeu;
            m_notes.push_back("no reference search control: every name is searched");
        }
        for (uint32_t j = 0; j < STD_VIDEO_AV1_REFS_PER_FRAME; j++) {
            if (searched & (1u << (j + 1))) {
                av1.referenceNames[j] = av1.referenceFrames[header.refFrameIdx[j]];
            }
        }
        const uint32_t backward = SearchedNames(picture.ref_frame_ctrl_l1);
        if (header.referenceSelect && (backward != 0)) {
            av1.predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR;
            av1.rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_BIPREDICTIVE_KHR;
        } else if (header.referenceSelect && (PopCount(searched) > 1)) {
            av1.predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_UNIDIRECTIONAL_COMPOUND_KHR;
            av1.rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR;
        } else {
            av1.predictionMode = VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR;
            av1.rateControlGroup = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR;
        }
    }

    // The tile groups: VA's, or one for every tile when VA's do not cover the tiles in order.
    const uint32_t numTiles = static_cast<uint32_t>(header.tileInfo.TileCols) * header.tileInfo.TileRows;
    uint32_t next = 0;
    for (const VAEncTileGroupBufferAV1& group : tileGroups) {
        if ((group.tg_start != next) || (group.tg_end < group.tg_start) || (group.tg_end >= numTiles)) {
            av1.tileGroups.clear();
            break;
        }
        av1.tileGroups.push_back({group.tg_start, group.tg_end});
        next = group.tg_end + 1u;
    }
    if (av1.tileGroups.empty() || (next != numTiles)) {
        if (numTiles > 1) {
            m_notes.push_back("the tile groups do not cover the tiles: one tile group holds them all");
        }
        av1.tileGroups.assign(1, {0u, numTiles - 1});
    }

    // The packet.
    out.codec = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    out.input = input.input;
    out.setup = setupKey;
    out.format.codec = out.codec;
    out.format.stdProfile = seq.std.seq_profile;
    out.format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    out.format.bitDepth =
        (seq.color.BitDepth == 10) ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    out.format.tuningMode = (m_config.entrypoint == VAEntrypointEncSliceLP) ? VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR
                                                                            : VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR;
    out.format.codedExtent = {seq.std.max_frame_width_minus_1 + 1u, seq.std.max_frame_height_minus_1 + 1u};
    out.format.dpbSlotCount = STD_VIDEO_AV1_NUM_REF_FRAMES + 1;
    out.format.maxActiveReferences = STD_VIDEO_AV1_REFS_PER_FRAME;
    const uint64_t identity = VkVaEncodeHash(kVkVaEncodeHashSeed, &seq.sourceHash, sizeof(seq.sourceHash));
    std::shared_ptr<const enc::EncodeParameterSets> parameterSets = m_parameterSets;
    if (!parameterSets || (parameterSets->identity != identity)) {
        auto sets = std::make_shared<enc::EncodeParameterSets>();
        sets->codec = out.codec;
        sets->identity = identity;
        sets->av1.sequenceHeader = seq.std;
        sets->av1.sequenceHeader.pColorConfig = nullptr;
        sets->av1.sequenceHeader.pTimingInfo = nullptr;
        sets->av1.colorConfig = seq.color;
        sets->av1.timingInfo = seq.timing;
        sets->av1.operatingPoint = seq.operatingPoint;
        parameterSets = sets;
    }
    out.parameterSets = parameterSets;

    StdVideoEncodeAV1PictureInfo& info = av1.info;
    info.flags.error_resilient_mode = header.errorResilientMode ? 1 : 0;
    info.flags.disable_cdf_update = header.disableCdfUpdate ? 1 : 0;
    info.flags.render_and_frame_size_different = header.renderAndFrameSizeDifferent ? 1 : 0;
    info.flags.allow_screen_content_tools = header.allowScreenContentTools ? 1 : 0;
    info.flags.is_filter_switchable = header.isFilterSwitchable ? 1 : 0;
    // force_integer_mv as a frame that predicts codes it: an intra frame's derived 1 (7.20's semantics)
    // applies to no motion vector, and NVIDIA's encoder takes it as a request for integer motion
    // vectors, which it asserts on and clears. FFmpeg's Vulkan encoder sends 0 likewise.
    info.flags.force_integer_mv = (header.forceIntegerMv && !header.IsIntra()) ? 1 : 0;
    info.flags.frame_size_override_flag = header.frameSizeOverride ? 1 : 0;
    info.flags.allow_high_precision_mv = header.allowHighPrecisionMv ? 1 : 0;
    info.flags.is_motion_mode_switchable = header.isMotionModeSwitchable ? 1 : 0;
    info.flags.use_ref_frame_mvs = header.useRefFrameMvs ? 1 : 0;
    info.flags.disable_frame_end_update_cdf = header.disableFrameEndUpdateCdf ? 1 : 0;
    info.flags.allow_warped_motion = header.allowWarpedMotion ? 1 : 0;
    info.flags.reduced_tx_set = header.reducedTxSet ? 1 : 0;
    info.flags.skip_mode_present = header.skipModePresent ? 1 : 0;
    info.flags.delta_q_present = header.deltaQPresent ? 1 : 0;
    info.flags.delta_lf_present = header.deltaLfPresent ? 1 : 0;
    info.flags.delta_lf_multi = header.deltaLfMulti ? 1 : 0;
    if (header.segmentationEnabled) {
        m_notes.push_back("segmentation: Vulkan's AV1 encode codes none, and the encode context codes the frame without it");
    }
    info.flags.segmentation_enabled = header.segmentationEnabled ? 1 : 0;
    info.flags.segmentation_update_map = header.segmentationUpdateMap ? 1 : 0;
    info.flags.segmentation_temporal_update = header.segmentationTemporalUpdate ? 1 : 0;
    info.flags.segmentation_update_data = header.segmentationUpdateData ? 1 : 0;
    info.flags.UsesLr = header.usesLr ? 1 : 0;
    info.flags.usesChromaLr = header.usesChromaLr ? 1 : 0;
    info.flags.show_frame = header.showFrame ? 1 : 0;
    info.flags.showable_frame = header.showableFrame ? 1 : 0;
    info.frame_type = static_cast<StdVideoAV1FrameType>(header.frameType);
    info.order_hint = static_cast<uint8_t>(header.orderHint);
    info.primary_ref_frame = static_cast<uint8_t>(header.primaryRefFrame);
    info.refresh_frame_flags = static_cast<uint8_t>(header.refreshFrameFlags);
    info.render_width_minus_1 = static_cast<uint16_t>(header.renderWidth - 1);
    info.render_height_minus_1 = static_cast<uint16_t>(header.renderHeight - 1);
    info.interpolation_filter = static_cast<StdVideoAV1InterpolationFilter>(header.interpolationFilter);
    info.TxMode = static_cast<StdVideoAV1TxMode>(header.txMode);
    info.delta_q_res = static_cast<uint8_t>(header.deltaQRes);
    info.delta_lf_res = static_cast<uint8_t>(header.deltaLfRes);
    for (uint32_t i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; i++) {
        info.ref_order_hint[i] =
            static_cast<uint8_t>(header.refOrderHintCoded ? header.refOrderHint[i]
                                                          : (model.Frame(i).syntax.valid ? model.Frame(i).syntax.orderHint : 0));
    }
    for (uint32_t j = 0; j < STD_VIDEO_AV1_REFS_PER_FRAME; j++) {
        info.ref_frame_idx[j] = static_cast<int8_t>(header.IsIntra() ? -1 : header.refFrameIdx[j]);
    }
    av1.frameExtent = {header.frameWidth, header.frameHeight};
    av1.tileInfo = header.tileInfo;
    av1.miColStarts = header.miColStarts;
    av1.miRowStarts = header.miRowStarts;
    av1.widthInSbsMinus1 = header.widthInSbsMinus1;
    av1.heightInSbsMinus1 = header.heightInSbsMinus1;
    av1.quantization = header.quantization;
    av1.segmentation = header.segmentation;
    av1.loopFilter = header.loopFilter;
    av1.cdef = header.cdef;
    av1.loopRestoration = header.loopRestoration;
    av1.constantQIndex = (rate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) ? header.quantization.base_q_idx : 0;
    av1.setup.flags.disable_frame_end_update_cdf = info.flags.disable_frame_end_update_cdf;
    av1.setup.flags.segmentation_enabled = info.flags.segmentation_enabled;
    av1.setup.frame_type = info.frame_type;
    av1.setup.OrderHint = info.order_hint;

    // Rate control: the first frame resets the session's state; a change is sent with its quality.
    VkVaRateControlOf(rate, m_rateSent, m_sessionStarted, resetRequested && shownKey, &out.rateControl);

    // The units around the implementation's output: before the frame header, the client's units,
    // its sequence header replaced by the implementation's; after it, the rest.
    for (size_t i = 0; i < units.size(); i++) {
        if (i == frameUnit) {
            continue;
        }
        const VkVaPackedUnit& unit = units[i];
        std::vector<enc::EncodeUnit>& list = (i < frameUnit) ? out.prefix : out.suffix;
        if (unit.nalUnitType == kVkVaAV1ObuSequenceHeader) {
            enc::EncodeUnit sets;
            sets.kind = enc::EncodeUnit::Kind::ParameterSets;
            sets.writeSps = true;
            list.push_back(sets);
            continue;
        }
        enc::EncodeUnit bytes;
        bytes.bytes = unit.bytes;
        list.push_back(std::move(bytes));
    }
    if (!sequenceHeaderPacked && shownKey && !(m_config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE)) {
        enc::EncodeUnit sets;
        sets.kind = enc::EncodeUnit::Kind::ParameterSets;
        sets.writeSps = true;
        out.prefix.insert(out.prefix.begin(), sets);
    }

    // The frame's segment ids: the client's map when the frame updates it; else those the primary reference
    // frame saved, when its size is the frame's (load_previous_segment_ids, 7.20); else every block is
    // segment 0.
    // A frame that updates its map without one leaves the map to the encoder (va_enc_av1.h): it is coded
    // without segment deltas.
    std::shared_ptr<const VkVaAV1SegmentIds> segmentIds;
    bool segmentDeltas = header.segmentationEnabled;
    if (header.segmentationEnabled && header.segmentationUpdateMap) {
        auto ids = std::make_shared<VkVaAV1SegmentIds>();
        std::string segmentError;
        if (!ReadSegmentMap(segmentMap, picture.seg_id_block_size, {header.frameWidth, header.frameHeight}, ids.get(),
                            &segmentError)) {
            return refuse(segmentError);
        }
        if (ids->ids.empty()) {
            m_notes.push_back(
                "segmentation: the frame updates its segment map and no buffer holds a map: coded without segment deltas");
            segmentDeltas = false;
        } else {
            segmentIds = std::move(ids);
        }
    } else if (header.segmentationEnabled && (header.primaryRefFrame != STD_VIDEO_AV1_PRIMARY_REF_NONE)) {
        const VkVaAV1Frame& previous = model.Frame(header.refFrameIdx[header.primaryRefFrame]);
        if ((previous.syntax.frameWidth == header.frameWidth) && (previous.syntax.frameHeight == header.frameHeight)) {
            segmentIds = previous.segmentIds;
        }
    } else if (segmentMap != nullptr) {
        m_notes.push_back("a segment map, and the frame updates no segment map: the map is not used");
    }

    // The frame enters the reference frames refresh_frame_flags names (7.20).
    VkVaAV1Frame frame;
    frame.key = setupKey;
    frame.surface = setupSurface;
    frame.syntax.valid = true;
    frame.syntax.frameType = header.frameType;
    frame.syntax.orderHint = header.orderHint;
    frame.syntax.upscaledWidth = header.frameWidth;
    frame.syntax.frameWidth = header.frameWidth;
    frame.syntax.frameHeight = header.frameHeight;
    frame.syntax.renderWidth = header.renderWidth;
    frame.syntax.renderHeight = header.renderHeight;
    frame.disableFrameEndUpdateCdf = header.disableFrameEndUpdateCdf;
    frame.segmentationEnabled = header.segmentationEnabled;
    frame.segmentIds = header.segmentationEnabled ? segmentIds : nullptr;
    for (uint32_t j = 0; !header.IsIntra() && (j < STD_VIDEO_AV1_REFS_PER_FRAME); j++) {
        const uint32_t hint = model.Frame(header.refFrameIdx[j]).syntax.orderHint;
        frame.savedOrderHints[STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + j] = static_cast<uint8_t>(hint);
        if (VkVaAV1RelativeDistance(seq, hint, header.orderHint) > 0) {
            frame.refFrameSignBias =
                static_cast<uint8_t>(frame.refFrameSignBias | (1u << (STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME + j)));
        }
    }
    model.Refresh(header.refreshFrameFlags, frame);
    // A frame header after the coded frame only shows a reference frame, which it may refresh.
    for (size_t i : laterFrameHeaders) {
        const VkVaPackedUnit& unit = units[i];
        VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES];
        model.RefFrames(refs);
        VkVaAV1FrameHeader later;
        if (!VkVaParseAV1FrameHeader(unit.bytes.data() + unit.payloadOffset, unit.bytes.size() - unit.payloadOffset, seq, refs,
                                     &later, error)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (!later.showExistingFrame) {
            return refuse("two coded frames in one picture");
        }
        model.ShowExisting(later.frameToShowMapIdx);
    }
    if (header.refreshFrameFlags == 0) {
        if (picture.picture_flags.bits.disable_frame_recon == 0) {
            m_notes.push_back("a frame that refreshes no reference frame: its reconstructed picture is not kept");
        }
    }

    // The quantization deltas the picture's ROI and delta QP per block buffers ask for, over the frame, in
    // quantizer index deltas.
    std::string mapError;
    if (!VkVaReadDeltaMap(input, m_config, out.av1.frameExtent, &out.deltaMap, &mapError)) {
        return refuse(mapError);
    }
    // Segmentation's quantizer feature (SEG_LVL_ALT_Q, feature 0) becomes a delta per block of the segment
    // ids, where the device takes maps: Vulkan's AV1 encode codes no segmentation, and the encode context
    // codes the frame without it. Its other features are not coded.
    if (segmentDeltas && m_config.deltaMap) {
        int32_t deltas[STD_VIDEO_AV1_MAX_SEGMENTS] = {};
        bool any = false;
        for (uint32_t s = 0; s < STD_VIDEO_AV1_MAX_SEGMENTS; s++) {
            if (header.segmentation.FeatureEnabled[s] & 1u) {
                deltas[s] = std::clamp<int32_t>(header.segmentation.FeatureData[s][0], -128, 127);
                any = any || (deltas[s] != 0);
            }
        }
        if (any && !out.deltaMap.blockDeltas.empty()) {
            return refuse("a delta QP per block buffer and segmentation by map");
        }
        if (any) {
            // Without ids every block is segment 0: one delta over 64-pixel blocks.
            const uint32_t block = segmentIds ? segmentIds->block : 64;
            const VkExtent2D grid =
                segmentIds ? segmentIds->grid
                           : VkExtent2D{(header.frameWidth + block - 1) / block, (header.frameHeight + block - 1) / block};
            out.deltaMap.blockSize = {block, block};
            out.deltaMap.blocks = grid;
            out.deltaMap.blockDeltas.resize(static_cast<size_t>(grid.width) * grid.height);
            for (size_t i = 0; i < out.deltaMap.blockDeltas.size(); i++) {
                out.deltaMap.blockDeltas[i] = static_cast<int8_t>(deltas[segmentIds ? segmentIds->ids[i] : 0]);
            }
        }
    } else if (segmentDeltas) {
        m_notes.push_back("segmentation: the device codes no quantization delta map, and the frame is coded without it");
    }
    // Rolling intra refresh of an inter frame, per picture partition. AV1's partitions are tiles, which the
    // implementation may lay out itself: the NVIDIA implementation codes one tile row per region, at most one
    // per row of superblocks, and the region intra_insertion_location falls in intra. A frame of the cycle
    // predicts from one reference frame at most (VUID 10838), its primary reference frame's included.
    VkVaIntraRefreshRequest refresh;
    if (!VkVaReadIntraRefresh(input, &refresh, &mapError)) {
        return refuse(mapError);
    }
    if (refresh.rows && !header.IsIntra()) {
        uint8_t active = enc::NoEntry;
        bool more = false;
        auto use = [&](uint8_t entry) {
            if (entry == enc::NoEntry) {
                return;
            }
            more = more || ((active != enc::NoEntry) && (active != entry));
            active = entry;
        };
        for (uint8_t entry : av1.referenceNames) {
            use(entry);
        }
        if (header.primaryRefFrame != STD_VIDEO_AV1_PRIMARY_REF_NONE) {
            use(av1.referenceFrames[header.refFrameIdx[header.primaryRefFrame]]);
        }
        if (more) {
            return refuse("rolling intra refresh with more than one active reference");
        }
        enc::EncodeIntraRefresh cycle;
        if (!VkVaRefreshCycle(refresh, m_config, header.frameHeight, (header.frameHeight + 63) / 64, &cycle, &mapError)) {
            return refuse(mapError);
        }
        out.intraRefresh = cycle;
    }

    // Every value of the packet in its range, or the picture is refused before the state moves on.
    std::string outOfRange;
    if (!VkVaValidatePacket(m_config, out, &outOfRange)) {
        return refuse("a value out of its range: " + outOfRange);
    }

    // Accepted: the state moves on.
    m_sequenceHeader = sequenceHeader;
    m_haveSequenceHeader = haveSequenceHeader;
    m_model = model;
    m_pictureCount++;
    m_parameterSets = parameterSets;
    m_sequence = sequence;
    m_haveSequence = haveSequence;
    m_rate = rate;
    m_rateSent = rate;
    m_sessionStarted = true;
    *packet = std::move(out);
    return VA_STATUS_SUCCESS;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
