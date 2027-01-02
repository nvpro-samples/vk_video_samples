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
 * vkva-encode-av1-test: the AV1 encode translator on VA parameters and packed OBUs the test writes,
 * device-free. It covers what FFmpeg's encodes do not send: Chromium's packing (a temporal delimiter
 * and a header-only OBU_FRAME), a hidden key frame shown by show_existing_frame, error-resilient
 * frames with ref_order_hint, frame_size_with_refs and smaller frames, non-uniform tiles with VA's
 * tile groups, skip mode, a reused reconstructed surface, a client without packed headers, rate
 * control, and the refusals, each of which leaves the translator as it was.
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_av1.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "VkVaAV1Encode.h"
#include "VkVaEncodeBits.h"
#include "VkVaEncodeValidate.h"
#include "VkVaObjects.h"

using namespace vk::video::vaapi;
namespace enc = vk::video::enc;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

// ---- A small AV1 header writer ----

struct SeqParams {
    uint32_t width = 352;
    uint32_t height = 288;
    bool timing = false;
    uint32_t numUnitsInDisplayTick = 1;
    uint32_t timeScale = 30;
    bool decoderModel = false;
    bool frameIds = false;
    bool reducedStill = false;
    bool superres = false;
    bool cdef = true;
    bool restoration = false;
    bool filmGrain = false;
    bool warped = false;
    bool dualFilter = false;
    bool chooseScreenContent = false;
};

struct FrameParams {
    uint32_t frameType = STD_VIDEO_AV1_FRAME_TYPE_KEY;
    bool showFrame = true;
    bool showable = false;
    bool errorResilient = false;
    bool showExisting = false;
    uint32_t showIndex = 0;
    bool allowScreenContent = false;
    bool sizeOverride = false;
    uint32_t width = 352;
    uint32_t height = 288;
    uint32_t orderHint = 0;
    uint32_t primaryRef = STD_VIDEO_AV1_PRIMARY_REF_NONE;
    uint32_t refresh = 0xff;
    std::vector<uint32_t> refOrderHint;  // 8 values when error resilient
    uint32_t refFrameIdx[7] = {};
    int32_t foundRef = -1;  // the index whose size frame_size_with_refs takes
    bool shortSignaling = false;
    bool superres = false;
    bool intrabc = false;
    bool uniformTiles = true;
    std::vector<uint32_t> tileWidthsSb;  // non-uniform: the column widths in superblocks
    uint32_t baseQ = 40;
    bool qmatrix = false;
    bool segmentation = false;
    bool segmentationUpdateMap = true;  // an inter frame's segmentation_update_map
    bool deltaLfUpdate = false;
    bool referenceSelect = false;
    bool skipMode = false;
    bool global = false;
    bool applyGrain = false;
    bool extension = false;
};

// ns(n) for value v (4.10.7).
void WriteNs(VkVaBitWriter& w, uint32_t n, uint32_t v) {
    uint32_t bits = 0;
    for (uint32_t x = n; x; x >>= 1) {
        bits++;
    }
    const uint32_t m = (1u << bits) - n;
    if (v < m) {
        w.Write(bits - 1, v);
    } else {
        w.Write(bits - 1, (v + m) >> 1);
        w.Bit((v + m) & 1);
    }
}

// An OBU with its obu_size, as leb128() in the fewest bytes or padded to sizeBytes (up to eight).
void WriteObu(std::vector<uint8_t>& out, uint32_t type, const VkVaBitWriter& payload, bool extension = false,
              uint32_t sizeBytes = 0) {
    out.push_back(static_cast<uint8_t>((type << 3) | (extension ? 0x4 : 0) | 0x2));
    if (extension) {
        out.push_back(0x20);  // temporal_id 1
    }
    size_t size = payload.Bytes().size();
    uint32_t written = 0;
    do {
        uint8_t byte = size & 0x7f;
        size >>= 7;
        written++;
        out.push_back(byte | ((size || (written < sizeBytes)) ? 0x80 : 0));
    } while (size || (written < sizeBytes));
    out.insert(out.end(), payload.Bytes().begin(), payload.Bytes().end());
}

std::vector<uint8_t> SequenceHeader(const SeqParams& p) {
    VkVaBitWriter w;
    w.Write(3, 0);  // seq_profile
    w.Bit(0);       // still_picture
    w.Bit(p.reducedStill ? 1 : 0);
    if (p.reducedStill) {
        w.Write(5, 8);
    } else {
        w.Bit(p.timing ? 1 : 0);
        if (p.timing) {
            w.Write(32, p.numUnitsInDisplayTick);
            w.Write(32, p.timeScale);
            w.Bit(0);  // equal_picture_interval
            w.Bit(p.decoderModel ? 1 : 0);
            if (p.decoderModel) {
                w.Write(5, 0);
                w.Write(32, 1);
                w.Write(5, 0);
                w.Write(5, 0);
            }
        }
        w.Bit(0);       // initial_display_delay_present_flag
        w.Write(5, 0);  // operating_points_cnt_minus_1
        w.Write(12, 0);
        w.Write(5, 8);  // seq_level_idx 4.0
        w.Bit(0);       // seq_tier
        if (p.decoderModel) {
            w.Bit(0);
        }
    }
    w.Write(4, 15);
    w.Write(4, 15);
    w.Write(16, p.width - 1);
    w.Write(16, p.height - 1);
    if (!p.reducedStill) {
        w.Bit(p.frameIds ? 1 : 0);
        if (p.frameIds) {
            w.Write(4, 13);
            w.Write(3, 0);
        }
    }
    w.Bit(0);  // use_128x128_superblock
    w.Bit(1);  // enable_filter_intra
    w.Bit(1);  // enable_intra_edge_filter
    if (!p.reducedStill) {
        w.Bit(0);  // enable_interintra_compound
        w.Bit(0);  // enable_masked_compound
        w.Bit(p.warped ? 1 : 0);
        w.Bit(p.dualFilter ? 1 : 0);
        w.Bit(1);  // enable_order_hint
        w.Bit(0);  // enable_jnt_comp
        w.Bit(0);  // enable_ref_frame_mvs
        w.Bit(p.chooseScreenContent ? 1 : 0);
        if (!p.chooseScreenContent) {
            w.Bit(0);  // seq_force_screen_content_tools
        } else {
            w.Bit(1);  // seq_choose_integer_mv
        }
        w.Write(3, 7);  // order_hint_bits_minus_1
    }
    w.Bit(p.superres ? 1 : 0);
    w.Bit(p.cdef ? 1 : 0);
    w.Bit(p.restoration ? 1 : 0);
    w.Bit(0);  // high_bitdepth
    w.Bit(0);  // mono_chrome
    w.Bit(0);  // color_description_present_flag
    w.Bit(0);  // color_range
    w.Write(2, 0);
    w.Bit(0);  // separate_uv_delta_q
    w.Bit(p.filmGrain ? 1 : 0);
    w.TrailingBits();
    std::vector<uint8_t> obu;
    WriteObu(obu, kVkVaAV1ObuSequenceHeader, w);
    return obu;
}

// uncompressed_header() for the sequence SequenceHeader writes.
void FrameHeaderBits(VkVaBitWriter& w, const SeqParams& s, const FrameParams& f) {
    w.Bit(f.showExisting ? 1 : 0);
    if (f.showExisting) {
        w.Write(3, f.showIndex);
        return;
    }
    w.Write(2, f.frameType);
    w.Bit(f.showFrame ? 1 : 0);
    if (!f.showFrame) {
        w.Bit(f.showable ? 1 : 0);
    }
    const bool intra = (f.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) || (f.frameType == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY);
    const bool shownKey = (f.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY) && f.showFrame;
    if (!shownKey && (f.frameType != STD_VIDEO_AV1_FRAME_TYPE_SWITCH)) {
        w.Bit(f.errorResilient ? 1 : 0);
    }
    const bool errorResilient = shownKey || f.errorResilient;
    w.Bit(0);  // disable_cdf_update
    if (s.chooseScreenContent) {
        w.Bit(f.allowScreenContent ? 1 : 0);
        if (f.allowScreenContent) {
            w.Bit(0);  // force_integer_mv
        }
    }
    w.Bit(f.sizeOverride ? 1 : 0);
    w.Write(8, f.orderHint);
    if (!intra && !errorResilient) {
        w.Write(3, f.primaryRef);
    }
    if (!shownKey) {
        w.Write(8, f.refresh);
    }
    if ((!intra || (f.refresh != 0xff)) && errorResilient) {
        for (uint32_t i = 0; i < 8; i++) {
            w.Write(8, (i < f.refOrderHint.size()) ? f.refOrderHint[i] : 0);
        }
    }
    auto frameSize = [&]() {
        if (f.sizeOverride) {
            w.Write(16, f.width - 1);
            w.Write(16, f.height - 1);
        }
        if (s.superres) {
            w.Bit(f.superres ? 1 : 0);
            if (f.superres) {
                w.Write(3, 0);
            }
        }
    };
    if (intra) {
        frameSize();
        w.Bit(0);  // render_and_frame_size_different
        if (f.allowScreenContent && !f.superres) {
            w.Bit(f.intrabc ? 1 : 0);
        }
    } else {
        w.Bit(f.shortSignaling ? 1 : 0);
        if (f.shortSignaling) {
            w.Write(3, 0);
            w.Write(3, 0);
        }
        for (uint32_t i = 0; i < 7; i++) {
            w.Write(3, f.refFrameIdx[i]);
        }
        if (f.sizeOverride && !errorResilient) {
            for (int32_t i = 0; i < 7; i++) {
                w.Bit((i == f.foundRef) ? 1 : 0);
                if (i == f.foundRef) {
                    break;
                }
            }
            if (f.foundRef < 0) {
                frameSize();
                w.Bit(0);
            } else if (s.superres) {
                w.Bit(f.superres ? 1 : 0);
            }
        } else {
            frameSize();
            w.Bit(0);
        }
        w.Bit(0);  // allow_high_precision_mv
        w.Bit(1);  // is_filter_switchable
        w.Bit(0);  // is_motion_mode_switchable
    }
    w.Bit(0);  // disable_frame_end_update_cdf
    // tile_info() with 64x64 superblocks (16 MI units): 352x288 is 6x5 superblocks, below every limit.
    const uint32_t sbCols = (2 * ((f.width + 7) >> 3) + 15) >> 4;
    const uint32_t sbRows = (2 * ((f.height + 7) >> 3) + 15) >> 4;
    w.Bit(f.uniformTiles ? 1 : 0);
    uint32_t colsLog2 = 0;
    if (f.uniformTiles) {
        w.Bit(0);  // increment_tile_cols_log2: none
        w.Bit(0);  // increment_tile_rows_log2: none
    } else {
        uint32_t used = 0;
        uint32_t widest = 0;
        for (uint32_t widthSb : f.tileWidthsSb) {
            WriteNs(w, sbCols - used, widthSb - 1);
            used += widthSb;
            widest = std::max(widest, widthSb);
        }
        while ((1u << colsLog2) < f.tileWidthsSb.size()) {
            colsLog2++;
        }
        // One row of every superblock row.
        WriteNs(w, std::min(sbRows, std::max<uint32_t>((sbRows * sbCols) / widest, 1)), sbRows - 1);
    }
    if (colsLog2 > 0) {
        w.Write(colsLog2, 0);  // context_update_tile_id
        w.Write(2, 3);         // tile_size_bytes_minus_1
    }
    w.Write(8, f.baseQ);
    w.Bit(0);  // delta_q y dc
    w.Bit(0);  // u dc
    w.Bit(0);  // u ac
    w.Bit(f.qmatrix ? 1 : 0);
    if (f.qmatrix) {
        w.Write(4, 0);
        w.Write(4, 0);
    }
    w.Bit(f.segmentation ? 1 : 0);
    if (f.segmentation) {
        if (f.primaryRef != STD_VIDEO_AV1_PRIMARY_REF_NONE && !intra && !errorResilient) {
            w.Bit(f.segmentationUpdateMap ? 1 : 0);  // segmentation_update_map
            if (f.segmentationUpdateMap) {
                w.Bit(0);  // segmentation_temporal_update
            }
            w.Bit(1);  // segmentation_update_data
        }
        for (uint32_t i = 0; i < 8; i++) {
            for (uint32_t j = 0; j < 8; j++) {
                const bool enabled = (i == 1) && (j == 0);
                w.Bit(enabled ? 1 : 0);
                if (enabled) {
                    w.Write(9, 0x1f6);  // su(1 + 8): -10
                }
            }
        }
    }
    if (f.baseQ > 0) {
        w.Bit(0);  // delta_q_present
    }
    w.Write(6, 10);
    w.Write(6, 10);
    w.Write(6, 5);
    w.Write(6, 5);
    w.Write(3, 0);  // loop_filter_sharpness
    w.Bit(f.deltaLfUpdate ? 1 : 0);
    if (f.deltaLfUpdate) {
        w.Bit(1);  // loop_filter_delta_update
        for (uint32_t i = 0; i < 8; i++) {
            w.Bit((i == 1) ? 1 : 0);
            if (i == 1) {
                w.Write(7, 0x7e);  // su(7): -2
            }
        }
        w.Bit(0);
        w.Bit(0);
    }
    if (s.cdef) {
        w.Write(2, 1);  // cdef_damping_minus_3
        w.Write(2, 0);  // cdef_bits
        w.Write(4, 2);
        w.Write(2, 3);
        w.Write(4, 1);
        w.Write(2, 0);
    }
    if (s.restoration) {
        w.Write(2, 2);  // y: WIENER
        w.Write(2, 0);
        w.Write(2, 0);
        w.Bit(1);  // lr_unit_shift
        w.Bit(0);  // lr_unit_extra_shift
    }
    w.Bit(1);  // tx_mode_select
    if (!intra) {
        w.Bit(f.referenceSelect ? 1 : 0);
        if (f.skipMode) {
            w.Bit(1);
        }
        if (!errorResilient && s.warped) {
            w.Bit(0);
        }
    }
    w.Bit(0);  // reduced_tx_set
    if (!intra) {
        for (uint32_t i = 0; i < 7; i++) {
            w.Bit((f.global && (i == 0)) ? 1 : 0);
            if (f.global && (i == 0)) {
                w.Bit(0);  // is_rot_zoom
                w.Bit(1);  // is_translation
                w.Write(8, 0);
            }
        }
    }
    if (s.filmGrain && (f.showFrame || f.showable)) {
        w.Bit(f.applyGrain ? 1 : 0);
    }
}

std::vector<uint8_t> FrameHeaderObu(const SeqParams& s, const FrameParams& f, uint32_t sizeBytes = 0) {
    VkVaBitWriter w;
    FrameHeaderBits(w, s, f);
    w.TrailingBits();
    std::vector<uint8_t> obu;
    WriteObu(obu, kVkVaAV1ObuFrameHeader, w, f.extension, sizeBytes);
    return obu;
}

// Chromium's OBU_FRAME: the frame header and byte_alignment(), without a tile group, behind the
// four-byte obu_size VA has the driver rewrite. Chromium's writer sets the continuation bit on all
// four bytes.
std::vector<uint8_t> HeaderOnlyFrameObu(const SeqParams& s, const FrameParams& f) {
    VkVaBitWriter w;
    FrameHeaderBits(w, s, f);
    while (w.BitCount() & 7) {
        w.Bit(0);
    }
    std::vector<uint8_t> obu = {static_cast<uint8_t>((kVkVaAV1ObuFrame << 3) | 0x2)};
    const size_t size = w.Bytes().size();
    for (uint32_t i = 0; i < 4; i++) {
        obu.push_back(static_cast<uint8_t>(((size >> (7 * i)) & 0x7f) | 0x80));
    }
    obu.insert(obu.end(), w.Bytes().begin(), w.Bytes().end());
    return obu;
}

// ---- One frame's VA buffers ----

struct Picture {
    std::vector<std::vector<uint8_t>> storage;
    VkVaEncodeInput input;

    template <typename T>
    void Add(uint32_t type, const T& value) {
        std::vector<uint8_t> bytes(sizeof(T));
        memcpy(bytes.data(), &value, sizeof(T));
        storage.push_back(std::move(bytes));
        VkVaEncodeBuffer buffer;
        buffer.type = type;
        buffer.elementSize = sizeof(T);
        buffer.numElements = 1;
        input.buffers.push_back(buffer);
    }
    void AddPacked(uint32_t vaType, const std::vector<uint8_t>& data) {
        VAEncPackedHeaderParameterBuffer parameters = {};
        parameters.type = vaType;
        parameters.bit_length = static_cast<uint32_t>(data.size() * 8);
        parameters.has_emulation_bytes = 0;
        Add(VAEncPackedHeaderParameterBufferType, parameters);
        storage.push_back(data);
        VkVaEncodeBuffer buffer;
        buffer.type = VAEncPackedHeaderDataBufferType;
        buffer.elementSize = static_cast<uint32_t>(data.size());
        buffer.numElements = 1;
        input.buffers.push_back(buffer);
    }
    template <typename T>
    void AddMisc(VAEncMiscParameterType type, const T& value) {
        std::vector<uint8_t> bytes(sizeof(uint32_t) + sizeof(T));
        memcpy(bytes.data(), &type, sizeof(uint32_t));
        memcpy(bytes.data() + sizeof(uint32_t), &value, sizeof(T));
        storage.push_back(std::move(bytes));
        VkVaEncodeBuffer buffer;
        buffer.type = VAEncMiscParameterBufferType;
        buffer.elementSize = static_cast<uint32_t>(sizeof(uint32_t) + sizeof(T));
        buffer.numElements = 1;
        input.buffers.push_back(buffer);
    }
    VkVaEncodeInput& Finish() {
        for (size_t i = 0; i < input.buffers.size(); i++) {
            input.buffers[i].data = storage[i].data();
        }
        return input;
    }
};

struct Frame {
    FrameParams f;
    VASurfaceID recon = VA_INVALID_SURFACE;
    std::vector<std::pair<uint32_t, VASurfaceID>> vaRefs;  // reference_frames[i] = surface
    uint32_t l0 = 0;                                       // search_idx0 of ref_frame_ctrl_l0, 0 for none
    uint32_t l1 = 0;
    std::vector<std::vector<uint8_t>> before;  // packed OBUs before the frame header
    std::vector<std::vector<uint8_t>> after;
    bool chromium = false;
    uint32_t obuSizeBytes = 0;  // the frame header's obu_size padded to this many bytes
    std::vector<std::pair<uint8_t, uint8_t>> tileGroups;
    // VA's order_hint when it is not the header's.
    int32_t vaOrderHint = -1;
};

struct Encoder {
    SeqParams seq;
    VkVaEncodeConfig config;
    std::unique_ptr<VkVaAV1EncodeTranslator> translator;
    enc::EncodePacket packet;
    std::string error;
    std::map<uint32_t, VASurfaceID> reconOf;
    uint32_t frames = 0;
    // What Encode leaves out or changes: a key frame's sequence parameters, VA's parameters.
    bool withSequence = true;
    std::function<void(VAEncSequenceParameterBufferAV1&)> editSequence;
    std::function<void(VAEncPictureParameterBufferAV1&)> editPicture;
    // Further buffers, after the tile groups.
    std::function<void(Picture&)> extra;

    explicit Encoder(uint32_t packed = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE | VA_ENC_PACKED_HEADER_MISC) {
        config.profile = VAProfileAV1Profile0;
        config.packedHeaders = packed;
        config.qualityLevels = 7;
        config.width = 352;
        config.height = 288;
        translator = std::make_unique<VkVaAV1EncodeTranslator>(config);
    }

    VAStatus Encode(const Frame& fr) {
        const FrameParams& f = fr.f;
        Picture p;
        const bool key = (f.frameType == STD_VIDEO_AV1_FRAME_TYPE_KEY);
        if (key && withSequence) {
            VAEncSequenceParameterBufferAV1 s = {};
            s.seq_profile = 0;
            s.seq_level_idx = 8;
            s.intra_period = 30;
            s.ip_period = 1;
            s.bits_per_second = 2000000;
            s.seq_fields.bits.enable_order_hint = 1;
            s.seq_fields.bits.enable_cdef = seq.cdef ? 1 : 0;
            s.seq_fields.bits.subsampling_x = 1;
            s.seq_fields.bits.subsampling_y = 1;
            s.order_hint_bits_minus_1 = 7;
            if (editSequence) {
                editSequence(s);
            }
            p.Add(VAEncSequenceParameterBufferType, s);
        }
        VAEncPictureParameterBufferAV1 pic = {};
        pic.frame_width_minus_1 = static_cast<uint16_t>(f.width - 1);
        pic.frame_height_minus_1 = static_cast<uint16_t>(f.height - 1);
        pic.reconstructed_frame = fr.recon;
        for (auto& r : pic.reference_frames) {
            r = VA_INVALID_SURFACE;
        }
        for (const auto& [index, surface] : fr.vaRefs) {
            pic.reference_frames[index] = surface;
        }
        for (uint32_t i = 0; i < 7; i++) {
            pic.ref_frame_idx[i] = static_cast<uint8_t>(f.refFrameIdx[i]);
        }
        pic.primary_ref_frame = static_cast<uint8_t>(f.primaryRef);
        pic.order_hint = static_cast<uint8_t>((fr.vaOrderHint >= 0) ? static_cast<uint32_t>(fr.vaOrderHint) : f.orderHint);
        pic.refresh_frame_flags = static_cast<uint8_t>(f.refresh);
        pic.ref_frame_ctrl_l0.fields.search_idx0 = fr.l0;
        pic.ref_frame_ctrl_l1.fields.search_idx0 = fr.l1;
        pic.picture_flags.bits.frame_type = f.frameType;
        pic.picture_flags.bits.error_resilient_mode = f.errorResilient ? 1 : 0;
        pic.base_qindex = static_cast<uint8_t>(f.baseQ);
        pic.mode_control_flags.bits.tx_mode = 2;
        pic.mode_control_flags.bits.reference_mode = f.referenceSelect ? 2 : 0;
        pic.tile_cols = f.uniformTiles ? 1 : static_cast<uint8_t>(f.tileWidthsSb.size());
        pic.tile_rows = 1;
        for (size_t i = 0; i < f.tileWidthsSb.size(); i++) {
            pic.width_in_sbs_minus_1[i] = static_cast<uint16_t>(f.tileWidthsSb[i] - 1);
        }
        if (f.uniformTiles) {
            pic.width_in_sbs_minus_1[0] = static_cast<uint16_t>(((2 * ((f.width + 7) >> 3) + 15) >> 4) - 1);
        }
        pic.height_in_sbs_minus_1[0] = static_cast<uint16_t>(((2 * ((f.height + 7) >> 3) + 15) >> 4) - 1);
        if (editPicture) {
            editPicture(pic);
        }
        p.Add(VAEncPictureParameterBufferType, pic);
        const uint32_t type = fr.chromium ? VAEncPackedHeaderPicture : VAEncPackedHeaderSequence;
        if (key && (config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE)) {
            if (fr.chromium) {
                p.AddPacked(VAEncPackedHeaderPicture, {0x12, 0x00});
            }
            p.AddPacked(type, SequenceHeader(seq));
        }
        for (const auto& obu : fr.before) {
            p.AddPacked(VAEncPackedHeaderPicture, obu);
        }
        if (config.packedHeaders & VA_ENC_PACKED_HEADER_PICTURE) {
            p.AddPacked(VAEncPackedHeaderPicture,
                        fr.chromium ? HeaderOnlyFrameObu(seq, f) : FrameHeaderObu(seq, f, fr.obuSizeBytes));
        }
        for (const auto& obu : fr.after) {
            p.AddPacked(VAEncPackedHeaderPicture, obu);
        }
        if (fr.tileGroups.empty()) {
            VAEncTileGroupBufferAV1 group = {};
            p.Add(VAEncSliceParameterBufferType, group);
        }
        for (const auto& [start, end] : fr.tileGroups) {
            VAEncTileGroupBufferAV1 group = {};
            group.tg_start = start;
            group.tg_end = end;
            p.Add(VAEncSliceParameterBufferType, group);
        }
        if (extra) {
            extra(p);
        }
        error.clear();
        const VAStatus status = translator->Translate(p.Finish(), &packet, &error);
        if (status == VA_STATUS_SUCCESS) {
            reconOf[packet.setup] = fr.recon;
            frames++;
        }
        return status;
    }

    VASurfaceID SurfaceOf(uint32_t key) const {
        const auto it = reconOf.find(key);
        return (it == reconOf.end()) ? VA_INVALID_SURFACE : it->second;
    }
    // The surface each of the eight reference frames holds, by the surface it was reconstructed into.
    std::vector<VASurfaceID> RefFrames() const {
        std::vector<VASurfaceID> surfaces;
        for (uint8_t entry : packet.av1.referenceFrames) {
            surfaces.push_back((entry == enc::NoEntry) ? VA_INVALID_SURFACE : SurfaceOf(packet.references[entry].picture));
        }
        return surfaces;
    }
    VASurfaceID Name(uint32_t name) const {
        const uint8_t entry = packet.av1.referenceNames[name - 1];
        return (entry == enc::NoEntry) ? VA_INVALID_SURFACE : SurfaceOf(packet.references[entry].picture);
    }
    bool HasNote(const std::string& part) const {
        for (const std::string& note : translator->Notes()) {
            if (note.find(part) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

const VASurfaceID X = VA_INVALID_SURFACE;
using Surfaces = std::vector<VASurfaceID>;

Frame Key(VASurfaceID recon) {
    Frame fr;
    fr.recon = recon;
    return fr;
}

// An inter frame that predicts from LAST, whose reference frame is slot, and refreshes refresh.
Frame Inter(VASurfaceID recon, uint32_t orderHint, uint32_t slot, uint32_t refresh, VASurfaceID slotSurface) {
    Frame fr;
    fr.recon = recon;
    fr.f.frameType = STD_VIDEO_AV1_FRAME_TYPE_INTER;
    fr.f.orderHint = orderHint;
    fr.f.primaryRef = 0;
    fr.f.refresh = refresh;
    for (auto& idx : fr.f.refFrameIdx) {
        idx = slot;
    }
    fr.vaRefs = {{slot, slotSurface}};
    fr.l0 = STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME;
    return fr;
}

// Segmentation's quantizer feature becomes a delta map over the frame's segment ids: from the client's map
// (as the core's snapshot holds it: the structure, then the map) or the primary reference frame's. The test
// writer's segment 1 has a quantizer delta of -10 and segment 0 none.
void TestSegmentation() {
    Encoder e;
    e.config.deltaMap = true;
    e.translator = std::make_unique<VkVaAV1EncodeTranslator>(e.config);
    std::vector<uint8_t> map;
    bool withMap = true;
    bool perBlock = false;
    uint8_t blockSize = 2;  // 64 pixels
    e.extra = [&](Picture& p) {
        if (withMap) {
            const uint32_t mapSize = static_cast<uint32_t>(map.size());
            std::vector<uint8_t> bytes(kSegmentMapSnapshotHeaderBytes + map.size(), 0);
            memcpy(bytes.data(), &mapSize, sizeof(mapSize));
            if (!map.empty()) {
                memcpy(bytes.data() + kSegmentMapSnapshotHeaderBytes, map.data(), map.size());
            }
            p.storage.push_back(bytes);
            VkVaEncodeBuffer buffer;
            buffer.type = VAEncMacroblockMapBufferType;
            buffer.elementSize = static_cast<uint32_t>(bytes.size());
            buffer.numElements = 1;
            p.input.buffers.push_back(buffer);
        }
        if (perBlock) {
            p.storage.emplace_back(30, 0);
            VkVaEncodeBuffer buffer;
            buffer.type = VAEncDeltaQpPerBlockBufferType;
            buffer.elementSize = 30;
            buffer.numElements = 1;
            p.input.buffers.push_back(buffer);
        }
    };
    e.editPicture = [&](VAEncPictureParameterBufferAV1& pic) { pic.seg_id_block_size = blockSize; };
    // 352x288 in 64-pixel blocks: 6 by 5.
    map.resize(30);
    for (size_t i = 0; i < map.size(); i++) {
        map[i] = static_cast<uint8_t>(i % 2);
    }
    auto pattern = [&](const enc::EncodeDeltaMap& m, uint32_t block, VkExtent2D grid, const std::vector<uint8_t>& ids) {
        if ((m.blockSize.width != block) || (m.blocks.width != grid.width) || (m.blocks.height != grid.height) ||
            (m.blockDeltas.size() != ids.size())) {
            return false;
        }
        for (size_t i = 0; i < ids.size(); i++) {
            if (m.blockDeltas[i] != ((ids[i] == 1) ? -10 : 0)) {
                return false;
            }
        }
        return true;
    };
    Frame key = Key(1);
    key.f.segmentation = true;
    Check((e.Encode(key) == VA_STATUS_SUCCESS) && pattern(e.packet.deltaMap, 64, {6, 5}, map),
          "segmentation: a key frame's map gives segment 1's delta on its blocks " + e.error);
    // An inter frame that keeps its map: the ids the key frame saved.
    withMap = false;
    Frame keep = Inter(2, 1, 0, 0x01, 1);
    keep.f.segmentation = true;
    keep.f.primaryRef = 0;
    keep.f.segmentationUpdateMap = false;
    Check((e.Encode(keep) == VA_STATUS_SUCCESS) && pattern(e.packet.deltaMap, 64, {6, 5}, map),
          "segmentation: a frame that keeps its map takes the primary reference frame's ids " + e.error);
    // 8-pixel blocks, the rows counted over the width aligned to 64 (48 blocks): 44 by 36 over the frame.
    withMap = true;
    blockSize = 3;
    map.assign(48 * 36, 0);
    std::vector<uint8_t> ids(44 * 36);
    for (uint32_t y = 0; y < 36; y++) {
        for (uint32_t x = 0; x < 44; x++) {
            map[y * 48 + x] = static_cast<uint8_t>((x + y) % 2);
            ids[y * 44 + x] = static_cast<uint8_t>((x + y) % 2);
        }
    }
    Frame update = Inter(3, 2, 0, 0x01, 2);
    update.f.segmentation = true;
    update.f.primaryRef = 0;
    Check((e.Encode(update) == VA_STATUS_SUCCESS) && pattern(e.packet.deltaMap, 8, {44, 36}, ids),
          "segmentation: an 8-pixel map whose rows are those of the width aligned to 64 " + e.error);
    // Refusals, which leave the reference frames as they were: an id past 7; a map of more rows than the
    // frame's height aligned to 64.
    Frame next = Inter(4, 3, 0, 0x01, 3);
    next.f.segmentation = true;
    next.f.primaryRef = 0;
    map[5] = 9;
    VAStatus status = e.Encode(next);
    Check((status == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error == "segmentation: a segment id past 7"),
          "segmentation: an id past 7 is refused " + e.error);
    map.assign(48 * 41, 0);
    status = e.Encode(next);
    Check((status == VA_STATUS_ERROR_INVALID_PARAMETER) &&
              (e.error == "segmentation: a segment map that covers no grid of the frame's blocks, or more than the frame"),
          "segmentation: a map larger than the frame is refused " + e.error);
    // A frame that updates its map without one leaves it to the encoder: no deltas.
    withMap = false;
    status = e.Encode(next);
    Check((status == VA_STATUS_SUCCESS) && e.packet.deltaMap.Empty() &&
              e.HasNote("segmentation: the frame updates its segment map and no buffer holds a map"),
          "segmentation: an update without a map is coded without segment deltas " + e.error);
    // A per-block buffer and segment deltas: refused.
    Frame last = Inter(5, 4, 0, 0x01, 4);
    last.f.segmentation = true;
    last.f.primaryRef = 0;
    withMap = true;
    perBlock = true;
    blockSize = 2;
    map.assign(30, 1);
    status = e.Encode(last);
    Check((status == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error == "a delta QP per block buffer and segmentation by map"),
          "segmentation: a per-block buffer with segment deltas is refused " + e.error);
    perBlock = false;
    // A device without maps: noted, no map.
    Encoder plain;
    plain.extra = e.extra;
    plain.editPicture = e.editPicture;
    Check((plain.Encode(key) == VA_STATUS_SUCCESS) && plain.packet.deltaMap.Empty() &&
              plain.HasNote("segmentation: the device codes no quantization delta map"),
          "segmentation: a device without maps codes the frame without segment deltas " + plain.error);
}

// ROI becomes the packet's map in quantizer index deltas over the frame; rolling intra refresh of an inter
// frame becomes intra refresh per picture partition, over the frame's superblock rows.
void TestMaps() {
    Encoder e;
    e.config.deltaMap = true;
    e.config.maxIntraRefreshCycle = 64;
    e.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
    e.config.intraRefreshRowHeight = 64;
    e.translator = std::make_unique<VkVaAV1EncodeTranslator>(e.config);
    bool rir = false;
    e.extra = [&rir](Picture& p) {
        VAEncMiscParameterBufferROI roi = {};
        roi.num_roi = 1;
        VAEncROI region = {};
        region.roi_rectangle.x = 320;
        region.roi_rectangle.y = 0;
        region.roi_rectangle.width = 64;
        region.roi_rectangle.height = 64;
        region.roi_value = -100;
        const uint32_t type = VAEncMiscParameterTypeROI;
        std::vector<uint8_t> bytes(sizeof(type) + sizeof(roi) + sizeof(region));
        memcpy(bytes.data(), &type, sizeof(type));
        memcpy(bytes.data() + sizeof(type), &roi, sizeof(roi));
        memcpy(bytes.data() + sizeof(type) + sizeof(roi), &region, sizeof(region));
        p.storage.push_back(bytes);
        VkVaEncodeBuffer buffer;
        buffer.type = VAEncMiscParameterBufferType;
        buffer.elementSize = static_cast<uint32_t>(bytes.size());
        buffer.numElements = 1;
        p.input.buffers.push_back(buffer);
        if (rir) {
            VAEncMiscParameterRIR refresh = {};
            refresh.rir_flags.bits.enable_rir_row = 1;
            refresh.intra_insert_size = 2;
            p.AddMisc(VAEncMiscParameterTypeRIR, refresh);
        }
    };
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "maps: key " + e.error);
    const std::vector<enc::EncodeDeltaRegion>& regions = e.packet.deltaMap.regions;
    Check((regions.size() == 1) && (regions[0].rect.extent.width == 32) && (regions[0].rect.extent.height == 64) &&
              (regions[0].delta == -100),
          "maps: a quantizer index delta region clipped to the frame");
    // 18 macroblock rows in regions of 2 is a cycle of 9, held to the frame's 5 superblock rows.
    rir = true;
    VAStatus status = e.Encode(Inter(2, 1, 0, 0x01, 1));
    Check((status == VA_STATUS_SUCCESS) && (e.packet.intraRefresh.cycleDuration == 5) && (e.packet.intraRefresh.index == 0),
          "maps: an inter frame's rolling intra refresh, a cycle of 5 superblock rows " + e.error);
    std::string why;
    Check(VkVaValidatePacket(e.config, e.packet, &why), "maps: the refreshed frame validates " + why);
    enc::EncodePacket keyFrame = e.packet;
    keyFrame.av1.info.frame_type = STD_VIDEO_AV1_FRAME_TYPE_KEY;
    Check(!VkVaValidatePacket(e.config, keyFrame, &why) && (why == "AV1 intra refresh of a frame other than an inter frame"),
          "maps: the validator refuses refresh of a key frame (" + why + ")");
    // A frame that searches LAST (frame 2) and GOLDEN (the key frame): two active references.
    Frame two = Inter(3, 2, 0, 0x01, 2);
    two.f.refFrameIdx[3] = 1;
    two.vaRefs = {{0, 2}, {1, 1}};
    e.editPicture = [](VAEncPictureParameterBufferAV1& pic) {
        pic.ref_frame_ctrl_l0.fields.search_idx1 = STD_VIDEO_AV1_REFERENCE_NAME_GOLDEN_FRAME;
    };
    status = e.Encode(two);
    Check((status == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error == "rolling intra refresh with more than one active reference"),
          "maps: AV1 rolling intra refresh from two reference frames is refused " + e.error);
    e.editPicture = nullptr;
    rir = false;
    Check(e.Encode(Inter(3, 2, 0, 0x01, 2)) == VA_STATUS_SUCCESS, "maps: the frame after the refusal " + e.error);
    // A key frame with the buffer: coded without refresh.
    rir = true;
    Check((e.Encode(Key(4)) == VA_STATUS_SUCCESS) && (e.packet.intraRefresh.cycleDuration == 0),
          "maps: a key frame is coded without refresh " + e.error);
}

void TestRefreshAndNames() {
    Encoder e;
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "refresh: key " + e.error);
    Check(e.packet.av1.info.flags.force_integer_mv == 0, "refresh: a key frame's force_integer_mv is not coded, and goes as 0");
    Check((e.packet.referenceCount == 0) && (e.packet.av1.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR),
          "refresh: a shown key frame has no reference");
    Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, "refresh: P1 " + e.error);
    Check((e.RefFrames() == Surfaces{1, 1, 1, 1, 1, 1, 1, 1}) && (e.packet.referenceCount == 1) && (e.Name(1) == 1) &&
              (e.Name(4) == X),
          "refresh: the key frame in all eight, LAST predicts from it");
    Check(e.packet.av1.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR, "refresh: single reference");
    Check(e.Encode(Inter(3, 2, 0, 0x02, 2)) == VA_STATUS_SUCCESS, "refresh: P2 " + e.error);
    Check((e.RefFrames() == Surfaces{2, 1, 1, 1, 1, 1, 1, 1}) && (e.packet.referenceCount == 2), "refresh: P1 in frame 0");
    // A hidden frame at order hint 4 into frame 2, then a B at 3 between P2 (frame 1) and it.
    Frame hidden = Inter(4, 4, 1, 0x04, 3);
    hidden.f.showFrame = false;
    hidden.f.showable = true;
    Check(e.Encode(hidden) == VA_STATUS_SUCCESS, "refresh: hidden " + e.error);
    Frame b = Inter(5, 3, 1, 0x00, 3);
    for (uint32_t i = 4; i < 7; i++) {
        b.f.refFrameIdx[i] = 2;
    }
    b.vaRefs = {{1, 3}, {2, 4}};
    b.l1 = STD_VIDEO_AV1_REFERENCE_NAME_BWDREF_FRAME;
    b.f.referenceSelect = true;
    b.f.skipMode = true;  // a forward and a backward reference allow skip mode
    Check(e.Encode(b) == VA_STATUS_SUCCESS, "refresh: B " + e.error);
    Check((e.Name(1) == 3) && (e.Name(5) == 4) && (e.Name(4) == X), "refresh: LAST and BWDREF");
    Check((e.packet.av1.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR) &&
              (e.packet.av1.rateControlGroup == VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_BIPREDICTIVE_KHR) &&
              e.packet.av1.info.flags.skip_mode_present,
          "refresh: the B is bidirectional with skip mode");
    // The B refreshes nothing: the next frame's state does not hold it.
    Check(e.Encode(Inter(6, 5, 2, 0x01, 4)) == VA_STATUS_SUCCESS, "refresh: P after the B " + e.error);
    Check((e.RefFrames() == Surfaces{2, 3, 4, 1, 1, 1, 1, 1}) && (e.packet.referenceCount == 4), "refresh: the B is not kept");
    // VA's reference_frames must be what the frames hold.
    Check(e.Encode(Inter(7, 6, 0, 0x01, 3)) == VA_STATUS_ERROR_INVALID_PARAMETER, "refresh: reference_frames[0] is not frame 0's");
    Check(e.Encode(Inter(7, 6, 0, 0x01, 6)) == VA_STATUS_SUCCESS, "refresh: the refusal changed nothing " + e.error);
}

void TestShowExistingKey() {
    Encoder e;
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "show existing: key " + e.error);
    Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, "show existing: P " + e.error);
    // A hidden key frame into frame 1.
    Frame hiddenKey = Key(3);
    hiddenKey.f.showFrame = false;
    hiddenKey.f.orderHint = 8;
    hiddenKey.f.refresh = 0x02;
    Check(e.Encode(hiddenKey) == VA_STATUS_SUCCESS, "show existing: hidden key " + e.error);
    Check(!e.packet.av1.info.flags.show_frame && (e.packet.referenceCount == 2),
          "show existing: the hidden key keeps the references");
    // Showing it refreshes every frame with it: the next frame sees only the key.
    FrameParams show;
    show.showExisting = true;
    show.showIndex = 1;
    Frame next = Inter(4, 9, 1, 0x01, 3);
    next.before = {FrameHeaderObu(e.seq, show)};
    Check(e.Encode(next) == VA_STATUS_SUCCESS, "show existing: the frame after it " + e.error);
    Check((e.packet.referenceCount == 1) && (e.RefFrames() == Surfaces{3, 3, 3, 3, 3, 3, 3, 3}) &&
              e.HasNote("shows a reference frame"),
          "show existing: every frame holds the key");
    Check(!e.packet.prefix.empty() && (e.packet.prefix.back().kind == enc::EncodeUnit::Kind::Bytes),
          "show existing: the header passes through before the frame");
}

void TestErrorResilience() {
    Encoder e;
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "error resilience: key " + e.error);
    Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, "error resilience: P " + e.error);
    // An error-resilient frame codes every frame's order hint.
    Frame er = Inter(3, 2, 0, 0x02, 2);
    er.f.errorResilient = true;
    er.f.primaryRef = STD_VIDEO_AV1_PRIMARY_REF_NONE;
    er.f.refOrderHint = {1, 0, 0, 0, 0, 0, 0, 0};
    Check(e.Encode(er) == VA_STATUS_SUCCESS, "error resilience: ref_order_hint " + e.error);
    Check(e.packet.av1.info.flags.error_resilient_mode && (e.packet.av1.info.ref_order_hint[0] == 1),
          "error resilience: the order hints are in the packet");
    // An order hint that is not the frame's makes it invalid: naming it is refused.
    Frame bad = Inter(4, 3, 2, 0x04, 1);
    bad.f.errorResilient = true;
    bad.f.primaryRef = STD_VIDEO_AV1_PRIMARY_REF_NONE;
    bad.f.refOrderHint = {1, 2, 5, 0, 0, 0, 0, 0};
    Check(e.Encode(bad) == VA_STATUS_ERROR_INVALID_PARAMETER, "error resilience: a frame its order hint invalidates");
    bad.f.refOrderHint = {1, 2, 0, 0, 0, 0, 0, 0};
    Check(e.Encode(bad) == VA_STATUS_SUCCESS, "error resilience: the refusal changed nothing " + e.error);
}

void TestSizes() {
    Encoder e;
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "sizes: key " + e.error);
    // A smaller frame, then one that takes its size from a reference.
    Frame small = Inter(2, 1, 0, 0x01, 1);
    small.f.sizeOverride = true;
    small.f.width = 176;
    small.f.height = 144;
    small.f.uniformTiles = true;
    Check(e.Encode(small) == VA_STATUS_SUCCESS, "sizes: a smaller frame " + e.error);
    Check((e.packet.av1.frameExtent.width == 176) && (e.packet.av1.frameExtent.height == 144) &&
              (e.packet.format.codedExtent.width == 352),
          "sizes: the frame's extent, the sequence's maximum");
    Frame withRef = Inter(3, 2, 0, 0x02, 2);
    withRef.f.sizeOverride = true;
    withRef.f.foundRef = 0;
    withRef.f.width = 176;
    withRef.f.height = 144;
    Check(e.Encode(withRef) == VA_STATUS_SUCCESS, "sizes: frame_size_with_refs " + e.error);
    Check(e.packet.av1.frameExtent.width == 176, "sizes: the size of LAST's frame");
    Frame larger = Inter(4, 3, 0, 0x01, 2);
    larger.f.sizeOverride = true;
    larger.f.width = 400;
    Check(e.Encode(larger) == VA_STATUS_ERROR_INVALID_PARAMETER, "sizes: a frame larger than the sequence's maximum");
}

void TestTiles() {
    Encoder e;
    Frame key = Key(1);
    key.f.uniformTiles = false;
    key.f.tileWidthsSb = {3, 3};
    key.tileGroups = {{0, 0}, {1, 1}};
    const VAStatus first = e.Encode(key);
    Check(first == VA_STATUS_SUCCESS, "tiles: two columns " + e.error);
    const enc::EncodePictureAV1& a = e.packet.av1;
    Check((a.tileInfo.TileCols == 2) && (a.tileInfo.TileRows == 1) && !a.tileInfo.flags.uniform_tile_spacing_flag &&
              (a.widthInSbsMinus1 == std::vector<uint16_t>{2, 2}) && (a.miColStarts == std::vector<uint16_t>{0, 48, 88}),
          "tiles: the column widths and starts");
    Check((a.tileGroups.size() == 2) && (a.tileGroups[1].first == 1) && (a.tileInfo.tile_size_bytes_minus_1 == 3),
          "tiles: VA's two tile groups");
    key.recon = 2;
    key.tileGroups = {{1, 1}};
    Check(e.Encode(key) == VA_STATUS_SUCCESS, "tiles: groups that do not start at 0 " + e.error);
    Check((e.packet.av1.tileGroups.size() == 1) && (e.packet.av1.tileGroups[0].second == 1) && e.HasNote("do not cover"),
          "tiles: one group holds them all");
}

// A sequence that turns dual filters on, in the client's packed header or in VA's parameters: the packet's has them off.
void TestDualFilter() {
    for (const bool packed : {true, false}) {
        const std::string what = packed ? "dual filter, packed: " : "dual filter, VA's parameters: ";
        Encoder e(packed ? (VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE) : 0);
        e.seq.dualFilter = true;
        e.editSequence = [](VAEncSequenceParameterBufferAV1& s) { s.seq_fields.bits.enable_dual_filter = 1; };
        Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, what + "key " + e.error);
        const StdVideoAV1SequenceHeader& h = e.packet.parameterSets->av1.sequenceHeader;
        Check(!h.flags.enable_dual_filter && e.HasNote("coded without them"), what + "off, with a note");
        Check(h.flags.enable_order_hint && h.flags.enable_cdef && (h.max_frame_width_minus_1 == 351),
              what + "the rest is the client's");
        Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, what + "P " + e.error);
        Check(!e.packet.parameterSets->av1.sequenceHeader.flags.enable_dual_filter && !e.HasNote("coded without them"),
              what + "off in the frames after it, noted once");
    }
}

void TestChromiumPacking() {
    Encoder e;
    Frame key = Key(1);
    key.chromium = true;
    Check(e.Encode(key) == VA_STATUS_SUCCESS, "chromium: key " + e.error);
    const std::vector<enc::EncodeUnit>& prefix = e.packet.prefix;
    Check((prefix.size() == 2) && (prefix[0].bytes == std::vector<uint8_t>{0x12, 0x00}) &&
              (prefix[1].kind == enc::EncodeUnit::Kind::ParameterSets),
          "chromium: the temporal delimiter, then the implementation's sequence header");
    Frame p = Inter(2, 1, 0, 0x01, 1);
    p.chromium = true;
    p.before = {{0x12, 0x00}};
    Check(e.Encode(p) == VA_STATUS_SUCCESS, "chromium: P " + e.error);
    Check((e.packet.prefix.size() == 1) && (e.Name(1) == 1), "chromium: the header-only OBU_FRAME is the frame header");
}

void TestPaddedObuSize() {
    // An obu_size padded to eight bytes is leb128() as AV1 allows it (4.10.5): the frame header follows all
    // eight, not VA's four-byte field. Argon's conformance streams pad frame OBU sizes this way.
    Encoder e;
    Frame key = Key(1);
    key.obuSizeBytes = 8;
    Check(e.Encode(key) == VA_STATUS_SUCCESS, "padded obu_size: key " + e.error);
    Frame p = Inter(2, 1, 0, 0x01, 1);
    p.obuSizeBytes = 8;
    Check(e.Encode(p) == VA_STATUS_SUCCESS, "padded obu_size: P " + e.error);
    Check(e.Name(1) == 1, "padded obu_size: the frame header read after the whole field");
}

void TestReusedSurface() {
    Encoder e;
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "reuse: key " + e.error);
    const uint32_t keyKey = e.packet.setup;
    Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, "reuse: P1 " + e.error);
    Check(e.Encode(Inter(3, 2, 0, 0x02, 2)) == VA_STATUS_SUCCESS, "reuse: P2 " + e.error);
    // P3 reconstructs into surface 1, which held the key frame frames 2 to 7 keep.
    Check(e.Encode(Inter(1, 3, 1, 0x01, 3)) == VA_STATUS_SUCCESS, "reuse: P3 into the key frame's surface " + e.error);
    Check(e.HasNote("no longer names") && (e.packet.references[e.packet.av1.referenceFrames[7]].picture == keyKey),
          "reuse: the key frame stays in frames 2 to 7 under its key");
    // VA's surface 1 is P3 now, which frame 0 holds; frame 2 still holds the key frame.
    Frame p4 = Inter(4, 4, 0, 0x02, 1);
    Check(e.Encode(p4) == VA_STATUS_SUCCESS, "reuse: P4 from P3 by surface 1 " + e.error);
    Frame named = Inter(5, 5, 2, 0x01, 1);
    Check(e.Encode(named) == VA_STATUS_ERROR_INVALID_PARAMETER, "reuse: surface 1 no longer names the key frame");
}

void TestRefusals() {
    struct Case {
        const char* what;
        SeqParams seq;
        FrameParams frame;
    };
    std::vector<Case> cases;
    {
        Case c{"decoder model", {}, {}};
        c.seq.timing = true;
        c.seq.decoderModel = true;
        cases.push_back(c);
    }
    {
        Case c{"frame ids", {}, {}};
        c.seq.frameIds = true;
        cases.push_back(c);
    }
    {
        Case c{"reduced still picture header", {}, {}};
        c.seq.reducedStill = true;
        cases.push_back(c);
    }
    {
        Case c{"superres", {}, {}};
        c.seq.superres = true;
        c.frame.superres = true;
        cases.push_back(c);
    }
    {
        Case c{"intra block copy", {}, {}};
        c.seq.chooseScreenContent = true;
        c.frame.allowScreenContent = true;
        c.frame.intrabc = true;
        cases.push_back(c);
    }
    {
        Case c{"quantizer matrices", {}, {}};
        c.frame.qmatrix = true;
        cases.push_back(c);
    }
    {
        Case c{"lossless", {}, {}};
        c.frame.baseQ = 0;
        cases.push_back(c);
    }
    {
        Case c{"film grain", {}, {}};
        c.seq.filmGrain = true;
        c.frame.applyGrain = true;
        cases.push_back(c);
    }
    {
        // VUID-VkVideoEncodeAV1SessionParametersCreateInfoKHR-pStdSequenceHeader-10288: the sequence header
        // may not state film grain, even with no frame applying it.
        Case c{"film grain in the sequence header only", {}, {}};
        c.seq.filmGrain = true;
        cases.push_back(c);
    }
    {
        Case c{"timing with a zero tick", {}, {}};
        c.seq.timing = true;
        c.seq.numUnitsInDisplayTick = 0;
        cases.push_back(c);
    }
    {
        Case c{"timing with a zero time scale", {}, {}};
        c.seq.timing = true;
        c.seq.timeScale = 0;
        cases.push_back(c);
    }
    {
        Case c{"an extension header", {}, {}};
        c.frame.extension = true;
        cases.push_back(c);
    }
    for (const Case& c : cases) {
        Encoder e;
        e.seq = c.seq;
        Frame key = Key(1);
        key.f = c.frame;
        Check(e.Encode(key) == VA_STATUS_ERROR_INVALID_PARAMETER, std::string("refusal: ") + c.what);
    }
    // Inter-frame refusals, each followed by the frame that is accepted.
    Encoder e;
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "refusal: key " + e.error);
    Frame global = Inter(2, 1, 0, 0x01, 1);
    global.f.global = true;
    Check(e.Encode(global) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: global motion");
    Frame shortSignaling = Inter(2, 1, 0, 0x01, 1);
    shortSignaling.f.shortSignaling = true;
    Check(e.Encode(shortSignaling) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: short reference signaling");
    Frame mismatch = Inter(2, 1, 0, 0x01, 1);
    mismatch.vaOrderHint = 2;
    Check(e.Encode(mismatch) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: the header and VA disagree on order_hint");
    Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, "refusal: the refusals changed nothing " + e.error);
    Check((e.packet.referenceCount == 1) && (e.Name(1) == 1), "refusal: the state is the key frame's");
}

void TestUnpacked() {
    Encoder e(0);
    Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "unpacked: key " + e.error);
    Check(!e.packet.prefix.empty() && (e.packet.prefix[0].kind == enc::EncodeUnit::Kind::ParameterSets) &&
              (e.packet.parameterSets->av1.sequenceHeader.max_frame_width_minus_1 == 351) && e.HasNote("no packed frame header"),
          "unpacked: the sequence header and the frame header from VA");
    Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, "unpacked: P " + e.error);
    Check((e.Name(1) == 1) && (e.RefFrames()[0] == 1), "unpacked: LAST from VA's ref_frame_idx");
}

// What the translators' fuzz targets found, each refused now or bounded: VA's parameters are wider than
// the syntax they fill.
void TestFuzzFindings() {
    {
        // 65 tile columns: VA's width array has 63 entries, and the 64th and later were read past it.
        Encoder e(0);
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) { pic.tile_cols = 65; };
        Check((e.Encode(Key(1)) == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error == "more than 64 tile columns or rows"),
              "fuzz: 65 tile columns are refused " + e.error);
    }
    {
        // Two tile columns of a 352-wide frame (six 64x64 superblocks): the first three, the last what
        // remains, whatever VA's array holds for it.
        Encoder e(0);
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) {
            pic.tile_cols = 2;
            pic.width_in_sbs_minus_1[0] = 2;
            pic.width_in_sbs_minus_1[1] = 50;
        };
        Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "fuzz: two tile columns " + e.error);
        Check((e.packet.av1.widthInSbsMinus1 == std::vector<uint16_t>{2, 2}) &&
                  (e.packet.av1.miColStarts == std::vector<uint16_t>{0, 48, 88}),
              "fuzz: the last tile column is what remains of the frame");
    }
    {
        // A key frame with a primary reference frame: intra frames have none (PRIMARY_REF_NONE).
        Encoder e(0);
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) { pic.primary_ref_frame = 0; };
        Check((e.Encode(Key(1)) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "primary_ref_frame is not a value the frame header codes"),
              "fuzz: a key frame with a primary reference frame is refused " + e.error);
    }
    {
        // The same with segmentation on and ref_frame_idx[0] 255: the segment ids would be read from
        // reference frame 255 of 8.
        Encoder e(0);
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) {
            pic.primary_ref_frame = 0;
            pic.ref_frame_idx[0] = 255;
            pic.segments.seg_flags.bits.segmentation_enabled = 1;
        };
        Check((e.Encode(Key(1)) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "primary_ref_frame is not a value the frame header codes"),
              "fuzz: a segmented key frame with a primary reference frame is refused " + e.error);
    }
    {
        // An inter frame's primary_ref_frame of 8: the syntax codes 3 bits, 7 for none.
        Encoder e(0);
        Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "fuzz: key " + e.error);
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) { pic.primary_ref_frame = 8; };
        Check((e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "primary_ref_frame is not a value the frame header codes"),
              "fuzz: primary_ref_frame 8 is refused " + e.error);
        e.editPicture = nullptr;
        Check(e.Encode(Inter(2, 1, 0, 0x01, 1)) == VA_STATUS_SUCCESS, "fuzz: the refusal changed nothing " + e.error);
    }
    {
        // VA's order_hint_bits_minus_1 of 9: the frame header parser read and shifted by 10 bits and more.
        Encoder e(0);
        e.editSequence = [](VAEncSequenceParameterBufferAV1& seq) { seq.order_hint_bits_minus_1 = 9; };
        Check((e.Encode(Key(1)) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "sequence parameters: order_hint_bits_minus_1 above 7"),
              "fuzz: order_hint_bits_minus_1 9 is refused " + e.error);
    }
    {
        // CDEF damping of 7 (cdef_damping_minus_3 4), past 3 to 6.
        Encoder e(0);
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) { pic.cdef_damping_minus_3 = 4; };
        Check((e.Encode(Key(1)) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error.find("cdef_damping_minus_3 4") != std::string::npos),
              "fuzz: cdef_damping_minus_3 4 is refused " + e.error);
    }
}

void TestRate() {
    Encoder cqp;
    Check(cqp.Encode(Key(1)) == VA_STATUS_SUCCESS, "rate: CQP key " + cqp.error);
    Check((cqp.packet.av1.constantQIndex == 40) && (cqp.packet.rateControl.control & VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR),
          "rate: CQP keeps base_q_idx, the first frame resets");
    Encoder cbr;
    cbr.config.rateControl = VA_RC_CBR;
    cbr.translator = std::make_unique<VkVaAV1EncodeTranslator>(cbr.config);
    Check(cbr.Encode(Key(1)) == VA_STATUS_SUCCESS, "rate: CBR key " + cbr.error);
    Check((cbr.packet.rateControl.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) &&
              (cbr.packet.rateControl.averageBitrate == 2000000) && (cbr.packet.av1.constantQIndex == 0),
          "rate: CBR from the sequence's bitrate, no constant quantizer");
}

// The translator's paths the capture tests do not take: VA's frame parameters with tiles, a loop
// filter delta update and loop restoration, unidirectional compound prediction, a frame without a
// search control, frame headers after the coded frame, the refusals of packed units, of what a client
// that packs nothing sends, and of a packed frame header VA's parameters contradict, and buffers
// missing or short.
void TestTranslatorEdges() {
    const VAStatus refused = VA_STATUS_ERROR_INVALID_PARAMETER;
    {
        Encoder e(VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_MISC);
        e.seq.restoration = true;
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) {
            pic.loop_filter_flags.bits.mode_ref_delta_enabled = 1;
            pic.loop_filter_flags.bits.mode_ref_delta_update = 1;
            pic.loop_restoration_flags.bits.yframe_restoration_type = 1;
            pic.loop_restoration_flags.bits.cbframe_restoration_type = 2;
            pic.loop_restoration_flags.bits.lr_unit_shift = 1;
            pic.loop_restoration_flags.bits.lr_uv_shift = 1;
        };
        Frame key = Key(1);
        key.f.uniformTiles = false;
        key.f.tileWidthsSb = {3, 3};
        Check(e.Encode(key) == VA_STATUS_SUCCESS, "edges: VA's frame with tiles, a delta update and restoration " + e.error);
        const enc::EncodePictureAV1& av1 = e.packet.av1;
        Check((av1.tileInfo.TileCols == 2) && (av1.tileInfo.tile_size_bytes_minus_1 == 3) &&
                  (av1.loopFilter.update_ref_delta == 0xff) && (av1.loopFilter.update_mode_delta == 0x3) &&
                  (av1.loopRestoration.LoopRestorationSize[0] == 128) && (av1.loopRestoration.LoopRestorationSize[1] == 64),
              "edges: two tiles of four-byte sizes, every delta updated, 128 and 64 restoration units");
    }
    {
        Encoder e;
        Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "edges: compound key " + e.error);
        Frame compound = Inter(2, 1, 0, 0x02, 1);
        compound.f.referenceSelect = true;
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) {
            pic.ref_frame_ctrl_l0.fields.search_idx1 = STD_VIDEO_AV1_REFERENCE_NAME_LAST2_FRAME;
        };
        Check((e.Encode(compound) == VA_STATUS_SUCCESS) &&
                  (e.packet.av1.predictionMode == VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_UNIDIRECTIONAL_COMPOUND_KHR),
              "edges: two forward names with reference_select: unidirectional compound " + e.error);
        e.editPicture = nullptr;
        Frame all = Inter(3, 2, 1, 0x04, 2);
        all.l0 = 0;
        Check((e.Encode(all) == VA_STATUS_SUCCESS) && e.HasNote("no reference search control: every name is searched") &&
                  (e.Name(STD_VIDEO_AV1_REFERENCE_NAME_LAST_FRAME) == 2) &&
                  (e.Name(STD_VIDEO_AV1_REFERENCE_NAME_ALTREF_FRAME) == 2),
              "edges: no search control " + e.error);
    }
    {
        // Frame headers after the coded frame: one that shows a reference frame, one that codes a
        // frame, one cut short.
        Encoder e;
        Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "edges: later headers key " + e.error);
        FrameParams show;
        show.showExisting = true;
        show.showIndex = 1;
        Frame shown = Inter(2, 1, 0, 0x02, 1);
        shown.f.showFrame = false;
        shown.f.showable = true;
        shown.after = {FrameHeaderObu(e.seq, show)};
        Check(e.Encode(shown) == VA_STATUS_SUCCESS, "edges: a hidden frame shown by a later header " + e.error);
        Frame twice = Inter(3, 2, 1, 0x04, 2);
        twice.after = {FrameHeaderObu(e.seq, Inter(4, 3, 1, 0x08, 2).f)};
        Check((e.Encode(twice) == refused) && (e.error == "two coded frames in one picture"), "edges: two coded frames");
        twice.after = {{static_cast<uint8_t>((kVkVaAV1ObuFrameHeader << 3) | 0x2), 0x00}};
        Check((e.Encode(twice) == refused) && (e.error == "frame header: cut short"), "edges: a later frame header cut short");
        Frame tileGroup = Inter(3, 2, 1, 0x04, 2);
        tileGroup.after = {{static_cast<uint8_t>((kVkVaAV1ObuTileGroup << 3) | 0x2), 0x01, 0x00}};
        Check((e.Encode(tileGroup) == refused) && (e.error == "a packed tile group: the implementation writes the tile data"),
              "edges: a packed tile group");
        Frame cut = Inter(3, 2, 1, 0x04, 2);
        cut.before = {{static_cast<uint8_t>((kVkVaAV1ObuMetadata << 3) | 0x6)}};
        Check((e.Encode(cut) == refused) && (e.error == "packed header: an OBU ends inside its extension header"),
              "edges: an OBU cut short in its extension header");
        Encoder noSequence(VA_ENC_PACKED_HEADER_PICTURE | VA_ENC_PACKED_HEADER_MISC);
        Check((noSequence.Encode(Key(1)) == refused) && (noSequence.error == "a frame header before any sequence header"),
              "edges: a frame header before any sequence header");
    }
    {
        // A packed frame header that VA's parameters contradict.
        Encoder e;
        Check(e.Encode(Key(1)) == VA_STATUS_SUCCESS, "edges: contradictions key " + e.error);
        const std::pair<std::function<void(VAEncPictureParameterBufferAV1&)>, const char*> edits[] = {
            {[](VAEncPictureParameterBufferAV1& pic) { pic.refresh_frame_flags = 0x80; },
             "the frame header and the picture parameters disagree on refresh_frame_flags"},
            {[](VAEncPictureParameterBufferAV1& pic) { pic.ref_frame_idx[2] = 5; },
             "the frame header and the picture parameters disagree on ref_frame_idx"},
            {[](VAEncPictureParameterBufferAV1& pic) { pic.frame_width_minus_1 = 175; },
             "the frame header and the picture parameters disagree on the frame size"},
        };
        for (const auto& [edit, reason] : edits) {
            e.editPicture = edit;
            Check((e.Encode(Inter(2, 1, 0, 0x02, 1)) == refused) && (e.error == reason), std::string("edges: ") + reason);
        }
        e.editPicture = [](VAEncPictureParameterBufferAV1& pic) { pic.base_qindex = 99; };
        Check((e.Encode(Inter(2, 1, 0, 0x02, 1)) == VA_STATUS_SUCCESS) &&
                  e.HasNote("base_q_idx of the frame header and base_qindex of the picture parameters differ"),
              "edges: VA's base_qindex differs " + e.error);
    }
    {
        // A client that packs nothing.
        Encoder none(0);
        none.withSequence = false;
        Check((none.Encode(Key(1)) == refused) &&
                  (none.error == "a key frame without sequence parameters, and no packed sequence header"),
              "edges: an unpacked key frame without sequence parameters");
        Encoder first(0);
        Check((first.Encode(Inter(2, 1, 0, 0x02, 1)) == refused) && (first.error == "no sequence header"),
              "edges: an unpacked inter frame before any key frame");
        Encoder mono(0);
        mono.editSequence = [](VAEncSequenceParameterBufferAV1& seq) { seq.seq_fields.value |= 1u << 19; };
        Check((mono.Encode(Key(1)) == refused) && (mono.error == "only 4:2:0 is encoded"), "edges: mono_chrome from VA");
        Encoder deep(0);
        deep.editSequence = [](VAEncSequenceParameterBufferAV1& seq) { seq.seq_fields.bits.bit_depth_minus8 = 2; };
        Check((deep.Encode(Key(1)) == refused) && (deep.error == "the sequence's bit depth is not the configuration's"),
              "edges: a 10-bit sequence in an 8-bit context");
        Encoder qm(0);
        qm.editPicture = [](VAEncPictureParameterBufferAV1& pic) { pic.qmatrix_flags.bits.using_qmatrix = 1; };
        Check((qm.Encode(Key(1)) == refused) && (qm.error == "quantizer matrices are not encoded"), "edges: quantizer matrices");
        Encoder superres(0);
        superres.editPicture = [](VAEncPictureParameterBufferAV1& pic) { pic.picture_flags.bits.use_superres = 1; };
        Check((superres.Encode(Key(1)) == refused) && (superres.error == "superres and intra block copy are not encoded"),
              "edges: superres");
        Encoder empty(0);
        Check(empty.Encode(Key(1)) == VA_STATUS_SUCCESS, "edges: unpacked key " + empty.error);
        Frame nine = Inter(2, 1, 0, 0x02, 1);
        nine.f.refFrameIdx[3] = 9;
        Check((empty.Encode(nine) == refused) && (empty.error == "a reference name selects an empty reference frame"),
              "edges: ref_frame_idx 9");
        Encoder cbr;
        cbr.config.rateControl = VA_RC_CBR;
        cbr.translator = std::make_unique<VkVaAV1EncodeTranslator>(cbr.config);
        cbr.editSequence = [](VAEncSequenceParameterBufferAV1& seq) { seq.bits_per_second = 0; };
        Check((cbr.Encode(Key(1)) == refused) && (cbr.error == "rate control without a bitrate"), "edges: CBR without a bitrate");
        // A rate control misc buffer gives the bitrate; a segment map is noted and ignored.
        cbr.extra = [](Picture& p) {
            VAEncMiscParameterRateControl rc = {};
            rc.bits_per_second = 3000000;
            rc.target_percentage = 100;
            p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
            const uint8_t map[64] = {};
            p.Add(VAEncMacroblockMapBufferType, map);
        };
        Check((cbr.Encode(Key(1)) == VA_STATUS_SUCCESS) && (cbr.packet.rateControl.averageBitrate == 3000000) &&
                  cbr.HasNote("a segment map, and the frame updates no segment map: the map is not used"),
              "edges: CBR from a misc buffer, with a segment map " + cbr.error);
    }
    {
        // A frame with segmentation: noted, the context codes it without.
        Encoder e;
        Frame segmented = Key(1);
        segmented.f.segmentation = true;
        Check((e.Encode(segmented) == VA_STATUS_SUCCESS) && e.HasNote("segmentation: Vulkan's AV1 encode codes none"),
              "edges: segmentation " + e.error);
        // A destroyed surface: VA can no longer name the frame in it.
        e.translator->Forget(1);
        Check((e.Encode(Inter(2, 1, 0, 0x02, 1)) == refused) &&
                  (e.error == "reference_frames[0] is not the frame that reference frame holds"),
              "edges: reference_frames names a forgotten surface");
        Frame unnamed = Inter(2, 1, 0, 0x02, 1);
        unnamed.vaRefs.clear();
        Check(e.Encode(unnamed) == VA_STATUS_SUCCESS, "edges: the forgotten frame, unnamed " + e.error);
    }
    {
        Encoder e;
        const uint8_t four[4] = {};
        const char* reasons[] = {"sequence parameters: the buffer is too short", "picture parameters: the buffer is too short"};
        const uint32_t types[] = {VAEncSequenceParameterBufferType, VAEncPictureParameterBufferType};
        for (uint32_t i = 0; i < 2; i++) {
            VkVaEncodeInput input;
            input.buffers.push_back({types[i], sizeof(four), 1, four});
            Check((e.translator->Translate(input, &e.packet, &e.error) == refused) && (e.error == reasons[i]),
                  std::string("edges: ") + reasons[i]);
        }
        VkVaEncodeInput nothing;
        Check((e.translator->Translate(nothing, &e.packet, &e.error) == refused) && (e.error == "no picture parameters"),
              "edges: no picture parameters");
    }
}

// The packed units of one parameter and data buffer pair.
bool CollectUnits(VkVaUnitSyntax syntax, const std::vector<uint8_t>& bytes, uint32_t bitLength, bool emulation,
                  std::vector<VkVaPackedUnit>* units, std::string* error) {
    VAEncPackedHeaderParameterBuffer parameters = {};
    parameters.type = VAEncPackedHeaderRawData;
    parameters.bit_length = bitLength;
    parameters.has_emulation_bytes = emulation ? 1 : 0;
    VkVaEncodeInput input;
    input.buffers.push_back(
        {VAEncPackedHeaderParameterBufferType, sizeof(parameters), 1, reinterpret_cast<const uint8_t*>(&parameters)});
    input.buffers.push_back({VAEncPackedHeaderDataBufferType, 1, static_cast<uint32_t>(bytes.size()), bytes.data()});
    return VkVaCollectPackedUnits(input, syntax, units, error);
}

// The OBU splitter and the AV1 parsers on what a client should not send.
void TestObuEdges() {
    std::vector<VkVaPackedUnit> units;
    std::string error;
    const uint8_t sequence = static_cast<uint8_t>((kVkVaAV1ObuSequenceHeader << 3) | 0x2);
    Check(!CollectUnits(VkVaUnitSyntax::AV1, {sequence, 0x00}, 24, false, &units, &error) &&
              (error == "packed header: bit_length is past the end of its data buffer"),
          "OBU edges: bit_length past the data");
    Check(!CollectUnits(VkVaUnitSyntax::AV1, {static_cast<uint8_t>(sequence | 0x4)}, 0, false, &units, &error) &&
              (error == "packed header: an OBU ends inside its extension header"),
          "OBU edges: an extension header cut short");
    Check(!CollectUnits(VkVaUnitSyntax::AV1, {sequence, 0x05, 0x00}, 0, false, &units, &error) &&
              (error == "packed header: an OBU size past the end of its buffer"),
          "OBU edges: obu_size past the buffer");
    Check(!CollectUnits(VkVaUnitSyntax::AV1, {sequence, 0x80, 0x80}, 0, false, &units, &error) &&
              (error == "packed header: an OBU size past the end of its buffer"),
          "OBU edges: obu_size cut short");

    size_t offset = 0;
    uint64_t value = 0;
    const uint8_t sixteen[] = {0x10};
    Check(VkVaReadObuSize(sixteen, sizeof(sixteen), kVkVaAV1ObuSequenceHeader, &offset, &value) && (offset == 1) && (value == 16),
          "OBU edges: a complete leb128() is the size, whatever follows it");
    const uint8_t open[] = {0x80, 0x80};
    offset = 0;
    Check(!VkVaReadObuSize(open, sizeof(open), kVkVaAV1ObuSequenceHeader, &offset, &value) && (offset == 0),
          "OBU edges: a leb128() cut short");
    // Four continuing bytes before a frame header: VA's field, but with a size past the data.
    const uint8_t field[] = {0xff, 0xff, 0xff, 0xff};
    offset = 0;
    Check(!VkVaReadObuSize(field, sizeof(field), kVkVaAV1ObuFrameHeader, &offset, &value) && (offset == 0),
          "OBU edges: VA's four-byte field with a size past the data");

    // Each OBU's payload offset: past its header, extension and obu_size, whichever it has.
    const std::vector<uint8_t> two = {static_cast<uint8_t>(sequence | 0x4), 0x20, 0x01, 0xaa,
                                      static_cast<uint8_t>(kVkVaAV1ObuTemporalDelimiter << 3)};
    Check(CollectUnits(VkVaUnitSyntax::AV1, two, 0, false, &units, &error) && (units.size() == 2) &&
              (units[0].payloadOffset == 3) && (units[0].bytes.size() == 4) && (units[0].temporalId == 1) &&
              (units[1].payloadOffset == 1) && (units[1].bytes.size() == 1),
          "OBU edges: the payload past an extension and obu_size, and that of a unit without obu_size");
    const std::vector<uint8_t> chromium = {static_cast<uint8_t>((kVkVaAV1ObuFrame << 3) | 0x2), 0x81, 0x80, 0x80, 0x80, 0xbb};
    Check(CollectUnits(VkVaUnitSyntax::AV1, chromium, 0, false, &units, &error) && (units.size() == 1) &&
              (units[0].payloadOffset == 5) && (units[0].bytes.size() == 6),
          "OBU edges: the payload past VA's four-byte obu_size");

    VkVaAV1SequenceHeader noHints;
    Check(VkVaAV1RelativeDistance(noHints, 5, 2) == 0, "OBU edges: without order hints every distance is 0");

    // SequenceHeader's OBU: its header, a one-byte obu_size, the payload.
    const std::vector<uint8_t> obu = SequenceHeader(SeqParams());
    VkVaAV1SequenceHeader parsed;
    Check(!VkVaParseAV1SequenceHeader(obu.data() + 2, 1, &parsed, &error) &&
              (error == "sequence header: cut short, or a value out of range"),
          "OBU edges: a sequence header cut short");
    std::vector<uint8_t> reserved(obu.begin() + 2, obu.end());
    reserved[0] |= 0x60;  // seq_profile 3
    Check(!VkVaParseAV1SequenceHeader(reserved.data(), reserved.size(), &parsed, &error) &&
              (error == "sequence header: a reserved seq_profile"),
          "OBU edges: seq_profile 3");
    Check(VkVaParseAV1SequenceHeader(obu.data() + 2, obu.size() - 2, &parsed, &error), "OBU edges: the sequence header " + error);
    VkVaAV1RefFrame refs[STD_VIDEO_AV1_NUM_REF_FRAMES];
    VkVaAV1FrameHeader frame;
    Check(!VkVaParseAV1FrameHeader(obu.data(), 0, parsed, refs, &frame, &error) && (error == "frame header: cut short"),
          "OBU edges: an empty frame header");
}

}  // namespace

int main() {
    TestRefreshAndNames();
    TestShowExistingKey();
    TestErrorResilience();
    TestSizes();
    TestTiles();
    TestDualFilter();
    TestChromiumPacking();
    TestPaddedObuSize();
    TestReusedSurface();
    TestRefusals();
    TestUnpacked();
    TestFuzzFindings();
    TestRate();
    TestObuEdges();
    TestTranslatorEdges();
    TestMaps();
    TestSegmentation();
    if (g_failures) {
        fprintf(stderr, "vkva-encode-av1-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-encode-av1-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
