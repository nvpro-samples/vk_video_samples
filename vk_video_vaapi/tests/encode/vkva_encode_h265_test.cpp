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
 * vkva-encode-h265-test: the H.265 encode translator on VA parameters and packed headers the test
 * writes, device-free. It covers what FFmpeg's encodes do not send: reference picture sets with
 * pictures kept for later, a kept picture the DPB does not hold, SPS sets selected by index and sets
 * coded by inter prediction (in the SPS and in a slice header), list modification and lists longer
 * than the set, a CRA picture with RASL pictures and after an end of sequence, the order-count lsb
 * wrap, a reused reconstructed surface, a client without packed headers, the output units, the chroma
 * formats and bit depths of each profile, the range extensions profile flags of coded parameter sets,
 * and the refusals, each of which leaves the translator as it was. The parsers' edge cases run on
 * RBSPs the test writes: every VPS, SPS, VUI, PPS and slice header syntax element they read, each
 * refusal, and each unit cut short.
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_hevc.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "VkVaEncodeBits.h"
#include "VkVaEncodeValidate.h"
#include "VkVaH265Encode.h"
#include "VkVaVideoFormat.h"
#include "vkvideo_encoder/VkVideoEncodeRangeExtensions.h"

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

uint32_t CeilLog2(uint32_t value) {
    uint32_t bits = 0;
    while ((1u << bits) < value) {
        bits++;
    }
    return bits;
}

// ---- A small H.265 header writer ----

// A short-term reference picture set: explicit (s0 and s1 as order-count deltas, closest first, with
// their used flags) or predicted from an earlier set.
struct RpsParams {
    std::vector<std::pair<int32_t, bool>> s0;
    std::vector<std::pair<int32_t, bool>> s1;
    bool inter = false;
    uint32_t deltaIdxMinus1 = 0;  // a slice header's set only
    int32_t deltaRps = 0;
    std::vector<bool> used;      // used_by_curr_pic_flag[j], j = 0 .. NumDeltaPocs[RefRpsIdx]
    std::vector<bool> useDelta;  // use_delta_flag[j], read where used is 0
};

struct SpsParams {
    uint32_t profile = 1;
    uint32_t rangeFlags = 0;  // general_max_12bit_constraint_flag to general_lower_bit_rate_constraint_flag
    uint32_t levelIdc = 93;
    uint32_t subLayers = 0;
    uint32_t chromaFormat = 1;
    bool separatePlanes = false;
    uint32_t lumaMinus8 = 0;
    uint32_t chromaMinus8 = 0;
    uint32_t width = 352;
    uint32_t height = 288;
    uint32_t cropLeft = 0;  // conf_win_left_offset, conf_win_right_offset, conf_win_top_offset and conf_win_bottom_offset
    uint32_t cropRight = 0;
    uint32_t cropTop = 0;
    uint32_t cropBottom = 0;
    uint32_t log2MaxPocLsb = 8;
    uint32_t dpbMinus1 = 4;
    uint32_t reorder = 2;
    bool scaling = false;
    bool sao = true;
    bool pcm = false;
    std::vector<RpsParams> sets;
    bool longTermPresent = false;
    bool tmvp = false;
};

struct PpsParams {
    bool dependentSlices = false;
    bool cabacInitPresent = false;
    uint32_t refIdxDefault[2] = {};
    int32_t initQp = 26;
    bool weighted = false;
    bool tiles = false;
    bool wpp = false;
    bool listsModification = false;
};

struct SliceParams {
    uint32_t nalType = kVkVaH265NalTrailR;
    uint32_t sliceType = 1;  // 0 B, 1 P, 2 I
    uint32_t pocLsb = 0;
    bool spsRps = false;
    uint32_t rpsIdx = 0;
    RpsParams rps;
    bool override = false;
    uint32_t refIdx[2] = {};
    bool mod[2] = {};
    std::vector<uint32_t> entries[2];
    int32_t qpDelta = 0;
    bool first = true;
    uint32_t address = 0;
    bool dependent = false;
    uint32_t longTermPics = 0;
};

std::vector<uint8_t> Nal(uint32_t type, const VkVaBitWriter& rbsp) {
    std::vector<uint8_t> nal = {0, 0, 0, 1, static_cast<uint8_t>(type << 1), 1};
    const std::vector<uint8_t> escaped = VkVaEscapeRbsp(rbsp.Bytes().data(), rbsp.Bytes().size());
    nal.insert(nal.end(), escaped.begin(), escaped.end());
    return nal;
}

void WritePtl(VkVaBitWriter& w, const SpsParams& p) {
    w.Write(2, 0);  // general_profile_space
    w.Bit(0);       // general_tier_flag
    w.Write(5, p.profile);
    w.Write(32, 1u << (31 - p.profile));
    w.Bit(1);  // progressive
    w.Bit(0);  // interlaced
    w.Bit(0);  // non-packed
    w.Bit(1);  // frame only
    // The constraint flags: the nine of the range extensions, 34 bits and general_inbld_flag.
    w.Write(9, p.rangeFlags);
    w.Write(32, 0);
    w.Write(3, 0);
    w.Write(8, p.levelIdc);
    for (uint32_t i = 0; i < p.subLayers; i++) {
        w.Bit(0);
        w.Bit(0);
    }
    if (p.subLayers > 0) {
        for (uint32_t i = p.subLayers; i < 8; i++) {
            w.Write(2, 0);
        }
    }
}

std::vector<uint8_t> WriteVps(const SpsParams& p) {
    VkVaBitWriter w;
    w.Write(4, 0);
    w.Bit(1);
    w.Bit(1);
    w.Write(6, 0);
    w.Write(3, p.subLayers);
    w.Bit(1);
    w.Write(16, 0xffff);
    WritePtl(w, p);
    w.Bit(1);  // vps_sub_layer_ordering_info_present_flag
    for (uint32_t i = 0; i <= p.subLayers; i++) {
        w.Ue(p.dpbMinus1);
        w.Ue(p.reorder);
        w.Ue(0);
    }
    w.Write(6, 0);  // vps_max_layer_id
    w.Ue(0);        // vps_num_layer_sets_minus1
    w.Bit(0);       // vps_timing_info_present_flag
    w.Bit(0);       // vps_extension_flag
    w.TrailingBits();
    return Nal(kVkVaH265NalVps, w);
}

void WriteRps(VkVaBitWriter& w, uint32_t idx, uint32_t numSets, const RpsParams& r) {
    if (idx != 0) {
        w.Bit(r.inter ? 1 : 0);
    }
    if (r.inter) {
        if (idx == numSets) {
            w.Ue(r.deltaIdxMinus1);
        }
        w.Bit(r.deltaRps < 0 ? 1 : 0);
        w.Ue(static_cast<uint32_t>(((r.deltaRps < 0) ? -r.deltaRps : r.deltaRps) - 1));
        for (size_t j = 0; j < r.used.size(); j++) {
            w.Bit(r.used[j] ? 1 : 0);
            if (!r.used[j]) {
                w.Bit(r.useDelta[j] ? 1 : 0);
            }
        }
        return;
    }
    w.Ue(static_cast<uint32_t>(r.s0.size()));
    w.Ue(static_cast<uint32_t>(r.s1.size()));
    int32_t previous = 0;
    for (const auto& [delta, used] : r.s0) {
        w.Ue(static_cast<uint32_t>(previous - delta - 1));
        w.Bit(used ? 1 : 0);
        previous = delta;
    }
    previous = 0;
    for (const auto& [delta, used] : r.s1) {
        w.Ue(static_cast<uint32_t>(delta - previous - 1));
        w.Bit(used ? 1 : 0);
        previous = delta;
    }
}

std::vector<uint8_t> WriteSps(const SpsParams& p) {
    VkVaBitWriter w;
    w.Write(4, 0);
    w.Write(3, p.subLayers);
    w.Bit(1);
    WritePtl(w, p);
    w.Ue(0);  // sps_seq_parameter_set_id
    w.Ue(p.chromaFormat);
    if (p.chromaFormat == 3) {
        w.Bit(p.separatePlanes ? 1 : 0);
    }
    w.Ue(p.width);
    w.Ue(p.height);
    const bool cropped = (p.cropLeft | p.cropRight | p.cropTop | p.cropBottom) != 0;
    w.Bit(cropped ? 1 : 0);  // conformance_window_flag
    if (cropped) {
        w.Ue(p.cropLeft);
        w.Ue(p.cropRight);
        w.Ue(p.cropTop);
        w.Ue(p.cropBottom);
    }
    w.Ue(p.lumaMinus8);
    w.Ue(p.chromaMinus8);
    w.Ue(p.log2MaxPocLsb - 4);
    w.Bit(1);  // sps_sub_layer_ordering_info_present_flag
    for (uint32_t i = 0; i <= p.subLayers; i++) {
        w.Ue(p.dpbMinus1);
        w.Ue(p.reorder);
        w.Ue(0);
    }
    w.Ue(0);  // log2_min_luma_coding_block_size_minus3: 8
    w.Ue(2);  // CTB 32
    w.Ue(0);  // transform 4
    w.Ue(3);  // to 32
    w.Ue(3);
    w.Ue(3);
    w.Bit(p.scaling ? 1 : 0);
    if (p.scaling) {
        w.Bit(0);  // sps_scaling_list_data_present_flag
    }
    w.Bit(1);  // amp_enabled_flag
    w.Bit(p.sao ? 1 : 0);
    w.Bit(p.pcm ? 1 : 0);
    if (p.pcm) {
        w.Write(4, 7);
        w.Write(4, 7);
        w.Ue(0);
        w.Ue(0);
        w.Bit(0);
    }
    w.Ue(static_cast<uint32_t>(p.sets.size()));
    for (size_t i = 0; i < p.sets.size(); i++) {
        WriteRps(w, static_cast<uint32_t>(i), static_cast<uint32_t>(p.sets.size()), p.sets[i]);
    }
    w.Bit(p.longTermPresent ? 1 : 0);
    if (p.longTermPresent) {
        w.Ue(0);  // num_long_term_ref_pics_sps
    }
    w.Bit(p.tmvp ? 1 : 0);
    w.Bit(0);  // strong_intra_smoothing_enabled_flag
    w.Bit(0);  // vui_parameters_present_flag
    w.Bit(0);  // sps_extension_present_flag
    w.TrailingBits();
    return Nal(kVkVaH265NalSps, w);
}

std::vector<uint8_t> WritePps(const PpsParams& p) {
    VkVaBitWriter w;
    w.Ue(0);
    w.Ue(0);
    w.Bit(p.dependentSlices ? 1 : 0);
    w.Bit(0);  // output_flag_present_flag
    w.Write(3, 0);
    w.Bit(0);  // sign_data_hiding_enabled_flag
    w.Bit(p.cabacInitPresent ? 1 : 0);
    w.Ue(p.refIdxDefault[0]);
    w.Ue(p.refIdxDefault[1]);
    w.Se(p.initQp - 26);
    w.Bit(0);  // constrained_intra_pred_flag
    w.Bit(0);  // transform_skip_enabled_flag
    w.Bit(0);  // cu_qp_delta_enabled_flag
    w.Se(0);
    w.Se(0);
    w.Bit(0);  // pps_slice_chroma_qp_offsets_present_flag
    w.Bit(p.weighted ? 1 : 0);
    w.Bit(0);  // weighted_bipred_flag
    w.Bit(0);  // transquant_bypass_enabled_flag
    w.Bit(p.tiles ? 1 : 0);
    w.Bit(p.wpp ? 1 : 0);
    if (p.tiles) {
        w.Ue(1);
        w.Ue(0);
        w.Bit(1);
        w.Bit(1);
    }
    w.Bit(0);  // pps_loop_filter_across_slices_enabled_flag
    w.Bit(0);  // deblocking_filter_control_present_flag
    w.Bit(0);  // pps_scaling_list_data_present_flag
    w.Bit(p.listsModification ? 1 : 0);
    w.Ue(0);   // log2_parallel_merge_level_minus2
    w.Bit(0);  // slice_segment_header_extension_present_flag
    w.Bit(0);  // pps_extension_present_flag
    w.TrailingBits();
    return Nal(kVkVaH265NalPps, w);
}

// The packed slice segment header with byte_alignment(); *bits is its bit length with the start code.
std::vector<uint8_t> WriteSlice(const SpsParams& sps, const PpsParams& pps, const SliceParams& s, uint32_t numPicTotalCurr,
                                uint32_t* bits) {
    VkVaBitWriter w;
    w.Bit(s.first ? 1 : 0);
    if ((s.nalType >= kVkVaH265NalBlaWLp) && (s.nalType <= 23)) {
        w.Bit(0);
    }
    w.Ue(0);
    if (!s.first) {
        if (pps.dependentSlices) {
            w.Bit(s.dependent ? 1 : 0);
        }
        w.Write(CeilLog2(((sps.width + 31) / 32) * ((sps.height + 31) / 32)), s.address);
    }
    w.Ue(s.sliceType);
    if (!VkVaH265IsIdr(s.nalType)) {
        w.Write(sps.log2MaxPocLsb, s.pocLsb);
        w.Bit(s.spsRps ? 1 : 0);
        if (!s.spsRps) {
            WriteRps(w, static_cast<uint32_t>(sps.sets.size()), static_cast<uint32_t>(sps.sets.size()), s.rps);
        } else if (sps.sets.size() > 1) {
            w.Write(CeilLog2(static_cast<uint32_t>(sps.sets.size())), s.rpsIdx);
        }
        if (sps.longTermPresent) {
            w.Ue(s.longTermPics);
        }
        if (sps.tmvp) {
            w.Bit(0);
        }
    }
    if (sps.sao) {
        w.Bit(1);
        w.Bit(1);
    }
    if (s.sliceType != 2) {
        w.Bit(s.override ? 1 : 0);
        if (s.override) {
            w.Ue(s.refIdx[0]);
            if (s.sliceType == 0) {
                w.Ue(s.refIdx[1]);
            }
        }
        if (pps.listsModification && (numPicTotalCurr > 1)) {
            for (uint32_t x = 0; x < ((s.sliceType == 0) ? 2u : 1u); x++) {
                w.Bit(s.mod[x] ? 1 : 0);
                for (uint32_t e : s.entries[x]) {
                    w.Write(CeilLog2(numPicTotalCurr), e);
                }
            }
        }
        if (s.sliceType == 0) {
            w.Bit(0);  // mvd_l1_zero_flag
        }
        if (pps.cabacInitPresent) {
            w.Bit(0);
        }
        w.Ue(0);  // five_minus_max_num_merge_cand
    }
    w.Se(s.qpDelta);
    w.Bit(1);  // byte_alignment()
    while (w.BitCount() & 7) {
        w.Bit(0);
    }
    *bits = static_cast<uint32_t>(w.BitCount()) + 16 + 32;
    return Nal(s.nalType, w);
}

// ---- One picture's VA buffers ----

struct Picture {
    std::vector<std::vector<uint8_t>> storage;
    VkVaEncodeInput input;

    template <typename T>
    void Add(uint32_t type, const T& value, uint32_t count = 1) {
        std::vector<uint8_t> bytes(sizeof(T) * count);
        memcpy(bytes.data(), &value, sizeof(T) * count);
        storage.push_back(std::move(bytes));
        VkVaEncodeBuffer buffer;
        buffer.type = type;
        buffer.elementSize = sizeof(T);
        buffer.numElements = count;
        input.buffers.push_back(buffer);
    }
    void AddPacked(uint32_t vaType, const std::vector<uint8_t>& data, uint32_t bits) {
        VAEncPackedHeaderParameterBuffer parameters = {};
        parameters.type = vaType;
        parameters.bit_length = bits ? bits : static_cast<uint32_t>(data.size() * 8);
        parameters.has_emulation_bytes = 1;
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

VAPictureHEVC Va(VASurfaceID surface, int32_t poc) {
    VAPictureHEVC picture = {};
    picture.picture_id = surface;
    picture.pic_order_cnt = poc;
    return picture;
}

VAPictureHEVC Invalid() {
    VAPictureHEVC picture = {};
    picture.picture_id = VA_INVALID_SURFACE;
    picture.flags = VA_PICTURE_HEVC_INVALID;
    return picture;
}

uint32_t NumUsed(const RpsParams& r) {
    uint32_t used = 0;
    for (const auto& e : r.s0) {
        used += e.second ? 1 : 0;
    }
    for (const auto& e : r.s1) {
        used += e.second ? 1 : 0;
    }
    return used;
}

struct Encoder {
    SpsParams sps;
    PpsParams pps;
    VkVaEncodeConfig config;
    std::unique_ptr<VkVaH265EncodeTranslator> translator;
    enc::EncodePacket packet;
    std::string error;
    // The surface each picture key was reconstructed into, for naming references by surface.
    std::map<uint32_t, VASurfaceID> reconOf;
    // What Encode leaves out, changes or adds: an IRAP picture's sequence parameters, packed VPS and
    // PPS, VA's parameters, and raw packed units before and after the slice segments.
    bool withSequence = true;
    bool packVps = true;
    bool packPps = true;
    std::function<void(VAEncSequenceParameterBufferHEVC&)> editSequence;
    std::function<void(VAEncPictureParameterBufferHEVC&)> editPicture;
    std::function<void(VAEncSliceParameterBufferHEVC&)> editSlice;
    std::vector<std::vector<uint8_t>> rawUnits;
    std::vector<std::vector<uint8_t>> rawUnitsAfter;
    // Further buffers, after the slice segments.
    std::function<void(Picture&)> extra;

    explicit Encoder(uint32_t packed = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE | VA_ENC_PACKED_HEADER_MISC) {
        config.profile = VAProfileHEVCMain;
        config.packedHeaders = packed;
        config.qualityLevels = 7;
        config.width = 352;
        config.height = 288;
        translator = std::make_unique<VkVaH265EncodeTranslator>(config);
    }
    void Configure(VAProfile profile, uint32_t rtFormat) {
        config.profile = profile;
        config.rtFormat = rtFormat;
        translator = std::make_unique<VkVaH265EncodeTranslator>(config);
    }

    // One picture: the packed VPS, SPS and PPS with an IRAP picture, the slice segment headers, VA's
    // buffers; the first list entries VA names are l0First and l1First.
    VAStatus Encode(const std::vector<SliceParams>& slices, VASurfaceID recon, int32_t poc,
                    VASurfaceID l0First = VA_INVALID_SURFACE, VASurfaceID l1First = VA_INVALID_SURFACE, uint32_t lastPicture = 0,
                    std::vector<VAPictureHEVC> references = {}, uint32_t numPicTotalCurr = 0) {
        const SliceParams& s = slices.front();
        Picture p;
        const bool irap = VkVaH265IsIrap(s.nalType);
        if (irap && withSequence) {
            VAEncSequenceParameterBufferHEVC seq = {};
            seq.general_profile_idc = static_cast<uint8_t>(sps.profile);
            seq.general_level_idc = static_cast<uint8_t>(sps.levelIdc);
            seq.intra_period = 30;
            seq.intra_idr_period = 30;
            seq.ip_period = 1;
            seq.pic_width_in_luma_samples = static_cast<uint16_t>(sps.width);
            seq.pic_height_in_luma_samples = static_cast<uint16_t>(sps.height);
            seq.seq_fields.bits.chroma_format_idc = sps.chromaFormat;
            seq.seq_fields.bits.separate_colour_plane_flag = sps.separatePlanes ? 1 : 0;
            seq.seq_fields.bits.bit_depth_luma_minus8 = sps.lumaMinus8;
            seq.seq_fields.bits.bit_depth_chroma_minus8 = sps.chromaMinus8;
            seq.seq_fields.bits.amp_enabled_flag = 1;
            seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = sps.sao ? 1 : 0;
            seq.log2_diff_max_min_luma_coding_block_size = 2;
            seq.log2_diff_max_min_transform_block_size = 3;
            seq.max_transform_hierarchy_depth_inter = 3;
            seq.max_transform_hierarchy_depth_intra = 3;
            if (editSequence) {
                editSequence(seq);
            }
            p.Add(VAEncSequenceParameterBufferType, seq);
        }
        VAEncPictureParameterBufferHEVC pic = {};
        pic.decoded_curr_pic = Va(recon, poc);
        for (auto& ref : pic.reference_frames) {
            ref = Invalid();
        }
        for (size_t i = 0; i < references.size() && i < 15; i++) {
            pic.reference_frames[i] = references[i];
        }
        pic.coded_buf = 0x40000001;
        pic.pic_init_qp = static_cast<uint8_t>(pps.initQp);
        pic.num_ref_idx_l0_default_active_minus1 = static_cast<uint8_t>(pps.refIdxDefault[0]);
        pic.num_ref_idx_l1_default_active_minus1 = static_cast<uint8_t>(pps.refIdxDefault[1]);
        pic.nal_unit_type = static_cast<uint8_t>(s.nalType);
        pic.pic_fields.bits.idr_pic_flag = VkVaH265IsIdr(s.nalType) ? 1 : 0;
        pic.pic_fields.bits.coding_type = (s.sliceType == 2) ? 1 : (s.sliceType == 1) ? 2 : 3;
        pic.pic_fields.bits.reference_pic_flag = VkVaH265IsSubLayerNonReference(s.nalType) ? 0 : 1;
        pic.pic_fields.bits.tiles_enabled_flag = pps.tiles ? 1 : 0;
        pic.pic_fields.bits.weighted_pred_flag = pps.weighted ? 1 : 0;
        pic.last_picture = static_cast<uint8_t>(lastPicture);
        if (editPicture) {
            editPicture(pic);
        }
        p.Add(VAEncPictureParameterBufferType, pic);
        if (irap && (config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE)) {
            std::vector<uint8_t> headers;
            if (packVps) {
                headers = WriteVps(sps);
            }
            const std::vector<uint8_t> spsBytes = WriteSps(sps);
            headers.insert(headers.end(), spsBytes.begin(), spsBytes.end());
            if (packPps) {
                const std::vector<uint8_t> ppsBytes = WritePps(pps);
                headers.insert(headers.end(), ppsBytes.begin(), ppsBytes.end());
            }
            p.AddPacked(VAEncPackedHeaderSequence, headers, 0);
        }
        for (const std::vector<uint8_t>& unit : rawUnits) {
            p.AddPacked(VAEncPackedHeaderRawData, unit, 0);
        }
        for (const SliceParams& sl : slices) {
            VAEncSliceParameterBufferHEVC slice = {};
            slice.slice_segment_address = sl.address;
            slice.slice_type = static_cast<uint8_t>(sl.sliceType);
            slice.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(sl.override ? sl.refIdx[0] : pps.refIdxDefault[0]);
            slice.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(sl.override ? sl.refIdx[1] : pps.refIdxDefault[1]);
            for (auto& ref : slice.ref_pic_list0) {
                ref = Invalid();
            }
            for (auto& ref : slice.ref_pic_list1) {
                ref = Invalid();
            }
            if (l0First != VA_INVALID_SURFACE) {
                slice.ref_pic_list0[0] = Va(l0First, 0);
            }
            if (l1First != VA_INVALID_SURFACE) {
                slice.ref_pic_list1[0] = Va(l1First, 0);
            }
            slice.max_num_merge_cand = 5;
            slice.slice_qp_delta = static_cast<int8_t>(sl.qpDelta);
            slice.slice_fields.bits.slice_sao_luma_flag = sps.sao ? 1 : 0;
            slice.slice_fields.bits.slice_sao_chroma_flag = sps.sao ? 1 : 0;
            slice.slice_fields.bits.dependent_slice_segment_flag = sl.dependent ? 1 : 0;
            if (editSlice) {
                editSlice(slice);
            }
            p.Add(VAEncSliceParameterBufferType, slice);
            if (config.packedHeaders & VA_ENC_PACKED_HEADER_SLICE) {
                uint32_t bits = 0;
                const uint32_t total = numPicTotalCurr ? numPicTotalCurr : NumUsed(sl.rps);
                const std::vector<uint8_t> header = WriteSlice(sps, pps, sl, total, &bits);
                p.AddPacked(VAEncPackedHeaderSlice, header, bits);
            }
        }
        for (const std::vector<uint8_t>& unit : rawUnitsAfter) {
            p.AddPacked(VAEncPackedHeaderRawData, unit, 0);
        }
        if (extra) {
            extra(p);
        }
        error.clear();
        const VAStatus status = translator->Translate(p.Finish(), &packet, &error);
        if (status == VA_STATUS_SUCCESS) {
            reconOf[packet.setup] = recon;
        }
        return status;
    }
    VAStatus Encode(const SliceParams& s, VASurfaceID recon, int32_t poc, VASurfaceID l0First = VA_INVALID_SURFACE,
                    VASurfaceID l1First = VA_INVALID_SURFACE, uint32_t lastPicture = 0, std::vector<VAPictureHEVC> references = {},
                    uint32_t numPicTotalCurr = 0) {
        return Encode(std::vector<SliceParams>{s}, recon, poc, l0First, l1First, lastPicture, references, numPicTotalCurr);
    }

    VASurfaceID SurfaceOf(uint32_t key) const {
        const auto it = reconOf.find(key);
        return (it == reconOf.end()) ? VA_INVALID_SURFACE : it->second;
    }
    // The reference state's pictures, by the surfaces they were reconstructed into, in entry order.
    std::vector<VASurfaceID> Dpb() const {
        std::vector<VASurfaceID> surfaces;
        for (uint32_t i = 0; i < packet.referenceCount; i++) {
            surfaces.push_back(SurfaceOf(packet.references[i].picture));
        }
        return surfaces;
    }
    std::vector<VASurfaceID> List(uint32_t x) const {
        std::vector<VASurfaceID> surfaces;
        const uint8_t* list = x ? packet.h265.lists.RefPicList1 : packet.h265.lists.RefPicList0;
        const uint32_t count =
            (x ? packet.h265.lists.num_ref_idx_l1_active_minus1 : packet.h265.lists.num_ref_idx_l0_active_minus1) + 1u;
        for (uint32_t i = 0; i < count; i++) {
            surfaces.push_back((list[i] == enc::NoEntry) ? VA_INVALID_SURFACE : SurfaceOf(packet.references[list[i]].picture));
        }
        return surfaces;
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

SliceParams Idr() {
    SliceParams s;
    s.nalType = kVkVaH265NalIdrWRadl;
    s.sliceType = 2;
    return s;
}

SliceParams Trail(uint32_t sliceType, uint32_t pocLsb, std::vector<std::pair<int32_t, bool>> s0,
                  std::vector<std::pair<int32_t, bool>> s1 = {}, uint32_t nalType = kVkVaH265NalTrailR) {
    SliceParams s;
    s.nalType = nalType;
    s.sliceType = sliceType;
    s.pocLsb = pocLsb;
    s.rps.s0 = std::move(s0);
    s.rps.s1 = std::move(s1);
    return s;
}

using Surfaces = std::vector<VASurfaceID>;

void TestReferencePictureSets() {
    Encoder e;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "rps: IDR " + e.error);
    Check(e.Dpb().empty() && (e.packet.h265.info.pic_type == STD_VIDEO_H265_PICTURE_TYPE_IDR), "rps: the IDR has no reference");
    Check(e.Encode(Trail(1, 4, {{-4, true}}), 2, 4, 1) == VA_STATUS_SUCCESS, "rps: P " + e.error);
    Check((e.Dpb() == Surfaces{1}) && (e.List(0) == Surfaces{1}), "rps: P references the IDR");
    Check(e.Encode(Trail(0, 2, {{-2, true}}, {{2, true}}), 3, 2, 1, 2) == VA_STATUS_SUCCESS, "rps: B " + e.error);
    Check((e.Dpb() == Surfaces({1, 2})) && (e.List(0) == Surfaces{1}) && (e.List(1) == Surfaces{2}),
          "rps: B between the IDR and P");
    // A non-reference B that keeps the P for later: the P is in the state, in no list.
    Check(e.Encode(Trail(0, 1, {{-1, true}}, {{1, true}, {3, false}}, kVkVaH265NalTrailN), 4, 1, 1, 3) == VA_STATUS_SUCCESS,
          "rps: TRAIL_N B " + e.error);
    Check((e.Dpb() == Surfaces({1, 2, 3})) && (e.List(0) == Surfaces{1}) && (e.List(1) == Surfaces{3}),
          "rps: the B keeps the P for later");
    Check(!e.packet.h265.info.flags.is_reference, "rps: TRAIL_N is not a reference");
    // The next P keeps only the P at order count 4: the IDR, the B and the TRAIL_N leave.
    Check(e.Encode(Trail(1, 8, {{-4, true}}), 5, 8, 2) == VA_STATUS_SUCCESS, "rps: second P " + e.error);
    Check((e.Dpb() == Surfaces{2}) && (e.packet.h265.setup.PicOrderCntVal == 8), "rps: the set drops what it does not list");
    // A kept picture the DPB does not hold is noted; a used one is refused, and changes nothing.
    Check(e.Encode(Trail(1, 12, {{-4, true}, {-6, false}}), 6, 12, 5) == VA_STATUS_SUCCESS, "rps: missing kept " + e.error);
    Check(e.HasNote("does not hold"), "rps: the missing kept picture is noted");
    Check(e.Encode(Trail(1, 16, {{-4, true}, {-10, true}}), 7, 16, 6) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "rps: a missing used picture is refused");
    Check(e.Encode(Trail(1, 16, {{-4, true}}), 7, 16, 6) == VA_STATUS_SUCCESS, "rps: the refusal changed nothing " + e.error);
    Check(e.Dpb() == Surfaces{6}, "rps: after the refusal");
    // VA's first list entry must be the list's first picture. A reference_frames entry the set dropped is noted
    // and not referenced (libva-utils' hevcencode lists num_ref_frames pictures, its sets keep fewer).
    Check(e.Encode(Trail(1, 20, {{-4, true}}), 8, 20, 6) == VA_STATUS_ERROR_INVALID_PARAMETER, "rps: VA's RefPicList0[0] differs");
    Check(e.Encode(Trail(1, 20, {{-4, true}}), 8, 20, 7, VA_INVALID_SURFACE, 0, {Va(7, 16), Va(6, 12)}) == VA_STATUS_SUCCESS,
          "rps: reference_frames names a dropped picture " + e.error);
    Check(e.HasNote("reference_frames lists surface 0x6") && (e.Dpb() == Surfaces{7}) && (e.List(0) == Surfaces{7}),
          "rps: the dropped picture is noted and not referenced");
    Check(e.Encode(Trail(1, 24, {{-4, true}}), 9, 24, 8, VA_INVALID_SURFACE, 0, {Va(8, 20)}) == VA_STATUS_SUCCESS,
          "rps: reference_frames names the kept picture " + e.error);
    Check(!e.HasNote("reference_frames lists surface"), "rps: a kept picture is not noted");
}

void TestSpsSets() {
    Encoder e;
    // Set 0: two pictures before, both used. Set 1, predicted from set 0 with deltaRps -1: j = 0 and 1
    // are set 0's pictures moved to -2 and -3, j = 2 the reference set's own picture at -1. -3 is kept
    // for later.
    RpsParams set0;
    set0.s0 = {{-1, true}, {-2, true}};
    RpsParams set1;
    set1.inter = true;
    set1.deltaRps = -1;
    set1.used = {true, false, true};
    set1.useDelta = {true, true, true};
    e.sps.sets = {set0, set1};
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "sps sets: IDR " + e.error);
    Check(e.Encode(Trail(1, 1, {{-1, true}}), 2, 1, 1) == VA_STATUS_SUCCESS, "sps sets: P1 " + e.error);
    SliceParams p2;
    p2.sliceType = 1;
    p2.pocLsb = 2;
    p2.spsRps = true;
    p2.rpsIdx = 0;
    Check(e.Encode(p2, 3, 2, 2) == VA_STATUS_SUCCESS, "sps sets: set 0 by index " + e.error);
    Check(e.Dpb() == Surfaces({1, 2}), "sps sets: set 0 keeps both");
    SliceParams p3 = p2;
    p3.pocLsb = 3;
    p3.rpsIdx = 1;
    p3.override = true;
    p3.refIdx[0] = 1;
    Check(e.Encode(p3, 4, 3, 3) == VA_STATUS_SUCCESS, "sps sets: predicted set 1 " + e.error);
    Check((e.Dpb() == Surfaces({1, 2, 3})) && (e.List(0) == Surfaces({3, 2})), "sps sets: set 1 uses -1 and -2 and keeps -3");
    Check(e.packet.h265.info.flags.short_term_ref_pic_set_sps_flag && (e.packet.h265.info.short_term_ref_pic_set_idx == 1),
          "sps sets: the picture selects set 1");
    const std::vector<StdVideoH265ShortTermRefPicSet>& sets = e.packet.parameterSets->h265.shortTermRefPicSets;
    Check((sets.size() == 2) && (sets[1].num_negative_pics == 3) && (sets[1].delta_poc_s0_minus1[0] == 0) &&
              (sets[1].delta_poc_s0_minus1[1] == 0) && (sets[1].delta_poc_s0_minus1[2] == 0) &&
              (sets[1].used_by_curr_pic_s0_flag == 3) && !sets[1].flags.inter_ref_pic_set_prediction_flag,
          "sps sets: set 1 in explicit form");
    const StdVideoH265ShortTermRefPicSet& selected = e.packet.h265.shortTermRefPicSet;
    Check((selected.num_negative_pics == 3) && (selected.num_positive_pics == 0) && (selected.used_by_curr_pic_s0_flag == 3) &&
              (selected.delta_poc_s0_minus1[0] == 0) && (selected.delta_poc_s0_minus1[1] == 0) &&
              (selected.delta_poc_s0_minus1[2] == 0) && !selected.flags.inter_ref_pic_set_prediction_flag,
          "sps sets: the picture carries the set it selects, in explicit form");
    // A slice's own set predicted from set 0 (delta_idx_minus1 1 from index 2): all three used.
    SliceParams p4;
    p4.sliceType = 1;
    p4.pocLsb = 4;
    p4.rps.inter = true;
    p4.rps.deltaIdxMinus1 = 1;
    p4.rps.deltaRps = -1;
    p4.rps.used = {true, true, true};
    p4.rps.useDelta = {true, true, true};
    p4.override = true;
    p4.refIdx[0] = 2;
    Check(e.Encode(p4, 5, 4, 4, VA_INVALID_SURFACE, 0, {}, 3) == VA_STATUS_SUCCESS, "sps sets: a predicted slice set " + e.error);
    Check((e.Dpb() == Surfaces({2, 3, 4})) && (e.List(0) == Surfaces({4, 3, 2})), "sps sets: the predicted slice set");
    Check((e.packet.h265.shortTermRefPicSet.num_negative_pics == 3) &&
              (e.packet.h265.shortTermRefPicSet.used_by_curr_pic_s0_flag == 7),
          "sps sets: the slice set in explicit form");
}

void TestListModification() {
    Encoder e;
    e.pps.listsModification = true;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "modification: IDR " + e.error);
    Check(e.Encode(Trail(1, 4, {{-4, true}}), 2, 4, 1) == VA_STATUS_SUCCESS, "modification: P " + e.error);
    // Without modification the lists are RefPicListTemp0 and RefPicListTemp1.
    Check(e.Encode(Trail(0, 2, {{-2, true}}, {{2, true}}), 3, 2, 1, 2) == VA_STATUS_SUCCESS, "modification: plain B " + e.error);
    Check((e.List(0) == Surfaces{1}) && (e.List(1) == Surfaces{2}), "modification: the initial lists");
    // list_entry 1 in each list swaps them.
    SliceParams b = Trail(0, 1, {{-1, true}}, {{1, true}, {3, true}}, kVkVaH265NalTrailN);
    b.mod[0] = b.mod[1] = true;
    b.entries[0] = {1};
    b.entries[1] = {2};
    Check(e.Encode(b, 4, 1, 3, 1) == VA_STATUS_SUCCESS, "modification: B with list_entry " + e.error);
    Check((e.List(0) == Surfaces{3}) && (e.List(1) == Surfaces{1}), "modification: list_entry picks the entries");
    Check(e.packet.h265.lists.flags.ref_pic_list_modification_flag_l0 && (e.packet.h265.lists.list_entry_l0[0] == 1) &&
              (e.packet.h265.lists.list_entry_l1[0] == 2),
          "modification: list_entry is in the packet");
    // An active count above NumPicTotalCurr cycles the set (8.3.4).
    SliceParams longer = Trail(0, 3, {{-1, true}}, {{1, true}}, kVkVaH265NalTrailN);
    longer.override = true;
    longer.refIdx[0] = 2;
    longer.refIdx[1] = 0;
    Check(e.Encode(longer, 5, 3, 3, 2) == VA_STATUS_SUCCESS, "modification: longer list " + e.error);
    Check(e.List(0) == Surfaces({3, 2, 3}), "modification: RefPicListTemp0 repeats the set");
    // Different lists in two slices of one picture.
    SliceParams s1 = Trail(1, 8, {{-4, true}, {-6, true}});
    SliceParams s2 = s1;
    s2.first = false;
    s2.address = 50;
    s2.override = true;
    s2.refIdx[0] = 1;
    Check(e.Encode({s1, s2}, 6, 8, 2) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "modification: slices with different lists are refused");
    s2.override = false;
    Check(e.Encode({s1, s2}, 6, 8, 2) == VA_STATUS_SUCCESS, "modification: two slices with one list " + e.error);
    Check(e.packet.h265.slices.size() == 2 && e.packet.h265.slices[1].slice_segment_address == 50,
          "modification: the second slice");
}

void TestCraAndEndOfSequence() {
    Encoder e;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "cra: IDR " + e.error);
    Check(e.Encode(Trail(1, 4, {{-4, true}}), 2, 4, 1) == VA_STATUS_SUCCESS, "cra: P " + e.error);
    // A CRA that keeps the P for its RASL pictures; one that uses a picture is refused.
    SliceParams cra = Trail(2, 8, {{-4, true}}, {}, kVkVaH265NalCra);
    Check(e.Encode(cra, 3, 8) == VA_STATUS_ERROR_INVALID_PARAMETER, "cra: a CRA using a picture is refused");
    cra.rps.s0 = {{-4, false}};
    Check(e.Encode(cra, 3, 8) == VA_STATUS_SUCCESS, "cra: CRA " + e.error);
    Check((e.Dpb() == Surfaces{2}) && e.packet.h265.info.flags.IrapPicFlag && (e.packet.h265.nalUnitType == kVkVaH265NalCra),
          "cra: the CRA keeps the P");
    Check(e.Encode(Trail(0, 6, {{-2, true}}, {{2, true}}, kVkVaH265NalRaslN), 4, 6, 2, 3) == VA_STATUS_SUCCESS,
          "cra: RASL " + e.error);
    Check((e.Dpb() == Surfaces({2, 3})) && (e.packet.h265.nalUnitType == kVkVaH265NalRaslN) && e.HasNote("D6"),
          "cra: the RASL picture references across the CRA");
    // The last picture before an end of sequence; the CRA after it starts over: no reference, and its
    // order count is its lsb, 200, where the picture at 12 before it would make it -56 (8.3.1).
    Check(e.Encode(Trail(1, 12, {{-4, true}}), 5, 12, 3, VA_INVALID_SURFACE, HEVC_LAST_PICTURE_EOSEQ) == VA_STATUS_SUCCESS,
          "cra: end of sequence " + e.error);
    Check(!e.packet.suffix.empty() && (e.packet.suffix.back().bytes == std::vector<uint8_t>({0, 0, 0, 1, 0x48, 0x01})),
          "cra: the end of sequence unit");
    SliceParams after = Trail(2, 200, {{-188, false}}, {}, kVkVaH265NalCra);
    Check(e.Encode(after, 6, 200) == VA_STATUS_SUCCESS, "cra: CRA after the end of sequence " + e.error);
    Check(e.Dpb().empty() && (e.packet.h265.info.PicOrderCntVal == 200), "cra: NoRaslOutputFlag 1 leaves no reference");
}

void TestOrderCountWrap() {
    Encoder e;
    e.sps.log2MaxPocLsb = 4;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "wrap: IDR " + e.error);
    VASurfaceID previous = 1;
    for (int32_t poc = 4; poc <= 36; poc += 4) {
        const VASurfaceID surface = (previous == 1) ? 2 : 1;
        Check(e.Encode(Trail(1, static_cast<uint32_t>(poc) & 15u, {{-4, true}}), surface, poc, previous) == VA_STATUS_SUCCESS,
              "wrap: P at " + std::to_string(poc) + " " + e.error);
        Check(e.packet.h265.info.PicOrderCntVal == poc, "wrap: order count " + std::to_string(poc) + " across the lsb wrap");
        previous = surface;
    }
    // Two pictures alternate two surfaces: each P's reconstructed surface held nothing still referenced.
    Check(!e.HasNote("no longer names"), "wrap: no reconstructed surface held a kept picture");
}

void TestReusedSurface() {
    Encoder e;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "reuse: IDR " + e.error);
    const uint32_t idrKey = e.packet.setup;
    Check(e.Encode(Trail(1, 1, {{-1, true}}), 2, 1, 1) == VA_STATUS_SUCCESS, "reuse: P1 " + e.error);
    // P2 reconstructs into surface 1 while the IDR in it is still kept (Foll): the IDR keeps its key,
    // and VA can no longer name it.
    Check(e.Encode(Trail(1, 2, {{-1, true}, {-2, false}}), 1, 2, 2) == VA_STATUS_SUCCESS, "reuse: P2 " + e.error);
    Check(e.HasNote("no longer names") && (e.packet.referenceCount == 2) && (e.packet.references[0].picture == idrKey),
          "reuse: the kept IDR stays under its key");
    e.translator->Forget(2);
    Check(e.Encode(Trail(1, 3, {{-1, true}}), 3, 3, 1) == VA_STATUS_SUCCESS, "reuse: P3 references P2 by surface 1 " + e.error);
    Check(e.Dpb() == Surfaces{1}, "reuse: the set drops the IDR and P1");
}

void TestRefusals() {
    {
        Encoder e;
        e.sps.scaling = true;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: scaling lists");
    }
    {
        Encoder e;
        e.sps.pcm = true;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: PCM");
    }
    {
        Encoder e;
        e.sps.subLayers = 1;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: temporal sub-layers");
    }
    {
        Encoder e;
        e.pps.tiles = true;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: tiles");
    }
    {
        Encoder e;
        e.pps.wpp = true;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: wavefront parallel processing");
    }
    {
        Encoder e;
        e.pps.weighted = true;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: weighted prediction");
    }
    {
        Encoder e;
        e.sps.longTermPresent = true;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refusal: long-term present but unused is accepted " + e.error);
        SliceParams lt = Trail(1, 4, {{-4, true}});
        lt.longTermPics = 1;
        Check(e.Encode(lt, 2, 4, 1) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: a long-term picture in a slice");
        Check(e.Encode(Trail(1, 4, {{-4, true}}), 2, 4, 1) == VA_STATUS_SUCCESS, "refusal: the refusal changed nothing " + e.error);
    }
    {
        Encoder e;
        e.pps.dependentSlices = true;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refusal: dependent slices enabled " + e.error);
        SliceParams s1 = Trail(1, 4, {{-4, true}});
        SliceParams s2 = s1;
        s2.first = false;
        s2.address = 50;
        s2.dependent = true;
        Check(e.Encode({s1, s2}, 2, 4, 1) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusal: a dependent slice segment");
    }
    {
        // A P slice whose set uses no picture.
        Encoder e;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refusal: IDR " + e.error);
        Check(e.Encode(Trail(1, 4, {{-4, false}}), 2, 4) == VA_STATUS_ERROR_INVALID_PARAMETER,
              "refusal: a P slice without references");
    }
}

// The chroma format and bit depth of a configuration, with the client's packed SPS and with VA's sequence
// parameters: the packet has them, and an SPS of another format is refused. The profile is the configuration's.
void TestFormats() {
    const struct {
        VAProfile profile;
        uint32_t rtFormat;
        uint32_t generalProfileIdc;
        uint32_t chromaFormat;
        uint32_t minus8;
        const char* name;
    } formats[] = {
        {VAProfileHEVCMain, VA_RT_FORMAT_YUV420, 1, 1, 0, "Main"},
        {VAProfileHEVCMain10, VA_RT_FORMAT_YUV420_10, 2, 1, 2, "Main 10"},
        {VAProfileHEVCMain422_10, VA_RT_FORMAT_YUV422, 4, 2, 0, "Main 4:2:2 10 with 8 bits"},
        {VAProfileHEVCMain422_10, VA_RT_FORMAT_YUV422_10, 4, 2, 2, "Main 4:2:2 10"},
        {VAProfileHEVCMain444, VA_RT_FORMAT_YUV444, 4, 3, 0, "Main 4:4:4"},
        {VAProfileHEVCMain444_10, VA_RT_FORMAT_YUV444, 4, 3, 0, "Main 4:4:4 10 with 8 bits"},
        {VAProfileHEVCMain444_10, VA_RT_FORMAT_YUV444_10, 4, 3, 2, "Main 4:4:4 10"},
    };
    const uint32_t packedHeaders[] = {VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE | VA_ENC_PACKED_HEADER_MISC, 0};
    for (const uint32_t packed : packedHeaders) {
        const std::string client = packed ? ", packed headers" : ", no packed headers";
        for (const auto& config : formats) {
            for (const auto& sps : formats) {
                Encoder e(packed);
                e.Configure(config.profile, config.rtFormat);
                e.sps.profile = sps.generalProfileIdc;
                e.sps.chromaFormat = sps.chromaFormat;
                e.sps.lumaMinus8 = sps.minus8;
                e.sps.chromaMinus8 = sps.minus8;
                const std::string what = std::string("formats: an SPS of ") + sps.name + " in " + config.name + client;
                const VAStatus status = e.Encode(Idr(), 1, 0);
                if ((sps.chromaFormat != config.chromaFormat) || (sps.minus8 != config.minus8)) {
                    Check((status == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                              (e.error == "the SPS's chroma format or bit depth is not the configuration's"),
                          what + " is refused: " + e.error);
                    continue;
                }
                Check(status == VA_STATUS_SUCCESS, what + ": " + e.error);
                if (status != VA_STATUS_SUCCESS) {
                    continue;
                }
                const VkVaVideoFormat* const video = VkVaFindVideoFormat(config.rtFormat);
                const StdVideoH265SequenceParameterSet& std = e.packet.parameterSets->h265.sps;
                Check((e.packet.format.stdProfile == sps.generalProfileIdc) &&
                          (e.packet.format.chromaSubsampling == video->chroma) && (e.packet.format.bitDepth == video->bitDepth),
                      what + ": the packet's format");
                Check((static_cast<uint32_t>(std.chroma_format_idc) == sps.chromaFormat) &&
                          (std.bit_depth_luma_minus8 == sps.minus8) && (std.bit_depth_chroma_minus8 == sps.minus8),
                      what + ": the SPS handed on");
                std::string why;
                Check(VkVaValidatePacket(e.config, e.packet, &why), what + " validates: " + why);
                Check(e.Encode(Trail(1, 4,
                                     packed ? std::vector<std::pair<int32_t, bool>>{{-4, true}}
                                            : std::vector<std::pair<int32_t, bool>>{}),
                               2, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS,
                      what + ", a P picture: " + e.error);
            }
        }
        // Sets that name another profile, as GStreamer's do for Main 10.
        for (const auto& config : formats) {
            for (const uint32_t named : {0u, 1u, 2u, 3u, 4u, 9u}) {
                Encoder e(packed);
                e.Configure(config.profile, config.rtFormat);
                e.sps.profile = named;
                e.sps.chromaFormat = config.chromaFormat;
                e.sps.lumaMinus8 = config.minus8;
                e.sps.chromaMinus8 = config.minus8;
                const std::string what = "formats: sets of profile " + std::to_string(named) + " in " + config.name + client;
                const VAStatus status = e.Encode(Idr(), 1, 0);
                Check(status == VA_STATUS_SUCCESS, what + ": " + e.error);
                if (status != VA_STATUS_SUCCESS) {
                    continue;
                }
                const enc::EncodeParameterSetsH265& sets = e.packet.parameterSets->h265;
                Check((e.packet.format.stdProfile == config.generalProfileIdc) &&
                          (static_cast<uint32_t>(sets.spsProfileTierLevel.general_profile_idc) == config.generalProfileIdc) &&
                          (static_cast<uint32_t>(sets.vpsProfileTierLevel.general_profile_idc) == config.generalProfileIdc),
                      what + ": the packet, the SPS and the VPS have the configuration's profile");
                Check(e.HasNote("the SPS names profile") == (named != config.generalProfileIdc),
                      what + ": a note names another profile");
            }
        }
        {
            Encoder e(packed);
            e.Configure(VAProfileHEVCMain444, VA_RT_FORMAT_YUV444);
            e.sps.profile = 4;
            e.sps.chromaFormat = 3;
            e.sps.separatePlanes = true;
            Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                      (e.error == "separate colour planes are not encoded"),
                  "formats: separate colour planes are refused" + client + ": " + e.error);
        }
        {
            Encoder e(packed);
            e.Configure(VAProfileHEVCMain10, VA_RT_FORMAT_YUV420_10);
            e.sps.profile = 2;
            e.sps.lumaMinus8 = 2;
            Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                      (e.error == "the SPS's chroma format or bit depth is not the configuration's"),
                  "formats: 10-bit luma with 8-bit chroma is refused" + client + ": " + e.error);
        }
    }

    // The conformance window in units of SubWidthC and SubHeightC luma samples (7.4.3.2.1): the largest that
    // leaves a sample of the 352x288 picture, and one unit more.
    const struct {
        uint32_t format;
        uint32_t right;
        uint32_t bottom;
    } windows[] = {{0, 175, 143}, {2, 175, 287}, {4, 351, 287}};
    for (const auto& w : windows) {
        const auto& f = formats[w.format];
        // Nothing, the width, the height, and a left and right, then a top and bottom that add up to 2^32.
        for (const uint32_t over : {0u, 1u, 2u, 3u, 4u}) {
            Encoder e;
            e.Configure(f.profile, f.rtFormat);
            e.sps.profile = f.generalProfileIdc;
            e.sps.chromaFormat = f.chromaFormat;
            e.sps.cropRight = w.right + ((over == 1) ? 1 : 0);
            e.sps.cropBottom = w.bottom + ((over == 2) ? 1 : 0);
            if (over == 3) {
                e.sps.cropLeft = e.sps.cropRight = 1u << 31;
            } else if (over == 4) {
                e.sps.cropTop = e.sps.cropBottom = 1u << 31;
            }
            const VAStatus status = e.Encode(Idr(), 1, 0);
            const std::string what = std::string("formats: a conformance window of ") + f.name + ", " + std::to_string(over);
            if (over == 0) {
                Check(status == VA_STATUS_SUCCESS, what + ": " + e.error);
            } else {
                Check((status != VA_STATUS_SUCCESS) &&
                          (e.error.find("an H.265 conformance window past the picture") != std::string::npos),
                      what + " past the picture is refused: " + e.error);
            }
        }
    }
}

// The profile of a range extensions stream: nine flags of profile_tier_level() in the VPS and the SPS (Table A.2).
void TestRangeExtensionsFlags() {
    const struct {
        StdVideoH265ChromaFormatIdc chroma;
        uint8_t minus8;
        uint32_t flags;
        const char* name;
    } profiles[] = {
        {STD_VIDEO_H265_CHROMA_FORMAT_IDC_420, 4, 0b100110001, "Main 12"},
        {STD_VIDEO_H265_CHROMA_FORMAT_IDC_422, 0, 0b110100001, "Main 4:2:2 10"},
        {STD_VIDEO_H265_CHROMA_FORMAT_IDC_422, 2, 0b110100001, "Main 4:2:2 10"},
        {STD_VIDEO_H265_CHROMA_FORMAT_IDC_422, 4, 0b100100001, "Main 4:2:2 12"},
        {STD_VIDEO_H265_CHROMA_FORMAT_IDC_444, 0, 0b111000001, "Main 4:4:4"},
        {STD_VIDEO_H265_CHROMA_FORMAT_IDC_444, 2, 0b110000001, "Main 4:4:4 10"},
        {STD_VIDEO_H265_CHROMA_FORMAT_IDC_444, 4, 0b100000001, "Main 4:4:4 12"},
    };
    StdVideoH265SequenceParameterSet sps = {};
    for (const auto& p : profiles) {
        sps.chroma_format_idc = p.chroma;
        sps.bit_depth_luma_minus8 = sps.bit_depth_chroma_minus8 = p.minus8;
        Check(enc::RangeExtensionsFlags(sps, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS) == p.flags,
              std::string("range extensions: the flags of ") + p.name);
    }
    Check(enc::RangeExtensionsFlags(sps, STD_VIDEO_H265_PROFILE_IDC_MAIN_10) == 0, "range extensions: none for Main 10");
    sps.bit_depth_chroma_minus8 = 8;
    Check(enc::RangeExtensionsFlags(sps, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS) == 0,
          "range extensions: none for 16 bits");

    // The sets of a sequence, its SPS behind a start code of three bytes.
    const auto sets = [](uint32_t profile, uint32_t flags) {
        SpsParams p;
        p.profile = profile;
        p.chromaFormat = 3;
        p.rangeFlags = flags;
        const std::vector<uint8_t> spsUnit = WriteSps(p);
        const std::vector<uint8_t> ppsUnit = WritePps(PpsParams());
        std::vector<uint8_t> bytes = WriteVps(p);
        bytes.insert(bytes.end(), spsUnit.begin() + 1, spsUnit.end());
        bytes.insert(bytes.end(), ppsUnit.begin(), ppsUnit.end());
        return bytes;
    };
    for (const auto& p : profiles) {
        Check(enc::WithRangeExtensionsFlags(sets(4, 0), p.flags) == sets(4, p.flags),
              std::string("range extensions: a VPS and an SPS get the flags of ") + p.name);
    }
    const uint32_t main444 = 0b111000001;
    const uint32_t intra = 0b111000100;
    Check(enc::WithRangeExtensionsFlags(sets(4, intra), main444) == sets(4, intra), "range extensions: flags in the sets stay");
    Check(enc::WithRangeExtensionsFlags(sets(1, 0), main444) == sets(1, 0), "range extensions: a Main stream stays");
    // Sets cut short, before and inside the flags, and bytes without a start code.
    const std::vector<uint8_t> whole = sets(4, 0);
    for (size_t size = 0; size < 16; size++) {
        const std::vector<uint8_t> cut(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(size));
        Check(enc::WithRangeExtensionsFlags(cut, main444) == cut,
              "range extensions: a VPS of " + std::to_string(size) + " bytes stays");
    }
}

void TestUnpacked() {
    Encoder e(0);
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "unpacked: IDR " + e.error);
    Check(!e.packet.prefix.empty() && (e.packet.prefix[0].kind == enc::EncodeUnit::Kind::ParameterSets) &&
              e.packet.prefix[0].writeVps && e.packet.prefix[0].writeSps && e.packet.prefix[0].writePps,
          "unpacked: the IDR carries the implementation's parameter sets");
    Check((e.packet.parameterSets->h265.sps.pic_width_in_luma_samples == 352) &&
              (e.packet.parameterSets->h265.spsProfileTierLevel.general_level_idc == STD_VIDEO_H265_LEVEL_IDC_3_1),
          "unpacked: the SPS from VA");
    Check(e.Encode(Trail(1, 4, {}), 2, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS, "unpacked: P " + e.error);
    Check((e.Dpb() == Surfaces{1}) && (e.List(0) == Surfaces{1}), "unpacked: the set from reference_frames and the list");
    // A B that lists both; reference_frames also holds a picture no list names: kept for later.
    Check(e.Encode(Trail(1, 8, {}), 3, 8, 2, VA_INVALID_SURFACE, 0, {Va(1, 0), Va(2, 4)}) == VA_STATUS_SUCCESS,
          "unpacked: P2 " + e.error);
    Check((e.Dpb() == Surfaces({1, 2})) && (e.List(0) == Surfaces{2}), "unpacked: the IDR kept, P1 used");
    Check(e.Encode(Trail(0, 6, {}), 4, 6, 2, 3, 0, {Va(1, 0), Va(2, 4), Va(3, 8)}) == VA_STATUS_SUCCESS, "unpacked: B " + e.error);
    Check((e.Dpb() == Surfaces({1, 2, 3})) && (e.List(0) == Surfaces{2}) && (e.List(1) == Surfaces{3}), "unpacked: the B's lists");
}

// A client that packs no headers gets a PPS whose slice flags (chroma QP offsets, cabac_init_flag,
// deblocking control and override) are set only where the picture's slices use them; a client that
// packs its slice segment headers gets them all.
void TestUnpackedSliceFlags() {
    const auto flags = [](const enc::EncodePacket& packet) {
        const StdVideoH265PpsFlags& f = packet.parameterSets->h265.pps.flags;
        return (f.pps_slice_chroma_qp_offsets_present_flag ? 1u : 0u) | (f.cabac_init_present_flag ? 2u : 0u) |
               (f.deblocking_filter_control_present_flag ? 4u : 0u) | (f.deblocking_filter_override_enabled_flag ? 8u : 0u);
    };
    {
        Encoder e(0);
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "slice flags: IDR " + e.error);
        Check(flags(e.packet) == 0, "slice flags: default slices set none");
        Check((e.packet.h265.slices.size() == 1) && !e.packet.h265.slices[0].flags.deblocking_filter_override_flag,
              "slice flags: no deblocking override in the slice");
        const uint64_t defaultIdentity = e.packet.parameterSets->identity;
        e.editSlice = [](VAEncSliceParameterBufferHEVC& s) { s.slice_cb_qp_offset = -2; };
        Check(e.Encode(Trail(1, 4, {}), 2, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS,
              "slice flags: P " + e.error);
        Check(flags(e.packet) == 1u, "slice flags: a chroma offset sets the chroma flag alone");
        Check(e.packet.parameterSets->identity != defaultIdentity, "slice flags: a changed flag changes the parameter sets");
        Check(e.packet.h265.slices[0].slice_cb_qp_offset == -2, "slice flags: the slice keeps its offset");
    }
    const struct {
        std::function<void(VAEncSliceParameterBufferHEVC&)> edit;
        uint32_t expected;
        const char* what;
    } cases[] = {
        {[](VAEncSliceParameterBufferHEVC& s) { s.slice_cr_qp_offset = 3; }, 1u, "cr offset"},
        {[](VAEncSliceParameterBufferHEVC& s) { s.slice_fields.bits.cabac_init_flag = 1; }, 2u, "cabac_init_flag"},
        {[](VAEncSliceParameterBufferHEVC& s) { s.slice_fields.bits.slice_deblocking_filter_disabled_flag = 1; }, 12u,
         "deblocking off"},
        {[](VAEncSliceParameterBufferHEVC& s) { s.slice_beta_offset_div2 = 1; }, 12u, "beta offset"},
        {[](VAEncSliceParameterBufferHEVC& s) { s.slice_tc_offset_div2 = -1; }, 12u, "tc offset"},
    };
    for (const auto& c : cases) {
        Encoder e(0);
        e.editSlice = c.edit;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, std::string("slice flags: ") + c.what + " " + e.error);
        Check(flags(e.packet) == c.expected, std::string("slice flags: ") + c.what);
        Check(e.packet.h265.slices[0].flags.deblocking_filter_override_flag == ((c.expected & 8u) ? 1u : 0u),
              std::string("slice flags: the slice's override with ") + c.what);
    }
    {
        // Two slices: the second one's offset sets the flag for the picture.
        Encoder e(0);
        int n = 0;
        e.editSlice = [&n](VAEncSliceParameterBufferHEVC& s) { s.slice_cb_qp_offset = (n++ == 1) ? 1 : 0; };
        SliceParams second = Idr();
        second.address = 50;
        Check(e.Encode(std::vector<SliceParams>{Idr(), second}, 1, 0) == VA_STATUS_SUCCESS, "slice flags: two slices " + e.error);
        Check(flags(e.packet) == 1u, "slice flags: any slice sets the flag");
    }
}

// The SPS handed to the implementation takes at least VkVaEncodeConfig::h265MinTransformDepth as its
// transform hierarchy depths, within the range its block sizes allow; 0 keeps the client's.
void TestTransformDepthBound() {
    // VA's SPS: 32x32 CTBs, 4x4 to 32x32 transforms (a range of 3), depths 1 inter and 2 intra.
    const auto depths = [](uint32_t bound, uint32_t* inter, uint32_t* intra) {
        Encoder e(0);
        e.config.h265MinTransformDepth = bound;
        e.translator = std::make_unique<VkVaH265EncodeTranslator>(e.config);
        e.editSequence = [](VAEncSequenceParameterBufferHEVC& s) {
            s.max_transform_hierarchy_depth_inter = 1;
            s.max_transform_hierarchy_depth_intra = 2;
        };
        const bool ok = (e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS);
        Check(ok, "transform depth: IDR " + e.error);
        *inter = ok ? e.packet.parameterSets->h265.sps.max_transform_hierarchy_depth_inter : 99;
        *intra = ok ? e.packet.parameterSets->h265.sps.max_transform_hierarchy_depth_intra : 99;
    };
    uint32_t inter = 0;
    uint32_t intra = 0;
    depths(0, &inter, &intra);
    Check((inter == 1) && (intra == 2), "transform depth: no bound (NVIDIA): the client's depths");
    depths(4, &inter, &intra);
    Check((inter == 3) && (intra == 3), "transform depth: RADV's bound 4 within the SPS's range 3");
    depths(2, &inter, &intra);
    Check((inter == 2) && (intra == 2), "transform depth: a bound of 2 raises the inter depth only");
}

// VkVaEncodeConfig::h265MaxSliceSegments (one on Mesa ANV): a picture of more slice segments is refused with
// the reason; 0 checks nothing.
void TestMaxSliceSegments() {
    SliceParams second = Idr();
    second.address = 50;
    for (const uint32_t max : {0u, 1u, 2u}) {
        Encoder e(0);
        e.config.h265MaxSliceSegments = max;
        e.translator = std::make_unique<VkVaH265EncodeTranslator>(e.config);
        const VAStatus status = e.Encode(std::vector<SliceParams>{Idr(), second}, 1, 0);
        const std::string what = "max slice segments " + std::to_string(max) + ": two slice segments ";
        if (max == 1) {
            Check(status != VA_STATUS_SUCCESS, what + "are refused");
            Check(e.error.find("more H.265 slice segments than the implementation encodes") != std::string::npos,
                  what + "with the reason: " + e.error);
        } else {
            Check(status == VA_STATUS_SUCCESS, what + "encode " + e.error);
        }
    }
    Encoder one(0);
    one.config.h265MaxSliceSegments = 1;
    one.translator = std::make_unique<VkVaH265EncodeTranslator>(one.config);
    Check(one.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "max slice segments 1: one slice segment encodes " + one.error);
}

// Temporal sub-layers: the layer structure gives each picture's TemporalId by coding order from the IDR
// picture, the VA-built VPS and SPS code the sub-layers, and a picture's lists hold no picture of a higher
// sub-layer. Without the device's sub-layers a structure is refused.
void TestTemporalLayers() {
    VkVaTemporalLayers dyadic;
    dyadic.count = 3;
    dyadic.pattern = {2, 1, 2, 0};
    Check(dyadic.Dyadic() && (dyadic.LayerOf(0) == 0) && (dyadic.LayerOf(1) == 2) && (dyadic.LayerOf(2) == 1) &&
              (dyadic.LayerOf(4) == 0) && (dyadic.LayerOf(6) == 1),
          "layers: the three-layer dyadic pattern");
    VkVaTemporalLayers flat = dyadic;
    flat.pattern = {1, 2, 1, 0};
    Check(!flat.Dyadic(), "layers: a pattern that is not dyadic");
    const auto structure = [](uint32_t count, std::vector<uint32_t> ids) {
        VAEncMiscParameterTemporalLayerStructure s = {};
        s.number_of_layers = count;
        s.periodicity = static_cast<uint32_t>(ids.size());
        for (size_t i = 0; i < ids.size(); i++) {
            s.layer_id[i] = ids[i];
        }
        return s;
    };
    const auto layered = [&](uint32_t maxLayers, VAEncMiscParameterTemporalLayerStructure s, Encoder* e) {
        e->config.maxTemporalLayers = maxLayers;
        e->translator = std::make_unique<VkVaH265EncodeTranslator>(e->config);
        e->extra = [s](Picture& p) { p.AddMisc(VAEncMiscParameterTypeTemporalLayerStructure, s); };
        const VAStatus status = e->Encode(Idr(), 1, 0);
        e->extra = nullptr;
        return status;
    };
    {
        Encoder e(0);
        Check(layered(4, structure(3, {2, 1, 2, 0}), &e) == VA_STATUS_SUCCESS, "layers: IDR " + e.error);
        Check((e.packet.h265.info.TemporalId == 0) && (e.packet.parameterSets->h265.sps.sps_max_sub_layers_minus1 == 2) &&
                  (e.packet.parameterSets->h265.vps.vps_max_sub_layers_minus1 == 2) &&
                  (e.packet.parameterSets->h265.spsDecPicBufMgr.max_dec_pic_buffering_minus1[2] ==
                   e.packet.parameterSets->h265.spsDecPicBufMgr.max_dec_pic_buffering_minus1[0]),
              "layers: the VA-built VPS and SPS code three sub-layers");
        // Picture 1, sub-layer 2, from the IDR picture; picture 2, sub-layer 1, from the IDR picture.
        Check(e.Encode(Trail(1, 1, {}), 2, 1, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS, "layers: P1 " + e.error);
        Check((e.packet.h265.info.TemporalId == 2) && (e.packet.h265.setup.TemporalId == 2) &&
                  (e.packet.references[0].info.h265.TemporalId == 0),
              "layers: picture 1 in sub-layer 2");
        Check(e.Encode(Trail(1, 2, {}), 3, 2, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS, "layers: P2 " + e.error);
        Check(e.packet.h265.info.TemporalId == 1, "layers: picture 2 in sub-layer 1");
        // Picture 3, sub-layer 2, from picture 2.
        Check(e.Encode(Trail(1, 3, {}), 2, 3, 3, VA_INVALID_SURFACE, 0, {Va(1, 0), Va(3, 2)}) == VA_STATUS_SUCCESS,
              "layers: P3 " + e.error);
        Check(e.packet.h265.info.TemporalId == 2, "layers: picture 3 in sub-layer 2");
        // Picture 4, sub-layer 0, may not list picture 2 (sub-layer 1).
        Check(e.Encode(Trail(1, 4, {}), 4, 4, 3, VA_INVALID_SURFACE, 0, {Va(1, 0), Va(3, 2)}) == VA_STATUS_ERROR_INVALID_PARAMETER,
              "layers: a sub-layer 0 picture listing a sub-layer 1 picture is refused");
        Check(e.error == "a reference of temporal sub-layer 1 in the lists of a picture of sub-layer 0",
              "layers: the reason " + e.error);
        Check(e.Encode(Trail(1, 4, {}), 4, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS, "layers: P4 " + e.error);
        Check(e.packet.h265.info.TemporalId == 0, "layers: picture 4 in sub-layer 0");
    }
    {
        Encoder e(0);
        Check((layered(2, structure(3, {2, 1, 2, 0}), &e) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "a temporal layer structure of 3 layers; the device codes 2"),
              "layers: more layers than the device codes");
    }
    {
        Encoder e(0);
        Check((layered(4, structure(2, {1, 2}), &e) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "a temporal layer structure naming a layer past its count"),
              "layers: a layer id past the count");
    }
    {
        Encoder e(0);
        Check((layered(4, structure(2, {}), &e) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "a temporal layer structure whose period is not 1 to 32 pictures"),
              "layers: a period of 0");
    }
    {
        // One layer (NVIDIA's devices): the structure of one layer changes nothing.
        Encoder plain(0);
        Encoder one(0);
        Check((plain.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) && (layered(1, structure(1, {0}), &one) == VA_STATUS_SUCCESS) &&
                  (plain.packet.parameterSets->identity == one.packet.parameterSets->identity),
              "layers: one layer keeps the parameter sets");
    }
}

// The device's block sizes: an SPS of a CTB size or transform bounds the device does not code is coded with
// listed ones (the largest CTB not above the client's, else the smallest; the transform bounds clamped), noted,
// and the slice segment addresses follow; a picture whose addresses fall off the device's CTBs, or an SPS with
// no equivalent, is refused with VA_STATUS_ERROR_INVALID_PARAMETER. The device's own sizes leave the SPS as the
// client gave it. Both SPSs here have 32x32 CTBs, 8x8 coding blocks and 4x4 to 32x32 transform blocks.
void TestBlockSizesCoded() {
    const VkVideoEncodeH265TransformBlockSizeFlagsKHR allTbs =
        VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR |
        VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR | VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR;
    const auto make = [](uint32_t packed, VkVideoEncodeH265CtbSizeFlagsKHR ctbs, VkVideoEncodeH265TransformBlockSizeFlagsKHR tbs,
                         Encoder* e) {
        e->config.packedHeaders = packed;
        e->config.h265CtbSizes = ctbs;
        e->config.h265TransformBlockSizes = tbs;
        e->translator = std::make_unique<VkVaH265EncodeTranslator>(e->config);
    };
    const auto twoSlices = [](uint32_t secondAddress) {
        SliceParams second = Idr();
        second.first = false;
        second.address = secondAddress;
        return std::vector<SliceParams>{Idr(), second};
    };
    for (const uint32_t packed : {0u, static_cast<uint32_t>(VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE)}) {
        const std::string what = packed ? "block sizes, packed SPS: " : "block sizes, VA's SPS: ";
        {
            // NVIDIA's sizes (32x32 CTBs, 4x4 to 32x32 transforms): the SPS and the addresses as without device sizes.
            Encoder plain;
            Encoder nvidia;
            make(packed, 0, 0, &plain);
            make(packed, VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR, allTbs, &nvidia);
            Check((plain.Encode(twoSlices(22), 1, 0) == VA_STATUS_SUCCESS) &&
                      (nvidia.Encode(twoSlices(22), 1, 0) == VA_STATUS_SUCCESS),
                  what + "the device's sizes " + plain.error + " | " + nvidia.error);
            const StdVideoH265SequenceParameterSet& a = plain.packet.parameterSets->h265.sps;
            const StdVideoH265SequenceParameterSet& b = nvidia.packet.parameterSets->h265.sps;
            Check(memcmp(&a, &b, sizeof(a)) == 0, what + "the device's sizes leave the SPS unchanged");
            Check(plain.packet.h265.slices[1].slice_segment_address == nvidia.packet.h265.slices[1].slice_segment_address,
                  what + "the device's sizes leave the addresses unchanged");
            Check(!nvidia.HasNote("are coded as"), what + "the device's sizes are not noted");
        }
        {
            // RADV's 64x64 CTBs only, one slice: coded with 64x64 CTBs, noted.
            Encoder e;
            make(packed, VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR, allTbs, &e);
            Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, what + "64x64 CTBs for 32x32 " + e.error);
            Check((e.packet.parameterSets->h265.sps.log2_diff_max_min_luma_coding_block_size == 3) &&
                      e.HasNote("the SPS's 32x32 CTBs, 4x4 to 32x32 transform blocks are coded as 64x64 CTBs, 4x4 to 32x32 "
                                "transform blocks, the sizes the device codes"),
                  what + "the CTB substituted and noted");
        }
        {
            // 16x16 CTBs only: the second slice at the client's address 22 (the third row of 32x32 CTBs, 11 a row)
            // starts at the fifth row of 16x16 CTBs, 22 a row: address 88.
            Encoder e;
            make(packed, VK_VIDEO_ENCODE_H265_CTB_SIZE_16_BIT_KHR, allTbs, &e);
            Check(e.Encode(twoSlices(22), 1, 0) == VA_STATUS_SUCCESS, what + "16x16 CTBs, two slices " + e.error);
            Check((e.packet.h265.slices.size() == 2) && (e.packet.h265.slices[1].slice_segment_address == 88) &&
                      (e.packet.parameterSets->h265.sps.log2_diff_max_min_luma_transform_block_size == 2),
                  what + "the address converted, the largest transform block within the CTB");
        }
        {
            // 64x64 CTBs only: address 22 (y 64) converts to 6; address 11 (y 32) is not on a 64x64 CTB.
            Encoder e;
            make(packed, VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR, allTbs, &e);
            Check((e.Encode(twoSlices(22), 1, 0) == VA_STATUS_SUCCESS) && (e.packet.h265.slices[1].slice_segment_address == 6),
                  what + "an address on a 64x64 CTB " + e.error);
            Encoder off;
            make(packed, VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR, allTbs, &off);
            Check(
                (off.Encode(twoSlices(11), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                    (off.error == "slice segment address 11 of the SPS's 32x32 CTBs, 4x4 to 32x32 transform blocks is not on a CTB "
                                  "of the device's 64x64 CTBs, 4x4 to 32x32 transform blocks"),
                what + "an address off the device's CTBs is refused " + off.error);
        }
        {
            // Transform blocks of 4x4 to 16x16: the largest clamped to 16x16.
            Encoder e;
            make(packed, VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR, allTbs & ~VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR,
                 &e);
            Check((e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) &&
                      (e.packet.parameterSets->h265.sps.log2_diff_max_min_luma_transform_block_size == 2),
                  what + "the largest transform block clamped " + e.error);
        }
        {
            // Transform blocks of 8x8 and up with 8x8 coding blocks: no smallest transform below the coding block.
            Encoder e;
            make(packed, VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR, allTbs & ~VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR,
                 &e);
            Check(
                (e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                    (e.error == "the SPS's 32x32 CTBs, 4x4 to 32x32 transform blocks have no equivalent among the sizes the device "
                                "codes (32x32 CTBs, 8x8 to 32x32 transform blocks with 8x8 coding blocks)"),
                what + "no equivalent is refused " + e.error);
        }
    }
}

// What the translators' fuzz targets found, each refused now: VA's parameters are wider than the syntax
// they fill.
void TestFuzzFindings() {
    {
        // A list of 21 active entries from VA's slice parameters was written past the Std list's 15.
        Encoder e(0);
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "fuzz: IDR " + e.error);
        SliceParams p1 = Trail(1, 4, {});
        p1.override = true;
        p1.refIdx[0] = 20;
        Check((e.Encode(p1, 2, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "more than 15 active references in a list"),
              "fuzz: 21 active entries in list 0 are refused " + e.error);
        Check(e.Encode(Trail(1, 4, {}), 2, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS,
              "fuzz: the next picture after the refusal " + e.error);
    }
    {
        // A reference 2^31 order counts away: the difference overflowed 32 bits, and no reference
        // picture set codes it.
        Encoder e(0);
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "fuzz: IDR " + e.error);
        Check((e.Encode(Trail(1, 4, {}), 2, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, INT32_MIN + 1)}) ==
               VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "a reference picture's order count is farther from the picture's than a reference picture set codes"),
              "fuzz: a reference 2^31 order counts away is refused " + e.error);
        Check((e.Encode(Trail(1, 4, {}), 2, 4, 1, VA_INVALID_SURFACE, 0, {Va(1, 4 - 32769)}) == VA_STATUS_ERROR_INVALID_PARAMETER),
              "fuzz: a reference 32769 order counts back is refused");
    }
    {
        // VA's coding block sizes give the CTB size the packed slice header is parsed with: a size past 64
        // shifted by up to 165 bits.
        Encoder e(VA_ENC_PACKED_HEADER_SLICE);
        e.editSequence = [](VAEncSequenceParameterBufferHEVC& seq) { seq.log2_diff_max_min_luma_coding_block_size = 200; };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "sequence parameters: a block size or the picture size out of its range"),
              "fuzz: a CTB of 2^206 samples is refused " + e.error);
        // The transform block sizes: 3 is the most the syntax codes.
        for (const bool smallest : {true, false}) {
            Encoder t(VA_ENC_PACKED_HEADER_SLICE);
            t.editSequence = [smallest](VAEncSequenceParameterBufferHEVC& seq) {
                (smallest ? seq.log2_min_transform_block_size_minus2 : seq.log2_diff_max_min_transform_block_size) = 4;
            };
            Check((t.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                      (t.error == "sequence parameters: a block size or the picture size out of its range"),
                  "fuzz: a transform block size past its range is refused " + t.error);
        }
    }
    {
        // A slice's cr QP offset of 13, past -12 to 12.
        Encoder e(0);
        e.editPicture = [](VAEncPictureParameterBufferHEVC& pic) { pic.pps_cr_qp_offset = 13; };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error.find("pps_cr_qp_offset 13") != std::string::npos),
              "fuzz: pps_cr_qp_offset 13 is refused " + e.error);
    }
}

void TestUnitsAndRate() {
    Encoder e;
    e.config.rateControl = VA_RC_CBR;
    e.translator = std::make_unique<VkVaH265EncodeTranslator>(e.config);
    Picture p;
    VAEncSequenceParameterBufferHEVC seq = {};
    seq.general_profile_idc = 1;
    seq.general_level_idc = 93;
    seq.intra_period = 30;
    seq.intra_idr_period = 30;
    seq.ip_period = 1;
    seq.bits_per_second = 2000000;
    seq.pic_width_in_luma_samples = 352;
    seq.pic_height_in_luma_samples = 288;
    p.Add(VAEncSequenceParameterBufferType, seq);
    VAEncPictureParameterBufferHEVC pic = {};
    pic.decoded_curr_pic = Va(1, 0);
    for (auto& ref : pic.reference_frames) {
        ref = Invalid();
    }
    pic.pic_init_qp = 26;
    pic.nal_unit_type = kVkVaH265NalIdrWRadl;
    pic.pic_fields.bits.idr_pic_flag = 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    pic.last_picture = HEVC_LAST_PICTURE_EOSTREAM;
    p.Add(VAEncPictureParameterBufferType, pic);
    // An AUD and the parameter sets in the sequence buffer, a prefix SEI before the slice, a suffix
    // SEI after it.
    std::vector<uint8_t> sequence = {0, 0, 0, 1, kVkVaH265NalAud << 1, 1, 0x10};
    for (const std::vector<uint8_t>& unit : {WriteVps(e.sps), WriteSps(e.sps), WritePps(e.pps)}) {
        sequence.insert(sequence.end(), unit.begin(), unit.end());
    }
    p.AddPacked(VAEncPackedHeaderSequence, sequence, 0);
    p.AddPacked(VAEncPackedHeaderRawData, {0, 0, 0, 1, kVkVaH265NalPrefixSei << 1, 1, 0x05, 0x01, 0x00, 0x80}, 0);
    VAEncSliceParameterBufferHEVC slice = {};
    slice.slice_type = 2;
    slice.max_num_merge_cand = 5;
    for (auto& ref : slice.ref_pic_list0) {
        ref = Invalid();
    }
    for (auto& ref : slice.ref_pic_list1) {
        ref = Invalid();
    }
    p.Add(VAEncSliceParameterBufferType, slice);
    uint32_t bits = 0;
    p.AddPacked(VAEncPackedHeaderSlice, WriteSlice(e.sps, e.pps, Idr(), 0, &bits), bits);
    p.AddPacked(VAEncPackedHeaderRawData, {0, 0, 0, 1, kVkVaH265NalSuffixSei << 1, 1, 0x05, 0x01, 0x00, 0x80}, 0);
    std::string error;
    Check(e.translator->Translate(p.Finish(), &e.packet, &error) == VA_STATUS_SUCCESS, "units: IDR " + error);
    const std::vector<enc::EncodeUnit>& prefix = e.packet.prefix;
    Check((prefix.size() == 3) && (prefix[0].kind == enc::EncodeUnit::Kind::Bytes) &&
              (prefix[0].bytes[4] == (kVkVaH265NalAud << 1)) && (prefix[1].kind == enc::EncodeUnit::Kind::ParameterSets) &&
              prefix[1].writeVps && prefix[1].writeSps && prefix[1].writePps &&
              (prefix[2].bytes[4] == (kVkVaH265NalPrefixSei << 1)),
          "units: AUD, the implementation's parameter sets, then the prefix SEI");
    const std::vector<enc::EncodeUnit>& suffix = e.packet.suffix;
    Check((suffix.size() == 2) && (suffix[0].bytes[4] == (kVkVaH265NalSuffixSei << 1)) &&
              (suffix[1].bytes == std::vector<uint8_t>({0, 0, 0, 1, 0x4a, 0x01})),
          "units: the suffix SEI, then the end of bitstream");
    const enc::EncodeRateControl& rc = e.packet.rateControl;
    Check((rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) && (rc.averageBitrate == 2000000) &&
              (rc.control & VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR) && (e.packet.h265.constantQp[0] == 0),
          "units: CBR from the sequence's bitrate, with a reset");
}

void TestUnitPlacement() {
    // Units go where their type allows in the access unit, whatever their buffer order: a suffix SEI
    // sent before the slice header goes after the slice segment; the AUD, VPS, SPS, prefix SEI and PPS
    // sent after it go before it, the PPS into the parameter sets unit the VPS placed.
    Encoder e;
    Picture p;
    VAEncSequenceParameterBufferHEVC seq = {};
    seq.general_profile_idc = 1;
    seq.general_level_idc = 93;
    seq.intra_period = 30;
    seq.intra_idr_period = 30;
    seq.ip_period = 1;
    seq.pic_width_in_luma_samples = 352;
    seq.pic_height_in_luma_samples = 288;
    p.Add(VAEncSequenceParameterBufferType, seq);
    VAEncPictureParameterBufferHEVC pic = {};
    pic.decoded_curr_pic = Va(1, 0);
    for (auto& ref : pic.reference_frames) {
        ref = Invalid();
    }
    pic.pic_init_qp = 26;
    pic.nal_unit_type = kVkVaH265NalIdrWRadl;
    pic.pic_fields.bits.idr_pic_flag = 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    p.Add(VAEncPictureParameterBufferType, pic);
    VAEncSliceParameterBufferHEVC slice = {};
    slice.slice_type = 2;
    slice.max_num_merge_cand = 5;
    for (auto& ref : slice.ref_pic_list0) {
        ref = Invalid();
    }
    for (auto& ref : slice.ref_pic_list1) {
        ref = Invalid();
    }
    p.Add(VAEncSliceParameterBufferType, slice);
    const std::vector<uint8_t> suffixSei = {0, 0, 0, 1, kVkVaH265NalSuffixSei << 1, 1, 0x05, 0x01, 0x00, 0x80};
    p.AddPacked(VAEncPackedHeaderRawData, suffixSei, 0);
    uint32_t bits = 0;
    p.AddPacked(VAEncPackedHeaderSlice, WriteSlice(e.sps, e.pps, Idr(), 0, &bits), bits);
    const std::vector<uint8_t> prefixSei = {0, 0, 0, 1, kVkVaH265NalPrefixSei << 1, 1, 0x05, 0x01, 0x00, 0x80};
    std::vector<uint8_t> sequence = {0, 0, 0, 1, kVkVaH265NalAud << 1, 1, 0x10};
    for (const std::vector<uint8_t>& unit : {WriteVps(e.sps), WriteSps(e.sps), prefixSei, WritePps(e.pps)}) {
        sequence.insert(sequence.end(), unit.begin(), unit.end());
    }
    p.AddPacked(VAEncPackedHeaderSequence, sequence, 0);
    std::string error;
    const VAStatus status = e.translator->Translate(p.Finish(), &e.packet, &error);
    Check(status == VA_STATUS_SUCCESS, "placement: IDR " + error);
    const std::vector<enc::EncodeUnit>& prefix = e.packet.prefix;
    Check((prefix.size() == 3) && (prefix[0].bytes.size() == 7) && (prefix[1].kind == enc::EncodeUnit::Kind::ParameterSets) &&
              prefix[1].writeVps && prefix[1].writeSps && prefix[1].writePps && (prefix[2].bytes == prefixSei),
          "placement: the AUD, the parameter sets with the VPS, SPS and PPS, then the prefix SEI, before the slice segment");
    Check((e.packet.suffix.size() == 1) && (e.packet.suffix[0].bytes == suffixSei), "placement: the suffix SEI after it");
}

// ---- The parsers' edge cases, on RBSPs the test writes ----

// The parsers take the RBSP after the two-byte NAL unit header, without emulation prevention.
std::vector<uint8_t> RbspOf(const VkVaBitWriter& w, size_t keepBytes = SIZE_MAX) {
    std::vector<uint8_t> bytes = w.Bytes();
    if (keepBytes < bytes.size()) {
        bytes.resize(keepBytes);
    }
    return bytes;
}

// The 8 bits after sps_extension_present_flag or pps_extension_present_flag: kNoExtension writes the
// flag 0, kExtensionCut the flag 1 and nothing after it. kRange is the range extension's bit, after which
// range writes its syntax; without range the unit ends there.
constexpr uint32_t kNoExtension = UINT32_MAX;
constexpr uint32_t kExtensionCut = 256;
constexpr uint32_t kRange = 0x80;

void WriteExtension(VkVaBitWriter& w, uint32_t extension, const std::function<void(VkVaBitWriter&)>& range = {}) {
    w.Bit((extension != kNoExtension) ? 1 : 0);
    if (extension == kExtensionCut) {
        return;
    }
    if (extension != kNoExtension) {
        w.Write(8, extension);
        if (extension & kRange) {
            if (!range) {
                return;
            }
            range(w);
        }
    }
    w.TrailingBits();
}

struct EdgeVps {
    uint32_t maxLayersMinus1 = 0;
    uint32_t levelIdc = 93;
    uint32_t numLayerSetsMinus1 = 0;
    bool timing = false;
    uint32_t numUnitsInTick = 1001;
    uint32_t timeScale = 60000;
    uint32_t numHrd = 0;
};

// hrd_parameters(commonInf, 0): with commonInf, NAL and VCL parameters with sub-picture parameters and
// two CPB specifications at a fixed picture rate; without it, a low-delay sub-layer and nothing else.
void WriteEdgeHrd(VkVaBitWriter& w, bool commonInf) {
    if (commonInf) {
        w.Bit(1);        // nal_hrd_parameters_present_flag
        w.Bit(1);        // vcl_hrd_parameters_present_flag
        w.Bit(1);        // sub_pic_hrd_params_present_flag
        w.Write(8, 23);  // tick_divisor_minus2
        w.Write(5, 4);   // du_cpb_removal_delay_increment_length_minus1
        w.Bit(1);        // sub_pic_cpb_params_in_pic_timing_sei_flag
        w.Write(5, 6);   // dpb_output_delay_du_length_minus1
        w.Write(4, 2);   // bit_rate_scale
        w.Write(4, 3);   // cpb_size_scale
        w.Write(4, 1);   // cpb_size_du_scale
        w.Write(5, 23);
        w.Write(5, 23);
        w.Write(5, 23);
        w.Bit(1);  // fixed_pic_rate_general_flag
        w.Ue(0);   // elemental_duration_in_tc_minus1
        w.Ue(1);   // cpb_cnt_minus1
        for (uint32_t layer = 0; layer < 2; layer++) {
            for (uint32_t i = 0; i < 2; i++) {
                w.Ue(1000 + i);  // bit_rate_value_minus1
                w.Ue(2000 + i);  // cpb_size_value_minus1
                w.Ue(300 + i);   // cpb_size_du_value_minus1
                w.Ue(400 + i);   // bit_rate_du_value_minus1
                w.Bit(i);        // cbr_flag
            }
        }
        return;
    }
    w.Bit(0);  // fixed_pic_rate_general_flag
    w.Bit(0);  // fixed_pic_rate_within_cvs_flag
    w.Bit(1);  // low_delay_hrd_flag: no cpb_cnt_minus1
}

std::vector<uint8_t> WriteEdgeVps(const EdgeVps& e) {
    SpsParams ptl;
    ptl.levelIdc = e.levelIdc;
    VkVaBitWriter w;
    w.Write(4, 0);
    w.Bit(1);
    w.Bit(1);
    w.Write(6, e.maxLayersMinus1);
    w.Write(3, 0);
    w.Bit(1);
    w.Write(16, 0xffff);
    WritePtl(w, ptl);
    w.Bit(1);
    w.Ue(4);
    w.Ue(2);
    w.Ue(0);
    w.Write(6, 0);  // vps_max_layer_id
    w.Ue(e.numLayerSetsMinus1);
    for (uint32_t i = 1; i <= e.numLayerSetsMinus1; i++) {
        w.Bit(1);  // layer_id_included_flag[i][0]
    }
    w.Bit(e.timing ? 1 : 0);
    if (e.timing) {
        w.Write(32, e.numUnitsInTick);
        w.Write(32, e.timeScale);
        w.Bit(1);  // vps_poc_proportional_to_timing_flag
        w.Ue(0);   // vps_num_ticks_poc_diff_one_minus1
        w.Ue(e.numHrd);
        for (uint32_t i = 0; (i < e.numHrd) && (i < 2); i++) {
            w.Ue(i);  // hrd_layer_set_idx
            if (i > 0) {
                w.Bit(0);  // cprms_present_flag
            }
            WriteEdgeHrd(w, i == 0);
        }
    }
    WriteExtension(w, kNoExtension);
    return w.Bytes();
}

struct VuiParams {
    bool extendedSar = false;
    bool overscan = false;
    bool colourDescription = false;
    bool chromaLoc = false;
    uint32_t chromaLocTop = 0;
    bool fieldSeq = false;
    bool timing = false;
    uint32_t numUnitsInTick = 1001;
    uint32_t timeScale = 60000;
};

void WriteVui(VkVaBitWriter& w, const VuiParams& v) {
    w.Bit(v.extendedSar ? 1 : 0);  // aspect_ratio_info_present_flag
    if (v.extendedSar) {
        w.Write(8, STD_VIDEO_H265_ASPECT_RATIO_IDC_EXTENDED_SAR);
        w.Write(16, 4);
        w.Write(16, 3);
    }
    w.Bit(v.overscan ? 1 : 0);
    if (v.overscan) {
        w.Bit(1);  // overscan_appropriate_flag
    }
    w.Bit(v.colourDescription ? 1 : 0);  // video_signal_type_present_flag
    if (v.colourDescription) {
        w.Write(3, 5);   // video_format
        w.Bit(1);        // video_full_range_flag
        w.Bit(1);        // colour_description_present_flag
        w.Write(8, 9);   // colour_primaries: BT.2020
        w.Write(8, 16);  // transfer_characteristics: PQ
        w.Write(8, 9);   // matrix_coeffs: BT.2020 non-constant
    }
    w.Bit(v.chromaLoc ? 1 : 0);
    if (v.chromaLoc) {
        w.Ue(v.chromaLocTop);
        w.Ue(1);
    }
    w.Bit(0);  // neutral_chroma_indication_flag
    w.Bit(v.fieldSeq ? 1 : 0);
    w.Bit(0);                 // frame_field_info_present_flag
    w.Bit(0);                 // default_display_window_flag
    w.Bit(v.timing ? 1 : 0);  // vui_timing_info_present_flag
    if (v.timing) {
        w.Write(32, v.numUnitsInTick);
        w.Write(32, v.timeScale);
        w.Bit(0);  // vui_poc_proportional_to_timing_flag
        w.Bit(0);  // vui_hrd_parameters_present_flag
    }
    w.Bit(0);  // bitstream_restriction_flag
}

// An SPS with 8-bit order counts, SAO, no temporal MVP, and the fields the edge cases vary.
struct EdgeSps {
    uint32_t levelIdc = 93;
    uint32_t chromaFormat = 1;
    uint32_t width = 352;
    uint32_t height = 288;
    uint32_t bitDepthLumaMinus8 = 0;
    uint32_t minCbMinus3 = 0;
    uint32_t diffMaxMinCb = 2;
    std::vector<RpsParams> sets;
    uint32_t numSets = UINT32_MAX;         // num_short_term_ref_pic_sets when not sets.size()
    uint32_t numLongTermSps = UINT32_MAX;  // long_term_ref_pics_present_flag with this many candidates
    bool vui = false;
    VuiParams vuiParams;
    uint32_t extension = kNoExtension;
    uint32_t rangeFlags = 0;  // the nine flags of sps_range_extension(), the first in bit 8
    bool rangeCut = false;    // the unit ends before them
};

std::vector<uint8_t> WriteEdgeSps(const EdgeSps& e) {
    SpsParams ptl;
    ptl.levelIdc = e.levelIdc;
    VkVaBitWriter w;
    w.Write(4, 0);
    w.Write(3, 0);
    w.Bit(1);
    WritePtl(w, ptl);
    w.Ue(0);
    w.Ue(e.chromaFormat);
    if (e.chromaFormat == 3) {
        w.Bit(0);  // separate_colour_plane_flag
    }
    w.Ue(e.width);
    w.Ue(e.height);
    w.Bit(0);  // conformance_window_flag
    w.Ue(e.bitDepthLumaMinus8);
    w.Ue(0);
    w.Ue(4);  // log2_max_pic_order_cnt_lsb_minus4
    w.Bit(1);
    w.Ue(4);
    w.Ue(2);
    w.Ue(0);
    w.Ue(e.minCbMinus3);
    w.Ue(e.diffMaxMinCb);
    w.Ue(0);
    w.Ue(3);
    w.Ue(3);
    w.Ue(3);
    w.Bit(0);  // scaling_list_enabled_flag
    w.Bit(1);  // amp_enabled_flag
    w.Bit(1);  // sample_adaptive_offset_enabled_flag
    w.Bit(0);  // pcm_enabled_flag
    const uint32_t numSets = (e.numSets != UINT32_MAX) ? e.numSets : static_cast<uint32_t>(e.sets.size());
    w.Ue(numSets);
    for (size_t i = 0; i < e.sets.size(); i++) {
        WriteRps(w, static_cast<uint32_t>(i), numSets, e.sets[i]);
    }
    w.Bit((e.numLongTermSps != UINT32_MAX) ? 1 : 0);
    if (e.numLongTermSps != UINT32_MAX) {
        w.Ue(e.numLongTermSps);
        for (uint32_t i = 0; (i < e.numLongTermSps) && (i <= STD_VIDEO_H265_MAX_LONG_TERM_REF_PICS_SPS); i++) {
            w.Write(8, i + 1);  // lt_ref_pic_poc_lsb_sps
            w.Bit(i & 1);       // used_by_curr_pic_lt_sps_flag
        }
    }
    w.Bit(0);  // sps_temporal_mvp_enabled_flag
    w.Bit(0);  // strong_intra_smoothing_enabled_flag
    w.Bit(e.vui ? 1 : 0);
    if (e.vui) {
        WriteVui(w, e.vuiParams);
    }
    std::function<void(VkVaBitWriter&)> range;
    if (!e.rangeCut) {
        range = [&e](VkVaBitWriter& writer) { writer.Write(9, e.rangeFlags); };
    }
    WriteExtension(w, e.extension, range);
    return w.Bytes();
}

// pps_range_extension() (7.3.2.3.2).
struct PpsRange {
    uint32_t transformSkipMinus2 = 0;  // log2_max_transform_skip_block_size_minus2, with transform skip only
    bool crossComponentPrediction = false;
    bool chromaQpOffsetList = false;  // one entry
    uint32_t saoScaleLuma = 0;
    uint32_t saoScaleChroma = 0;
};

struct EdgePps {
    int32_t initQpMinus26 = 0;
    bool transformSkip = false;
    bool outputFlagPresent = false;
    bool cuQpDelta = false;
    bool chromaQpOffsets = false;  // pps_slice_chroma_qp_offsets_present_flag
    bool loopFilterAcrossSlices = false;
    bool deblockingControl = false;  // with deblocking_filter_override_enabled_flag
    bool deblockingDisabled = false;
    bool listsModification = false;
    uint32_t parallelMergeMinus2 = 0;
    bool sliceHeaderExtension = false;
    uint32_t extension = kNoExtension;
    PpsRange range;
    bool rangeCut = false;  // the unit ends before the range extension's syntax
};

std::vector<uint8_t> WriteEdgePps(const EdgePps& e) {
    VkVaBitWriter w;
    w.Ue(0);
    w.Ue(0);
    w.Bit(0);  // dependent_slice_segments_enabled_flag
    w.Bit(e.outputFlagPresent ? 1 : 0);
    w.Write(3, 0);
    w.Bit(0);  // sign_data_hiding_enabled_flag
    w.Bit(0);  // cabac_init_present_flag
    w.Ue(0);
    w.Ue(0);
    w.Se(e.initQpMinus26);
    w.Bit(0);  // constrained_intra_pred_flag
    w.Bit(e.transformSkip ? 1 : 0);
    w.Bit(e.cuQpDelta ? 1 : 0);
    if (e.cuQpDelta) {
        w.Ue(2);  // diff_cu_qp_delta_depth
    }
    w.Se(-3);  // pps_cb_qp_offset
    w.Se(4);   // pps_cr_qp_offset
    w.Bit(e.chromaQpOffsets ? 1 : 0);
    w.Bit(0);  // weighted_pred_flag
    w.Bit(0);  // weighted_bipred_flag
    w.Bit(0);  // transquant_bypass_enabled_flag
    w.Bit(0);  // tiles_enabled_flag
    w.Bit(0);  // entropy_coding_sync_enabled_flag
    w.Bit(e.loopFilterAcrossSlices ? 1 : 0);
    w.Bit(e.deblockingControl ? 1 : 0);
    if (e.deblockingControl) {
        w.Bit(1);  // deblocking_filter_override_enabled_flag
        w.Bit(e.deblockingDisabled ? 1 : 0);
        if (!e.deblockingDisabled) {
            w.Se(-2);  // pps_beta_offset_div2
            w.Se(3);   // pps_tc_offset_div2
        }
    }
    w.Bit(0);  // pps_scaling_list_data_present_flag
    w.Bit(e.listsModification ? 1 : 0);
    w.Ue(e.parallelMergeMinus2);
    w.Bit(e.sliceHeaderExtension ? 1 : 0);
    std::function<void(VkVaBitWriter&)> range;
    if (!e.rangeCut) {
        range = [&e](VkVaBitWriter& writer) {
            if (e.transformSkip) {
                writer.Ue(e.range.transformSkipMinus2);
            }
            writer.Bit(e.range.crossComponentPrediction ? 1 : 0);
            writer.Bit(e.range.chromaQpOffsetList ? 1 : 0);
            if (e.range.chromaQpOffsetList) {
                writer.Ue(1);  // diff_cu_chroma_qp_offset_depth
                writer.Ue(0);  // chroma_qp_offset_list_len_minus1
                writer.Se(2);
                writer.Se(-2);
            }
            writer.Ue(e.range.saoScaleLuma);
            writer.Ue(e.range.saoScaleChroma);
        };
    }
    WriteExtension(w, e.extension, range);
    return w.Bytes();
}

// A slice segment header's first syntax elements: the first segment of its picture, PPS 0.
void SliceHead(VkVaBitWriter& w, uint32_t nalType, uint32_t sliceType) {
    w.Bit(1);  // first_slice_segment_in_pic_flag
    if (VkVaH265IsIrap(nalType)) {
        w.Bit(0);  // no_output_of_prior_pics_flag
    }
    w.Ue(0);
    w.Ue(sliceType);
}

// An IDR I slice's header on an EdgeSps and a plain EdgePps, without byte_alignment(): 9 bits.
void IdrHeader(VkVaBitWriter& w, int32_t qpDelta) {
    SliceHead(w, kVkVaH265NalIdrWRadl, STD_VIDEO_H265_SLICE_TYPE_I);
    w.Bit(1);  // slice_sao_luma_flag
    w.Bit(1);  // slice_sao_chroma_flag
    w.Se(qpDelta);
}

std::vector<RpsParams> NegativeSets(uint32_t pictures) {
    RpsParams set;
    for (uint32_t i = 1; i <= pictures; i++) {
        set.s0.push_back({-static_cast<int32_t>(i), true});
    }
    return {set};
}

void TestParameterSetEdges() {
    std::string error;
    // Timing with a tick or a time scale of zero, which 7.4.3.1 and E.3.1 forbid, is refused rather than handed on.
    for (const bool tick : {true, false}) {
        EdgeVps e;
        e.timing = true;
        (tick ? e.numUnitsInTick : e.timeScale) = 0;
        const std::vector<uint8_t> vpsRbsp = WriteEdgeVps(e);
        VkVaH265Vps vps;
        Check(!VkVaParseH265Vps(vpsRbsp.data(), vpsRbsp.size(), &vps, &error),
              std::string("VPS edges: timing with a zero ") + (tick ? "vps_num_units_in_tick" : "vps_time_scale") + " is refused");
        EdgeSps s;
        s.sets = NegativeSets(1);
        s.vui = true;
        s.vuiParams.timing = true;
        (tick ? s.vuiParams.numUnitsInTick : s.vuiParams.timeScale) = 0;
        const std::vector<uint8_t> spsRbsp = WriteEdgeSps(s);
        VkVaH265Sps sps;
        Check(!VkVaParseH265Sps(spsRbsp.data(), spsRbsp.size(), &sps, &error),
              std::string("SPS edges: VUI timing with a zero ") + (tick ? "vui_num_units_in_tick" : "vui_time_scale") +
                  " is refused");
        s.vuiParams.numUnitsInTick = 1001;
        s.vuiParams.timeScale = 60000;
        const std::vector<uint8_t> goodRbsp = WriteEdgeSps(s);
        Check(VkVaParseH265Sps(goodRbsp.data(), goodRbsp.size(), &sps, &error) && (sps.vui.vui_time_scale == 60000),
              "SPS edges: VUI timing " + error);
    }
    {
        VkVaH265Vps vps;
        EdgeVps e;
        e.numLayerSetsMinus1 = 1;
        e.timing = true;
        e.numHrd = 2;
        const std::vector<uint8_t> rbsp = WriteEdgeVps(e);
        const bool parsed = VkVaParseH265Vps(rbsp.data(), rbsp.size(), &vps, &error);
        Check(parsed && (vps.numLayerSetsMinus1 == 1) && (vps.std.vps_time_scale == 60000) && (vps.hrd.size() == 2),
              "VPS edges: two layer sets, timing and two HRDs " + error);
        if (parsed && (vps.hrd.size() == 2)) {
            const VkVaH265Hrd& first = vps.hrd[0];
            Check(first.std.flags.sub_pic_hrd_params_present_flag && (first.std.cpb_size_du_scale == 1) &&
                      (first.std.cpb_cnt_minus1[0] == 1) && (first.std.flags.fixed_pic_rate_within_cvs_flag == 1) &&
                      (first.nal.size() == 1) && (first.vcl.size() == 1) && (first.nal[0].cpb_size_du_value_minus1[1] == 301) &&
                      (first.vcl[0].bit_rate_du_value_minus1[0] == 400) && (first.vcl[0].cbr_flag == 2),
                  "VPS edges: the first HRD's common and sub-picture parameters");
            const VkVaH265Hrd& second = vps.hrd[1];
            Check(!second.std.flags.nal_hrd_parameters_present_flag && (second.std.flags.low_delay_hrd_flag == 1) &&
                      (second.std.cpb_cnt_minus1[0] == 0) && second.nal.empty() && second.vcl.empty(),
                  "VPS edges: the second HRD without common parameters, low delay");
        }
    }
    {
        VkVaH265Vps vps;
        const std::vector<uint8_t> rbsp = WriteEdgeVps(EdgeVps());
        Check(!VkVaParseH265Vps(rbsp.data(), 3, &vps, &error) && (error == "VPS: cut short"), "VPS edges: cut short");
        EdgeVps layers;
        layers.maxLayersMinus1 = 1;
        const std::vector<uint8_t> two = WriteEdgeVps(layers);
        Check(!VkVaParseH265Vps(two.data(), two.size(), &vps, &error) && (error == "VPS: more than one layer is not encoded"),
              "VPS edges: two layers");
        EdgeVps hrds;
        hrds.timing = true;
        hrds.numHrd = 2;
        const std::vector<uint8_t> many = WriteEdgeVps(hrds);
        Check(!VkVaParseH265Vps(many.data(), many.size(), &vps, &error) && (error == "VPS: cut short or a value out of range"),
              "VPS edges: more HRDs than layer sets");
        EdgeVps level;
        level.levelIdc = 91;
        const std::vector<uint8_t> unlisted = WriteEdgeVps(level);
        Check(!VkVaParseH265Vps(unlisted.data(), unlisted.size(), &vps, &error) &&
                  (error == "VPS: a general_level_idc Table A.8 does not list"),
              "VPS edges: level_idc 91");
    }
    auto parseSps = [&](const EdgeSps& e, VkVaH265Sps* out) {
        const std::vector<uint8_t> rbsp = WriteEdgeSps(e);
        return VkVaParseH265Sps(rbsp.data(), rbsp.size(), out, &error);
    };
    {
        VkVaH265Sps s;
        EdgeSps e;
        e.vui = true;
        e.vuiParams.extendedSar = true;
        e.vuiParams.overscan = true;
        e.vuiParams.colourDescription = true;
        e.vuiParams.chromaLoc = true;
        e.vuiParams.chromaLocTop = 2;
        e.numLongTermSps = 2;
        e.extension = 0;
        const bool parsed = parseSps(e, &s);
        Check(parsed && (s.vui.aspect_ratio_idc == STD_VIDEO_H265_ASPECT_RATIO_IDC_EXTENDED_SAR) && (s.vui.sar_width == 4) &&
                  (s.vui.sar_height == 3) && s.vui.flags.overscan_appropriate_flag && s.vui.flags.video_full_range_flag &&
                  (s.vui.colour_primaries == 9) && (s.vui.transfer_characteristics == 16) && (s.vui.matrix_coeffs == 9) &&
                  (s.vui.chroma_sample_loc_type_top_field == 2) && (s.vui.chroma_sample_loc_type_bottom_field == 1),
              "SPS edges: the VUI's aspect ratio, overscan, colour description and chroma location " + error);
        Check(parsed && (s.std.num_long_term_ref_pics_sps == 2) && (s.longTerm.lt_ref_pic_poc_lsb_sps[1] == 2) &&
                  (s.longTerm.used_by_curr_pic_lt_sps_flag == 2) && s.std.flags.sps_extension_present_flag,
              "SPS edges: long-term candidates and an empty extension");
    }
    for (const uint32_t chromaFormat : {0u, 1u, 2u, 3u}) {
        VkVaH265Sps s;
        EdgeSps e;
        e.chromaFormat = chromaFormat;
        e.extension = kRange;
        Check(parseSps(e, &s) && (static_cast<uint32_t>(s.std.chroma_format_idc) == chromaFormat) &&
                  (s.std.pic_width_in_luma_samples == 352) && s.std.flags.sps_extension_present_flag,
              "SPS edges: chroma_format_idc " + std::to_string(chromaFormat) + " and a range extension that turns nothing on " +
                  error);
    }
    {
        // Sets predicted from the set before them (7.4.8): set 1 from set 0 with deltaRps -1, set 2
        // from set 1 with deltaRps +2, some pictures dropped and some kept unused.
        EdgeSps e;
        RpsParams set0;
        set0.s0 = {{-1, true}, {-3, false}};
        set0.s1 = {{2, true}};
        RpsParams set1;
        set1.inter = true;
        set1.deltaRps = -1;
        set1.used = {true, false, false, true};
        set1.useDelta = {true, false, true, true};
        RpsParams set2;
        set2.inter = true;
        set2.deltaRps = 2;
        set2.used = {true, false, true, true};
        set2.useDelta = {true, true, true, true};
        e.sets = {set0, set1, set2};
        VkVaH265Sps s;
        const bool parsed = parseSps(e, &s);
        Check(parsed && (s.rps.size() == 3), "SPS edges: predicted sets " + error);
        if (parsed && (s.rps.size() == 3)) {
            const VkVaH265Rps& one = s.rps[1];
            Check((one.numNegative == 2) && (one.deltaPocS0[0] == -1) && (one.deltaPocS0[1] == -2) && one.usedS0[0] &&
                      one.usedS0[1] && (one.numPositive == 1) && (one.deltaPocS1[0] == 1) && !one.usedS1[0],
                  "SPS edges: set 1 holds -1, -2 and an unused +1");
            const VkVaH265Rps& two = s.rps[2];
            Check((two.numNegative == 0) && (two.numPositive == 3) && (two.deltaPocS1[0] == 1) && (two.deltaPocS1[1] == 2) &&
                      (two.deltaPocS1[2] == 3) && two.usedS1[0] && two.usedS1[1] && two.usedS1[2],
                  "SPS edges: set 2 holds +1, +2 and +3");
        }
    }
    struct Refusal {
        const char* what;
        EdgeSps sps;
        const char* error;
    };
    std::vector<Refusal> refusals;
    {
        Refusal r = {"a chroma location past 5", EdgeSps(), "SPS: the VUI is cut short or holds a value out of range"};
        r.sps.vui = true;
        r.sps.vuiParams.chromaLoc = true;
        r.sps.vuiParams.chromaLocTop = 6;
        refusals.push_back(r);
    }
    {
        Refusal r = {"field coding", EdgeSps(), "SPS: field coding is not encoded"};
        r.sps.vui = true;
        r.sps.vuiParams.fieldSeq = true;
        refusals.push_back(r);
    }
    {
        Refusal r = {"a 17-bit luma", EdgeSps(), "SPS: cut short or a value out of range"};
        r.sps.bitDepthLumaMinus8 = 9;
        refusals.push_back(r);
    }
    {
        Refusal r = {"65 short-term sets", EdgeSps(), "SPS: cut short or a value out of range"};
        r.sps.numSets = STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS + 1;
        refusals.push_back(r);
    }
    {
        Refusal r = {"a set of 16 pictures", EdgeSps(), "reference picture set: more pictures than a DPB holds"};
        r.sps.sets = NegativeSets(16);
        refusals.push_back(r);
    }
    {
        Refusal r = {"33 long-term candidates", EdgeSps(), "SPS: cut short or a value out of range"};
        r.sps.numLongTermSps = STD_VIDEO_H265_MAX_LONG_TERM_REF_PICS_SPS + 1;
        refusals.push_back(r);
    }
    {
        Refusal r = {"an extension flag cut short", EdgeSps(), "SPS: cut short or a value out of range"};
        r.sps.extension = kExtensionCut;
        refusals.push_back(r);
    }
    for (uint32_t bit = 0; bit < 9; bit++) {
        Refusal r = {"a coding tool of the range extension", EdgeSps(),
                     "SPS: the coding tools of the range extension are not encoded"};
        r.sps.extension = kRange;
        r.sps.rangeFlags = 1u << bit;
        refusals.push_back(r);
    }
    {
        Refusal r = {"a range extension cut short", EdgeSps(), "SPS: cut short or a value out of range"};
        r.sps.extension = kRange;
        r.sps.rangeCut = true;
        refusals.push_back(r);
    }
    for (const uint32_t extension : {0x40u, 0x20u, 0x10u, 0x01u, 0xc0u}) {
        Refusal r = {"another extension", EdgeSps(), "SPS: the multilayer, 3D and screen content extensions are not encoded"};
        r.sps.extension = extension;
        refusals.push_back(r);
    }
    for (uint32_t size : {0u, 350u, 290u}) {
        Refusal r = {"a picture size off the minimum coding block", EdgeSps(),
                     "SPS: the picture size is not a multiple of the minimum coding block"};
        if (size == 290) {
            r.sps.height = size;
        } else {
            r.sps.width = size;
        }
        refusals.push_back(r);
    }
    {
        Refusal r = {"a coding tree block of 128", EdgeSps(), "SPS: a coding tree block larger than 64"};
        r.sps.minCbMinus3 = 3;
        r.sps.diffMaxMinCb = 1;
        r.sps.width = 384;
        r.sps.height = 320;
        refusals.push_back(r);
    }
    {
        Refusal r = {"level_idc 91", EdgeSps(), "SPS: a general_level_idc Table A.8 does not list"};
        r.sps.levelIdc = 91;
        refusals.push_back(r);
    }
    for (const Refusal& r : refusals) {
        VkVaH265Sps s;
        Check(!parseSps(r.sps, &s) && (error == r.error), std::string("SPS edges: ") + r.what + " is refused: " + error);
    }
    {
        VkVaH265Sps s;
        Check(!VkVaParseH265Sps(nullptr, 0, &s, &error) && (error == "SPS: cut short"), "SPS edges: an empty SPS");
    }
    auto parsePps = [&](const EdgePps& e, VkVaH265Pps* out) {
        const std::vector<uint8_t> rbsp = WriteEdgePps(e);
        return VkVaParseH265Pps(rbsp.data(), rbsp.size(), out, &error);
    };
    {
        VkVaH265Pps p;
        EdgePps e;
        e.cuQpDelta = true;
        e.deblockingControl = true;
        e.extension = 0;
        Check(parsePps(e, &p) && (p.std.diff_cu_qp_delta_depth == 2) && p.std.flags.deblocking_filter_override_enabled_flag &&
                  (p.std.pps_beta_offset_div2 == -2) && (p.std.pps_tc_offset_div2 == 3) && (p.std.pps_cb_qp_offset == -3) &&
                  (p.std.pps_cr_qp_offset == 4),
              "PPS edges: a QP delta depth, deblocking control and an empty extension " + error);
        e.deblockingDisabled = true;
        Check(parsePps(e, &p) && p.std.flags.pps_deblocking_filter_disabled_flag && (p.std.pps_beta_offset_div2 == 0),
              "PPS edges: deblocking disabled, without offsets " + error);
        EdgePps qp;
        qp.initQpMinus26 = 26;
        Check(!parsePps(qp, &p) && (error == "PPS: cut short or a value out of range"), "PPS edges: init_qp_minus26 26");
        for (const bool transformSkip : {false, true}) {
            const std::string with = transformSkip ? ", with transform skip " : " ";
            EdgePps range;
            range.transformSkip = transformSkip;
            range.extension = kRange;
            Check(parsePps(range, &p) && p.std.flags.pps_extension_present_flag &&
                      (p.std.flags.transform_skip_enabled_flag == (transformSkip ? 1u : 0u)),
                  "PPS edges: a range extension that turns nothing on" + with + error);
            range.rangeCut = true;
            Check(!parsePps(range, &p) && (error == "PPS: cut short or a value out of range"),
                  "PPS edges: a range extension cut short" + with + error);
            range.rangeCut = false;
            for (uint32_t tool = transformSkip ? 0 : 1; tool < 5; tool++) {
                range.range = PpsRange();
                range.range.transformSkipMinus2 = (tool == 0) ? 1 : 0;
                range.range.crossComponentPrediction = (tool == 1);
                range.range.chromaQpOffsetList = (tool == 2);
                range.range.saoScaleLuma = (tool == 3) ? 1 : 0;
                range.range.saoScaleChroma = (tool == 4) ? 1 : 0;
                Check(!parsePps(range, &p) && (error == "PPS: the coding tools of the range extension are not encoded"),
                      "PPS edges: coding tool " + std::to_string(tool) + " of the range extension is refused" + with + error);
            }
        }
        for (const uint32_t extension : {0x40u, 0x20u, 0x10u, 0x01u, 0xc0u}) {
            EdgePps other;
            other.extension = extension;
            Check(!parsePps(other, &p) && (error == "PPS: the multilayer, 3D and screen content extensions are not encoded"),
                  "PPS edges: another extension is refused: " + error);
        }
        EdgePps cut;
        cut.extension = kExtensionCut;
        Check(!parsePps(cut, &p) && (error == "PPS: cut short or a value out of range"), "PPS edges: an extension flag cut short");
        EdgePps merge;
        merge.parallelMergeMinus2 = 5;
        Check(!parsePps(merge, &p) && (error == "PPS: cut short or a value out of range"),
              "PPS edges: a parallel merge level of 128");
    }
}

void TestSliceHeaderEdges() {
    std::string error;
    auto parseSps = [&](const EdgeSps& e) {
        VkVaH265Sps s;
        const std::vector<uint8_t> rbsp = WriteEdgeSps(e);
        Check(VkVaParseH265Sps(rbsp.data(), rbsp.size(), &s, &error), "slice edges: the SPS " + error);
        return s;
    };
    auto parsePps = [&](const EdgePps& e) {
        VkVaH265Pps p;
        const std::vector<uint8_t> rbsp = WriteEdgePps(e);
        Check(VkVaParseH265Pps(rbsp.data(), rbsp.size(), &p, &error), "slice edges: the PPS " + error);
        return p;
    };
    const VkVaH265Sps none = parseSps(EdgeSps());
    EdgeSps oneSet;
    oneSet.sets = NegativeSets(1);
    const VkVaH265Sps one = parseSps(oneSet);
    EdgeSps eightSet;
    eightSet.sets = NegativeSets(8);
    const VkVaH265Sps eight = parseSps(eightSet);
    EdgeSps fifteenSet;
    fifteenSet.sets = NegativeSets(15);
    const VkVaH265Sps fifteen = parseSps(fifteenSet);
    EdgeSps threeSets;
    threeSets.sets = {NegativeSets(1)[0], NegativeSets(2)[0], NegativeSets(3)[0]};
    const VkVaH265Sps three = parseSps(threeSets);
    const VkVaH265Pps plain = parsePps(EdgePps());

    VkVaH265SliceHeader h;
    auto parse = [&](const std::vector<uint8_t>& rbsp, uint32_t nalType, const VkVaH265Sps& s, const VkVaH265Pps& p) {
        return VkVaParseH265SliceHeader(rbsp.data(), rbsp.size(), nalType, 0, s, p, &h, &error);
    };
    auto refused = [&](const std::vector<uint8_t>& rbsp, uint32_t nalType, const VkVaH265Sps& s, const VkVaH265Pps& p,
                       const char* reason) { return !parse(rbsp, nalType, s, p) && (error == reason); };

    Check(refused({}, kVkVaH265NalIdrWRadl, none, plain, "slice segment header: cut short"), "slice edges: an empty header");
    {
        // A P slice cut short in pic_order_cnt_lsb.
        VkVaBitWriter w;
        SliceHead(w, kVkVaH265NalTrailR, STD_VIDEO_H265_SLICE_TYPE_P);
        w.Write(8, 1);
        w.Bit(1);
        Check(refused(RbspOf(w, 1), kVkVaH265NalTrailR, one, plain, "slice segment header: cut short"),
              "slice edges: cut short in the order count");
    }
    {
        // colour_plane_id, and no slice_sao_chroma_flag, with separate colour planes.
        VkVaH265Sps planes = none;
        planes.std.flags.separate_colour_plane_flag = 1;
        VkVaBitWriter w;
        SliceHead(w, kVkVaH265NalIdrWRadl, STD_VIDEO_H265_SLICE_TYPE_I);
        w.Write(2, 2);  // colour_plane_id
        w.Bit(1);       // slice_sao_luma_flag
        w.Se(0);
        w.TrailingBits();
        Check(parse(RbspOf(w), kVkVaH265NalIdrWRadl, planes, plain) && h.saoLuma && !h.saoChroma && (h.bits == w.BitCount()),
              "slice edges: a colour plane " + error);
    }
    // The slice header's own set (stRpsIdx num_short_term_ref_pic_sets), after a P slice's order count.
    auto ownSet = [&](const VkVaH265Sps& s, const RpsParams& set, bool trailing) {
        VkVaBitWriter w;
        SliceHead(w, kVkVaH265NalTrailR, STD_VIDEO_H265_SLICE_TYPE_P);
        w.Write(8, 9);
        w.Bit(0);  // short_term_ref_pic_set_sps_flag
        WriteRps(w, s.std.num_short_term_ref_pic_sets, s.std.num_short_term_ref_pic_sets, set);
        if (trailing) {
            w.Bit(1);  // slice_sao_luma_flag
            w.Bit(1);  // slice_sao_chroma_flag
            w.Bit(0);  // num_ref_idx_active_override_flag
            w.Ue(0);   // five_minus_max_num_merge_cand
            w.Se(0);
            w.TrailingBits();
        }
        return RbspOf(w);
    };
    {
        RpsParams set;
        set.inter = true;
        set.deltaIdxMinus1 = 1;
        set.deltaRps = -1;
        set.used = {true, true};
        Check(refused(ownSet(one, set, true), kVkVaH265NalTrailR, one, plain,
                      "reference picture set: cut short or a value out of range"),
              "slice edges: delta_idx_minus1 past the SPS's sets");
        set.deltaIdxMinus1 = 0;
        VkVaH265Sps hollow = one;
        hollow.rps.clear();
        Check(refused(ownSet(hollow, set, true), kVkVaH265NalTrailR, hollow, plain,
                      "reference picture set: predicted from a set that is not coded"),
              "slice edges: an SPS whose sets the parser did not read");
    }
    {
        RpsParams set;
        set.inter = true;
        set.deltaRps = -1;
        Check(refused(ownSet(eight, set, false), kVkVaH265NalTrailR, eight, plain, "reference picture set: cut short"),
              "slice edges: a predicted set cut short in its flags");
        set.used.assign(16, true);
        Check(refused(ownSet(fifteen, set, true), kVkVaH265NalTrailR, fifteen, plain,
                      "reference picture set: more pictures than a DPB holds"),
              "slice edges: a predicted set of 16 pictures");
    }
    {
        VkVaBitWriter w;
        SliceHead(w, kVkVaH265NalTrailR, STD_VIDEO_H265_SLICE_TYPE_P);
        w.Write(8, 9);
        w.Bit(0);
        w.Ue(2);  // num_negative_pics
        w.Ue(0);  // num_positive_pics, and nothing after it
        Check(refused(RbspOf(w), kVkVaH265NalTrailR, none, plain, "reference picture set: cut short or a value out of range"),
              "slice edges: an explicit set cut short");
        RpsParams wide;
        wide.s0 = NegativeSets(10)[0].s0;
        for (int32_t i = 1; i <= 6; i++) {
            wide.s1.push_back({i, true});
        }
        Check(refused(ownSet(none, wide, true), kVkVaH265NalTrailR, none, plain,
                      "reference picture set: more pictures than a DPB holds"),
              "slice edges: an explicit set of 10 and 6 pictures");
    }
    {
        // short_term_ref_pic_set_sps_flag with no SPS set, and with an index past the SPS's sets.
        VkVaBitWriter w;
        SliceHead(w, kVkVaH265NalTrailR, STD_VIDEO_H265_SLICE_TYPE_P);
        w.Write(8, 9);
        w.Bit(1);
        w.TrailingBits();
        Check(refused(RbspOf(w), kVkVaH265NalTrailR, none, plain,
                      "slice segment header: selects a reference picture set of an SPS that codes none"),
              "slice edges: an SPS set from an SPS without sets");
        VkVaBitWriter past;
        SliceHead(past, kVkVaH265NalTrailR, STD_VIDEO_H265_SLICE_TYPE_P);
        past.Write(8, 9);
        past.Bit(1);
        past.Write(2, 3);  // short_term_ref_pic_set_idx
        past.TrailingBits();
        Check(refused(RbspOf(past), kVkVaH265NalTrailR, three, plain,
                      "slice segment header: selects a reference picture set the SPS does not code"),
              "slice edges: SPS set 3 of 3");
    }
    {
        // list_entry_l0 3 with NumPicTotalCurr 3.
        EdgePps e;
        e.listsModification = true;
        const VkVaH265Pps mods = parsePps(e);
        VkVaBitWriter w;
        SliceHead(w, kVkVaH265NalTrailR, STD_VIDEO_H265_SLICE_TYPE_P);
        w.Write(8, 9);
        w.Bit(1);
        w.Write(2, 2);  // the SPS set of three pictures
        w.Bit(1);
        w.Bit(1);
        w.Bit(0);       // num_ref_idx_active_override_flag
        w.Bit(1);       // ref_pic_list_modification_flag_l0
        w.Write(2, 3);  // list_entry_l0[0]
        w.Ue(0);
        w.Se(0);
        w.TrailingBits();
        Check(refused(RbspOf(w), kVkVaH265NalTrailR, three, mods, "slice segment header: a list_entry past NumPicTotalCurr"),
              "slice edges: a list entry past the set");
    }
    {
        // slice_segment_header_extension_length and its bytes.
        EdgePps e;
        e.sliceHeaderExtension = true;
        const VkVaH265Pps extension = parsePps(e);
        VkVaBitWriter w;
        IdrHeader(w, 0);
        w.Ue(2);
        w.Write(16, 0xabcd);
        w.TrailingBits();
        Check(parse(RbspOf(w), kVkVaH265NalIdrWRadl, none, extension) && (h.bits == w.BitCount()),
              "slice edges: a slice header extension " + error);
        VkVaBitWriter longer;
        IdrHeader(longer, 0);
        longer.Ue(3);
        longer.Write(16, 0xabcd);
        Check(refused(RbspOf(longer), kVkVaH265NalIdrWRadl, none, extension,
                      "slice segment header: cut short or a value out of range"),
              "slice edges: a slice header extension longer than the header");
    }
    {
        // pic_output_flag, chroma QP offsets, a deblocking override and the loop filter across slices.
        EdgePps e;
        e.outputFlagPresent = true;
        e.chromaQpOffsets = true;
        e.loopFilterAcrossSlices = true;
        e.deblockingControl = true;
        const VkVaH265Pps full = parsePps(e);
        auto header = [&](int32_t cbOffset, bool deblockingDisabled) {
            VkVaBitWriter w;
            SliceHead(w, kVkVaH265NalIdrWRadl, STD_VIDEO_H265_SLICE_TYPE_I);
            w.Bit(0);  // pic_output_flag
            w.Bit(1);
            w.Bit(1);
            w.Se(-3);
            w.Se(cbOffset);
            w.Se(-2);
            w.Bit(1);  // deblocking_filter_override_flag
            w.Bit(deblockingDisabled ? 1 : 0);
            if (!deblockingDisabled) {
                w.Se(1);
                w.Se(-1);
            }
            w.Bit(0);  // slice_loop_filter_across_slices_enabled_flag
            w.TrailingBits();
            return RbspOf(w);
        };
        Check(parse(header(2, false), kVkVaH265NalIdrWRadl, none, full) && !h.picOutput && (h.sliceQpDelta == -3) &&
                  (h.sliceCbQpOffset == 2) && (h.sliceCrQpOffset == -2) && h.deblockingFilterOverride &&
                  !h.deblockingFilterDisabled && (h.betaOffsetDiv2 == 1) && (h.tcOffsetDiv2 == -1) && !h.loopFilterAcrossSlices,
              "slice edges: output, chroma offsets, deblocking and loop filter " + error);
        Check(parse(header(2, true), kVkVaH265NalIdrWRadl, none, full) && h.deblockingFilterDisabled && (h.betaOffsetDiv2 == -2),
              "slice edges: deblocking disabled in the slice, the PPS offsets kept " + error);
        Check(
            refused(header(13, false), kVkVaH265NalIdrWRadl, none, full, "slice segment header: cut short or a value out of range"),
            "slice edges: slice_cb_qp_offset 13");
    }
    {
        // byte_alignment(): the IDR header ends at bit 9.
        VkVaBitWriter ones;
        IdrHeader(ones, 0);
        ones.Bit(1);
        ones.Bit(1);
        Check((ones.BitCount() % 8) != 0, "slice edges: the alignment test needs bits before the byte boundary");
        Check(refused(RbspOf(ones), kVkVaH265NalIdrWRadl, none, plain,
                      "slice segment header: byte_alignment() with a one after its first bit"),
              "slice edges: byte_alignment() with two ones");
        VkVaBitWriter zeros;
        IdrHeader(zeros, 0);
        Check(parse(RbspOf(zeros), kVkVaH265NalIdrWRadl, none, plain) && (h.bits == 16),
              "slice edges: zero padding after the header " + error);
        VkVaBitWriter data;
        IdrHeader(data, 0);
        data.Bit(0);
        data.Bit(1);
        Check(refused(RbspOf(data), kVkVaH265NalIdrWRadl, none, plain,
                      "slice segment header: data after the header that is not byte_alignment()"),
              "slice edges: a one after zero padding");
    }
    for (int32_t qpDelta : {26, -27}) {
        VkVaBitWriter w;
        IdrHeader(w, qpDelta);
        w.TrailingBits();
        Check(refused(RbspOf(w), kVkVaH265NalIdrWRadl, none, plain, "slice segment header: SliceQpY out of range"),
              "slice edges: SliceQpY " + std::to_string(26 + qpDelta));
    }
}

// The translator's and the decoder model's paths the capture tests do not take: an order count lsb
// more than half the range above the previous, a sub-layer non-reference picture used, packed units
// of other layers and sub-layers, a packed end of sequence, the parameter sets of a client that packs
// some or none, buffers missing or short, and the refusals of what a picture's slice segments and
// parameters do not agree on.
void TestTranslatorEdges() {
    const VAStatus refused = VA_STATUS_ERROR_INVALID_PARAMETER;
    {
        Encoder e;
        e.sps.log2MaxPocLsb = 4;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: IDR " + e.error);
        Check(e.Encode(Trail(1, 6, {{-6, true}}), 2, 6) == VA_STATUS_SUCCESS, "edges: P6 " + e.error);
        Check(e.Encode(Trail(1, 12, {{-6, true}}), 3, 12) == VA_STATUS_SUCCESS, "edges: P12 " + e.error);
        Check((e.Encode(Trail(1, 2, {{-6, true}}), 4, 18) == VA_STATUS_SUCCESS) && (e.packet.h265.info.PicOrderCntVal == 18),
              "edges: lsb 2 after 12 wraps forward to 18 " + e.error);
        Check((e.Encode(Trail(1, 14, {{-2, true}}, {{4, false}}), 5, 14) == VA_STATUS_SUCCESS) &&
                  (e.packet.h265.info.PicOrderCntVal == 14) && (e.Dpb() == Surfaces({3, 4})),
              "edges: lsb 14 after 2 wraps back to 14, keeping 18 " + e.error);
        Check(e.Encode(Trail(1, 15, {{-1, true}}, {{3, false}}), 6, 99) == VA_STATUS_SUCCESS, "edges: P15 " + e.error);
        Check(e.HasNote("decoded_curr_pic.pic_order_cnt 99, the slice segment header's order count 15"),
              "edges: VA's order count differs from the slice segment header's");
    }
    {
        Encoder e;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: sub-layer IDR " + e.error);
        Check(e.Encode(Trail(1, 1, {{-1, true}}, {}, kVkVaH265NalTrailN), 2, 1) == VA_STATUS_SUCCESS, "edges: TRAIL_N " + e.error);
        Check((e.Encode(Trail(1, 2, {{-1, true}, {-2, true}}), 3, 2) == refused) &&
                  (e.error == "the reference picture set uses a sub-layer non-reference picture"),
              "edges: a TRAIL_N picture used");
    }
    {
        // The model's lists from slice segment headers the parser never gives.
        VkVaH265DecoderModel model;
        VkVaH265SliceHeader h;
        h.sliceType = STD_VIDEO_H265_SLICE_TYPE_P;
        h.numRefIdxActiveMinus1[0] = 1;
        h.modificationFlag[0] = true;
        h.listEntry[0] = {0};
        VkVaH265RefSets sets;
        sets.stCurrBefore = {0};
        std::vector<uint8_t> lists[2];
        std::string error;
        Check(!model.Lists(h, sets, lists, &error) && (error == "list modification with fewer entries than the active references"),
              "edges: list_entry for one of two active references");
        h.listEntry[0] = {0, 2};
        Check(!model.Lists(h, sets, lists, &error) && (error == "a list_entry past the reference picture set"),
              "edges: list_entry 2 of a two-entry list");
    }
    {
        // VA's sequence parameters with a VUI; the VPS takes the SPS's timing.
        Encoder e(0);
        e.editSequence = [](VAEncSequenceParameterBufferHEVC& seq) {
            seq.vui_parameters_present_flag = 1;
            seq.vui_fields.bits.aspect_ratio_info_present_flag = 1;
            seq.aspect_ratio_idc = 255;
            seq.sar_width = 4;
            seq.sar_height = 3;
            seq.vui_fields.bits.vui_timing_info_present_flag = 1;
            seq.vui_num_units_in_tick = 1001;
            seq.vui_time_scale = 60000;
            seq.vui_fields.bits.bitstream_restriction_flag = 1;
            seq.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
            seq.vui_fields.bits.log2_max_mv_length_horizontal = 15;
            seq.vui_fields.bits.log2_max_mv_length_vertical = 15;
            seq.max_bytes_per_pic_denom = 2;
            seq.max_bits_per_min_cu_denom = 1;
        };
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: unpacked VUI " + e.error);
        const enc::EncodeParameterSetsH265& h = e.packet.parameterSets->h265;
        Check(h.sps.flags.vui_parameters_present_flag && (h.vui.sar_width == 4) && (h.vui.vui_time_scale == 60000) &&
                  h.vui.flags.bitstream_restriction_flag && (h.vui.max_bytes_per_pic_denom == 2) &&
                  h.vps.flags.vps_timing_info_present_flag && (h.vps.vps_time_scale == 60000),
              "edges: the SPS's VUI and the VPS's timing from VA");
        Encoder deep(0);
        deep.editSequence = [](VAEncSequenceParameterBufferHEVC& seq) {
            seq.seq_fields.bits.bit_depth_luma_minus8 = 2;
            seq.seq_fields.bits.bit_depth_chroma_minus8 = 2;
        };
        Check((deep.Encode(Idr(), 1, 0) == refused) &&
                  (deep.error == "the SPS's chroma format or bit depth is not the configuration's"),
              "edges: a 10-bit SPS in a Main context");
        Encoder none(0);
        none.withSequence = false;
        Check((none.Encode(Idr(), 1, 0) == refused) &&
                  (none.error == "an IDR picture without sequence parameters, and no packed SPS"),
              "edges: an unpacked IDR without sequence parameters");
        Encoder first(0);
        Check((first.Encode(Trail(1, 4, {{-4, true}}), 1, 4) == refused) && (first.error == "the PPS's SPS was never given"),
              "edges: an unpacked P before any IDR");
        Encoder weighted(0);
        weighted.pps.weighted = true;
        Check((weighted.Encode(Idr(), 1, 0) == refused) && (weighted.error == "weighted prediction is not encoded"),
              "edges: unpacked weighted prediction");
        Encoder tiles(0);
        tiles.pps.tiles = true;
        Check((tiles.Encode(Idr(), 1, 0) == refused) && (tiles.error == "tiles and wavefront parallel processing are not encoded"),
              "edges: unpacked tiles");
        Encoder dependent(0);
        SliceParams dependentIdr = Idr();
        dependentIdr.dependent = true;
        Check((dependent.Encode(dependentIdr, 1, 0) == refused) && (dependent.error == "dependent slice segments are not encoded"),
              "edges: an unpacked dependent slice segment");
    }
    {
        Encoder noVps;
        noVps.packVps = false;
        Check(noVps.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: no VPS " + noVps.error);
        Check(noVps.HasNote("no VPS: the VPS comes from the SPS"), "edges: the VPS from the SPS");
        // VA's PPS lets slice headers carry deblocking and chroma offsets: VA's slice parameters go with it.
        const uint32_t sequenceOnly = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_MISC;
        Encoder noPps(sequenceOnly);
        noPps.packPps = false;
        Check(noPps.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: no PPS " + noPps.error);
        Check(noPps.HasNote("no packed PPS: the PPS comes from the picture parameters"), "edges: the PPS from VA");
        Encoder large;
        large.sps.width = 416;
        Check(large.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: a picture larger than the context " + large.error);
        Check(large.HasNote("the SPS's picture is larger than the context"), "edges: the larger picture is noted");
        Encoder type;
        type.editPicture = [](VAEncPictureParameterBufferHEVC& pic) { pic.nal_unit_type = kVkVaH265NalIdrNLp; };
        Check(type.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: VA's nal_unit_type differs " + type.error);
        Check(type.HasNote("nal_unit_type 20 in the picture parameters, 19 in the slice segment header"),
              "edges: the slice segment header's nal_unit_type wins");
        Encoder ids(sequenceOnly);
        ids.editPicture = [](VAEncPictureParameterBufferHEVC& pic) { pic.slice_pic_parameter_set_id = 1; };
        Check((ids.Encode(Idr(), 1, 0) == refused) &&
                  (ids.error == "the slice segment header and the picture parameters name different PPS ids"),
              "edges: the slice segment header's PPS is not the picture's");
        Encoder idr;
        idr.editPicture = [](VAEncPictureParameterBufferHEVC& pic) { pic.pic_fields.bits.idr_pic_flag = 0; };
        Check((idr.Encode(Idr(), 1, 0) == refused) &&
                  (idr.error == "the slice segment header and the picture parameters disagree on IDR"),
              "edges: an IDR slice segment in a picture VA calls non-IDR");
        Encoder cbr;
        cbr.config.rateControl = VA_RC_CBR;
        cbr.translator = std::make_unique<VkVaH265EncodeTranslator>(cbr.config);
        Check((cbr.Encode(Idr(), 1, 0) == refused) && (cbr.error == "rate control without a bitrate"),
              "edges: CBR without a bitrate");
        cbr.extra = [](Picture& p) {
            VAEncMiscParameterRateControl rc = {};
            rc.bits_per_second = 3000000;
            rc.target_percentage = 100;
            p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
        };
        Check((cbr.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) &&
                  (cbr.packet.rateControl.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) &&
                  (cbr.packet.rateControl.averageBitrate == 3000000),
              "edges: CBR from a rate control misc buffer " + cbr.error);
    }
    {
        // Packed units the translator refuses: no start code, nuh_layer_id 1 and 32, a slice segment of
        // temporal sub-layer 1.
        const std::vector<std::vector<uint8_t>> units = {
            {0x4e, 0x01, 0x05, 0x01, 0x00, 0x80},
            {0, 0, 0, 1, 0x4e, 0x09, 0x05, 0x01, 0x00, 0x80},
            {0, 0, 0, 1, 0x4f, 0x01, 0x05, 0x01, 0x00, 0x80},
            {0, 0, 0, 1, 0x02, 0x02, 0xaf, 0x00, 0x80},
        };
        const char* reasons[] = {"packed header: the data does not begin with a start code",
                                 "a packed NAL unit of a layer other than the base layer",
                                 "a packed NAL unit of a layer other than the base layer",
                                 "a slice segment of temporal sub-layer 1: the device codes 1"};
        for (size_t i = 0; i < units.size(); i++) {
            Encoder e;
            e.rawUnits = {units[i]};
            Check((e.Encode(Idr(), 1, 0) == refused) && (e.error == reasons[i]), std::string("edges: ") + reasons[i]);
        }
    }
    {
        // A VPS with HRD parameters: the parameter sets carry them.
        Encoder e;
        EdgeVps hrd;
        hrd.numLayerSetsMinus1 = 1;
        hrd.timing = true;
        hrd.numHrd = 1;
        const std::vector<uint8_t> rbsp = WriteEdgeVps(hrd);
        std::vector<uint8_t> vps = {0, 0, 0, 1, kVkVaH265NalVps << 1, 1};
        const std::vector<uint8_t> escaped = VkVaEscapeRbsp(rbsp.data(), rbsp.size());
        vps.insert(vps.end(), escaped.begin(), escaped.end());
        e.rawUnits = {vps};
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: a VPS with HRD parameters " + e.error);
        Check(e.packet.parameterSets->h265.vpsHasHrd && (e.packet.parameterSets->h265.vpsHrd.nal.size() == 1) &&
                  e.HasNote("the VPS codes HRD parameters"),
              "edges: the VPS's HRD parameters");
    }
    {
        // A packed end of sequence after the slice segment: the CRA after it starts over.
        Encoder e;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: EOS IDR " + e.error);
        e.rawUnitsAfter = {{0, 0, 0, 1, kVkVaH265NalEndOfSequence << 1, 1}};
        Check(e.Encode(Trail(1, 4, {{-4, true}}), 2, 4) == VA_STATUS_SUCCESS, "edges: P with an end of sequence " + e.error);
        e.rawUnitsAfter.clear();
        Check((e.Encode(Trail(2, 200, {{-196, false}}, {}, kVkVaH265NalCra), 3, 200) == VA_STATUS_SUCCESS) && e.Dpb().empty() &&
                  (e.packet.h265.info.PicOrderCntVal == 200),
              "edges: the CRA after a packed end of sequence " + e.error);
    }
    {
        // Slice segments of one picture that differ.
        Encoder e;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: segments IDR " + e.error);
        Check(e.Encode(Trail(1, 4, {{-4, true}}), 2, 4) == VA_STATUS_SUCCESS, "edges: segments P " + e.error);
        SliceParams one = Trail(1, 8, {{-4, true}}, {{4, false}});
        SliceParams two = one;
        two.first = false;
        two.address = 50;
        const std::vector<std::pair<std::vector<std::pair<int32_t, bool>>, std::vector<std::pair<int32_t, bool>>>> sets = {
            {{{-4, true}, {-8, false}}, {{4, false}}}, {{{-5, true}}, {{4, false}}}, {{{-4, true}}, {{5, false}}}};
        for (const auto& [s0, s1] : sets) {
            two.rps.s0 = s0;
            two.rps.s1 = s1;
            Check((e.Encode({one, two}, 3, 8) == refused) &&
                      (e.error == "the slice segments of one picture differ in type, order count, PPS or reference picture set"),
                  "edges: slice segments with different reference picture sets");
        }
        SliceParams notFirst = one;
        notFirst.first = false;
        notFirst.address = 50;
        Check((e.Encode(notFirst, 3, 8) == refused) &&
                  (e.error == "the picture's first slice segment is not first_slice_segment_in_pic"),
              "edges: a picture without its first slice segment");
    }
    {
        Encoder e;
        Picture p;
        VAEncPictureParameterBufferHEVC pic = {};
        VAEncSliceParameterBufferHEVC slice = {};
        pic.pic_fields.bits.idr_pic_flag = 1;
        p.Add(VAEncPictureParameterBufferType, pic);
        std::vector<uint8_t> sets = WriteVps(e.sps);
        for (const std::vector<uint8_t>& unit : {WriteSps(e.sps), WritePps(e.pps)}) {
            sets.insert(sets.end(), unit.begin(), unit.end());
        }
        p.AddPacked(VAEncPackedHeaderSequence, sets, 0);
        const VAEncSliceParameterBufferHEVC twoSlices[2] = {slice, slice};
        p.Add(VAEncSliceParameterBufferType, twoSlices[0], 2);
        uint32_t bits = 0;
        p.AddPacked(VAEncPackedHeaderSlice, WriteSlice(e.sps, e.pps, Idr(), 0, &bits), bits);
        Check((e.translator->Translate(p.Finish(), &e.packet, &e.error) == refused) &&
                  (e.error == "the packed slice segment headers and the slice parameters differ in number"),
              "edges: two slice parameters, one packed slice segment header");
        const uint8_t four[4] = {};
        const char* reasons[] = {"sequence parameters: the buffer is too short", "picture parameters: the buffer is too short",
                                 "slice parameters: the buffer is too short"};
        const uint32_t types[] = {VAEncSequenceParameterBufferType, VAEncPictureParameterBufferType, VAEncSliceParameterBufferType};
        for (uint32_t i = 0; i < 3; i++) {
            VkVaEncodeInput input;
            input.buffers.push_back({types[i], sizeof(four), 1, four});
            Check((e.translator->Translate(input, &e.packet, &e.error) == refused) && (e.error == reasons[i]),
                  std::string("edges: ") + reasons[i]);
        }
        VkVaEncodeInput sliceOnly;
        sliceOnly.buffers.push_back({VAEncSliceParameterBufferType, sizeof(slice), 1, reinterpret_cast<const uint8_t*>(&slice)});
        Check((e.translator->Translate(sliceOnly, &e.packet, &e.error) == refused) && (e.error == "no picture parameters"),
              "edges: no picture parameters");
        VkVaEncodeInput pictureOnly;
        pictureOnly.buffers.push_back({VAEncPictureParameterBufferType, sizeof(pic), 1, reinterpret_cast<const uint8_t*>(&pic)});
        Check((e.translator->Translate(pictureOnly, &e.packet, &e.error) == refused) && (e.error == "no slice parameters"),
              "edges: no slice parameters");
    }
}

}  // namespace

// Rolling intra refresh by rows of macroblocks becomes intra refresh per picture partition, in slice
// segments over the picture's CTB rows; ROI becomes the packet's map.
void TestMapsAndRefresh() {
    Encoder e;
    e.config.deltaMap = true;
    e.config.maxIntraRefreshCycle = 64;
    e.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
    e.config.intraRefreshRowHeight = 32;
    e.translator = std::make_unique<VkVaH265EncodeTranslator>(e.config);
    VAEncMiscParameterRIR rir = {};
    rir.rir_flags.bits.enable_rir_row = 1;
    rir.intra_insertion_location = 4;
    rir.intra_insert_size = 2;
    rir.qp_delta_for_inserted_intra = static_cast<uint8_t>(-2);
    e.extra = [&rir](Picture& p) { p.AddMisc(VAEncMiscParameterTypeRIR, rir); };
    Check((e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) && (e.packet.intraRefresh.cycleDuration == 0),
          "refresh: an IDR is coded without refresh " + e.error);
    const VAStatus status = e.Encode(Trail(1, 4, {{-4, true}}), 2, 4, 1);
    Check(status == VA_STATUS_SUCCESS, "refresh: P " + std::to_string(status) + " " + e.error);
    const StdVideoH265SequenceParameterSet& sps = e.packet.parameterSets->h265.sps;
    const uint32_t ctb = 1u << (sps.log2_min_luma_coding_block_size_minus3 + 3 + sps.log2_diff_max_min_luma_coding_block_size);
    const uint32_t widthCtbs = (352 + ctb - 1) / ctb;
    const uint32_t heightCtbs = (288 + ctb - 1) / ctb;
    // 18 macroblock rows in regions of 2 is a cycle of 9, held to the device's 32-pixel rows (9) and to
    // the picture's CTB rows; location 4 is in region 4 * cycle / 18.
    const uint32_t cycle = std::min(9u, heightCtbs);
    const uint32_t index = 4 * cycle / 18;
    const enc::EncodePictureH265& pic = e.packet.h265;
    Check((e.packet.intraRefresh.cycleDuration == cycle) && (e.packet.intraRefresh.index == index) && (pic.slices.size() == cycle),
          "refresh: one slice segment per region, the picture's region " + std::to_string(index));
    // The QP of the segments the cycle does not refresh, and 2 less for the refreshed one.
    const int32_t baseQp = pic.constantQp.empty() ? 0 : pic.constantQp[(index == 0) ? 1 : 0];
    bool layout = (pic.constantQp.size() == cycle);
    for (uint32_t k = 0; layout && (k < cycle); k++) {
        const StdVideoEncodeH265SliceSegmentHeader& slice = pic.slices[k];
        layout = (slice.slice_segment_address == (k * heightCtbs / cycle) * widthCtbs) &&
                 (slice.flags.first_slice_segment_in_pic_flag == ((k == 0) ? 1u : 0u)) &&
                 !slice.flags.dependent_slice_segment_flag &&
                 (slice.slice_type == ((k == index) ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P)) &&
                 (pic.constantQp[k] == baseQp - ((k == index) ? 2 : 0));
    }
    Check(layout, "refresh: the slice segments split the CTB rows evenly, the refreshed one intra at its QP less 2");
    std::string why;
    Check(VkVaValidatePacket(e.config, e.packet, &why), "refresh: the packet validates " + why);
    Check((e.Encode(Trail(0, 2, {{-2, true}}, {{2, true}}), 3, 2, 1, 2) == VA_STATUS_SUCCESS) &&
              (e.packet.intraRefresh.cycleDuration == 0) && (e.packet.h265.slices.size() == 1),
          "refresh: a B picture is coded without refresh " + e.error);
    rir.intra_insertion_location = 18;
    Check((e.Encode(Trail(1, 8, {{-4, true}}), 4, 8, 2) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
              (e.error == "rolling intra refresh: a location past the picture"),
          "refresh: a location past the picture is refused " + e.error);
}

int main() {
    TestReferencePictureSets();
    TestSpsSets();
    TestListModification();
    TestCraAndEndOfSequence();
    TestOrderCountWrap();
    TestReusedSurface();
    TestRefusals();
    TestFormats();
    TestRangeExtensionsFlags();
    TestUnpacked();
    TestUnpackedSliceFlags();
    TestTransformDepthBound();
    TestMaxSliceSegments();
    TestTemporalLayers();
    TestBlockSizesCoded();
    TestFuzzFindings();
    TestUnitsAndRate();
    TestUnitPlacement();
    TestParameterSetEdges();
    TestSliceHeaderEdges();
    TestTranslatorEdges();
    TestMapsAndRefresh();
    if (g_failures) {
        fprintf(stderr, "vkva-encode-h265-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-encode-h265-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
