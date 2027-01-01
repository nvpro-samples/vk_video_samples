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
 * vkva-encode-h264-test: the H.264 encode translator on VA parameters and packed headers the test
 * writes, device-free. It covers what FFmpeg's encodes do not send: the sliding window at its limit,
 * every memory management control operation, list modification by long-term number and by adding,
 * the list 1 swap, picture order count type 2, frame_num and pic_order_cnt_lsb wraps, a reused
 * reconstructed surface, the output units, a client without packed headers, rate-control requests,
 * the chroma formats and bit depths of each profile, and the refusals, each of which leaves the
 * translator as it was.
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_h264.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "VkVaEncodeBits.h"
#include "VkVaEncodeRate.h"
#include "VkVaEncodeTranslator.h"
#include "VkVaEncodeValidate.h"
#include "VkVaH264Encode.h"
#include "VkVaVideoFormat.h"
#include "vkvideo_encoder/VkVideoEncodeDeltaMap.h"
#include "vkvideo_encoder/VkVideoEncodeFiller.h"
#include "vkvideo_encoder/VkVideoEncodePictureSize.h"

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

// ---- A small H.264 header writer ----

struct SpsParams {
    uint32_t profile = 100;
    uint32_t level = 31;
    uint32_t chromaFormat = 1;  // this and the depths from High on
    bool separatePlanes = false;
    uint32_t lumaMinus8 = 0;
    uint32_t chromaMinus8 = 0;
    uint32_t cropLeft = 0;  // frame_crop_left_offset, frame_crop_right_offset, frame_crop_top_offset and frame_crop_bottom_offset
    uint32_t cropRight = 0;
    uint32_t cropTop = 0;
    uint32_t cropBottom = 0;
    uint32_t log2MaxFrameNum = 8;
    uint32_t pocType = 0;
    uint32_t log2MaxPocLsb = 8;
    uint32_t maxNumRefFrames = 4;
    uint32_t widthMbs = 22;
    uint32_t heightMbs = 18;
    bool scalingMatrix = false;
    bool frameMbsOnly = true;
};

struct PpsParams {
    bool cabac = true;
    bool bottomFieldPicOrder = false;
    uint32_t refIdxL0Default = 0;
    uint32_t refIdxL1Default = 0;
    bool weightedPred = false;
    int32_t initQp = 26;
    bool deblockingControl = true;
};

struct Mmco {
    uint32_t op = 0;
    uint32_t diffPicNumsMinus1 = 0;
    uint32_t longTermPicNum = 0;
    uint32_t longTermFrameIdx = 0;
    uint32_t maxLongTermFrameIdxPlus1 = 0;
};

struct Rplm {
    uint32_t idc = 0;
    uint32_t value = 0;  // abs_diff_pic_num_minus1 or long_term_pic_num
};

struct SliceParams {
    bool idr = false;
    uint32_t nalRefIdc = 1;
    uint32_t sliceType = 0;  // 0 P, 1 B, 2 I
    uint32_t frameNum = 0;
    uint32_t idrPicId = 0;
    uint32_t pocLsb = 0;
    int32_t deltaPocBottom = 0;
    bool override = false;
    uint32_t refIdx[2] = {};
    std::vector<Rplm> rplm[2];
    bool longTermReference = false;
    bool adaptive = false;
    std::vector<Mmco> mmco;
    int32_t qpDelta = 0;
    uint32_t firstMb = 0;
};

std::vector<uint8_t> Nal(uint32_t refIdc, uint32_t type, const VkVaBitWriter& rbsp) {
    std::vector<uint8_t> nal = {0, 0, 0, 1, static_cast<uint8_t>((refIdc << 5) | type)};
    const std::vector<uint8_t> escaped = VkVaEscapeRbsp(rbsp.Bytes().data(), rbsp.Bytes().size());
    nal.insert(nal.end(), escaped.begin(), escaped.end());
    return nal;
}

std::vector<uint8_t> WriteSps(const SpsParams& p) {
    VkVaBitWriter w;
    w.Write(8, p.profile);
    w.Write(8, 0);  // constraint flags, reserved
    w.Write(8, p.level);
    w.Ue(0);  // seq_parameter_set_id
    if (p.profile >= 100) {
        w.Ue(p.chromaFormat);
        if (p.chromaFormat == 3) {
            w.Bit(p.separatePlanes ? 1 : 0);
        }
        w.Ue(p.lumaMinus8);
        w.Ue(p.chromaMinus8);
        w.Bit(0);  // qpprime_y_zero_transform_bypass_flag
        w.Bit(p.scalingMatrix ? 1 : 0);
        if (p.scalingMatrix) {
            for (int i = 0; i < ((p.chromaFormat == 3) ? 12 : 8); i++) {
                w.Bit(0);
            }
        }
    }
    w.Ue(p.log2MaxFrameNum - 4);
    w.Ue(p.pocType);
    if (p.pocType == 0) {
        w.Ue(p.log2MaxPocLsb - 4);
    } else if (p.pocType == 1) {
        w.Bit(1);
        w.Se(0);
        w.Se(0);
        w.Ue(0);
    }
    w.Ue(p.maxNumRefFrames);
    w.Bit(0);  // gaps_in_frame_num_value_allowed_flag
    w.Ue(p.widthMbs - 1);
    w.Ue(p.heightMbs - 1);
    w.Bit(p.frameMbsOnly ? 1 : 0);
    if (!p.frameMbsOnly) {
        w.Bit(0);
    }
    w.Bit(1);  // direct_8x8_inference_flag
    const bool cropped = (p.cropLeft | p.cropRight | p.cropTop | p.cropBottom) != 0;
    w.Bit(cropped ? 1 : 0);  // frame_cropping_flag
    if (cropped) {
        w.Ue(p.cropLeft);
        w.Ue(p.cropRight);
        w.Ue(p.cropTop);
        w.Ue(p.cropBottom);
    }
    w.Bit(0);  // vui_parameters_present_flag
    w.TrailingBits();
    return Nal(3, kVkVaH264NalSps, w);
}

std::vector<uint8_t> WritePps(const PpsParams& p) {
    VkVaBitWriter w;
    w.Ue(0);
    w.Ue(0);
    w.Bit(p.cabac ? 1 : 0);
    w.Bit(p.bottomFieldPicOrder ? 1 : 0);
    w.Ue(0);  // num_slice_groups_minus1
    w.Ue(p.refIdxL0Default);
    w.Ue(p.refIdxL1Default);
    w.Bit(p.weightedPred ? 1 : 0);
    w.Write(2, 0);  // weighted_bipred_idc
    w.Se(p.initQp - 26);
    w.Se(0);
    w.Se(0);  // chroma_qp_index_offset
    w.Bit(p.deblockingControl ? 1 : 0);
    w.Bit(0);
    w.Bit(0);
    w.Bit(1);  // transform_8x8_mode_flag
    w.Bit(0);  // pic_scaling_matrix_present_flag
    w.Se(0);   // second_chroma_qp_index_offset
    w.TrailingBits();
    return Nal(3, kVkVaH264NalPps, w);
}

// The packed slice header: the header bits only, as VA clients pack it; *bits is its bit length.
std::vector<uint8_t> WriteSlice(const SpsParams& sps, const PpsParams& pps, const SliceParams& s, uint32_t* bits) {
    VkVaBitWriter w;
    w.Ue(s.firstMb);
    w.Ue(s.sliceType + 5);
    w.Ue(0);
    w.Write(sps.log2MaxFrameNum, s.frameNum);
    if (s.idr) {
        w.Ue(s.idrPicId);
    }
    if (sps.pocType == 0) {
        w.Write(sps.log2MaxPocLsb, s.pocLsb);
        if (pps.bottomFieldPicOrder) {
            w.Se(s.deltaPocBottom);
        }
    }
    if (s.sliceType == 1) {
        w.Bit(1);  // direct_spatial_mv_pred_flag
    }
    if ((s.sliceType == 0) || (s.sliceType == 1)) {
        w.Bit(s.override ? 1 : 0);
        if (s.override) {
            w.Ue(s.refIdx[0]);
            if (s.sliceType == 1) {
                w.Ue(s.refIdx[1]);
            }
        }
    }
    for (uint32_t x = 0; x < ((s.sliceType == 1) ? 2u : (s.sliceType == 0) ? 1u : 0u); x++) {
        w.Bit(s.rplm[x].empty() ? 0 : 1);
        if (!s.rplm[x].empty()) {
            for (const Rplm& r : s.rplm[x]) {
                w.Ue(r.idc);
                w.Ue(r.value);
            }
            w.Ue(3);
        }
    }
    if (pps.weightedPred && (s.sliceType == 0)) {
        w.Ue(0);  // luma_log2_weight_denom
        w.Ue(0);
        for (uint32_t i = 0; i <= s.refIdx[0]; i++) {
            w.Bit(0);
            w.Bit(0);
        }
    }
    if (s.nalRefIdc != 0) {
        if (s.idr) {
            w.Bit(0);
            w.Bit(s.longTermReference ? 1 : 0);
        } else {
            w.Bit(s.adaptive ? 1 : 0);
            if (s.adaptive) {
                for (const Mmco& m : s.mmco) {
                    w.Ue(m.op);
                    if ((m.op == 1) || (m.op == 3)) {
                        w.Ue(m.diffPicNumsMinus1);
                    }
                    if (m.op == 2) {
                        w.Ue(m.longTermPicNum);
                    }
                    if ((m.op == 3) || (m.op == 6)) {
                        w.Ue(m.longTermFrameIdx);
                    }
                    if (m.op == 4) {
                        w.Ue(m.maxLongTermFrameIdxPlus1);
                    }
                }
                w.Ue(0);
            }
        }
    }
    if (pps.cabac && (s.sliceType != 2)) {
        w.Ue(0);
    }
    w.Se(s.qpDelta);
    if (pps.deblockingControl) {
        w.Ue(0);
        w.Se(0);
        w.Se(0);
    }
    *bits = static_cast<uint32_t>(w.BitCount()) + 8 + 32;  // with the NAL header and the start code
    return Nal(s.nalRefIdc, s.idr ? kVkVaH264NalIdr : kVkVaH264NalSlice, w);
}

// ---- One picture's VA buffers ----

struct Picture {
    std::vector<std::vector<uint8_t>> storage;
    VkVaEncodeInput input;

    template <typename T>
    void Add(uint32_t type, const T& value, uint32_t count = 1) {
        std::vector<uint8_t> bytes(sizeof(T) * count);
        memcpy(bytes.data(), &value, sizeof(T));
        storage.push_back(std::move(bytes));
        VkVaEncodeBuffer buffer;
        buffer.type = type;
        buffer.elementSize = sizeof(T);
        buffer.numElements = count;
        input.buffers.push_back(buffer);
    }
    void AddPacked(uint32_t vaType, const std::vector<uint8_t>& data, uint32_t bits, bool emulation = true) {
        VAEncPackedHeaderParameterBuffer parameters = {};
        parameters.type = vaType;
        parameters.bit_length = bits ? bits : static_cast<uint32_t>(data.size() * 8);
        parameters.has_emulation_bytes = emulation ? 1 : 0;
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

VAPictureH264 Va(VASurfaceID surface, int32_t poc, uint32_t frameIdx = 0, uint32_t flags = 0) {
    VAPictureH264 picture = {};
    picture.picture_id = surface;
    picture.frame_idx = frameIdx;
    picture.flags = flags;
    picture.TopFieldOrderCnt = poc;
    picture.BottomFieldOrderCnt = poc;
    return picture;
}

VAPictureH264 Invalid() {
    VAPictureH264 picture = {};
    picture.picture_id = VA_INVALID_SURFACE;
    picture.flags = VA_PICTURE_H264_INVALID;
    return picture;
}

struct Encoder {
    SpsParams sps;
    PpsParams pps;
    VkVaEncodeConfig config;
    std::unique_ptr<VkVaH264EncodeTranslator> translator;
    enc::EncodePacket packet;
    std::string error;
    // The surface each picture key was reconstructed into, for naming references by surface.
    std::map<uint32_t, VASurfaceID> reconOf;
    // What Encode leaves out, changes or adds: an IDR's sequence parameters and packed PPS, VA's
    // parameters, raw packed units before the slice, and the picture's further slices (their packed
    // headers, with one VA slice parameter element each, zero beyond the first).
    bool withSequence = true;
    bool packPps = true;
    std::function<void(VAEncSequenceParameterBufferH264&)> editSequence;
    std::function<void(VAEncPictureParameterBufferH264&)> editPicture;
    std::function<void(VAEncSliceParameterBufferH264&)> editSlice;
    std::vector<std::vector<uint8_t>> rawUnits;
    std::vector<SliceParams> moreSlices;
    // Further buffers, after the slices.
    std::function<void(Picture&)> extra;

    explicit Encoder(uint32_t packed = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE | VA_ENC_PACKED_HEADER_MISC) {
        config.profile = VAProfileH264High;
        config.packedHeaders = packed;
        config.qualityLevels = 5;
        config.width = 352;
        config.height = 288;
        translator = std::make_unique<VkVaH264EncodeTranslator>(config);
    }
    void Configure(VAProfile profile, uint32_t rtFormat) {
        config.profile = profile;
        config.rtFormat = rtFormat;
        translator = std::make_unique<VkVaH264EncodeTranslator>(config);
    }

    // One picture: packed SPS and PPS with an IDR, the slice header, VA's buffers; the first list
    // entries VA names are l0First and l1First.
    VAStatus Encode(const SliceParams& s, VASurfaceID recon, int32_t poc, VASurfaceID l0First = VA_INVALID_SURFACE,
                    VASurfaceID l1First = VA_INVALID_SURFACE, uint32_t lastPicture = 0,
                    std::vector<VAPictureH264> references = {}) {
        Picture p;
        if (s.idr && withSequence) {
            VAEncSequenceParameterBufferH264 seq = {};
            seq.max_num_ref_frames = sps.maxNumRefFrames;
            seq.picture_width_in_mbs = static_cast<uint16_t>(sps.widthMbs);
            seq.picture_height_in_mbs = static_cast<uint16_t>(sps.heightMbs);
            seq.seq_fields.bits.chroma_format_idc = sps.chromaFormat;
            seq.bit_depth_luma_minus8 = static_cast<uint8_t>(sps.lumaMinus8);
            seq.bit_depth_chroma_minus8 = static_cast<uint8_t>(sps.chromaMinus8);
            seq.seq_fields.bits.frame_mbs_only_flag = 1;
            seq.seq_fields.bits.log2_max_frame_num_minus4 = sps.log2MaxFrameNum - 4;
            seq.seq_fields.bits.pic_order_cnt_type = sps.pocType;
            seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = sps.log2MaxPocLsb - 4;
            seq.seq_fields.bits.direct_8x8_inference_flag = 1;
            seq.level_idc = static_cast<uint8_t>(sps.level);
            seq.intra_period = 30;
            seq.intra_idr_period = 30;
            seq.ip_period = 1;
            if (editSequence) {
                editSequence(seq);
            }
            p.Add(VAEncSequenceParameterBufferType, seq);
        }
        VAEncPictureParameterBufferH264 pic = {};
        pic.CurrPic = Va(recon, poc);
        for (auto& ref : pic.ReferenceFrames) {
            ref = Invalid();
        }
        for (size_t i = 0; i < references.size() && i < 16; i++) {
            pic.ReferenceFrames[i] = references[i];
        }
        pic.coded_buf = 0x40000001;
        pic.frame_num = static_cast<uint16_t>(s.frameNum);
        pic.pic_init_qp = static_cast<uint8_t>(pps.initQp);
        pic.pic_fields.bits.idr_pic_flag = s.idr ? 1 : 0;
        pic.pic_fields.bits.reference_pic_flag = s.nalRefIdc ? 1 : 0;
        pic.pic_fields.bits.entropy_coding_mode_flag = pps.cabac ? 1 : 0;
        pic.pic_fields.bits.deblocking_filter_control_present_flag = pps.deblockingControl ? 1 : 0;
        pic.pic_fields.bits.transform_8x8_mode_flag = 1;
        pic.last_picture = static_cast<uint8_t>(lastPicture);
        if (editPicture) {
            editPicture(pic);
        }
        p.Add(VAEncPictureParameterBufferType, pic);
        if (s.idr && (config.packedHeaders & VA_ENC_PACKED_HEADER_SEQUENCE)) {
            std::vector<uint8_t> headers = WriteSps(sps);
            if (packPps) {
                const std::vector<uint8_t> ppsBytes = WritePps(pps);
                headers.insert(headers.end(), ppsBytes.begin(), ppsBytes.end());
            }
            p.AddPacked(VAEncPackedHeaderSequence, headers, 0);
        }
        for (const std::vector<uint8_t>& unit : rawUnits) {
            p.AddPacked(VAEncPackedHeaderRawData, unit, 0);
        }
        VAEncSliceParameterBufferH264 slice = {};
        slice.slice_type = static_cast<uint8_t>(s.sliceType);
        slice.idr_pic_id = static_cast<uint16_t>(s.idrPicId);
        slice.pic_order_cnt_lsb = static_cast<uint16_t>(s.pocLsb);
        slice.num_ref_idx_active_override_flag = s.override ? 1 : 0;
        slice.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(s.refIdx[0]);
        slice.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(s.refIdx[1]);
        for (auto& ref : slice.RefPicList0) {
            ref = Invalid();
        }
        for (auto& ref : slice.RefPicList1) {
            ref = Invalid();
        }
        if (l0First != VA_INVALID_SURFACE) {
            slice.RefPicList0[0] = Va(l0First, 0);
        }
        if (l1First != VA_INVALID_SURFACE) {
            slice.RefPicList1[0] = Va(l1First, 0);
        }
        slice.slice_qp_delta = static_cast<int8_t>(s.qpDelta);
        if (editSlice) {
            editSlice(slice);
        }
        p.Add(VAEncSliceParameterBufferType, slice, 1 + static_cast<uint32_t>(moreSlices.size()));
        if (config.packedHeaders & VA_ENC_PACKED_HEADER_SLICE) {
            uint32_t bits = 0;
            const std::vector<uint8_t> header = WriteSlice(sps, pps, s, &bits);
            p.AddPacked(VAEncPackedHeaderSlice, header, bits);
            for (const SliceParams& more : moreSlices) {
                const std::vector<uint8_t> next = WriteSlice(sps, pps, more, &bits);
                p.AddPacked(VAEncPackedHeaderSlice, next, bits);
            }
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
    bool HasNote(const std::string& part) const {
        for (const std::string& note : translator->Notes()) {
            if (note.find(part) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    // List x as surfaces.
    std::vector<VASurfaceID> List(uint32_t x) const {
        std::vector<VASurfaceID> surfaces;
        const uint8_t* list = x ? packet.h264.lists.RefPicList1 : packet.h264.lists.RefPicList0;
        const uint32_t count =
            (x ? packet.h264.lists.num_ref_idx_l1_active_minus1 : packet.h264.lists.num_ref_idx_l0_active_minus1) + 1u;
        for (uint32_t i = 0; i < count; i++) {
            surfaces.push_back((list[i] == enc::NoEntry) ? VA_INVALID_SURFACE : SurfaceOf(packet.references[list[i]].picture));
        }
        return surfaces;
    }
    const enc::EncodeReference* Ref(VASurfaceID surface) const {
        for (uint32_t i = 0; i < packet.referenceCount; i++) {
            if (SurfaceOf(packet.references[i].picture) == surface) {
                return &packet.references[i];
            }
        }
        return nullptr;
    }
};

SliceParams Idr() {
    SliceParams s;
    s.idr = true;
    s.sliceType = 2;
    return s;
}

SliceParams P(uint32_t frameNum, uint32_t pocLsb) {
    SliceParams s;
    s.sliceType = 0;
    s.frameNum = frameNum;
    s.pocLsb = pocLsb;
    return s;
}

using Surfaces = std::vector<VASurfaceID>;

void TestSlidingWindow() {
    Encoder e;
    e.sps.maxNumRefFrames = 2;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "sliding window: IDR " + e.error);
    Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "sliding window: P1 " + e.error);
    Check(e.Dpb() == Surfaces{1}, "sliding window: P1 references the IDR");
    Check(e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_SUCCESS, "sliding window: P2 " + e.error);
    Check(e.Dpb() == Surfaces({1, 2}), "sliding window: P2 sees the IDR and P1");
    Check(e.List(0) == Surfaces{2}, "sliding window: P2's list starts with the latest frame");
    Check(e.Encode(P(3, 6), 4, 6, 3) == VA_STATUS_SUCCESS, "sliding window: P3 " + e.error);
    Check(e.Dpb() == Surfaces({2, 3}), "sliding window: the IDR left the DPB when it was full");
    Check(e.packet.h264.setup.FrameNum == 3 && e.packet.h264.setup.PicOrderCnt == 6, "sliding window: P3's setup");
}

void TestMarking() {
    Encoder e;
    e.sps.maxNumRefFrames = 4;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "marking: IDR " + e.error);
    SliceParams p1 = P(1, 2);
    p1.adaptive = true;
    p1.mmco = {{6, 0, 0, 0, 0}};  // MMCO 6 without MMCO 4: no long-term index allowed yet
    Check(e.Encode(p1, 2, 2, 1) == VA_STATUS_ERROR_INVALID_PARAMETER, "marking: MMCO 6 above MaxLongTermFrameIdx is refused");
    p1.mmco = {{4, 0, 0, 0, 2}, {6, 0, 0, 1, 0}};  // MaxLongTermFrameIdx 1, the current picture long-term at index 1
    Check(e.Encode(p1, 2, 2, 1) == VA_STATUS_SUCCESS, "marking: MMCO 4 then 6 " + e.error);
    Check(e.packet.h264.setup.flags.used_for_long_term_reference && (e.packet.h264.setup.long_term_frame_idx == 1),
          "marking: MMCO 6 marks the picture itself long-term");
    // P2: the IDR (picNum 0) to long-term index 0 with MMCO 3; P1 is long-term index 1.
    SliceParams p2 = P(2, 4);
    p2.adaptive = true;
    p2.mmco = {{3, 1, 0, 0, 0}};  // picNumX = 2 - (1 + 1) = 0: the IDR
    Check(e.Encode(p2, 3, 4, 1) == VA_STATUS_SUCCESS, "marking: MMCO 3 " + e.error);
    Check(e.List(0) == Surfaces{1}, "marking: P2's list starts with the IDR, its only short-term reference");
    SliceParams p3 = P(3, 6);
    p3.override = true;
    p3.refIdx[0] = 2;
    Check(e.Encode(p3, 4, 6, 3) == VA_STATUS_SUCCESS, "marking: P3 " + e.error);
    const enc::EncodeReference* idr = e.Ref(1);
    const enc::EncodeReference* p1Ref = e.Ref(2);
    Check(idr && idr->info.h264.flags.used_for_long_term_reference && (idr->info.h264.long_term_frame_idx == 0),
          "marking: the IDR is long-term index 0");
    Check(p1Ref && p1Ref->info.h264.flags.used_for_long_term_reference && (p1Ref->info.h264.long_term_frame_idx == 1),
          "marking: P1 is long-term index 1");
    // P list: short-term by descending PicNum, then long-term by ascending LongTermPicNum.
    Check(e.List(0) == Surfaces({3, 1, 2}), "marking: P3's list is P2, then the long-term IDR and P1");
    // P4: MMCO 2 drops long-term index 0 (the IDR); MMCO 1 drops P2 (picNum 2 = 4 - (1 + 1)).
    SliceParams p4 = P(4, 8);
    p4.adaptive = true;
    p4.mmco = {{2, 0, 0, 0, 0}, {1, 1, 0, 0, 0}};
    Check(e.Encode(p4, 5, 8, 4) == VA_STATUS_SUCCESS, "marking: MMCO 2 and 1 " + e.error);
    SliceParams p5 = P(5, 10);
    Check(e.Encode(p5, 6, 10, 5) == VA_STATUS_SUCCESS, "marking: P5 " + e.error);
    Check(e.Dpb() == Surfaces({2, 4, 5}), "marking: P1 long-term, P3 and P4 remain");
    // P6: MMCO 4 with max index 0 drops every long-term picture.
    SliceParams p6 = P(6, 12);
    p6.adaptive = true;
    p6.mmco = {{4, 0, 0, 0, 0}};
    Check(e.Encode(p6, 7, 12, 6) == VA_STATUS_SUCCESS, "marking: MMCO 4 to none " + e.error);
    SliceParams p7 = P(7, 14);
    Check(e.Encode(p7, 8, 14, 7) == VA_STATUS_SUCCESS, "marking: P7 " + e.error);
    Check(e.Dpb() == Surfaces({4, 5, 6, 7}), "marking: no long-term picture remains");
    // P8 carries MMCO 5: every reference goes, and its own order count and frame_num start over.
    SliceParams p8 = P(8, 16);
    p8.adaptive = true;
    p8.mmco = {{5, 0, 0, 0, 0}};
    Check(e.Encode(p8, 9, 16, 8) == VA_STATUS_SUCCESS, "marking: MMCO 5 " + e.error);
    Check((e.packet.h264.setup.PicOrderCnt == 0), "marking: the MMCO 5 picture's own order count becomes 0");
    SliceParams p9 = P(1, 2);
    Check(e.Encode(p9, 10, 2, 9) == VA_STATUS_SUCCESS, "marking: after MMCO 5 " + e.error);
    Check((e.Dpb() == Surfaces{9}) && (e.Ref(9)->info.h264.FrameNum == 0) && (e.Ref(9)->info.h264.PicOrderCnt == 0),
          "marking: after MMCO 5 the picture is frame_num 0 at order count 0");
    Check(e.packet.h264.info.PicOrderCnt == 2, "marking: order counts continue from the reset");
    // MMCO 1 naming a picture the DPB does not hold.
    SliceParams bad = P(2, 4);
    bad.adaptive = true;
    bad.mmco = {{1, 5, 0, 0, 0}};
    Check(e.Encode(bad, 11, 4, 10) == VA_STATUS_ERROR_INVALID_PARAMETER, "marking: MMCO 1 of an absent picture is refused");
}

void TestListModification() {
    Encoder e;
    e.sps.maxNumRefFrames = 4;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "modification: IDR " + e.error);
    Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "modification: P1");
    Check(e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_SUCCESS, "modification: P2");
    // P3: the initial list is P2, P1, IDR; subtracting 2 from picNumPred 3 puts the IDR (picNum 0)...
    // abs_diff_pic_num_minus1 2 gives 3 - 3 = 0.
    SliceParams p3 = P(3, 6);
    p3.override = true;
    p3.refIdx[0] = 2;
    p3.rplm[0] = {{0, 2}};
    Check(e.Encode(p3, 4, 6, 1) == VA_STATUS_SUCCESS, "modification: subtract " + e.error);
    Check(e.List(0) == Surfaces({1, 3, 2}), "modification: the IDR first, then P2 and P1 in their order");
    // P4: subtract to the IDR (4 - 4 = 0), then add 2 to P2 (0 + 2 = 2).
    SliceParams p4 = P(4, 8);
    p4.override = true;
    p4.refIdx[0] = 1;
    p4.rplm[0] = {{0, 3}, {1, 1}};
    Check(e.Encode(p4, 5, 8, 1) == VA_STATUS_SUCCESS, "modification: subtract then add " + e.error);
    Check(e.List(0) == Surfaces({1, 3}), "modification: the IDR, then P2");
    // A VA RefPicList0[0] that the slice header's list does not start with is refused.
    SliceParams p5 = P(5, 10);
    Check(e.Encode(p5, 6, 10, 2) == VA_STATUS_ERROR_INVALID_PARAMETER, "modification: VA's first entry must match");
    Check(e.Encode(p5, 6, 10, 5) == VA_STATUS_SUCCESS, "modification: the refused picture changed nothing " + e.error);
}

void TestLongTermModification() {
    Encoder e;
    e.sps.maxNumRefFrames = 4;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "long-term modification: IDR " + e.error);
    SliceParams p1 = P(1, 2);
    p1.adaptive = true;
    p1.mmco = {{4, 0, 0, 0, 2}, {6, 0, 0, 1, 0}};  // P1 long-term at index 1
    Check(e.Encode(p1, 2, 2, 1) == VA_STATUS_SUCCESS, "long-term modification: P1 " + e.error);
    // P2: the initial list is the IDR (short-term), then P1 (LongTermPicNum 1); idc 2 moves P1 to the front.
    SliceParams p2 = P(2, 4);
    p2.override = true;
    p2.refIdx[0] = 1;
    p2.rplm[0] = {{2, 1}};
    Check(e.Encode(p2, 3, 4, 2) == VA_STATUS_SUCCESS, "long-term modification: P2 " + e.error);
    Check(e.List(0) == Surfaces({2, 1}), "long-term modification: P1 first, then the IDR");
    // A long-term picture number no long-term picture has is refused.
    SliceParams p3 = P(3, 6);
    p3.override = true;
    p3.refIdx[0] = 1;
    p3.rplm[0] = {{2, 0}};
    Check(e.Encode(p3, 4, 6, 2) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "long-term modification: an absent LongTermPicNum is refused");
}

void TestBLists() {
    Encoder e;
    e.sps.maxNumRefFrames = 4;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "B lists: IDR");
    Check(e.Encode(P(1, 8), 2, 8, 1) == VA_STATUS_SUCCESS, "B lists: P at order count 8");
    SliceParams b = P(2, 4);
    b.sliceType = 1;
    b.nalRefIdc = 0;
    Check(e.Encode(b, 3, 4, 1, 2) == VA_STATUS_SUCCESS, "B lists: B between " + e.error);
    Check((e.List(0) == Surfaces{1}) && (e.List(1) == Surfaces{2}), "B lists: list 0 the past, list 1 the future");
    // A B picture after both references: list 1 would equal list 0, so its first two entries swap.
    SliceParams late = P(2, 12);
    late.sliceType = 1;
    late.nalRefIdc = 0;
    late.override = true;
    late.refIdx[0] = 1;
    late.refIdx[1] = 1;
    Check(e.Encode(late, 4, 12, 2, 1) == VA_STATUS_SUCCESS, "B lists: B after both " + e.error);
    Check((e.List(0) == Surfaces({2, 1})) && (e.List(1) == Surfaces({1, 2})), "B lists: list 1 swaps when it equals list 0");
    Check(!e.packet.h264.info.flags.is_reference && (e.Dpb() == Surfaces({1, 2})), "B lists: non-reference B pictures stay out");
}

void TestOrderCountsAndWraps() {
    // pic_order_cnt_lsb wraps at 16; frame_num wraps at 16.
    Encoder e;
    e.sps.log2MaxPocLsb = 4;
    e.sps.log2MaxFrameNum = 4;
    e.sps.maxNumRefFrames = 2;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "wraps: IDR");
    VASurfaceID previous = 1;
    for (uint32_t n = 1; n < 20; n++) {
        const int32_t poc = static_cast<int32_t>(2 * n);
        const VASurfaceID surface = 2 + (n % 3);
        Check(e.Encode(P(n % 16, poc % 16), surface, poc, previous) == VA_STATUS_SUCCESS,
              "wraps: P " + std::to_string(n) + " " + e.error);
        Check(e.packet.h264.info.PicOrderCnt == poc, "wraps: order count " + std::to_string(poc) + " across the lsb wrap");
        previous = surface;
    }
    // Each picture's list starts with the previous picture across the frame_num wrap (FrameNumWrap):
    // the translator checks it against VA's RefPicList0[0], which names the previous surface.
    Check(e.packet.referenceCount == 2, "wraps: the window holds two frames");

    // Picture order count type 2: twice the frame number, one less for a non-reference picture.
    Encoder t;
    t.sps.pocType = 2;
    Check(t.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "type 2: IDR " + t.error);
    Check(t.Encode(P(1, 0), 2, 2, 1) == VA_STATUS_SUCCESS, "type 2: P1");
    Check(t.packet.h264.info.PicOrderCnt == 2, "type 2: P1 at 2");
    SliceParams nonRef = P(2, 0);
    nonRef.nalRefIdc = 0;
    Check(t.Encode(nonRef, 3, 3, 2) == VA_STATUS_SUCCESS, "type 2: non-reference P");
    Check(t.packet.h264.info.PicOrderCnt == 3, "type 2: a non-reference picture at 2 * frame_num - 1");

    Encoder one;
    one.sps.pocType = 1;
    Check(one.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "type 1 is refused");
}

void TestReusedSurface() {
    Encoder e;
    e.sps.maxNumRefFrames = 2;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "reuse: IDR");
    const uint32_t idrKey = e.packet.setup;
    Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "reuse: P1");
    // P2 reconstructs into surface 1, where the IDR, still a reference, was: the IDR keeps its key,
    // and VA can no longer name it.
    Check(e.Encode(P(2, 4), 1, 4, 2) == VA_STATUS_SUCCESS, "reuse: P2 into the IDR's surface " + e.error);
    const uint32_t p2Key = e.packet.setup;
    Check((e.packet.referenceCount == 2) && (e.packet.references[0].picture == idrKey) && (p2Key != idrKey) &&
              e.HasNote("no longer names"),
          "reuse: the IDR stays a reference under its own key");
    // VA's surface 1 is P2 now.
    Check(e.Encode(P(3, 6), 3, 6, 1) == VA_STATUS_SUCCESS, "reuse: P3 references P2 by surface 1 " + e.error);
    Check((e.Dpb() == Surfaces({2, 1})) && (e.packet.references[1].picture == p2Key), "reuse: the window drops the IDR first");
}

void TestUnitsAndRefusals() {
    Encoder e;
    Picture p;
    // AUD, SPS, PPS, SEI without emulation bytes, then the slice: the prefix keeps the AUD, puts the
    // implementation's parameter sets in the SPS and PPS place, and escapes the SEI.
    VAEncSequenceParameterBufferH264 seq = {};
    seq.max_num_ref_frames = 4;
    seq.picture_width_in_mbs = 22;
    seq.picture_height_in_mbs = 18;
    p.Add(VAEncSequenceParameterBufferType, seq);
    VAEncPictureParameterBufferH264 pic = {};
    pic.CurrPic = Va(1, 0);
    for (auto& ref : pic.ReferenceFrames) {
        ref = Invalid();
    }
    pic.pic_fields.bits.idr_pic_flag = 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    pic.last_picture = H264_LAST_PICTURE_EOSEQ | H264_LAST_PICTURE_EOSTREAM;
    p.Add(VAEncPictureParameterBufferType, pic);
    std::vector<uint8_t> headers = {0, 0, 0, 1, 0x09, 0xf0};
    const std::vector<uint8_t> sps = WriteSps(e.sps);
    const std::vector<uint8_t> pps = WritePps(e.pps);
    headers.insert(headers.end(), sps.begin(), sps.end());
    headers.insert(headers.end(), pps.begin(), pps.end());
    p.AddPacked(VAEncPackedHeaderSequence, headers, 0);
    p.AddPacked(VAEncPackedHeaderRawData, {0, 0, 0, 1, 0x06, 0x05, 0x02, 0x00, 0x00, 0x01, 0x80}, 0, false);
    VAEncSliceParameterBufferH264 slice = {};
    slice.slice_type = 2;
    for (auto& ref : slice.RefPicList0) {
        ref = Invalid();
    }
    for (auto& ref : slice.RefPicList1) {
        ref = Invalid();
    }
    p.Add(VAEncSliceParameterBufferType, slice);
    uint32_t bits = 0;
    p.AddPacked(VAEncPackedHeaderSlice, WriteSlice(e.sps, e.pps, Idr(), &bits), bits);
    Check(e.translator->Translate(p.Finish(), &e.packet, &e.error) == VA_STATUS_SUCCESS, "units: " + e.error);
    const std::vector<enc::EncodeUnit>& prefix = e.packet.prefix;
    Check(prefix.size() == 3, "units: AUD, parameter sets, SEI");
    if (prefix.size() == 3) {
        Check((prefix[0].kind == enc::EncodeUnit::Kind::Bytes) && (prefix[0].bytes.size() == 6), "units: the AUD as written");
        Check((prefix[1].kind == enc::EncodeUnit::Kind::ParameterSets) && prefix[1].writeSps && prefix[1].writePps,
              "units: the implementation's SPS and PPS in their place");
        const std::vector<uint8_t> escaped = {0, 0, 0, 1, 0x06, 0x05, 0x02, 0x00, 0x00, 0x03, 0x01, 0x80};
        Check(prefix[2].bytes == escaped, "units: the SEI gets its emulation prevention byte");
    }
    Check((e.packet.suffix.size() == 2) && (e.packet.suffix[0].bytes.back() == kVkVaH264NalEndOfSequence) &&
              (e.packet.suffix[1].bytes.back() == kVkVaH264NalEndOfStream),
          "units: end of sequence and end of stream from last_picture");

    // Refusals.
    Encoder w;
    w.pps.weightedPred = true;
    Check(w.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refusals: an IDR with weighted prediction in its PPS " + w.error);
    Check(w.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusals: explicit weighted prediction");
    Encoder s;
    s.sps.scalingMatrix = true;
    Check(s.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusals: scaling matrices");
    Encoder f;
    f.sps.frameMbsOnly = false;
    Check(f.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusals: field coding");
    Encoder l;
    SliceParams idrLong = Idr();
    idrLong.longTermReference = true;
    Check(l.Encode(idrLong, 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusals: a long-term IDR");
    Encoder d;
    d.pps.bottomFieldPicOrder = true;
    SliceParams bottom = Idr();
    bottom.deltaPocBottom = 1;
    Check(d.Encode(bottom, 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "refusals: field order counts that differ");
    Encoder r;
    Check(r.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refusals: IDR");
    // A ReferenceFrames entry the marking does not keep is noted and not referenced.
    Check(r.Encode(P(1, 2), 2, 2, 1, VA_INVALID_SURFACE, 0, {Va(1, 0), Va(7, 0)}) == VA_STATUS_SUCCESS,
          "refusals: ReferenceFrames names a surface the marking does not keep " + r.error);
    Check(r.HasNote("ReferenceFrames lists surface 0x7") && (r.List(0) == std::vector<VASurfaceID>{1}),
          "refusals: the surface is noted and not referenced");
}

void TestChromiumHeaders() {
    // Chromium's first picture as its VA encoder sends it (captured): the packed slice header before
    // the SPS and the PPS, each one NAL unit without emulation prevention bytes. The SPS payload holds
    // 00 00 00 and 00 00 01, and log2_max_mv_length_horizontal and _vertical of 16.
    VkVaEncodeConfig config;
    config.profile = VAProfileH264ConstrainedBaseline;
    config.entrypoint = VAEntrypointEncSliceLP;
    config.rateControl = VA_RC_CBR;
    config.packedHeaders = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE | VA_ENC_PACKED_HEADER_SLICE;
    config.qualityLevels = 5;
    config.width = 320;
    config.height = 192;
    VkVaH264EncodeTranslator translator(config);
    Picture p;
    VAEncSequenceParameterBufferH264 seq = {};
    seq.level_idc = 40;
    seq.max_num_ref_frames = 2;
    seq.picture_width_in_mbs = 20;
    seq.picture_height_in_mbs = 12;
    seq.seq_fields.bits.chroma_format_idc = 1;
    seq.seq_fields.bits.frame_mbs_only_flag = 1;
    seq.seq_fields.bits.log2_max_frame_num_minus4 = 7;
    seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 8;
    seq.intra_idr_period = 2048;
    seq.ip_period = 1;
    seq.bits_per_second = 184000;
    p.Add(VAEncSequenceParameterBufferType, seq);
    VAEncPictureParameterBufferH264 pic = {};
    pic.CurrPic = Va(1, 0);
    for (auto& ref : pic.ReferenceFrames) {
        ref = Invalid();
    }
    pic.coded_buf = 0x40000001;
    pic.pic_init_qp = 26;
    pic.num_ref_idx_l0_active_minus1 = 1;
    pic.pic_fields.bits.idr_pic_flag = 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    p.Add(VAEncPictureParameterBufferType, pic);
    VAEncSliceParameterBufferH264 slice = {};
    slice.num_macroblocks = 240;
    slice.slice_type = 2;
    slice.idr_pic_id = 1;
    for (auto& ref : slice.RefPicList0) {
        ref = Invalid();
    }
    for (auto& ref : slice.RefPicList1) {
        ref = Invalid();
    }
    p.Add(VAEncSliceParameterBufferType, slice);
    VAEncMiscParameterRateControl rc = {};
    rc.bits_per_second = 184000;
    rc.target_percentage = 100;
    rc.window_size = 1500;
    rc.initial_qp = 26;
    rc.min_qp = 1;
    rc.max_qp = 42;
    rc.rc_flags.bits.disable_frame_skip = 1;
    p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
    VAEncMiscParameterFrameRate frameRate = {};
    frameRate.framerate = 30;
    p.AddMisc(VAEncMiscParameterTypeFrameRate, frameRate);
    VAEncMiscParameterHRD hrd = {};
    hrd.initial_buffer_fullness = 138000;
    hrd.buffer_size = 276000;
    p.AddMisc(VAEncMiscParameterTypeHRD, hrd);
    p.AddPacked(VAEncPackedHeaderSlice, {0x00, 0x00, 0x00, 0x01, 0x65, 0xb8, 0x00, 0x40, 0x00, 0x78}, 77, false);
    p.AddPacked(VAEncPackedHeaderSequence,
                {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x28, 0x88, 0x89, 0x70, 0xa0, 0xc9, 0x08, 0x00, 0x00, 0x00, 0x08, 0x00,
                 0x00, 0x01, 0xe7, 0x00, 0x00, 0x16, 0x76, 0x00, 0x04, 0x36, 0x2d, 0xef, 0x7c, 0x09, 0xa0, 0x88, 0x46, 0xe0},
                296, false);
    p.AddPacked(VAEncPackedHeaderPicture, {0x00, 0x00, 0x00, 0x01, 0x68, 0xca, 0x8f, 0x20}, 64, false);
    enc::EncodePacket packet;
    std::string error;
    const VAStatus status = translator.Translate(p.Finish(), &packet, &error);
    Check(status == VA_STATUS_SUCCESS, "Chromium: its first picture " + std::to_string(status) + " " + error);
    if (packet.parameterSets) {
        const enc::EncodeParameterSetsH264& h264 = packet.parameterSets->h264;
        Check((h264.sps.profile_idc == STD_VIDEO_H264_PROFILE_IDC_BASELINE) && h264.sps.flags.constraint_set0_flag &&
                  h264.sps.flags.constraint_set1_flag && (h264.sps.level_idc == STD_VIDEO_H264_LEVEL_IDC_4_0),
              "Chromium: constrained baseline, level 4");
        Check((h264.sps.pic_width_in_mbs_minus1 == 19) && (h264.sps.pic_height_in_map_units_minus1 == 11) &&
                  (h264.sps.max_num_ref_frames == 2) && (h264.sps.log2_max_frame_num_minus4 == 7) &&
                  (h264.sps.log2_max_pic_order_cnt_lsb_minus4 == 8),
              "Chromium: the SPS fields before the VUI");
        Check(h264.sps.flags.vui_parameters_present_flag && h264.vui.flags.nal_hrd_parameters_present_flag &&
                  (h264.hrd.bit_rate_value_minus1[0] == 2874) && (h264.hrd.cpb_size_value_minus1[0] == 17249) &&
                  (h264.vui.time_scale == 60) && (h264.vui.max_dec_frame_buffering == 2),
              "Chromium: the VUI and its HRD");
        Check(h264.pps.flags.deblocking_filter_control_present_flag && (h264.pps.num_ref_idx_l0_default_active_minus1 == 1),
              "Chromium: the PPS");
        Check((packet.prefix.size() == 1) && (packet.prefix[0].kind == enc::EncodeUnit::Kind::ParameterSets) &&
                  packet.prefix[0].writeSps && packet.prefix[0].writePps && packet.suffix.empty(),
              "Chromium: the SPS and PPS go before the slice that preceded them in its buffers");
        Check(packet.rateControl.fillerData, "Chromium: CBR with VA's bit stuffing on asks for filler");
    } else {
        Check(false, "Chromium: the packet names its parameter sets");
    }
}

void TestUnitPlacement() {
    // Units go where their type allows in the access unit, whatever their buffer order: filler data
    // sent before the slice header goes after the slice; the AUD, SPS, SEI and PPS sent after it go
    // before it, the PPS into the parameter sets unit the SPS placed; an end of sequence sent after
    // the slice header stays after it.
    Encoder e;
    Picture p;
    VAEncSequenceParameterBufferH264 seq = {};
    seq.max_num_ref_frames = 4;
    seq.picture_width_in_mbs = 22;
    seq.picture_height_in_mbs = 18;
    p.Add(VAEncSequenceParameterBufferType, seq);
    VAEncPictureParameterBufferH264 pic = {};
    pic.CurrPic = Va(1, 0);
    for (auto& ref : pic.ReferenceFrames) {
        ref = Invalid();
    }
    pic.pic_fields.bits.idr_pic_flag = 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    p.Add(VAEncPictureParameterBufferType, pic);
    VAEncSliceParameterBufferH264 slice = {};
    slice.slice_type = 2;
    for (auto& ref : slice.RefPicList0) {
        ref = Invalid();
    }
    for (auto& ref : slice.RefPicList1) {
        ref = Invalid();
    }
    p.Add(VAEncSliceParameterBufferType, slice);
    const std::vector<uint8_t> filler = {0, 0, 0, 1, 0x0c, 0xff, 0x80};
    p.AddPacked(VAEncPackedHeaderRawData, filler, 0, false);
    uint32_t bits = 0;
    p.AddPacked(VAEncPackedHeaderSlice, WriteSlice(e.sps, e.pps, Idr(), &bits), bits);
    const std::vector<uint8_t> sei = {0, 0, 0, 1, 0x06, 0x05, 0x01, 0xaa, 0x80};
    std::vector<uint8_t> headers = {0, 0, 0, 1, 0x09, 0xf0};
    const std::vector<uint8_t> sps = WriteSps(e.sps);
    const std::vector<uint8_t> pps = WritePps(e.pps);
    headers.insert(headers.end(), sps.begin(), sps.end());
    headers.insert(headers.end(), sei.begin(), sei.end());
    headers.insert(headers.end(), pps.begin(), pps.end());
    p.AddPacked(VAEncPackedHeaderSequence, headers, 0);
    const std::vector<uint8_t> endOfSequence = {0, 0, 0, 1, kVkVaH264NalEndOfSequence};
    p.AddPacked(VAEncPackedHeaderRawData, endOfSequence, 0, false);
    const VAStatus status = e.translator->Translate(p.Finish(), &e.packet, &e.error);
    Check(status == VA_STATUS_SUCCESS, "placement: " + e.error);
    const std::vector<enc::EncodeUnit>& prefix = e.packet.prefix;
    Check((prefix.size() == 3) && (prefix[0].bytes.size() == 6) && (prefix[1].kind == enc::EncodeUnit::Kind::ParameterSets) &&
              prefix[1].writeSps && prefix[1].writePps && (prefix[2].bytes == sei),
          "placement: the AUD, the parameter sets with both the SPS and the PPS, then the SEI, before the slice");
    const std::vector<enc::EncodeUnit>& suffix = e.packet.suffix;
    Check((suffix.size() == 2) && (suffix[0].bytes == filler) && (suffix[1].bytes == endOfSequence),
          "placement: the filler data and the end of sequence after the slice");
}

// ---- The parsers on syntax no encoding client writes ----

// An RBSP of a writer's bits.
std::vector<uint8_t> RbspOf(VkVaBitWriter& w) {
    w.TrailingBits();
    return w.Bytes();
}

// A Baseline SPS header up to frame_num's size: profile, constraints, level, id, log2_max_frame_num_minus4 0.
void SpsHead(VkVaBitWriter& w, uint32_t profile, uint32_t constraints, uint32_t level) {
    w.Write(8, profile);
    w.Write(8, constraints);
    w.Write(8, level);
    w.Ue(0);
    if (profile == 244) {
        w.Ue(3);   // chroma_format_idc 4:4:4
        w.Bit(1);  // separate_colour_plane_flag
        w.Ue(0);
        w.Ue(0);
        w.Bit(0);
        w.Bit(0);  // seq_scaling_matrix_present_flag
    }
    w.Ue(0);  // log2_max_frame_num_minus4
}

// The rest of a 352x288 progressive SPS after the order count syntax.
void SpsTail(VkVaBitWriter& w, bool vui) {
    w.Ue(1);  // max_num_ref_frames
    w.Bit(0);
    w.Ue(21);
    w.Ue(17);
    w.Bit(1);  // frame_mbs_only_flag
    w.Bit(1);
    w.Bit(0);  // frame_cropping_flag
    w.Bit(vui ? 1 : 0);
}

void WriteHrd(VkVaBitWriter& w) {
    w.Ue(0);  // cpb_cnt_minus1
    w.Write(4, 1);
    w.Write(4, 2);
    w.Ue(999);
    w.Ue(1999);
    w.Bit(1);  // cbr_flag
    w.Write(5, 23);
    w.Write(5, 23);
    w.Write(5, 23);
    w.Write(5, 24);
}

// A PPS: CAVLC, no FMO unless sliceGroups, one reference each way, the given flags.
std::vector<uint8_t> PpsRbsp(bool bottomFieldPicOrder, uint32_t sliceGroups, bool redundantPicCnt, bool deblockingControl = false) {
    VkVaBitWriter w;
    w.Ue(0);
    w.Ue(0);
    w.Bit(0);
    w.Bit(bottomFieldPicOrder ? 1 : 0);
    w.Ue(sliceGroups);
    if (sliceGroups > 0) {
        w.Ue(0);  // slice_group_map_type
    }
    w.Ue(0);
    w.Ue(0);
    w.Bit(0);
    w.Write(2, 0);
    w.Se(0);
    w.Se(0);
    w.Se(0);
    w.Bit(deblockingControl ? 1 : 0);
    w.Bit(0);
    w.Bit(redundantPicCnt ? 1 : 0);
    return RbspOf(w);
}

void TestSyntaxEdges() {
    std::string error;
    // A VUI with the VCL HRD and every other optional part: the Std VUI keeps the NAL HRD, the VCL one is read past.
    {
        VkVaBitWriter w;
        SpsHead(w, 66, 0xc0, 30);
        w.Ue(0);  // pic_order_cnt_type
        w.Ue(4);
        SpsTail(w, true);
        w.Bit(1);  // aspect_ratio_info_present_flag
        w.Write(8, 255);
        w.Write(16, 4);
        w.Write(16, 3);
        w.Bit(1);  // overscan_info_present_flag
        w.Bit(1);
        w.Bit(1);  // video_signal_type_present_flag
        w.Write(3, 5);
        w.Bit(1);
        w.Bit(1);
        w.Write(8, 1);
        w.Write(8, 1);
        w.Write(8, 1);
        w.Bit(1);  // chroma_loc_info_present_flag
        w.Ue(1);
        w.Ue(1);
        w.Bit(0);  // timing_info_present_flag
        w.Bit(0);  // nal_hrd_parameters_present_flag
        w.Bit(1);  // vcl_hrd_parameters_present_flag
        WriteHrd(w);
        w.Bit(1);  // low_delay_hrd_flag
        w.Bit(1);  // pic_struct_present_flag
        w.Bit(0);  // bitstream_restriction_flag
        const std::vector<uint8_t> rbsp = RbspOf(w);
        VkVaH264Sps sps;
        Check(VkVaParseH264Sps(rbsp.data(), rbsp.size(), &sps, &error), "syntax: a VUI with the VCL HRD " + error);
        Check(sps.vui.flags.vcl_hrd_parameters_present_flag && !sps.vui.flags.nal_hrd_parameters_present_flag && sps.lowDelayHrd &&
                  sps.picStructPresent && (sps.vui.sar_width == 4) && (sps.vui.chroma_sample_loc_type_top_field == 1),
              "syntax: the VUI's fields");
    }
    // VUI timing with a tick or a time scale of zero, which E.2.1 forbids, is refused rather than handed on.
    for (const uint32_t zero : {0u, 1u}) {
        VkVaBitWriter w;
        SpsHead(w, 66, 0xc0, 30);
        w.Ue(0);  // pic_order_cnt_type
        w.Ue(4);
        SpsTail(w, true);
        w.Bit(0);  // aspect_ratio_info_present_flag
        w.Bit(0);  // overscan_info_present_flag
        w.Bit(0);  // video_signal_type_present_flag
        w.Bit(0);  // chroma_loc_info_present_flag
        w.Bit(1);  // timing_info_present_flag
        w.Write(32, (zero == 0) ? 0 : 1001);
        w.Write(32, (zero == 1) ? 0 : 60000);
        w.Bit(1);  // fixed_frame_rate_flag
        w.Bit(0);  // nal_hrd_parameters_present_flag
        w.Bit(0);  // vcl_hrd_parameters_present_flag
        w.Bit(0);  // pic_struct_present_flag
        w.Bit(0);  // bitstream_restriction_flag
        const std::vector<uint8_t> rbsp = RbspOf(w);
        VkVaH264Sps sps;
        Check(!VkVaParseH264Sps(rbsp.data(), rbsp.size(), &sps, &error),
              std::string("syntax: VUI timing with a zero ") + ((zero == 0) ? "num_units_in_tick" : "time_scale") + " is refused");
    }
    // Level 1b: level_idc 11 with constraint_set3_flag in the Baseline profile, which Vulkan's Std cannot state.
    {
        VkVaBitWriter w;
        SpsHead(w, 66, 0x10, 11);
        w.Ue(0);
        w.Ue(4);
        SpsTail(w, false);
        const std::vector<uint8_t> rbsp = RbspOf(w);
        VkVaH264Sps sps;
        Check(!VkVaParseH264Sps(rbsp.data(), rbsp.size(), &sps, &error) && (error.find("1b") != std::string::npos),
              "syntax: level 1b is refused");
    }
    // Picture order count type 1 with a cycle, and a PPS with bottom-field order counts: the slice reads
    // delta_pic_order_cnt[0] and [1].
    VkVaH264Sps poc1;
    {
        VkVaBitWriter w;
        SpsHead(w, 66, 0xc0, 30);
        w.Ue(1);   // pic_order_cnt_type
        w.Bit(0);  // delta_pic_order_always_zero_flag
        w.Se(-2);
        w.Se(1);
        w.Ue(2);  // num_ref_frames_in_pic_order_cnt_cycle
        w.Se(2);
        w.Se(-1);
        SpsTail(w, false);
        const std::vector<uint8_t> rbsp = RbspOf(w);
        Check(VkVaParseH264Sps(rbsp.data(), rbsp.size(), &poc1, &error) && (poc1.offsetForRefFrame == std::vector<int32_t>{2, -1}),
              "syntax: order count type 1 and its cycle " + error);
    }
    {
        const std::vector<uint8_t> ppsRbsp = PpsRbsp(true, 0, true, true);
        VkVaH264Pps pps;
        Check(VkVaParseH264Pps(ppsRbsp.data(), ppsRbsp.size(), &pps, &error), "syntax: PPS with redundant_pic_cnt " + error);
        VkVaBitWriter w;
        w.Ue(0);  // first_mb_in_slice
        w.Ue(7);  // slice_type I
        w.Ue(0);
        w.Write(4, 0);  // frame_num
        w.Ue(0);        // idr_pic_id
        w.Se(-3);       // delta_pic_order_cnt[0]
        w.Se(1);        // delta_pic_order_cnt[1]
        w.Ue(0);        // redundant_pic_cnt
        w.Bit(0);       // no_output_of_prior_pics_flag
        w.Bit(0);       // long_term_reference_flag
        w.Se(0);        // slice_qp_delta
        w.Ue(1);        // disable_deblocking_filter_idc
        const std::vector<uint8_t> rbsp = RbspOf(w);
        VkVaH264SliceHeader h;
        Check(VkVaParseH264SliceHeader(rbsp.data(), rbsp.size(), 3, kVkVaH264NalIdr, poc1, pps, &h, &error) &&
                  (h.deltaPicOrderCnt[0] == -3) && (h.deltaPicOrderCnt[1] == 1),
              "syntax: a slice of order count type 1 " + error);
        Check(!VkVaParseH264SliceHeader(rbsp.data(), rbsp.size(), 3, 2, poc1, pps, &h, &error),
              "syntax: a slice data partition is refused");
        Check(!VkVaParseH264SliceHeader(rbsp.data(), 2, 3, kVkVaH264NalIdr, poc1, pps, &h, &error),
              "syntax: a slice header cut short is refused");
    }
    // Separate colour planes (High 4:4:4 Predictive): the slice reads colour_plane_id.
    {
        VkVaBitWriter w;
        SpsHead(w, 244, 0, 30);
        w.Ue(0);
        w.Ue(4);
        SpsTail(w, false);
        const std::vector<uint8_t> rbsp = RbspOf(w);
        VkVaH264Sps sps;
        Check(VkVaParseH264Sps(rbsp.data(), rbsp.size(), &sps, &error) && sps.std.flags.separate_colour_plane_flag,
              "syntax: separate colour planes " + error);
        const std::vector<uint8_t> ppsRbsp = PpsRbsp(false, 0, false);
        VkVaH264Pps pps;
        VkVaParseH264Pps(ppsRbsp.data(), ppsRbsp.size(), &pps, &error);
        VkVaBitWriter s;
        s.Ue(0);
        s.Ue(7);
        s.Ue(0);
        s.Write(2, 2);  // colour_plane_id
        s.Write(4, 0);
        s.Ue(0);
        s.Write(8, 0);  // pic_order_cnt_lsb
        s.Bit(0);
        s.Bit(0);
        s.Se(0);
        const std::vector<uint8_t> slice = RbspOf(s);
        VkVaH264SliceHeader h;
        Check(VkVaParseH264SliceHeader(slice.data(), slice.size(), 3, kVkVaH264NalIdr, sps, pps, &h, &error),
              "syntax: a slice with colour_plane_id " + error);
    }
    // Refusals and units cut short.
    {
        VkVaBitWriter w;
        SpsHead(w, 66, 0xc0, 30);
        const std::vector<uint8_t> rbsp = RbspOf(w);
        VkVaH264Sps sps;
        Check(!VkVaParseH264Sps(rbsp.data(), rbsp.size(), &sps, &error) && (error.find("ends early") != std::string::npos),
              "syntax: an SPS cut short is refused");
        const std::vector<uint8_t> fmo = PpsRbsp(false, 1, false);
        VkVaH264Pps pps;
        Check(!VkVaParseH264Pps(fmo.data(), fmo.size(), &pps, &error) && (error.find("FMO") != std::string::npos),
              "syntax: slice groups are refused");
        const std::vector<uint8_t> whole = PpsRbsp(false, 0, false);
        Check(!VkVaParseH264Pps(whole.data(), 1, &pps, &error) && (error.find("ends early") != std::string::npos),
              "syntax: a PPS cut short is refused");
    }
    // A list modification Vulkan cannot state, too many marking operations, and SP slices.
    {
        VkVaBitWriter w;
        SpsHead(w, 66, 0xc0, 30);
        w.Ue(0);
        w.Ue(4);
        SpsTail(w, false);
        const std::vector<uint8_t> spsRbsp = RbspOf(w);
        VkVaH264Sps sps;
        VkVaParseH264Sps(spsRbsp.data(), spsRbsp.size(), &sps, &error);
        const std::vector<uint8_t> ppsRbsp = PpsRbsp(false, 0, false);
        VkVaH264Pps pps;
        VkVaParseH264Pps(ppsRbsp.data(), ppsRbsp.size(), &pps, &error);
        const auto pSlice = [](uint32_t type) {
            VkVaBitWriter s;
            s.Ue(0);
            s.Ue(type);
            s.Ue(0);
            s.Write(4, 1);  // frame_num
            s.Write(8, 2);  // pic_order_cnt_lsb
            s.Bit(0);       // num_ref_idx_active_override_flag
            return s;
        };
        VkVaBitWriter multiview = pSlice(5);
        multiview.Bit(1);  // ref_pic_list_modification_flag_l0
        multiview.Ue(4);   // modification_of_pic_nums_idc 4: MVC
        const std::vector<uint8_t> mvc = RbspOf(multiview);
        VkVaH264SliceHeader h;
        Check(!VkVaParseH264SliceHeader(mvc.data(), mvc.size(), 2, kVkVaH264NalSlice, sps, pps, &h, &error) &&
                  (error.find("multiview") != std::string::npos),
              "syntax: a multiview list modification is refused");
        VkVaBitWriter marking = pSlice(5);
        marking.Bit(0);  // no list modification
        marking.Bit(1);  // adaptive_ref_pic_marking_mode_flag
        for (int i = 0; i < 67; i++) {
            marking.Ue(1);  // MMCO 1
            marking.Ue(0);
        }
        marking.Ue(0);
        const std::vector<uint8_t> mmco = RbspOf(marking);
        Check(!VkVaParseH264SliceHeader(mmco.data(), mmco.size(), 2, kVkVaH264NalSlice, sps, pps, &h, &error) &&
                  (error.find("marking operations") != std::string::npos),
              "syntax: more marking operations than a slice holds are refused");
        VkVaBitWriter sp = pSlice(8);  // SP
        sp.Bit(0);
        sp.Se(0);  // slice_qp_delta
        const std::vector<uint8_t> spRbsp = RbspOf(sp);
        Check(!VkVaParseH264SliceHeader(spRbsp.data(), spRbsp.size(), 0, kVkVaH264NalSlice, sps, pps, &h, &error) &&
                  (error.find("SP and SI") != std::string::npos),
              "syntax: SP slices are refused");
    }
}

// Temporal layers: the layer structure, or the client's prefix NAL unit, gives each picture's temporal_id;
// a picture's lists hold no picture of a higher layer; an IDR picture is in layer 0.
void TestTemporalLayers() {
    VAEncMiscParameterTemporalLayerStructure two = {};
    two.number_of_layers = 2;
    two.periodicity = 2;
    two.layer_id[0] = 1;
    two.layer_id[1] = 0;
    const auto start = [&](Encoder* e) {
        e->config.maxTemporalLayers = 2;
        e->translator = std::make_unique<VkVaH264EncodeTranslator>(e->config);
        e->extra = [&two](Picture& p) { p.AddMisc(VAEncMiscParameterTypeTemporalLayerStructure, two); };
        const VAStatus status = e->Encode(Idr(), 1, 0);
        e->extra = nullptr;
        return status;
    };
    {
        // IDR (layer 0), a non-reference picture of layer 1, a picture of layer 0 from the IDR picture.
        Encoder e;
        e.sps.maxNumRefFrames = 2;
        Check(start(&e) == VA_STATUS_SUCCESS, "layers: IDR " + e.error);
        Check((e.packet.h264.info.temporal_id == 0) && (e.packet.h264.setup.temporal_id == 0),
              "layers: the IDR picture in layer 0");
        SliceParams top = P(1, 2);
        top.nalRefIdc = 0;
        Check(e.Encode(top, 2, 2, 1) == VA_STATUS_SUCCESS, "layers: P1 " + e.error);
        Check((e.packet.h264.info.temporal_id == 1) && (e.packet.h264.setup.temporal_id == 1) &&
                  (e.packet.references[0].info.h264.temporal_id == 0),
              "layers: picture 1 in layer 1");
        Check(e.Encode(P(1, 4), 3, 4, 1) == VA_STATUS_SUCCESS, "layers: P2 " + e.error);
        Check(e.packet.h264.info.temporal_id == 0, "layers: picture 2 in layer 0");
    }
    {
        // A layer 1 reference picture in the list of a layer 0 picture.
        Encoder e;
        e.sps.maxNumRefFrames = 2;
        Check(start(&e) == VA_STATUS_SUCCESS, "layers: IDR " + e.error);
        Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "layers: P1 as a reference " + e.error);
        Check((e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "a reference of temporal layer 1 in the lists of a picture of layer 0"),
              "layers: a layer 0 picture listing a layer 1 picture is refused " + e.error);
    }
    {
        // The client's prefix NAL unit names the layer; one that differs from the structure is noted.
        Encoder e;
        e.sps.maxNumRefFrames = 2;
        Check(start(&e) == VA_STATUS_SUCCESS, "layers: IDR " + e.error);
        e.rawUnits = {{0, 0, 0, 1, 0x0e, 0x80, 0x00, 0x00, 0x80}};
        SliceParams top = P(1, 2);
        top.nalRefIdc = 0;
        Check(e.Encode(top, 2, 2, 1) == VA_STATUS_SUCCESS, "layers: P1 with a prefix NAL unit " + e.error);
        Check((e.packet.h264.info.temporal_id == 0) &&
                  e.HasNote("the prefix NAL unit's temporal_id differs from the layer structure's"),
              "layers: the prefix NAL unit's layer, noted");
    }
}

// Rate control per temporal layer: with the client's RateControlExt bitrate flag, a CBR or VBR sequence of
// two or more layers takes one Vulkan rate control layer per temporal layer, each buffer's bitrate and frame
// rate for the layer its temporal_id names, unchanged (VA's per-layer value is Vulkan's per-layer value).
void TestRateLayers() {
    VAEncMiscParameterTemporalLayerStructure two = {};
    two.number_of_layers = 2;
    two.periodicity = 2;
    two.layer_id[0] = 1;
    two.layer_id[1] = 0;
    struct LayerRate {
        uint32_t layer;
        uint32_t bitsPerSecond;
        uint32_t fps;
    };
    const auto encode = [&](uint32_t rcMode, uint32_t rateControlLayers, std::vector<LayerRate> rates, Encoder* e) {
        e->config.rateControl = rcMode;
        e->config.rateControlLayers = rateControlLayers;
        e->config.maxTemporalLayers = 4;
        e->translator = std::make_unique<VkVaH264EncodeTranslator>(e->config);
        e->extra = [&two, rates](Picture& p) {
            p.AddMisc(VAEncMiscParameterTypeTemporalLayerStructure, two);
            for (const LayerRate& r : rates) {
                VAEncMiscParameterRateControl rc = {};
                rc.bits_per_second = r.bitsPerSecond;
                rc.target_percentage = 100;
                rc.rc_flags.bits.temporal_id = r.layer;
                p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
                VAEncMiscParameterFrameRate fps = {};
                fps.framerate = r.fps;
                fps.framerate_flags.bits.temporal_id = r.layer;
                p.AddMisc(VAEncMiscParameterTypeFrameRate, fps);
            }
        };
        const VAStatus status = e->Encode(Idr(), 1, 0);
        e->extra = nullptr;
        return status;
    };
    {
        Encoder e;
        Check(encode(VA_RC_CBR, 4, {{0, 300000, 15}, {1, 600000, 30}}, &e) == VA_STATUS_SUCCESS, "rate layers: CBR " + e.error);
        const enc::EncodeRateControl& rc = e.packet.rateControl;
        Check((rc.layers.size() == 2) && (rc.layers[0].averageBitrate == 300000) && (rc.layers[0].maxBitrate == 300000) &&
                  (rc.layers[1].averageBitrate == 600000) && (rc.layers[1].maxBitrate == 600000) &&
                  (rc.layers[0].frameRateNumerator == 15) && (rc.layers[1].frameRateNumerator == 30) &&
                  (rc.layers[1].frameRateDenominator == 1),
              "rate layers: each layer's bitrate and frame rate as VA gives it");
        Check(rc.dyadicLayers && !rc.fillerData && (rc.averageBitrate == 900000) && (rc.temporalLayers == 2),
              "rate layers: dyadic, no filler, the sum");
    }
    {
        // Without the client's bitrate flag, temporal_id is ignored: one layer, the last buffer's values.
        Encoder e;
        Check(encode(VA_RC_CBR, 1, {{0, 300000, 15}, {1, 600000, 30}}, &e) == VA_STATUS_SUCCESS, "rate layers: no flag " + e.error);
        Check(e.packet.rateControl.layers.empty() && (e.packet.rateControl.averageBitrate == 600000),
              "rate layers: one layer without the flag");
    }
    {
        Encoder e;
        Check(encode(VA_RC_CQP, 4, {{0, 300000, 15}, {1, 600000, 30}}, &e) == VA_STATUS_SUCCESS, "rate layers: CQP " + e.error);
        Check(e.packet.rateControl.layers.empty() && (e.packet.rateControl.temporalLayers == 2),
              "rate layers: none under CQP, which states the two temporal layers");
    }
    {
        Encoder e;
        Check((encode(VA_RC_CBR, 4, {{0, 300000, 15}}, &e) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "rate control without a bitrate for temporal layer 1"),
              "rate layers: a layer without a bitrate " + e.error);
    }
    {
        Encoder e;
        Check((encode(VA_RC_CBR, 4, {{0, 300000, 15}, {2, 600000, 30}}, &e) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "rate control: temporal_id 2 past the 2 layers"),
              "rate layers: a temporal_id past the layers " + e.error);
    }
}

void TestUnpacked() {
    // No packed headers: the SPS and PPS come from VA's buffers, the marking is the sliding window,
    // and the implementation's parameter sets go before every IDR.
    Encoder e(0);
    e.sps.maxNumRefFrames = 1;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "unpacked: IDR " + e.error);
    Check((e.packet.prefix.size() == 1) && (e.packet.prefix[0].kind == enc::EncodeUnit::Kind::ParameterSets),
          "unpacked: the parameter sets before the IDR");
    Check(e.packet.parameterSets->h264.sps.max_num_ref_frames == 1, "unpacked: the SPS from the sequence parameters");
    Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "unpacked: P1 " + e.error);
    Check(e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_SUCCESS, "unpacked: P2 " + e.error);
    Check(e.Dpb() == Surfaces{2}, "unpacked: the sliding window of one frame");
    Check(e.packet.prefix.empty(), "unpacked: no parameter sets before a P picture");
}

void TestUnpackedLists() {
    Encoder e(VA_ENC_PACKED_HEADER_NONE);
    e.sps.maxNumRefFrames = 3;
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "unpacked lists: IDR");
    SliceParams missing = P(1, 2);
    missing.override = true;
    missing.refIdx[0] = 1;
    Check((e.Encode(missing, 2, 2, 1) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
              (e.error == "an active reference is missing from the DPB"),
          "unpacked lists: a second active entry with only the IDR in the DPB");
    Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "unpacked lists: P1");
    Check(e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_SUCCESS, "unpacked lists: P2");

    // The default L0 is [3, 2]. Surface 1 is still in the DPB, but choosing it second
    // requires list modification. The same picture must work on retry with the initial order.
    SliceParams p = P(3, 6);
    p.override = true;
    p.refIdx[0] = 1;
    e.editSlice = [](VAEncSliceParameterBufferH264& slice) { slice.RefPicList0[1] = Va(1, 0); };
    Check((e.Encode(p, 4, 6, 3) == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error.find("RefPicList0[1]") != std::string::npos),
          "unpacked lists: refuse [3, 1] instead of changing the second reference");
    e.editSlice = [](VAEncSliceParameterBufferH264& slice) {
        slice.RefPicList0[1] = Va(2, 2);
        slice.RefPicList0[2] = Va(99, 0);  // inactive
    };
    e.extra = [](Picture& picture) {
        VAEncSliceParameterBufferH264 second = {};
        second.macroblock_address = 198;
        second.pic_order_cnt_lsb = 6;
        second.num_ref_idx_active_override_flag = 1;
        second.num_ref_idx_l0_active_minus1 = 1;
        second.RefPicList0[0] = Va(3, 4);
        second.RefPicList0[1] = Va(1, 0);
        picture.Add(VAEncSliceParameterBufferType, second);
    };
    Check((e.Encode(p, 4, 6, 3) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
              (e.error.find("RefPicList0[1] of slice 1") != std::string::npos),
          "unpacked lists: a later slice cannot select a different reference");
    e.extra = {};
    Check((e.Encode(p, 4, 6, 3) == VA_STATUS_SUCCESS) && (e.List(0) == Surfaces({3, 2})) && (e.Dpb() == Surfaces({1, 2, 3})),
          "unpacked lists: retry with [3, 2] and the original DPB");

    // A B picture between surfaces 3 and 4 has initial L1 [4, 3]. Use the picture's active count.
    SliceParams b = P(4, 5);
    b.sliceType = 1;
    b.nalRefIdc = 0;
    e.editPicture = [](VAEncPictureParameterBufferH264& pic) { pic.num_ref_idx_l1_active_minus1 = 1; };
    e.editSlice = [](VAEncSliceParameterBufferH264& slice) { slice.RefPicList1[1] = Va(2, 2); };
    Check((e.Encode(b, 5, 5, 3, 4) == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error.find("RefPicList1[1]") != std::string::npos),
          "unpacked lists: refuse [4, 2] in L1");
    e.editSlice = [](VAEncSliceParameterBufferH264& slice) {
        slice.RefPicList1[0] = Va(VA_INVALID_SURFACE, 0);
        slice.RefPicList1[1] = Va(2, 2, 0, VA_PICTURE_H264_INVALID);
    };
    Check((e.Encode(b, 5, 5, 3) == VA_STATUS_SUCCESS) && (e.List(1) == Surfaces({4, 3})),
          "unpacked lists: unspecified surfaces use the initial list");
}

void TestRateControl() {
    Encoder e;
    e.config.rateControl = VA_RC_CBR;
    e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
    // CBR without a bitrate is refused; with the sequence's bitrate it starts with a reset.
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER, "rate control: CBR without a bitrate is refused");
    Picture p;
    VAEncSequenceParameterBufferH264 seq = {};
    seq.max_num_ref_frames = 4;
    seq.picture_width_in_mbs = 22;
    seq.picture_height_in_mbs = 18;
    seq.bits_per_second = 2000000;
    seq.intra_period = 60;
    seq.intra_idr_period = 120;
    seq.ip_period = 3;
    p.Add(VAEncSequenceParameterBufferType, seq);
    VAEncPictureParameterBufferH264 pic = {};
    pic.CurrPic = Va(1, 0);
    for (auto& ref : pic.ReferenceFrames) {
        ref = Invalid();
    }
    pic.pic_fields.bits.idr_pic_flag = 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    p.Add(VAEncPictureParameterBufferType, pic);
    std::vector<uint8_t> headers = WriteSps(e.sps);
    const std::vector<uint8_t> pps = WritePps(e.pps);
    headers.insert(headers.end(), pps.begin(), pps.end());
    p.AddPacked(VAEncPackedHeaderSequence, headers, 0);
    VAEncMiscParameterHRD hrd = {};
    hrd.buffer_size = 4000000;
    hrd.initial_buffer_fullness = 2000000;
    p.AddMisc(VAEncMiscParameterTypeHRD, hrd);
    VAEncMiscParameterFrameRate fps = {};
    fps.framerate = 60 | (1u << 16);
    p.AddMisc(VAEncMiscParameterTypeFrameRate, fps);
    VAEncMiscParameterBufferQualityLevel quality = {};
    quality.quality_level = 1;
    p.AddMisc(VAEncMiscParameterTypeQualityLevel, quality);
    VAEncSliceParameterBufferH264 slice = {};
    slice.slice_type = 2;
    for (auto& ref : slice.RefPicList0) {
        ref = Invalid();
    }
    for (auto& ref : slice.RefPicList1) {
        ref = Invalid();
    }
    p.Add(VAEncSliceParameterBufferType, slice);
    uint32_t bits = 0;
    p.AddPacked(VAEncPackedHeaderSlice, WriteSlice(e.sps, e.pps, Idr(), &bits), bits);
    Check(e.translator->Translate(p.Finish(), &e.packet, &e.error) == VA_STATUS_SUCCESS, "rate control: CBR " + e.error);
    const enc::EncodeRateControl& rc = e.packet.rateControl;
    Check(rc.control == (VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR |
                         VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR),
          "rate control: the first picture resets with rate control and quality");
    Check(
        (rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) && (rc.averageBitrate == 2000000) && (rc.maxBitrate == 2000000),
        "rate control: CBR at the sequence's bitrate");
    Check((rc.virtualBufferSizeInMs == 2000) && (rc.initialVirtualBufferSizeInMs == 1000), "rate control: HRD sizes in ms");
    Check((rc.frameRateNumerator == 60) && (rc.frameRateDenominator == 1), "rate control: frame rate");
    Check(rc.qualityLevel == 4, "rate control: VA quality level 1 is Vulkan's highest of 5");
    Check((rc.gopFrameCount == 60) && (rc.idrPeriod == 120) && (rc.consecutiveBFrameCount == 2), "rate control: GOP hints");
    Check(e.packet.h264.constantQp.front() == 0, "rate control: no constant QP under CBR");
    Check(rc.fillerData, "rate control: CBR asks for filler, VA's bit stuffing being on by default");
    Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "rate control: P1 " + e.error);
    Check(e.packet.rateControl.control == 0, "rate control: no control command while nothing changes");

    Encoder q;
    Check(q.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "CQP: IDR");
    Check((q.packet.rateControl.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) &&
              (q.packet.h264.constantQp.front() == 26),
          "CQP: the slice QP from the PPS's initial QP");
    SliceParams p1 = P(1, 2);
    p1.qpDelta = 4;
    Check(q.Encode(p1, 2, 2, 1) == VA_STATUS_SUCCESS, "CQP: P1");
    Check(q.packet.h264.constantQp.front() == 30, "CQP: plus slice_qp_delta");
    Check(q.packet.rateControl.qualityLevel == 3, "CQP: the default quality level is the middle one");
    Check(!q.packet.rateControl.fillerData, "CQP: no filler");
}

// The most bytes of a coded picture, which the encode context's bitstream buffers hold.
void TestPictureSize() {
    const auto h264 = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    const auto h265 = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    const auto av1 = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    const auto is420 = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    const auto is422 = VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
    const auto is444 = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
    const auto bits8 = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    const auto bits10 = VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
    const struct {
        VkVideoCodecOperationFlagBitsKHR codec;
        VkVideoChromaSubsamplingFlagBitsKHR chroma;
        VkVideoComponentBitDepthFlagBitsKHR depth;
        VkExtent2D extent;
        VkDeviceSize bytes;
    } cases[] = {
        // 30 x 17 blocks of 64x64 luma samples: 6144, 8192 or 12288 samples each, 3.5 times over for H.264.
        {h264, is420, bits8, {1920, 1080}, 510 * 21504},
        {h264, is422, bits8, {1920, 1080}, 510 * 28672},
        {h264, is444, bits8, {1920, 1080}, 510 * 43008},
        // Ten bits for each sample.
        {h264, is420, bits10, {1920, 1080}, 510 * 26880},
        {h264, is422, bits10, {1920, 1080}, 510 * 35840},
        // 2.5 times over for H.265 and AV1.
        {h265, is420, bits8, {1920, 1080}, 510 * 15360},
        {h265, is422, bits10, {1920, 1080}, 510 * 25600},
        {h265, is444, bits10, {1920, 1080}, 510 * 38400},
        {h265, is444, bits10, {8192, 8192}, 128 * 128 * 38400},
        {av1, is420, bits8, {1920, 1080}, 510 * 15360},
        {av1, is420, bits10, {1920, 1080}, 510 * 19200},
        // One luma sample past a block takes another one.
        {h264, is420, bits8, {64, 64}, 21504},
        {h264, is420, bits8, {65, 64}, 2 * 21504},
    };
    for (const auto& c : cases) {
        enc::EncodeFormat format;
        format.codec = c.codec;
        format.chromaSubsampling = c.chroma;
        format.bitDepth = c.depth;
        const VkDeviceSize bytes = enc::MaxPictureBytes(format, c.extent);
        Check(bytes == c.bytes, "picture size: codec " + std::to_string(c.codec) + ", chroma " + std::to_string(c.chroma) +
                                    ", depth " + std::to_string(c.depth) + ": " + std::to_string(bytes) + " bytes, not " +
                                    std::to_string(c.bytes));
    }
}

void TestFillerData() {
    // VA's bit stuffing: CBR asks the encode context for filler unless the rate control buffer
    // disables it; VBR never does.
    VkVaEncodeConfig config;
    config.profile = VAProfileH264High;
    config.rateControl = VA_RC_CBR;
    VkVaEncodeRate rate = VkVaInitialRate(config);
    Picture p;
    VAEncMiscParameterRateControl on = {};
    on.bits_per_second = 1000000;
    p.AddMisc(VAEncMiscParameterTypeRateControl, on);
    VAEncMiscParameterRateControl off = on;
    off.rc_flags.bits.disable_bit_stuffing = 1;
    p.AddMisc(VAEncMiscParameterTypeRateControl, off);
    const VkVaEncodeInput& input = p.Finish();
    bool reset = false;
    std::string error;
    enc::EncodeRateControl out;
    Check(VkVaApplyMiscRate(config, {&input.buffers[0]}, &rate, &reset, &error), "filler: CBR " + error);
    VkVaRateControlOf(rate, rate, true, false, &out);
    Check(out.fillerData && (out.control == 0), "filler: CBR stuffs bits, and asking for it sends no control");
    Check(VkVaApplyMiscRate(config, {&input.buffers[1]}, &rate, &reset, &error), "filler: CBR " + error);
    VkVaRateControlOf(rate, rate, true, false, &out);
    Check(!out.fillerData, "filler: disable_bit_stuffing turns it off");
    rate.mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
    rate.bitStuffing = true;
    VkVaRateControlOf(rate, rate, true, false, &out);
    Check(!out.fillerData, "filler: none under VBR");

    // The coded picture buffer at 184000 bit/s, 30 fps, 1500 ms, 750 ms full at the first removal:
    // pictures of 1000 bits let it fill by 5133.3 bits a picture, and from picture 26 on filler keeps
    // it at its size less one picture's arrival. The bits out are the initial 138000, the 299 later
    // arrivals, less what stays in the buffer: 138000 + 299 * 6133.3 - 269866.7 = 1702000.
    const auto h264 = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    enc::EncodeRateControl cbr;
    cbr.mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
    cbr.fillerData = true;
    cbr.averageBitrate = 184000;
    cbr.maxBitrate = 184000;
    cbr.frameRateNumerator = 30;
    cbr.frameRateDenominator = 1;
    cbr.virtualBufferSizeInMs = 1500;
    cbr.initialVirtualBufferSizeInMs = 750;
    enc::CbrFiller filler;
    uint64_t bits = 0;
    uint32_t first = 0;
    for (uint32_t i = 0; i < 300; i++) {
        cbr.control = (i == 0) ? VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR : 0;
        const uint32_t added = filler.After(h264, cbr, 125);
        if ((added != 0) && (first == 0)) {
            first = i;
        }
        bits += 8ull * (125 + added);
    }
    Check(first == 26, "filler: none until the buffer fills, from picture 26 (" + std::to_string(first) + ")");
    Check((bits >= 1702000) && (bits < 1702000 + 64), "filler: the bits out of the buffer (" + std::to_string(bits) + ")");
    Check(filler.After(h264, cbr, 1000) == 0, "filler: none after a picture larger than one picture's arrival");
    cbr.control = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR;
    Check(filler.After(h264, cbr, 125) == 0, "filler: a reset starts at the initial fullness again");
    cbr.control = 0;
    for (uint32_t i = 0; i < 40; i++) {
        filler.After(h264, cbr, 125);
    }
    Check(filler.After(h264, cbr, 125, 5) == 0, "filler: none when the bound is below the smallest unit");
    Check(filler.After(h264, cbr, 125, 100) == 100, "filler: at most the bound");
    // A frame that is not shown leaves the buffer with the next shown frame: no filler after it, and
    // the pair takes one frame interval. Two 500-byte halves need no filler where a 1000-byte frame
    // needed none.
    Check(filler.After(h264, cbr, 500, UINT32_MAX, false) == 0, "filler: none after a frame that is not shown");
    Check(filler.After(h264, cbr, 500) == 0, "filler: the shown frame carries the hidden frame's bits");
    cbr.fillerData = false;
    Check(filler.After(h264, cbr, 125) == 0, "filler: none when the rate control asks for none");

    // The units: H.264 and H.265 filler data NAL units, an AV1 padding OBU.
    Check(enc::FillerUnit(h264, 8) == std::vector<uint8_t>({0, 0, 0, 1, 0x0c, 0xff, 0xff, 0x80}), "filler: H.264 unit");
    Check(enc::FillerUnit(h264, 1) == std::vector<uint8_t>({0, 0, 0, 1, 0x0c, 0x80}), "filler: the smallest H.264 unit");
    Check(enc::FillerUnit(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, 9) ==
              std::vector<uint8_t>({0, 0, 0, 1, 38 << 1, 1, 0xff, 0xff, 0x80}),
          "filler: H.265 unit, FD_NUT with TemporalId 0");
    const auto av1 = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    Check(enc::FillerUnit(av1, 2) == std::vector<uint8_t>({0x7a, 0x00}), "filler: the smallest AV1 padding OBU");
    Check(enc::FillerUnit(av1, 3) == std::vector<uint8_t>({0x7a, 0x01, 0x80}), "filler: AV1 padding OBU of trailing bits only");
    Check(enc::FillerUnit(av1, 5) == std::vector<uint8_t>({0x7a, 0x03, 0, 0, 0x80}), "filler: AV1 padding OBU");
    const std::vector<uint8_t> long1 = enc::FillerUnit(av1, 130);
    Check((long1.size() == 131) && (long1[1] == 0x80) && (long1[2] == 0x01) && (long1.back() == 0x80),
          "filler: an AV1 padding OBU no length fits exactly is one byte longer, with a two-byte obu_size");
}

// The translator's and the decoder model's paths the capture tests do not take: order counts across
// wraps, list modification wrapping picNumPred, the marking refusals, the sequence and picture
// parameters of a client that packs none, buffers missing or short, and the refusals of what a
// picture's slices and parameters do not agree on.
void TestTranslatorEdges() {
    const VAStatus refused = VA_STATUS_ERROR_INVALID_PARAMETER;
    {
        // 8-3: an lsb that wraps forward, then a later picture's lsb more than half the range above.
        Encoder e;
        e.sps.log2MaxPocLsb = 4;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: IDR " + e.error);
        Check(e.Encode(P(1, 6), 2, 6) == VA_STATUS_SUCCESS, "edges: P1 " + e.error);
        Check(e.Encode(P(2, 12), 3, 12) == VA_STATUS_SUCCESS, "edges: P2 " + e.error);
        Check((e.Encode(P(3, 2), 4, 18) == VA_STATUS_SUCCESS) && (e.packet.h264.info.PicOrderCnt == 18),
              "edges: lsb 2 after 12 wraps forward to 18 " + e.error);
        SliceParams back = P(4, 14);
        back.nalRefIdc = 0;
        Check((e.Encode(back, 5, 14) == VA_STATUS_SUCCESS) && (e.packet.h264.info.PicOrderCnt == 14),
              "edges: lsb 14 after 2 wraps back to 14 " + e.error);
    }
    {
        // Order count type 2 across a frame_num wrap, then list modifications whose picNumPred wraps
        // below 0 and past MaxFrameNum (8.2.4.3.1).
        Encoder e;
        e.sps.pocType = 2;
        e.sps.log2MaxFrameNum = 4;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: type 2 IDR " + e.error);
        for (uint32_t n = 1; n < 16; n++) {
            Check(e.Encode(P(n, 0), 10 + n, 2 * static_cast<int32_t>(n)) == VA_STATUS_SUCCESS,
                  "edges: type 2 P" + std::to_string(n) + " " + e.error);
        }
        Check((e.Encode(P(0, 0), 30, 32) == VA_STATUS_SUCCESS) && (e.packet.h264.info.PicOrderCnt == 32),
              "edges: type 2 frame_num 0 after 15 counts on: 32 " + e.error);
        SliceParams subtract = P(1, 0);
        subtract.rplm[0] = {{0, 1}};  // 1 - 2 wraps to 15: frame_num 15, PicNum -1
        Check((e.Encode(subtract, 31, 34) == VA_STATUS_SUCCESS) && (e.List(0) == Surfaces{25}),
              "edges: picNumPred below 0 wraps " + e.error);
        SliceParams add = P(2, 0);
        add.rplm[0] = {{1, 13}};  // 2 + 14 wraps to 0: frame_num 0
        Check((e.Encode(add, 32, 36) == VA_STATUS_SUCCESS) && (e.List(0) == Surfaces{30}),
              "edges: picNumPred past MaxFrameNum wraps " + e.error);
    }
    {
        Encoder e;
        e.sps.pocType = 1;
        Check((e.Encode(Idr(), 1, 0) == refused) && (e.error == "picture order count type 1 is not encoded"),
              "edges: order count type 1");
    }
    {
        Encoder e;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: lists IDR " + e.error);
        Check(e.Encode(P(1, 2), 2, 2) == VA_STATUS_SUCCESS, "edges: lists P1 " + e.error);
        SliceParams two = P(2, 4);
        two.rplm[0] = {{0, 0}, {0, 0}};
        Check((e.Encode(two, 3, 4) == refused) && (e.error == "list modification: more operations than the list's active entries"),
              "edges: two modifications of a one-entry list");
        SliceParams nine = P(2, 4);
        nine.override = true;
        nine.refIdx[0] = 1;
        nine.rplm[0].assign(9, {2, 0});
        Check((e.Encode(nine, 3, 4) == refused) && (e.error == "more than 8 list modification operations in a list"),
              "edges: nine modifications");
        SliceParams mark = P(2, 4);
        mark.adaptive = true;
        mark.mmco = {{3, 0, 0, 0, 0}};
        Check((e.Encode(mark, 3, 4) == refused) && (e.error == "MMCO 3 uses a long-term index above MaxLongTermFrameIdx"),
              "edges: MMCO 3 without long-term indices");
        mark.mmco = {{4, 0, 0, 0, 1}, {3, 4, 0, 0, 0}};
        Check((e.Encode(mark, 3, 4) == refused) && (e.error == "MMCO 3 names no short-term picture"),
              "edges: MMCO 3 of a picture the DPB does not hold");
        mark.mmco.assign(9, {4, 0, 0, 0, 0});
        Check((e.Encode(mark, 3, 4) == refused) && (e.error == "more than 8 memory management control operations in a slice"),
              "edges: nine MMCOs");
        Check(e.Encode(P(2, 4), 3, 99) == VA_STATUS_SUCCESS, "edges: P2 " + e.error);
        Check(e.HasNote("CurrPic.TopFieldOrderCnt 99, the slice header's picture order count 4"),
              "edges: VA's order count differs from the slice header's");
        SliceParams intra = P(3, 6);
        intra.sliceType = 2;
        Check(
            (e.Encode(intra, 4, 6) == VA_STATUS_SUCCESS) && (e.packet.h264.info.primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_I),
            "edges: a non-IDR I picture " + e.error);
        // A surface the client destroys: VA can no longer name the picture in it as a reference.
        e.translator->Forget(4);
        Check((e.Encode(P(4, 8), 5, 8, VA_INVALID_SURFACE, VA_INVALID_SURFACE, 0, {Va(4, 6)}) == VA_STATUS_SUCCESS) &&
                  e.HasNote("ReferenceFrames lists surface 0x4"),
              "edges: ReferenceFrames names a forgotten surface: noted " + e.error);
    }
    {
        Encoder e;
        e.sps.maxNumRefFrames = 1;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: one frame IDR " + e.error);
        SliceParams keep = P(1, 2);
        keep.adaptive = true;
        keep.mmco = {{4, 0, 0, 0, 0}};
        Check((e.Encode(keep, 2, 2) == refused) && (e.error == "the marking keeps more reference frames than max_num_ref_frames"),
              "edges: adaptive marking that frees no frame");
    }
    {
        // The model refuses an operation the parser never gives it.
        VkVaH264DecoderModel model;
        VkVaH264Sps sps;
        sps.std.max_num_ref_frames = 4;
        VkVaH264SliceHeader h;
        h.nalRefIdc = 1;
        h.nalUnitType = kVkVaH264NalSlice;
        h.frameNum = 1;
        h.adaptiveMarking = true;
        StdVideoEncodeH264RefPicMarkingEntry op = {};
        op.memory_management_control_operation = static_cast<StdVideoH264MemMgmtControlOp>(7);
        h.marking.push_back(op);
        VkVaH264DpbPicture marked;
        std::string error;
        Check(!model.Finish(sps, h, 1, 1, 0, 0, STD_VIDEO_H264_PICTURE_TYPE_P, &marked, &error) &&
                  (error == "an unknown memory management control operation"),
              "edges: MMCO 7");
    }
    for (VAProfile profile : {VAProfileH264ConstrainedBaseline, VAProfileH264Main}) {
        // VA's sequence parameters at the context's profile, with a VUI.
        Encoder e(0);
        e.config.profile = profile;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        e.editSequence = [](VAEncSequenceParameterBufferH264& seq) {
            seq.vui_parameters_present_flag = 1;
            seq.vui_fields.bits.aspect_ratio_info_present_flag = 1;
            seq.aspect_ratio_idc = 255;
            seq.sar_width = 4;
            seq.sar_height = 3;
            seq.vui_fields.bits.timing_info_present_flag = 1;
            seq.num_units_in_tick = 1001;
            seq.time_scale = 60000;
        };
        const bool baseline = (profile == VAProfileH264ConstrainedBaseline);
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: unpacked IDR " + e.error);
        const enc::EncodeParameterSets& sets = *e.packet.parameterSets;
        Check((sets.h264.sps.profile_idc == (baseline ? STD_VIDEO_H264_PROFILE_IDC_BASELINE : STD_VIDEO_H264_PROFILE_IDC_MAIN)) &&
                  (sets.h264.sps.flags.constraint_set0_flag == (baseline ? 1u : 0u)) && sets.h264.sps.flags.constraint_set1_flag &&
                  sets.h264.sps.flags.vui_parameters_present_flag && (sets.h264.vui.sar_width == 4) &&
                  (sets.h264.vui.time_scale == 60000) && (sets.h264.vui.max_dec_frame_buffering == 4),
              std::string("edges: unpacked ") + (baseline ? "constrained baseline" : "main") + " SPS with a VUI");
        Check(!sets.h264.pps.flags.transform_8x8_mode_flag &&
                  (sets.h264.pps.flags.entropy_coding_mode_flag == (baseline ? 0u : 1u)) &&
                  e.HasNote("transform_8x8_mode_flag is cleared") && (baseline == e.HasNote("entropy_coding_mode_flag is cleared")),
              std::string("edges: the ") + (baseline ? "constrained baseline" : "main") + " PPS keeps its profile's tools");
    }
    {
        Encoder e(0);
        e.sps.maxNumRefFrames = 17;
        Check((e.Encode(Idr(), 1, 0) == refused) &&
                  (e.error == "sequence parameters: max_num_ref_frames above 16 (MaxDpbFrames, A.3.1)"),
              "edges: VA's max_num_ref_frames 17");
        Encoder none(0);
        none.withSequence = false;
        Check((none.Encode(Idr(), 1, 0) == refused) &&
                  (none.error == "an IDR picture without sequence parameters, and no packed SPS"),
              "edges: an unpacked IDR without sequence parameters");
        Encoder first(0);
        Check((first.Encode(P(1, 2), 1, 2) == refused) && (first.error == "the PPS's SPS was never given"),
              "edges: an unpacked P before any IDR");
        Encoder redundant(0);
        redundant.editPicture = [](VAEncPictureParameterBufferH264& pic) {
            pic.pic_fields.bits.redundant_pic_cnt_present_flag = 1;
        };
        Check((redundant.Encode(Idr(), 1, 0) == refused) && (redundant.error == "redundant pictures are not encoded"),
              "edges: redundant_pic_cnt_present_flag");
        Encoder weighted(0);
        weighted.editPicture = [](VAEncPictureParameterBufferH264& pic) { pic.pic_fields.bits.weighted_pred_flag = 1; };
        Check((weighted.Encode(Idr(), 1, 0) == refused) && (weighted.error == "explicit weighted prediction is not encoded"),
              "edges: unpacked weighted prediction");
    }
    {
        Encoder e;
        e.packPps = false;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: a packed SPS without a PPS " + e.error);
        Check(e.HasNote("no packed PPS: the PPS comes from the picture parameters"), "edges: the PPS from VA");
        Encoder pps;
        pps.pps.initQp = 60;
        Check((pps.Encode(Idr(), 1, 0) == refused) && (pps.error.rfind("PPS: ", 0) == 0), "edges: a packed PPS the parser refuses");
        Encoder bare;
        bare.rawUnits = {{0x06, 0x05, 0x01, 0x00, 0x80}};
        Check((bare.Encode(Idr(), 1, 0) == refused) && (bare.error == "packed header: the data does not begin with a start code"),
              "edges: a packed unit without a start code");
        // Prefix NAL units: temporal layer 0 passes; MVC's extension, a spatial layer and a temporal layer the
        // device does not code (one layer here) are refused.
        Encoder prefix;
        prefix.rawUnits = {{0, 0, 0, 1, 0x6e, 0x80, 0x00, 0x00, 0x80}};
        Check(prefix.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: a prefix NAL unit of temporal layer 0 " + prefix.error);
        Encoder mvc;
        mvc.rawUnits = {{0, 0, 0, 1, 0x6e, 0x00, 0x00, 0x00, 0x80}};
        Check((mvc.Encode(Idr(), 1, 0) == refused) &&
                  (mvc.error == "a prefix NAL unit of a spatial or quality layer, or of MVC: only temporal layers are encoded"),
              "edges: an MVC prefix NAL unit");
        Encoder spatial;
        spatial.rawUnits = {{0, 0, 0, 1, 0x6e, 0x80, 0x10, 0x00, 0x80}};
        Check((spatial.Encode(Idr(), 1, 0) == refused) &&
                  (spatial.error == "a prefix NAL unit of a spatial or quality layer, or of MVC: only temporal layers are encoded"),
              "edges: a prefix NAL unit of a spatial layer");
        Encoder layer1;
        layer1.rawUnits = {{0, 0, 0, 1, 0x6e, 0x80, 0x00, 0x20, 0x80}};
        Check((layer1.Encode(Idr(), 1, 0) == refused) && (layer1.error == "a picture of temporal layer 1; the device codes 1"),
              "edges: a prefix NAL unit of a temporal layer the device does not code");
        Encoder cbr;
        cbr.config.rateControl = VA_RC_CBR;
        cbr.translator = std::make_unique<VkVaH264EncodeTranslator>(cbr.config);
        Check((cbr.Encode(Idr(), 1, 0) == refused) && (cbr.error == "rate control without a bitrate"),
              "edges: CBR without a bitrate");
        Encoder ids;
        ids.editPicture = [](VAEncPictureParameterBufferH264& pic) { pic.pic_parameter_set_id = 1; };
        Check((ids.Encode(Idr(), 1, 0) == refused) &&
                  (ids.error == "the slice header and the picture parameters name different PPS ids"),
              "edges: the slice header's PPS is not the picture's");
        Encoder idr;
        idr.editPicture = [](VAEncPictureParameterBufferH264& pic) { pic.pic_fields.bits.idr_pic_flag = 0; };
        Check((idr.Encode(Idr(), 1, 0) == refused) && (idr.error == "the slice header and the picture parameters disagree on IDR"),
              "edges: an IDR slice in a picture VA calls non-IDR");
    }
    {
        // Two slices that differ, and a packed slice header per VA slice parameter element.
        Encoder e;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "edges: slices IDR " + e.error);
        Check(e.Encode(P(1, 2), 2, 2) == VA_STATUS_SUCCESS, "edges: slices P1 " + e.error);
        SliceParams second = P(2, 4);
        second.firstMb = 198;
        second.sliceType = 2;
        e.moreSlices = {second};
        Check((e.Encode(P(2, 4), 3, 4) == refused) &&
                  (e.error == "the slices of one picture differ in type, frame_num, reference or PPS"),
              "edges: a P slice and an I slice");
        second.sliceType = 0;
        second.override = true;
        second.refIdx[0] = 1;
        e.moreSlices = {second};
        Check((e.Encode(P(2, 4), 3, 4) == refused) &&
                  (e.error == "the slices of one picture have different reference lists: Vulkan takes one list per picture"),
              "edges: two slices with lists of different lengths");
        e.moreSlices.clear();
        Check(e.Encode(P(2, 4), 3, 4) == VA_STATUS_SUCCESS, "edges: one slice " + e.error);
    }
    {
        Encoder e;
        Picture p;
        VAEncPictureParameterBufferH264 pic = {};
        VAEncSliceParameterBufferH264 slice = {};
        pic.pic_fields.bits.idr_pic_flag = 1;
        p.Add(VAEncPictureParameterBufferType, pic);
        std::vector<uint8_t> sets = WriteSps(e.sps);
        const std::vector<uint8_t> ppsBytes = WritePps(e.pps);
        sets.insert(sets.end(), ppsBytes.begin(), ppsBytes.end());
        p.AddPacked(VAEncPackedHeaderSequence, sets, 0);
        p.Add(VAEncSliceParameterBufferType, slice, 2);
        uint32_t bits = 0;
        p.AddPacked(VAEncPackedHeaderSlice, WriteSlice(e.sps, e.pps, Idr(), &bits), bits);
        Check((e.translator->Translate(p.Finish(), &e.packet, &e.error) == refused) &&
                  (e.error == "the packed slice headers and the slice parameters differ in number"),
              "edges: two slice parameters, one packed slice header");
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

// VkVaEncodeTranslator: the translator of the context's profile, none for a profile no translator
// encodes; each passes the calls on.
void TestTranslatorWrapper() {
    VkVaEncodeConfig config;
    config.profile = VAProfileVP9Profile0;
    Check(!VkVaEncodeTranslator::Create(config), "wrapper: no translator for VP9");
    for (VAProfile profile : {VAProfileH264Main, VAProfileHEVCMain10, VAProfileAV1Profile0}) {
        config.profile = profile;
        const std::unique_ptr<VkVaEncodeTranslator> translator = VkVaEncodeTranslator::Create(config);
        Check(translator != nullptr, "wrapper: a translator for profile " + std::to_string(profile));
        if (!translator) {
            continue;
        }
        enc::EncodePacket packet;
        std::string reason;
        Check((translator->Translate(VkVaEncodeInput(), &packet, &reason) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (reason == "no picture parameters") && translator->Notes().empty(),
              "wrapper: the codec's translator refuses a picture without parameters, profile " + std::to_string(profile));
        translator->Forget(1);
    }
    // The VA status of each kind of encode context result.
    const std::pair<VkResult, VAStatus> statuses[] = {
        {VK_SUCCESS, VA_STATUS_SUCCESS},
        {VK_ERROR_FORMAT_NOT_SUPPORTED, VA_STATUS_ERROR_INVALID_PARAMETER},
        {VK_ERROR_VALIDATION_FAILED, VA_STATUS_ERROR_INVALID_PARAMETER},
        {VK_ERROR_TOO_MANY_OBJECTS, VA_STATUS_ERROR_MAX_NUM_EXCEEDED},
        {VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR, VA_STATUS_ERROR_UNSUPPORTED_PROFILE},
        {VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR, VA_STATUS_ERROR_UNSUPPORTED_PROFILE},
        {VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR, VA_STATUS_ERROR_UNSUPPORTED_PROFILE},
        {VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR, VA_STATUS_ERROR_UNSUPPORTED_PROFILE},
        {VK_ERROR_VIDEO_STD_VERSION_NOT_SUPPORTED_KHR, VA_STATUS_ERROR_UNSUPPORTED_PROFILE},
        {VK_ERROR_OUT_OF_HOST_MEMORY, VA_STATUS_ERROR_ALLOCATION_FAILED},
        {VK_ERROR_OUT_OF_DEVICE_MEMORY, VA_STATUS_ERROR_ALLOCATION_FAILED},
        {VK_ERROR_DEVICE_LOST, VA_STATUS_ERROR_OPERATION_FAILED},
    };
    for (const auto& [result, status] : statuses) {
        Check(VkVaEncodeStatusOf(result) == status, "wrapper: the VA status of VkResult " + std::to_string(result));
    }
}

// The log gets each text of a translator's notes once, whichever pictures have it, and at most kMaxTexts texts.
void TestNoteLog() {
    using Notes = std::vector<std::string>;
    VkVaEncodeNoteLog log;
    Check(log.New(Notes()).empty(), "note log: a picture without notes");
    Check(log.New(Notes{"a", "b"}) == Notes{"a", "b"}, "note log: a picture's notes in their order");
    Check(log.New(Notes{"c", "a"}) == Notes{"c"}, "note log: as many notes as the picture before, one of them new");
    Check(log.New(Notes{"d", "d"}) == Notes{"d"}, "note log: a picture with the same note twice");
    Check(log.New(Notes{"a", "b", "c", "d"}).empty(), "note log: no text twice");
    size_t texts = 4;
    for (int i = 0; i < 1000; i++) {
        texts += log.New(Notes{"picture " + std::to_string(i)}).size();
    }
    Check((texts == VkVaEncodeNoteLog::kMaxTexts) && log.New(Notes{"e"}).empty(), "note log: no more texts than its limit");
}

// VBR: the average bitrate is target_percentage of bits_per_second, without filler; a later bitrate
// controls the session again, without a reset.
void TestVbrAndRateChange() {
    Encoder e;
    e.config.rateControl = VA_RC_VBR;
    e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
    uint32_t bitsPerSecond = 4000000;
    e.extra = [&bitsPerSecond](Picture& p) {
        VAEncMiscParameterRateControl rc = {};
        rc.bits_per_second = bitsPerSecond;
        rc.target_percentage = 75;
        p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
    };
    Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "vbr: IDR " + e.error);
    const enc::EncodeRateControl& rc = e.packet.rateControl;
    Check((rc.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) && (rc.maxBitrate == 4000000) &&
              (rc.averageBitrate == 3000000) && !rc.fillerData,
          "vbr: 75 percent of 4 Mbit/s on average");
    bitsPerSecond = 6000000;
    Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "vbr: P1 " + e.error);
    Check((e.packet.rateControl.control ==
           (VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR)) &&
              (e.packet.rateControl.averageBitrate == 4500000),
          "vbr: a new bitrate controls the session without a reset");
}

// The rate control values a client can send past what Vulkan takes: the translation refuses them or
// brings them into range, never hands them on (found by the translators' fuzz targets).
void TestRateRanges() {
    VkVaEncodeConfig config;
    config.profile = VAProfileH264High;
    config.rateControl = VA_RC_CBR;
    Picture p;
    VAEncMiscParameterRateControl rc = {};
    rc.bits_per_second = 1000000;
    rc.min_qp = 52;
    p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
    rc.min_qp = 0;
    rc.max_qp = 0x80000001u;
    p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
    rc.min_qp = 40;
    rc.max_qp = 30;
    p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
    rc.min_qp = 51;
    rc.max_qp = 51;
    p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
    VAEncMiscParameterHRD full = {};
    full.buffer_size = 2000000;
    full.initial_buffer_fullness = 2000000;
    p.AddMisc(VAEncMiscParameterTypeHRD, full);
    VAEncMiscParameterHRD huge = {};
    huge.buffer_size = 0xffffffffu;
    huge.initial_buffer_fullness = 0xffffffffu;
    p.AddMisc(VAEncMiscParameterTypeHRD, huge);
    const VkVaEncodeInput& input = p.Finish();
    VkVaEncodeRate rate = VkVaInitialRate(config);
    bool reset = false;
    std::string error;
    Check(!VkVaApplyMiscRate(config, {&input.buffers[0]}, &rate, &reset, &error) &&
              (error == "rate control: a QP bound past the codec's largest QP"),
          "rate ranges: a minimum QP of 52 is refused");
    Check(!VkVaApplyMiscRate(config, {&input.buffers[1]}, &rate, &reset, &error),
          "rate ranges: a maximum QP of 2^31 + 1 is refused");
    Check(!VkVaApplyMiscRate(config, {&input.buffers[2]}, &rate, &reset, &error) &&
              (error == "rate control: a minimum QP above the maximum"),
          "rate ranges: a minimum QP above the maximum is refused");
    Check(VkVaApplyMiscRate(config, {&input.buffers[3]}, &rate, &reset, &error) && rate.useMinQp && rate.useMaxQp &&
              (rate.minQp == 51) && (rate.maxQp == 51),
          "rate ranges: QP bounds of 51 are kept " + error);
    VkVaEncodeConfig av1 = config;
    av1.profile = VAProfileAV1Profile0;
    VkVaEncodeRate av1Rate = VkVaInitialRate(av1);
    Check(VkVaApplyMiscRate(av1, {&input.buffers[0]}, &av1Rate, &reset, &error) && (av1Rate.minQp == 52),
          "rate ranges: AV1 bounds are quantizer indices, up to 255 " + error);
    // An HRD that starts full: Vulkan takes an initial occupancy below the buffer's size.
    enc::EncodeRateControl out;
    Check(VkVaApplyMiscRate(config, {&input.buffers[3], &input.buffers[4]}, &rate, &reset, &error),
          "rate ranges: a full HRD " + error);
    VkVaRateControlOf(rate, rate, true, false, &out);
    Check((out.virtualBufferSizeInMs == 2000) && (out.initialVirtualBufferSizeInMs == 1999),
          "rate ranges: a buffer that starts full starts 1 ms short of full");
    // A buffer of 2^32 - 1 bits at 1 Mbit/s fits the 32 bits of milliseconds; so does one at 1 bit/s.
    Check(VkVaApplyMiscRate(config, {&input.buffers[5]}, &rate, &reset, &error), "rate ranges: a huge HRD " + error);
    VkVaRateControlOf(rate, rate, true, false, &out);
    Check((out.virtualBufferSizeInMs == 4294968) && (out.initialVirtualBufferSizeInMs == 4294967), "rate ranges: a huge HRD in ms");
    rate.maxBitrate = 1;
    rate.averageBitrate = 1;
    Check(VkVaApplyMiscRate(config, {&input.buffers[5]}, &rate, &reset, &error), "rate ranges: an HRD at 1 bit/s " + error);
    VkVaRateControlOf(rate, rate, true, false, &out);
    Check((out.virtualBufferSizeInMs == UINT32_MAX) && (out.initialVirtualBufferSizeInMs == UINT32_MAX - 1),
          "rate ranges: an HRD past 32 bits of milliseconds stops at their largest value");

    // VBR as FFmpeg sends it (-b:v 1M -maxrate 2M): 50% of 2 Mbit/s, a 2 Mbit buffer three quarters full.
    // Vulkan's virtual buffer is in milliseconds of the average bitrate: 2000 ms, 1500 ms initially, in
    // either order of the two buffers.
    VkVaEncodeConfig vbrConfig = config;
    vbrConfig.rateControl = VA_RC_VBR;
    Picture vbr;
    VAEncMiscParameterRateControl vbrRc = {};
    vbrRc.bits_per_second = 2000000;
    vbrRc.target_percentage = 50;
    vbr.AddMisc(VAEncMiscParameterTypeRateControl, vbrRc);
    VAEncMiscParameterHRD vbrHrd = {};
    vbrHrd.buffer_size = 2000000;
    vbrHrd.initial_buffer_fullness = 1500000;
    vbr.AddMisc(VAEncMiscParameterTypeHRD, vbrHrd);
    const VkVaEncodeInput& vbrInput = vbr.Finish();
    for (bool hrdFirst : {false, true}) {
        VkVaEncodeRate vbrRate = VkVaInitialRate(vbrConfig);
        const std::vector<const VkVaEncodeBuffer*> order =
            hrdFirst ? std::vector<const VkVaEncodeBuffer*>{&vbrInput.buffers[1], &vbrInput.buffers[0]}
                     : std::vector<const VkVaEncodeBuffer*>{&vbrInput.buffers[0], &vbrInput.buffers[1]};
        Check(VkVaApplyMiscRate(vbrConfig, order, &vbrRate, &reset, &error) &&
                  (vbrRate.mode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) && (vbrRate.averageBitrate == 1000000) &&
                  (vbrRate.maxBitrate == 2000000) && (vbrRate.virtualBufferSizeInMs == 2000) &&
                  (vbrRate.initialVirtualBufferSizeInMs == 1500),
              std::string("rate ranges: VBR's buffer in ms of the average bitrate") + (hrdFirst ? ", HRD first " : " ") + error);
    }
}

// VA's largest frame, in bits, as the rate-control layers' bound in bytes; none without rate control.
void TestMaxFrameSize() {
    VkVaEncodeConfig config;
    config.profile = VAProfileH264High;
    config.rateControl = VA_RC_VBR;
    Picture p;
    VAEncMiscParameterRateControl rc = {};
    rc.bits_per_second = 2000000;
    p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
    VAEncMiscParameterBufferMaxFrameSize frameSize = {};
    frameSize.max_frame_size = 400003;
    p.AddMisc(VAEncMiscParameterTypeMaxFrameSize, frameSize);
    frameSize.max_frame_size = 7;
    p.AddMisc(VAEncMiscParameterTypeMaxFrameSize, frameSize);
    frameSize.max_frame_size = 0;
    p.AddMisc(VAEncMiscParameterTypeMaxFrameSize, frameSize);
    const VkVaEncodeInput& input = p.Finish();
    VkVaEncodeRate rate = VkVaInitialRate(config);
    bool reset = false;
    std::string error;
    enc::EncodeRateControl out;
    Check(VkVaApplyMiscRate(config, {&input.buffers[0], &input.buffers[1]}, &rate, &reset, &error) && (rate.maxFrameSize == 50000),
          "max frame size: 400003 bits is a bound of 50000 bytes " + error);
    VkVaEncodeRate unbounded = rate;
    unbounded.maxFrameSize = 0;
    Check(rate != unbounded, "max frame size: a new bound is a rate control change");
    VkVaRateControlOf(rate, rate, true, false, &out);
    Check(out.maxFrameSize == 50000, "max frame size: the packet's bound");
    Check(VkVaApplyMiscRate(config, {&input.buffers[2]}, &rate, &reset, &error) && (rate.maxFrameSize == 1),
          "max frame size: a bound under a byte is one byte");
    Check(VkVaApplyMiscRate(config, {&input.buffers[3]}, &rate, &reset, &error) && (rate.maxFrameSize == 0),
          "max frame size: 0 removes the bound");
    config.rateControl = VA_RC_CQP;
    VkVaEncodeRate cqp = VkVaInitialRate(config);
    Check(VkVaApplyMiscRate(config, {&input.buffers[1]}, &cqp, &reset, &error), "max frame size: CQP " + error);
    VkVaRateControlOf(cqp, cqp, true, false, &out);
    Check(out.maxFrameSize == 0, "max frame size: no bound without rate control");
}

// What the translators' fuzz targets found, each refused now: VA's parameters are wider than the syntax
// they fill.
void TestFuzzFindings() {
    {
        // A list of 41 active entries from VA's slice parameters was written past the Std list's 32.
        Encoder e(0);
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "fuzz: IDR " + e.error);
        SliceParams p1 = P(1, 2);
        p1.override = true;
        p1.refIdx[0] = 40;
        Check(
            (e.Encode(p1, 2, 2, 1) == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error == "more than 32 active references in a list"),
            "fuzz: 41 active entries in list 0 are refused");
        Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "fuzz: the next picture after the refusal " + e.error);
    }
    {
        // A slice's cabac_init_idc of 3 from VA's parameters, past the syntax's 0 to 2.
        Encoder e(0);
        e.editSlice = [](VAEncSliceParameterBufferH264& slice) { slice.cabac_init_idc = 3; };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "a value out of its range: H.264 cabac_init_idc 3 outside [0, 2]"),
              "fuzz: cabac_init_idc 3 is refused " + e.error);
        e.editSlice = nullptr;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "fuzz: the IDR after the refusal " + e.error);
    }
    {
        // slice_alpha_c0_offset_div2 of 7, past -6 to 6.
        Encoder e(0);
        e.editSlice = [](VAEncSliceParameterBufferH264& slice) { slice.slice_alpha_c0_offset_div2 = 7; };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error.find("slice_alpha_c0_offset_div2 7") != std::string::npos),
              "fuzz: slice_alpha_c0_offset_div2 7 is refused " + e.error);
    }
}

// A ROI misc parameter as the core's snapshot of it holds it: the structure, then its regions.
void AddRoi(Picture& p, const std::vector<VAEncROI>& regions, bool qpDelta, int8_t minDelta = -128, int8_t maxDelta = 127,
            uint32_t numRoi = UINT32_MAX) {
    VAEncMiscParameterBufferROI roi = {};
    roi.num_roi = (numRoi == UINT32_MAX) ? static_cast<uint32_t>(regions.size()) : numRoi;
    roi.min_delta_qp = minDelta;
    roi.max_delta_qp = maxDelta;
    roi.roi_flags.bits.roi_value_is_qp_delta = qpDelta ? 1 : 0;
    const uint32_t type = VAEncMiscParameterTypeROI;
    std::vector<uint8_t> bytes(sizeof(type) + sizeof(roi) + regions.size() * sizeof(VAEncROI));
    memcpy(bytes.data(), &type, sizeof(type));
    memcpy(bytes.data() + sizeof(type), &roi, sizeof(roi));
    if (!regions.empty()) {
        memcpy(bytes.data() + sizeof(type) + sizeof(roi), regions.data(), regions.size() * sizeof(VAEncROI));
    }
    p.storage.push_back(bytes);
    VkVaEncodeBuffer buffer;
    buffer.type = VAEncMiscParameterBufferType;
    buffer.elementSize = static_cast<uint32_t>(bytes.size());
    buffer.numElements = 1;
    p.input.buffers.push_back(buffer);
}

VAEncROI Roi(int16_t x, int16_t y, uint16_t width, uint16_t height, int8_t value) {
    VAEncROI roi = {};
    roi.roi_rectangle.x = x;
    roi.roi_rectangle.y = y;
    roi.roi_rectangle.width = width;
    roi.roi_rectangle.height = height;
    roi.roi_value = value;
    return roi;
}

// A delta QP per block buffer.
void AddBlocks(Picture& p, const std::vector<int8_t>& deltas) {
    p.storage.emplace_back(deltas.begin(), deltas.end());
    VkVaEncodeBuffer buffer;
    buffer.type = VAEncDeltaQpPerBlockBufferType;
    buffer.elementSize = static_cast<uint32_t>(deltas.size());
    buffer.numElements = 1;
    p.input.buffers.push_back(buffer);
}

VAEncMiscParameterRIR Rir(uint16_t location, uint16_t size, int8_t qpDelta = 0, bool columns = false) {
    VAEncMiscParameterRIR rir = {};
    rir.rir_flags.bits.enable_rir_row = columns ? 0 : 1;
    rir.rir_flags.bits.enable_rir_column = columns ? 1 : 0;
    rir.intra_insertion_location = location;
    rir.intra_insert_size = size;
    rir.qp_delta_for_inserted_intra = static_cast<uint8_t>(qpDelta);
    return rir;
}

// The texels of a quantization delta map: the mean of the blocks each texel covers, plus the first region
// that overlaps the texel, within the device's range.
void TestDeltaMapTexels() {
    const VkExtent2D picture = {352, 288};
    const VkExtent2D texel = {16, 16};
    const VkExtent2D extent = {22, 18};
    enc::EncodeDeltaMap map;
    map.blockSize = {32, 32};
    map.blocks = {11, 9};
    for (uint32_t i = 0; i < 99; i++) {
        map.blockDeltas.push_back(static_cast<int8_t>(i % 7) - 3);
    }
    std::vector<int8_t> t = enc::DeltaMapTexels(map, picture, texel, extent, -51, 51);
    Check(t.size() == 22u * 18u, "map texels: one per 16x16 pixels");
    Check((t[0] == map.blockDeltas[0]) && (t[1] == map.blockDeltas[0]) && (t[2] == map.blockDeltas[1]) &&
              (t[22 * 2] == map.blockDeltas[11]),
          "map texels: a texel takes the one block that holds it");
    Check(t[17 * 22 + 21] == map.blockDeltas[8 * 11 + 10], "map texels: the last texel takes the last block");

    map = enc::EncodeDeltaMap();
    map.regions.push_back({{{20, 20}, {8, 8}}, -10});
    map.regions.push_back({{{0, 0}, {64, 64}}, 4});
    map.regions.push_back({{{336, 272}, {16, 16}}, 100});
    t = enc::DeltaMapTexels(map, picture, texel, extent, -51, 51);
    Check(t[1 * 22 + 1] == -10, "map texels: where regions overlap, the first wins");
    Check((t[0] == 4) && (t[3 * 22 + 3] == 4) && (t[4] == 0) && (t[4 * 22] == 0),
          "map texels: a region covers the texels it touches, and no others");
    Check(t[17 * 22 + 21] == 51, "map texels: a delta is held to the device's range");
    map.regions = {{{{17, 17}, {1, 1}}, -7}};
    t = enc::DeltaMapTexels(map, picture, texel, extent, -51, 51);
    Check((t[1 * 22 + 1] == -7) && (t[0] == 0), "map texels: a region smaller than a texel covers the texel it is in");

    map.blockSize = {16, 16};
    map.blocks = {22, 18};
    map.blockDeltas.assign(22 * 18, -3);
    map.regions = {{{{0, 0}, {16, 16}}, 4}};
    t = enc::DeltaMapTexels(map, picture, texel, extent, -51, 51);
    Check((t[0] == 1) && (t[1] == -3), "map texels: a region's delta adds to its block's");

    // AV1: 64x64 texels over 16-pixel blocks, and the quantizer index range.
    map.blockDeltas.assign(22 * 18, 0);
    map.blockDeltas[2 * 22 + 2] = 9;
    for (uint32_t row = 0; row < 4; row++) {
        for (uint32_t column = 4; column < 8; column++) {
            map.blockDeltas[row * 22 + column] = static_cast<int8_t>((row == 0) ? -2 : -3);
        }
    }
    map.blockDeltas[17 * 22 + 21] = 5;
    map.regions = {{{{0, 64}, {64, 64}}, 120}, {{{64, 64}, {64, 64}}, -120}};
    t = enc::DeltaMapTexels(map, picture, {64, 64}, {6, 5}, -128, 127);
    Check((t.size() == 30) && (t[0] == 1) && (t[1] == -3),
          "map texels: a 64-pixel texel takes the mean of its 16 blocks, rounded half away from zero (9/16 to 1, -44/16 to -3)");
    Check(t[29] == 1, "map texels: the last texel takes the mean of the blocks inside the picture (5/4 to 1)");
    Check((t[6] == 120) && (t[7] == -120), "map texels: quantizer index deltas within -128 and 127");
    t = enc::DeltaMapTexels(map, picture, {64, 64}, {6, 5}, -51, 51);
    Check((t[6] == 51) && (t[7] == -51), "map texels: and within the device's narrower range");
}

// The map texel widths the encode context writes, and the row writer: each delta at its format's width,
// within the format's range.
void TestDeltaMapFormats() {
    Check(enc::DeltaMapTexelBytes(VK_FORMAT_R8_SINT) == 1, "R8_SINT texels are 1 byte");
    Check(enc::DeltaMapTexelBytes(VK_FORMAT_R16_SINT) == 2, "R16_SINT texels are 2 bytes");
    Check(enc::DeltaMapTexelBytes(VK_FORMAT_R32_SINT) == 4, "R32_SINT texels are 4 bytes");
    Check(enc::DeltaMapTexelBytes(VK_FORMAT_R8_UINT) == 0, "no maps in R8_UINT");
    const int32_t deltas[4] = {-200, -51, 40, 300};
    uint8_t bytes[16] = {};
    enc::WriteDeltaMapRow(deltas, 4, VK_FORMAT_R8_SINT, bytes);
    Check((static_cast<int8_t>(bytes[0]) == -128) && (static_cast<int8_t>(bytes[1]) == -51) &&
              (static_cast<int8_t>(bytes[2]) == 40) && (static_cast<int8_t>(bytes[3]) == 127) && (bytes[4] == 0),
          "R8_SINT row: one byte a texel, clamped to the format");
    memset(bytes, 0, sizeof(bytes));
    enc::WriteDeltaMapRow(deltas, 4, VK_FORMAT_R16_SINT, bytes);
    int16_t r16[4] = {};
    memcpy(r16, bytes, sizeof(r16));
    Check((r16[0] == -200) && (r16[1] == -51) && (r16[2] == 40) && (r16[3] == 300) && (bytes[8] == 0),
          "R16_SINT row: two bytes a texel, the AV1 range kept");
    memset(bytes, 0, sizeof(bytes));
    enc::WriteDeltaMapRow(deltas, 4, VK_FORMAT_R32_SINT, bytes);
    int32_t r32[4] = {};
    memcpy(r32, bytes, sizeof(r32));
    Check((r32[0] == -200) && (r32[1] == -51) && (r32[2] == 40) && (r32[3] == 300), "R32_SINT row: four bytes a texel");
    // DeltaMapValues clamps to the device's range, not to 8 bits: an AV1 quantizer index delta of 200 stays.
    enc::EncodeDeltaMap map;
    map.regions.push_back({{{0, 0}, {64, 64}}, 200});
    const std::vector<int32_t> values = enc::DeltaMapValues(map, {64, 64}, {64, 64}, {1, 1}, -255, 255);
    Check((values.size() == 1) && (values[0] == 200), "wide maps keep deltas past 8 bits");
    const std::vector<int8_t> narrow = enc::DeltaMapTexels(map, {64, 64}, {64, 64}, {1, 1}, -255, 255);
    Check((narrow.size() == 1) && (narrow[0] == 127), "R8_SINT texels stay within 8 bits");
}

// ROI and the delta QP per block buffer become the packet's quantization delta map; rolling intra
// refresh becomes intra refresh per picture partition.
void TestMapsAndRefresh() {
    {
        Encoder e(0);
        e.extra = [](Picture& p) { AddRoi(p, {Roi(16, 16, 32, 32, -5), Roi(300, 200, 100, 100, 3)}, true); };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "ROI, and the device codes no quantization delta map"),
              "maps: ROI where the device codes no map is refused " + e.error);
        e.config.deltaMap = true;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "maps: ROI " + e.error);
        const std::vector<enc::EncodeDeltaRegion>& regions = e.packet.deltaMap.regions;
        Check((regions.size() == 2) && (regions[0].rect.offset.x == 16) && (regions[0].rect.offset.y == 16) &&
                  (regions[0].rect.extent.width == 32) && (regions[0].delta == -5),
              "maps: the first region");
        Check((regions.size() == 2) && (regions[1].rect.extent.width == 52) && (regions[1].rect.extent.height == 88) &&
                  (regions[1].delta == 3),
              "maps: a region clipped to the picture");
        Check(e.packet.deltaMap.blockDeltas.empty(), "maps: no blocks without a per-block buffer");
        e.extra = [](Picture& p) { AddRoi(p, {Roi(400, 400, 16, 16, -5)}, true); };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) && e.packet.deltaMap.Empty(),
              "maps: a region outside the picture is dropped " + e.error);
        e.extra = [](Picture& p) { AddRoi(p, {Roi(0, 0, 16, 16, -5)}, true, -128, 127, 2); };
        Check(
            (e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error == "ROI: more regions than the buffer holds"),
            "maps: num_roi past the buffer's regions is refused " + e.error);
    }
    {
        Encoder e(0);
        e.config.deltaMap = true;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        const std::pair<uint32_t, uint32_t> grids[] = {{396, 16}, {99, 32}, {30, 64}};
        for (const auto& [count, block] : grids) {
            e.extra = [count = count](Picture& p) { AddBlocks(p, std::vector<int8_t>(count, -2)); };
            Check((e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) && (e.packet.deltaMap.blockSize.width == block) &&
                      (e.packet.deltaMap.blockDeltas.size() == count) && (e.packet.deltaMap.blockDeltas[0] == -2),
                  "maps: a per-block buffer of " + std::to_string(count) + " bytes is a grid of " + std::to_string(block) +
                      "-pixel blocks " + e.error);
        }
        e.extra = [](Picture& p) { AddBlocks(p, std::vector<int8_t>(397, 0)); };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "the delta QP per block buffer fills no grid of 16, 32 or 64-pixel blocks of the picture"),
              "maps: a per-block buffer that fills no grid is refused " + e.error);
        e.config.deltaMap = false;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        e.extra = [](Picture& p) { AddBlocks(p, std::vector<int8_t>(396, 0)); };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "a delta QP per block buffer, and the device codes no quantization delta map"),
              "maps: a per-block buffer where the device codes no map is refused " + e.error);
    }
    {
        // Under rate control a region's value is a delta, held within the buffer's bounds.
        Encoder e(0);
        e.config.rateControl = VA_RC_VBR;
        e.config.deltaMap = true;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        bool qpDelta = false;
        e.extra = [&qpDelta](Picture& p) {
            VAEncMiscParameterRateControl rc = {};
            rc.bits_per_second = 2000000;
            p.AddMisc(VAEncMiscParameterTypeRateControl, rc);
            AddRoi(p, {Roi(0, 0, 32, 32, -9), Roi(32, 0, 32, 32, 1)}, qpDelta, -4, 4);
        };
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "ROI: priorities are not offered, only QP deltas"),
              "maps: ROI priorities are refused " + e.error);
        qpDelta = true;
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) && (e.packet.deltaMap.regions.size() == 2) &&
                  (e.packet.deltaMap.regions[0].delta == -4) && (e.packet.deltaMap.regions[1].delta == 1),
              "maps: deltas held within min_delta_qp and max_delta_qp " + e.error);
    }
    {
        // Rolling intra refresh: 18 rows of macroblocks, two per region, is a cycle of 9; location 4 is
        // region 2.
        Encoder e(0);
        bool columns = false;
        uint16_t location = 4;
        uint16_t size = 2;
        e.extra = [&](Picture& p) { p.AddMisc(VAEncMiscParameterTypeRIR, Rir(location, size, -3, columns)); };
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refresh: IDR " + e.error);
        Check((e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "rolling intra refresh, and the device offers no intra refresh"),
              "refresh: where the device offers none it is refused " + e.error);
        e.config.maxIntraRefreshCycle = 64;
        e.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
        e.config.intraRefreshRowHeight = 16;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) && (e.packet.intraRefresh.cycleDuration == 0) &&
                  (e.packet.h264.slices.size() == 1),
              "refresh: an IDR is coded without refresh " + e.error);
        Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "refresh: P " + e.error);
        const enc::EncodePictureH264& pic = e.packet.h264;
        Check((e.packet.intraRefresh.cycleDuration == 9) && (e.packet.intraRefresh.index == 2) && (pic.slices.size() == 9),
              "refresh: a cycle of 9, the picture's region 2, one slice per region");
        bool layout = (pic.constantQp.size() == 9);
        for (uint32_t k = 0; layout && (k < 9); k++) {
            layout = (pic.slices[k].first_mb_in_slice == k * 2 * 22) &&
                     (pic.slices[k].slice_type == ((k == 2) ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P)) &&
                     (pic.constantQp[k] == ((k == 2) ? 23 : 26));
        }
        Check(layout, "refresh: the slices split the rows evenly, the refreshed one intra at its QP less 3");
        std::string why;
        Check(VkVaValidatePacket(e.config, e.packet, &why), "refresh: the packet validates " + why);

        // The device's longest cycle holds the cycle; the location falls in the region of its rows.
        e.config.maxIntraRefreshCycle = 4;
        e.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        location = 10;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refresh: IDR " + e.error);
        Check((e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS) && (e.packet.intraRefresh.cycleDuration == 4) &&
                  (e.packet.intraRefresh.index == 2) && (e.packet.h264.slices[2].first_mb_in_slice == 9 * 22),
              "refresh: a cycle held to the device's 4 regions, row 10 in region 2 " + e.error);
        location = 18;
        Check((e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "rolling intra refresh: a location past the picture"),
              "refresh: a location past the picture is refused " + e.error);
        location = 0;
        size = 18;
        Check((e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "rolling intra refresh: a cycle of fewer than two regions"),
              "refresh: a region of the whole picture is refused " + e.error);
        size = 2;
        columns = true;
        Check((e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "rolling intra refresh by columns is not encoded, only by rows"),
              "refresh: columns are refused " + e.error);
        columns = false;
        SliceParams twoRefs = P(2, 4);
        twoRefs.override = true;
        twoRefs.refIdx[0] = 1;
        Check((e.Encode(twoRefs, 3, 4, 2) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                  (e.error == "rolling intra refresh with more than one active reference"),
              "refresh: two active references are refused " + e.error);
        Check(e.Encode(P(2, 4), 3, 4, 2) == VA_STATUS_SUCCESS, "refresh: the next picture after the refusals " + e.error);

        // At 10 bits the quantizer goes down to -12 (7.4.3): a refreshed slice keeps a QP below 0 and ends there.
        for (const auto& [qp, refreshedQp] : {std::pair<int32_t, int32_t>(-5, -8), std::pair<int32_t, int32_t>(-11, -12)}) {
            Encoder deep(0);
            deep.config.maxIntraRefreshCycle = 64;
            deep.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
            deep.config.intraRefreshRowHeight = 16;
            deep.Configure(VkVaProfileH264High10, VA_RT_FORMAT_YUV420_10);
            deep.sps.profile = 110;
            deep.sps.lumaMinus8 = 2;
            deep.sps.chromaMinus8 = 2;
            deep.extra = [](Picture& p) { p.AddMisc(VAEncMiscParameterTypeRIR, Rir(4, 2, -3, false)); };
            Check(deep.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "refresh at 10 bits: IDR " + deep.error);
            SliceParams low = P(1, 2);
            low.qpDelta = qp - static_cast<int32_t>(deep.pps.initQp);
            Check(deep.Encode(low, 2, 2, 1) == VA_STATUS_SUCCESS, "refresh at 10 bits: P " + deep.error);
            const std::vector<int32_t>& qps = deep.packet.h264.constantQp;
            Check((qps.size() == 9) && (qps[1] == qp) && (qps[2] == refreshedQp) && (qps[3] == qp),
                  "refresh at 10 bits: QP " + std::to_string(qp) + " less 3 in the refreshed slice");
            Check(VkVaValidatePacket(deep.config, deep.packet, &why), "refresh at 10 bits: the packet validates " + why);
        }

        // By rows of blocks (RADV): the same cycle and index, the client's one slice kept, P throughout.
        e.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_BLOCK_ROW_BASED_BIT_KHR;
        e.config.maxIntraRefreshCycle = 64;
        e.config.intraRefreshRowHeight = 0;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        location = 4;
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "block refresh: IDR " + e.error);
        Check((e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS) && (e.packet.intraRefresh.cycleDuration == 9) &&
                  (e.packet.intraRefresh.index == 2) && (e.packet.h264.slices.size() == 1) &&
                  (e.packet.h264.slices[0].slice_type == STD_VIDEO_H264_SLICE_TYPE_P),
              "block refresh: a cycle of 9, region 2, the client's slice kept " + e.error);
        std::string blockWhy;
        Check(VkVaValidatePacket(e.config, e.packet, &blockWhy), "block refresh: the packet validates " + blockWhy);
        enc::EncodeIntraRefresh nine;
        nine.cycleDuration = 9;
        Check(VkVaRefreshPartitions(e.config, nine) == 0, "block refresh: no partitions to lay out");
        e.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
        Check(VkVaRefreshPartitions(e.config, nine) == 9, "partition refresh: one partition per region");
    }
    {
        // The validator's map and refresh rules.
        Encoder e(0);
        e.config.deltaMap = true;
        e.config.maxIntraRefreshCycle = 64;
        e.config.intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_PER_PICTURE_PARTITION_BIT_KHR;
        e.config.intraRefreshRowHeight = 16;
        e.translator = std::make_unique<VkVaH264EncodeTranslator>(e.config);
        e.extra = [](Picture& p) { p.AddMisc(VAEncMiscParameterTypeRIR, Rir(0, 6)); };
        Check(e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS, "validate: IDR " + e.error);
        Check(e.Encode(P(1, 2), 2, 2, 1) == VA_STATUS_SUCCESS, "validate: P " + e.error);
        const enc::EncodePacket good = e.packet;
        std::string why;
        auto refused = [&](const std::function<void(enc::EncodePacket&)>& edit, const std::string& reason) {
            enc::EncodePacket bad = good;
            edit(bad);
            Check(!VkVaValidatePacket(e.config, bad, &why) && (why == reason), "validate: " + reason + " (" + why + ")");
        };
        refused([](enc::EncodePacket& p) { p.intraRefresh.index = 3; }, "intra refresh index 3 outside [0, 2]");
        refused([](enc::EncodePacket& p) { p.intraRefresh.cycleDuration = 1; }, "an intra refresh cycle of fewer than two regions");
        refused([](enc::EncodePacket& p) { p.h264.slices[0].slice_type = STD_VIDEO_H264_SLICE_TYPE_P; },
                "an H.264 intra refresh slice of the wrong type");
        refused([](enc::EncodePacket& p) { p.h264.slices.pop_back(); },
                "H.264 intra refresh with a slice count other than the cycle");
        refused(
            [](enc::EncodePacket& p) {
                p.intraRefresh = enc::EncodeIntraRefresh();
                p.intraRefresh.index = 1;
            },
            "an intra refresh index without a cycle");
        refused(
            [](enc::EncodePacket& p) {
                p.deltaMap.regions.push_back({{{340, 0}, {16, 16}}, 1});
            },
            "a delta map region outside the picture");
        refused(
            [](enc::EncodePacket& p) {
                p.deltaMap.regions.push_back({{{0, 0}, {16, 16}}, 200});
            },
            "delta map region delta 200 outside [-128, 127]");
        refused(
            [](enc::EncodePacket& p) {
                p.deltaMap.blockSize = {16, 16};
                p.deltaMap.blocks = {22, 17};
                p.deltaMap.blockDeltas.assign(22 * 17, 0);
            },
            "delta map blocks that do not cover the picture");
        refused(
            [](enc::EncodePacket& p) {
                p.deltaMap.blockSize = {4, 4};
                p.deltaMap.blocks = {88, 72};
                p.deltaMap.blockDeltas.assign(88 * 72, 0);
            },
            "a delta map block other than 8, 16, 32 or 64 pixels square");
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

// The packed header splitter, the buffer readers and ue(v) on what a client should not send.
void TestInputEdges() {
    std::vector<VkVaPackedUnit> units;
    std::string error;
    const std::vector<uint8_t> aud = {0, 0, 0, 1, 0x09, 0x10};
    Check(!CollectUnits(VkVaUnitSyntax::H264, aud, 8 * 7, true, &units, &error) &&
              (error == "packed header: bit_length is past the end of its data buffer"),
          "input edges: bit_length past the data");
    Check(!CollectUnits(VkVaUnitSyntax::H264, {0x09, 0x10}, 0, true, &units, &error) &&
              (error == "packed header: the data does not begin with a start code"),
          "input edges: no start code");
    Check(!CollectUnits(VkVaUnitSyntax::H264, {0x11, 0, 0, 1, 0x09, 0x10}, 0, true, &units, &error) &&
              (error == "packed header: the data does not begin with a start code"),
          "input edges: a byte before the start code");
    Check(!CollectUnits(VkVaUnitSyntax::H264, {0, 0, 1, 0x09, 0x10, 0, 0, 1}, 0, true, &units, &error) &&
              (error == "packed header: a NAL unit without its header"),
          "input edges: a start code at the end");
    // An H.265 VPS header with bit_length one short of its two bytes.
    Check(!CollectUnits(VkVaUnitSyntax::H265, {0, 0, 0, 1, 0x40, 0x01, 0x0c}, 47, true, &units, &error) &&
              (error == "packed header: bit_length ends inside a NAL unit header"),
          "input edges: bit_length inside the NAL unit header");
    const uint8_t shortParameters[4] = {};
    VkVaEncodeInput input;
    input.buffers.push_back({VAEncPackedHeaderParameterBufferType, sizeof(shortParameters), 1, shortParameters});
    input.buffers.push_back({VAEncPackedHeaderDataBufferType, 1, static_cast<uint32_t>(aud.size()), aud.data()});
    Check(!VkVaCollectPackedUnits(input, VkVaUnitSyntax::H264, &units, &error) &&
              (error == "packed header: a parameter buffer too short for VAEncPackedHeaderParameterBuffer"),
          "input edges: a short parameter buffer");
    input.buffers.erase(input.buffers.begin());
    Check(!VkVaCollectPackedUnits(input, VkVaUnitSyntax::H264, &units, &error) &&
              (error == "packed header: a data buffer without its parameter buffer"),
          "input edges: a data buffer alone");
    // An H.265 end of sequence: its NAL unit header and nothing after it.
    Check(CollectUnits(VkVaUnitSyntax::H265, {0, 0, 1, 0x48, 0x01}, 0, true, &units, &error) && (units.size() == 1) &&
              (units[0].nalUnitType == 36) && VkVaUnitRbsp(units[0], 2).empty(),
          "input edges: an end of sequence has no RBSP " + error);
    Check(VkVaUnitPrecedesSlices(VkVaUnitSyntax::H265, 36, 0, 1) && !VkVaUnitPrecedesSlices(VkVaUnitSyntax::H265, 36, 2, 1),
          "input edges: an H.265 end of sequence keeps its place");
    Check(VkVaUnitPrecedesSlices(VkVaUnitSyntax::H265, 50, 3, 1) && !VkVaUnitPrecedesSlices(VkVaUnitSyntax::H265, 60, 0, 1),
          "input edges: UNSPEC48..55 before the slices, UNSPEC56..63 after");
    const uint32_t metadata = 5;  // OBU_METADATA
    Check(
        VkVaUnitPrecedesSlices(VkVaUnitSyntax::AV1, metadata, 0, 1) && !VkVaUnitPrecedesSlices(VkVaUnitSyntax::AV1, metadata, 1, 1),
        "input edges: an OBU keeps its place");
    VAEncSequenceParameterBufferH264 seq;
    const uint8_t four[4] = {};
    Check(!VkVaEncodeBuffer().As(&seq), "input edges: a buffer without data");
    Check(!VkVaEncodeBuffer{VAEncSequenceParameterBufferType, sizeof(four), 1, four}.As(&seq),
          "input edges: a buffer shorter than its structure");
    Check(!VkVaEncodeBuffer{VAEncSequenceParameterBufferType, sizeof(seq), 0, four}.As(&seq),
          "input edges: a buffer of no elements");
    VAEncMiscParameterRateControl rc;
    Check(!VkVaMiscAs(VkVaEncodeBuffer(), VAEncMiscParameterTypeRateControl, &rc), "input edges: a misc buffer without data");
    Check(!VkVaMiscAs(VkVaEncodeBuffer{VAEncMiscParameterBufferType, 2, 1, four}, VAEncMiscParameterTypeRateControl, &rc),
          "input edges: a misc buffer shorter than its type");
    const uint8_t zeros[5] = {0, 0, 0, 0, 0x80};
    VkVaRbspReader reader(zeros, sizeof(zeros));
    uint32_t value = 0;
    Check(!reader.Ue(&value), "input edges: ue(v) with 32 leading zeros");
}

}  // namespace

// The chroma format and bit depth of a configuration, with the client's packed SPS and with VA's sequence
// parameters: the packet has them and the SPS's profile, and an SPS of another format is refused.
void TestFormats() {
    const struct {
        VAProfile profile;
        uint32_t rtFormat;
        uint32_t profileIdc;
        uint32_t chromaFormat;
        uint32_t minus8;
        const char* name;
    } formats[] = {
        {VAProfileH264ConstrainedBaseline, VA_RT_FORMAT_YUV420, 66, 1, 0, "Constrained Baseline"},
        {VAProfileH264Main, VA_RT_FORMAT_YUV420, 77, 1, 0, "Main"},
        {VAProfileH264High, VA_RT_FORMAT_YUV420, 100, 1, 0, "High"},
        {VkVaProfileH264High10, VA_RT_FORMAT_YUV420_10, 110, 1, 2, "High 10"},
        {VkVaProfileH264High422, VA_RT_FORMAT_YUV422, 122, 2, 0, "High 4:2:2 with 8 bits"},
        {VkVaProfileH264High422, VA_RT_FORMAT_YUV422_10, 122, 2, 2, "High 4:2:2"},
        {VkVaProfileH264High444Predictive, VA_RT_FORMAT_YUV444, 244, 3, 0, "High 4:4:4 Predictive"},
    };
    const uint32_t packedHeaders[] = {VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE | VA_ENC_PACKED_HEADER_MISC, 0};
    for (const uint32_t packed : packedHeaders) {
        const std::string client = packed ? ", packed headers" : ", no packed headers";
        for (const auto& config : formats) {
            for (const auto& sps : formats) {
                Encoder e(packed);
                e.Configure(config.profile, config.rtFormat);
                e.sps.profile = sps.profileIdc;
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
                // VA's sequence parameters have no profile: without a packed SPS it is the configuration's.
                const uint32_t profileIdc = packed ? sps.profileIdc : config.profileIdc;
                const VkVaVideoFormat* const video = VkVaFindVideoFormat(config.rtFormat);
                const enc::EncodeParameterSetsH264& sets = e.packet.parameterSets->h264;
                Check((e.packet.format.stdProfile == profileIdc) && (e.packet.format.chromaSubsampling == video->chroma) &&
                          (e.packet.format.bitDepth == video->bitDepth),
                      what + ": the packet's format");
                Check((static_cast<uint32_t>(sets.sps.profile_idc) == profileIdc) &&
                          (static_cast<uint32_t>(sets.sps.chroma_format_idc) == sps.chromaFormat) &&
                          (sets.sps.bit_depth_luma_minus8 == sps.minus8) && (sets.sps.bit_depth_chroma_minus8 == sps.minus8),
                      what + ": the SPS handed on");
                // The 8x8 transform is every profile's from High on; CABAC every profile's but Baseline's.
                Check((sets.pps.flags.transform_8x8_mode_flag == ((profileIdc >= 100) ? 1u : 0u)) &&
                          (sets.pps.flags.entropy_coding_mode_flag == ((profileIdc == 66) ? 0u : 1u)),
                      what + ": the tools of its profile");
                std::string why;
                Check(VkVaValidatePacket(e.config, e.packet, &why), what + " validates: " + why);
                Check(e.Encode(P(1, 2), 2, 2, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS,
                      what + ", a P picture: " + e.error);
            }
        }
        {
            Encoder e(packed);
            e.Configure(VkVaProfileH264High10, VA_RT_FORMAT_YUV420_10);
            e.sps.profile = 110;
            e.sps.lumaMinus8 = 2;
            Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) &&
                      (e.error == "the SPS's chroma format or bit depth is not the configuration's"),
                  "formats: 10-bit luma with 8-bit chroma is refused" + client + ": " + e.error);
        }
        {
            // A device that codes 4:4:4 with CAVLC: the PPS handed on says so, with a note.
            Encoder e(packed);
            e.config.h264Cabac = false;
            e.Configure(VkVaProfileH264High444Predictive, VA_RT_FORMAT_YUV444);
            e.sps.profile = 244;
            e.sps.chromaFormat = 3;
            Check((e.Encode(Idr(), 1, 0) == VA_STATUS_SUCCESS) &&
                      !e.packet.parameterSets->h264.pps.flags.entropy_coding_mode_flag &&
                      e.packet.parameterSets->h264.pps.flags.transform_8x8_mode_flag,
                  "formats: CAVLC on a device without CABAC" + client + ": " + e.error);
            Check(e.HasNote("the device codes this chroma format with CAVLC"), "formats: the note of it" + client);
            Check((e.Encode(P(1, 2), 2, 2, 1, VA_INVALID_SURFACE, 0, {Va(1, 0)}) == VA_STATUS_SUCCESS) &&
                      !e.packet.parameterSets->h264.pps.flags.entropy_coding_mode_flag,
                  "formats: CAVLC in the next picture" + client + ": " + e.error);
            std::string why;
            Check(VkVaValidatePacket(e.config, e.packet, &why), "formats: the CAVLC packet validates" + client + ": " + why);
        }
    }
    {
        Encoder e;
        e.Configure(VkVaProfileH264High444Predictive, VA_RT_FORMAT_YUV444);
        e.sps.profile = 244;
        e.sps.chromaFormat = 3;
        e.sps.separatePlanes = true;
        Check((e.Encode(Idr(), 1, 0) == VA_STATUS_ERROR_INVALID_PARAMETER) && (e.error == "separate colour planes are not encoded"),
              "formats: separate colour planes are refused: " + e.error);
    }

    // An SPS of the configuration's format that names a profile the configuration does not stand for: the device's
    // session is created with the SPS's profile, and only the configuration's is known to be encoded.
    const struct {
        uint32_t format;
        uint32_t profileIdc;
    } strangers[] = {{2, 110}, {3, 122}, {5, 244}, {6, 122}};
    for (const auto& s : strangers) {
        const auto& f = formats[s.format];
        Encoder e;
        e.Configure(f.profile, f.rtFormat);
        e.sps.profile = s.profileIdc;
        e.sps.chromaFormat = f.chromaFormat;
        e.sps.lumaMinus8 = f.minus8;
        e.sps.chromaMinus8 = f.minus8;
        const VAStatus status = e.Encode(Idr(), 1, 0);
        Check((status != VA_STATUS_SUCCESS) && (e.error.find("an H.264 profile_idc other than the format's") != std::string::npos),
              "formats: an SPS of profile_idc " + std::to_string(s.profileIdc) + " in " + f.name + " is refused: " + e.error);
    }

    // The quantizer down to -QpBdOffsetY (7.4.2.2, 7.4.3): -12 at 10 bits, 0 at 8 bits.
    for (const bool deep : {false, true}) {
        const int32_t lowest = deep ? -12 : 0;
        for (const int32_t initQp : {lowest, 26}) {
            for (const int32_t qp : {lowest, lowest - 1}) {
                Encoder e;
                if (deep) {
                    e.Configure(VkVaProfileH264High10, VA_RT_FORMAT_YUV420_10);
                    e.sps.profile = 110;
                    e.sps.lumaMinus8 = 2;
                    e.sps.chromaMinus8 = 2;
                }
                e.pps.initQp = initQp;
                SliceParams idr = Idr();
                idr.qpDelta = qp - initQp;
                const VAStatus status = e.Encode(idr, 1, 0);
                const std::string what =
                    "formats: QP " + std::to_string(qp) + " from " + std::to_string(initQp) + (deep ? " at 10 bits" : " at 8 bits");
                if (qp == lowest) {
                    Check((status == VA_STATUS_SUCCESS) && (e.packet.h264.constantQp.front() == qp), what + ": " + e.error);
                } else {
                    Check(status != VA_STATUS_SUCCESS, what + " is refused");
                }
            }
        }
    }

    // Cropping in units of CropUnitX and CropUnitY luma samples (7-19 to 7-22): the most that leaves a sample of
    // the 352x288 picture, and one unit more.
    const struct {
        uint32_t format;
        uint32_t right;
        uint32_t bottom;
    } windows[] = {{2, 175, 143}, {4, 175, 287}, {6, 351, 287}};
    for (const auto& w : windows) {
        const auto& f = formats[w.format];
        // Nothing, the width, the height, and a left and right, then a top and bottom that add up to 2^32.
        for (const uint32_t over : {0u, 1u, 2u, 3u, 4u}) {
            Encoder e;
            e.Configure(f.profile, f.rtFormat);
            e.sps.profile = f.profileIdc;
            e.sps.chromaFormat = f.chromaFormat;
            e.sps.cropRight = w.right + ((over == 1) ? 1 : 0);
            e.sps.cropBottom = w.bottom + ((over == 2) ? 1 : 0);
            if (over == 3) {
                e.sps.cropLeft = e.sps.cropRight = 1u << 31;
            } else if (over == 4) {
                e.sps.cropTop = e.sps.cropBottom = 1u << 31;
            }
            const VAStatus status = e.Encode(Idr(), 1, 0);
            const std::string what = std::string("formats: cropping of ") + f.name + ", " + std::to_string(over);
            if (over == 0) {
                Check(status == VA_STATUS_SUCCESS, what + ": " + e.error);
            } else {
                Check((status != VA_STATUS_SUCCESS) && (e.error.find("H.264 cropping past the picture") != std::string::npos),
                      what + " past the picture is refused: " + e.error);
            }
        }
    }
}

int main() {
    TestSlidingWindow();
    TestMarking();
    TestListModification();
    TestLongTermModification();
    TestBLists();
    TestOrderCountsAndWraps();
    TestReusedSurface();
    TestUnitsAndRefusals();
    TestChromiumHeaders();
    TestUnitPlacement();
    TestFormats();
    TestSyntaxEdges();
    TestUnpacked();
    TestUnpackedLists();
    TestTemporalLayers();
    TestRateLayers();
    TestRateControl();
    TestPictureSize();
    TestFillerData();
    TestTranslatorEdges();
    TestVbrAndRateChange();
    TestRateRanges();
    TestMaxFrameSize();
    TestDeltaMapTexels();
    TestDeltaMapFormats();
    TestMapsAndRefresh();
    TestFuzzFindings();
    TestTranslatorWrapper();
    TestNoteLog();
    TestInputEdges();
    if (g_failures) {
        fprintf(stderr, "vkva-encode-h264-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-encode-h264-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
