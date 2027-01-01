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
 * vkva-layers-encode: a VA encode client with temporal layers, for any VA driver (LIBVA_DRIVER_NAME,
 * LIBVA_DRIVERS_PATH).
 *
 *   vkva-layers-encode --codec h264|h265 --device <render node> --source <yuv420p file> --size WxH --frames N
 *       --out <Annex B stream> [--layers L] [--rc cqp|cbr|vbr] [--bitrates b0,b1,...] [--fps f0,f1,...] [--qp Q]
 *       [--any-driver]
 *
 * One IDR picture, then P pictures in the dyadic pattern of L temporal layers (a period of 2^(L-1) pictures; picture
 * i's layer is L - 1 minus the trailing zero bits of i, at least 0). A picture predicts from the latest picture of a
 * lower layer, or of its own layer for layer 0; the top layer's pictures are not references. The client writes the
 * parameter sets and slice headers as packed headers, as FFmpeg does: H.264 Main with a prefix NAL unit
 * (VAEncPackedHeaderRawData) before each slice that carries its temporal_id, and the list modification that names
 * the reference; H.265 Main with the sub-layers in the VPS and SPS and nuh_temporal_id_plus1 in each slice segment.
 * The first picture sends VAEncMiscParameterTemporalLayerStructure and, under CBR or VBR, one
 * VAEncMiscParameterRateControl and one VAEncMiscParameterFrameRate per layer (temporal_id), with the configuration's
 * VAConfigAttribEncRateControlExt asking for rate control per layer.
 *
 * Prints the driver, the entrypoint, VAConfigAttribEncRateControlExt and each picture's layer. Exit 0 encoded,
 * 1 failed, 77 skipped: no node, no encode entrypoint, or fewer layers in VAConfigAttribEncRateControlExt than asked.
 */

#if VA_API_SUPPORT

#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <va/va_str.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct Options {
    std::string codec = "h264";
    std::string device;
    std::string source;
    std::string out;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frames = 0;
    uint32_t layers = 1;
    std::string rc = "cqp";
    std::vector<uint32_t> bitrates;
    std::vector<uint32_t> fps;
    uint32_t qp = 30;
    // Encode even where VAConfigAttribEncRateControlExt offers fewer layers: the device-free capture driver,
    // whose coded buffers hold the packed headers, to check the client's syntax.
    bool anyDriver = false;
};

bool Ok(VAStatus status, const char* what) {
    if (status != VA_STATUS_SUCCESS) {
        fprintf(stderr, "%s: %s\n", what, vaErrorStr(status));
        return false;
    }
    return true;
}

std::vector<uint32_t> List(const char* text) {
    std::vector<uint32_t> values;
    for (const char* p = text; *p != '\0';) {
        char* end = nullptr;
        values.push_back(static_cast<uint32_t>(strtoul(p, &end, 10)));
        p = (*end == ',') ? end + 1 : end;
        if (end == p) {
            break;
        }
    }
    return values;
}

bool ParseOptions(int argc, char** argv, Options* o) {
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        const bool value = (i + 1 < argc);
        if ((a == "--codec") && value) {
            o->codec = argv[++i];
        } else if ((a == "--device") && value) {
            o->device = argv[++i];
        } else if ((a == "--source") && value) {
            o->source = argv[++i];
        } else if ((a == "--out") && value) {
            o->out = argv[++i];
        } else if ((a == "--size") && value) {
            if (sscanf(argv[++i], "%ux%u", &o->width, &o->height) != 2) {
                return false;
            }
        } else if ((a == "--frames") && value) {
            o->frames = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if ((a == "--layers") && value) {
            o->layers = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if ((a == "--rc") && value) {
            o->rc = argv[++i];
        } else if ((a == "--bitrates") && value) {
            o->bitrates = List(argv[++i]);
        } else if ((a == "--fps") && value) {
            o->fps = List(argv[++i]);
        } else if ((a == "--qp") && value) {
            o->qp = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (a == "--any-driver") {
            o->anyDriver = true;
        } else {
            return false;
        }
    }
    const bool rateControl = (o->rc == "cbr") || (o->rc == "vbr");
    return ((o->codec == "h264") || (o->codec == "h265")) && !o->device.empty() && !o->source.empty() && !o->out.empty() &&
           (o->width != 0) && (o->height != 0) && ((o->width % 16) == 0) && ((o->height % 16) == 0) && (o->frames >= 2) &&
           (o->layers >= 1) && (o->layers <= 4) && ((o->rc == "cqp") || rateControl) &&
           (!rateControl || ((o->bitrates.size() == o->layers) && (o->fps.size() == o->layers))) && (o->qp <= 51);
}

// The dyadic pattern of L layers: picture i's layer, the picture it predicts from, and whether it is a reference.
uint32_t LayerOf(uint32_t i, uint32_t layers) {
    if (i == 0) {
        return 0;
    }
    uint32_t zeros = 0;
    for (uint32_t k = i; ((k & 1) == 0) && (zeros < layers - 1); k >>= 1) {
        zeros++;
    }
    return layers - 1 - zeros;
}
uint32_t RefOf(uint32_t i, uint32_t layers) { return i - (1u << (layers - 1 - LayerOf(i, layers))); }
bool IsReference(uint32_t i, uint32_t layers) { return (layers == 1) || (LayerOf(i, layers) < layers - 1); }
// Whether picture j (before picture i) is still needed at picture i: picture i or a later one predicts from it. A
// later picture predicts at most one period back. Pictures only higher layers need are dropped at a lower layer's
// picture, so the stream without those layers names no missing picture.
bool Needed(uint32_t j, uint32_t i, uint32_t layers) {
    const uint32_t period = 1u << (layers - 1);
    for (uint32_t k = i; k <= i + period; k++) {
        if ((k != 0) && (RefOf(k, layers) == j)) {
            return true;
        }
    }
    return false;
}
// H.264 frame_num: the reference pictures before picture i after the IDR picture.
uint32_t FrameNum(uint32_t i, uint32_t layers) {
    uint32_t count = 0;
    for (uint32_t j = 0; j < i; j++) {
        count += IsReference(j, layers) ? 1 : 0;
    }
    return (i == 0) ? 0 : count % 256;
}

bool Upload(VADisplay display, VASurfaceID surface, const Options& o, const std::vector<uint8_t>& frame) {
    VAImageFormat format = {};
    format.fourcc = VA_FOURCC_NV12;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = 12;
    VAImage image = {};
    if (!Ok(vaCreateImage(display, &format, static_cast<int>(o.width), static_cast<int>(o.height), &image), "vaCreateImage")) {
        return false;
    }
    void* mapped = nullptr;
    bool ok = Ok(vaMapBuffer(display, image.buf, &mapped), "vaMapBuffer image");
    if (ok) {
        uint8_t* base = static_cast<uint8_t*>(mapped);
        const uint8_t* y = frame.data();
        const uint8_t* u = y + static_cast<size_t>(o.width) * o.height;
        const uint8_t* v = u + static_cast<size_t>(o.width / 2) * (o.height / 2);
        for (uint32_t row = 0; row < o.height; row++) {
            memcpy(base + image.offsets[0] + static_cast<size_t>(row) * image.pitches[0], y + static_cast<size_t>(row) * o.width,
                   o.width);
        }
        for (uint32_t row = 0; row < o.height / 2; row++) {
            uint8_t* dst = base + image.offsets[1] + static_cast<size_t>(row) * image.pitches[1];
            for (uint32_t x = 0; x < o.width / 2; x++) {
                dst[2 * x] = u[static_cast<size_t>(row) * (o.width / 2) + x];
                dst[2 * x + 1] = v[static_cast<size_t>(row) * (o.width / 2) + x];
            }
        }
        ok = Ok(vaUnmapBuffer(display, image.buf), "vaUnmapBuffer image") &&
             Ok(vaPutImage(display, surface, image.image_id, 0, 0, o.width, o.height, 0, 0, o.width, o.height), "vaPutImage");
    }
    vaDestroyImage(display, image.image_id);
    return ok;
}

template <typename T>
bool Buffer(VADisplay display, VAContextID context, VABufferType type, const T& data, std::vector<VABufferID>* buffers) {
    VABufferID id = VA_INVALID_ID;
    if (!Ok(vaCreateBuffer(display, context, type, sizeof(T), 1, const_cast<T*>(&data), &id), "vaCreateBuffer")) {
        return false;
    }
    buffers->push_back(id);
    return true;
}

// A misc parameter buffer: VAEncMiscParameterBuffer's type, then the parameter where its flexible data member starts.
template <typename T>
bool Misc(VADisplay display, VAContextID context, VAEncMiscParameterType type, const T& parameter,
          std::vector<VABufferID>* buffers) {
    std::vector<uint8_t> misc(offsetof(VAEncMiscParameterBuffer, data) + sizeof(T), 0);
    const uint32_t typeValue = type;
    memcpy(misc.data(), &typeValue, sizeof(typeValue));
    memcpy(misc.data() + offsetof(VAEncMiscParameterBuffer, data), &parameter, sizeof(T));
    VABufferID id = VA_INVALID_ID;
    if (!Ok(vaCreateBuffer(display, context, VAEncMiscParameterBufferType, static_cast<unsigned int>(misc.size()), 1, misc.data(),
                           &id),
            "vaCreateBuffer misc")) {
        return false;
    }
    buffers->push_back(id);
    return true;
}

// The first picture's layer structure and, under CBR or VBR, each layer's rate control and frame rate.
bool LayerBuffers(VADisplay display, VAContextID context, const Options& o, std::vector<VABufferID>* buffers) {
    if (o.layers > 1) {
        VAEncMiscParameterTemporalLayerStructure structure = {};
        structure.number_of_layers = o.layers;
        structure.periodicity = 1u << (o.layers - 1);
        for (uint32_t k = 0; k < structure.periodicity; k++) {
            structure.layer_id[k] = LayerOf(k + 1, o.layers);
        }
        if (!Misc(display, context, VAEncMiscParameterTypeTemporalLayerStructure, structure, buffers)) {
            return false;
        }
    }
    for (uint32_t layer = 0; (o.rc != "cqp") && (layer < o.layers); layer++) {
        VAEncMiscParameterRateControl rc = {};
        rc.bits_per_second = o.bitrates[layer];
        rc.target_percentage = (o.rc == "vbr") ? 90 : 100;
        rc.window_size = 1000;
        rc.rc_flags.bits.temporal_id = layer;
        VAEncMiscParameterFrameRate fps = {};
        fps.framerate = o.fps[layer];
        fps.framerate_flags.bits.temporal_id = layer;
        if (!Misc(display, context, VAEncMiscParameterTypeRateControl, rc, buffers) ||
            !Misc(display, context, VAEncMiscParameterTypeFrameRate, fps, buffers)) {
            return false;
        }
    }
    return true;
}

// Exp-Golomb and fixed-width writer of RBSP bits.
struct Bits {
    std::vector<uint8_t> bytes;
    uint32_t count = 0;  // bits written
    void U(uint32_t value, uint32_t n) {
        for (uint32_t k = n; k > 0; k--) {
            if ((count % 8) == 0) {
                bytes.push_back(0);
            }
            bytes.back() |= static_cast<uint8_t>(((value >> (k - 1)) & 1u) << (7 - (count % 8)));
            count++;
        }
    }
    void Ue(uint32_t value) {
        const uint32_t v = value + 1;
        uint32_t len = 0;
        while ((v >> len) > 1) {
            len++;
        }
        U(0, len);
        U(v, len + 1);
    }
    void Se(int32_t value) { Ue((value > 0) ? static_cast<uint32_t>(2 * value - 1) : static_cast<uint32_t>(-2 * value)); }
    void Trailing() {
        U(1, 1);
        while ((count % 8) != 0) {
            U(0, 1);
        }
    }
};

// A NAL unit as a packed header: a four-byte start code, the header bytes, the payload with emulation prevention.
void Nal(const std::vector<uint8_t>& header, const Bits& payload, bool wholeBytes, std::vector<uint8_t>* out, uint32_t* bits) {
    const uint8_t start[4] = {0, 0, 0, 1};
    out->insert(out->end(), start, start + 4);
    out->insert(out->end(), header.begin(), header.end());
    uint32_t zeros = 0;
    uint32_t added = 0;
    for (uint8_t byte : payload.bytes) {
        if ((zeros >= 2) && (byte <= 3)) {
            out->push_back(3);
            added++;
            zeros = 0;
        }
        out->push_back(byte);
        zeros = (byte == 0) ? zeros + 1 : 0;
    }
    const uint32_t payloadBits = wholeBytes ? static_cast<uint32_t>(payload.bytes.size()) * 8 : payload.count;
    *bits += (4 + static_cast<uint32_t>(header.size()) + added) * 8 + payloadBits;
}

bool Packed(VADisplay display, VAContextID context, uint32_t type, const std::vector<uint8_t>& data, uint32_t bits,
            std::vector<VABufferID>* buffers) {
    VAEncPackedHeaderParameterBuffer parameter = {};
    parameter.type = type;
    parameter.bit_length = bits;
    parameter.has_emulation_bytes = 1;
    VABufferID id = VA_INVALID_ID;
    if (!Buffer(display, context, VAEncPackedHeaderParameterBufferType, parameter, buffers) ||
        !Ok(vaCreateBuffer(display, context, VAEncPackedHeaderDataBufferType, static_cast<unsigned int>(data.size()), 1,
                           const_cast<uint8_t*>(data.data()), &id),
            "vaCreateBuffer packed data")) {
        return false;
    }
    buffers->push_back(id);
    return true;
}

// H.264 Main: the SPS and PPS of the IDR picture; picture i's prefix NAL unit (with two or more layers) and slice
// header (frame_num and POC lsb of 8 bits).
bool H264Packed(VADisplay display, VAContextID context, const Options& o, uint32_t i, std::vector<VABufferID>* buffers) {
    if (i == 0) {
        std::vector<uint8_t> data;
        uint32_t bits = 0;
        Bits sps;
        sps.U(77, 8);      // profile_idc: Main
        sps.U(0, 8);       // constraint flags, reserved
        sps.U(41, 8);      // level_idc
        sps.Ue(0);         // seq_parameter_set_id
        sps.Ue(4);         // log2_max_frame_num_minus4
        sps.Ue(0);         // pic_order_cnt_type
        sps.Ue(4);         // log2_max_pic_order_cnt_lsb_minus4
        sps.Ue(o.layers);  // max_num_ref_frames
        sps.U(0, 1);       // gaps_in_frame_num_value_allowed_flag
        sps.Ue(o.width / 16 - 1);
        sps.Ue(o.height / 16 - 1);
        sps.U(1, 1);  // frame_mbs_only_flag
        sps.U(1, 1);  // direct_8x8_inference_flag
        sps.U(0, 1);  // frame_cropping_flag
        sps.U(0, 1);  // vui_parameters_present_flag
        sps.Trailing();
        Nal({0x67}, sps, true, &data, &bits);
        Bits pps;
        pps.Ue(0);    // pic_parameter_set_id
        pps.Ue(0);    // seq_parameter_set_id
        pps.U(1, 1);  // entropy_coding_mode_flag: CABAC
        pps.U(0, 1);  // bottom_field_pic_order_in_frame_present_flag
        pps.Ue(0);    // num_slice_groups_minus1
        pps.Ue(0);    // num_ref_idx_l0_default_active_minus1
        pps.Ue(0);    // num_ref_idx_l1_default_active_minus1
        pps.U(0, 1);  // weighted_pred_flag
        pps.U(0, 2);  // weighted_bipred_idc
        pps.Se(static_cast<int32_t>(o.qp) - 26);
        pps.Se(0);    // pic_init_qs_minus26
        pps.Se(0);    // chroma_qp_index_offset
        pps.U(1, 1);  // deblocking_filter_control_present_flag
        pps.U(0, 1);  // constrained_intra_pred_flag
        pps.U(0, 1);  // redundant_pic_cnt_present_flag
        pps.Trailing();
        Nal({0x68}, pps, true, &data, &bits);
        if (!Packed(display, context, VAEncPackedHeaderSequence, data, bits, buffers)) {
            return false;
        }
    }
    const bool idr = (i == 0);
    const bool reference = IsReference(i, o.layers);
    const uint32_t refIdc = reference ? 3 : 0;
    const uint32_t layer = LayerOf(i, o.layers);
    if (o.layers > 1) {
        // nal_unit_header_svc_extension() (G.7.3.1.1) and prefix_nal_unit_svc() of a temporal layer.
        Bits prefix;
        prefix.U(1, 1);            // svc_extension_flag
        prefix.U(idr ? 1 : 0, 1);  // idr_flag
        prefix.U(0, 6);            // priority_id
        prefix.U(1, 1);            // no_inter_layer_pred_flag
        prefix.U(0, 3);            // dependency_id
        prefix.U(0, 4);            // quality_id
        prefix.U(layer, 3);        // temporal_id
        prefix.U(0, 1);            // use_ref_base_pic_flag
        prefix.U(0, 1);            // discardable_flag
        prefix.U(1, 1);            // output_flag
        prefix.U(3, 2);            // reserved_three_2bits
        if (reference) {
            prefix.U(0, 1);  // store_ref_base_pic_flag
            prefix.U(0, 1);  // additional_prefix_nal_unit_extension_flag
        }
        prefix.Trailing();
        std::vector<uint8_t> data;
        uint32_t bits = 0;
        Nal({static_cast<uint8_t>((refIdc << 5) | 14)}, prefix, true, &data, &bits);
        if (!Packed(display, context, VAEncPackedHeaderRawData, data, bits, buffers)) {
            return false;
        }
    }
    Bits slice;
    slice.Ue(0);                        // first_mb_in_slice
    slice.Ue(idr ? 7 : 5);              // slice_type: I or P, all slices
    slice.Ue(0);                        // pic_parameter_set_id
    slice.U(FrameNum(i, o.layers), 8);  // frame_num
    if (idr) {
        slice.Ue(0);  // idr_pic_id
    }
    slice.U((2 * i) % 256, 8);  // pic_order_cnt_lsb
    if (!idr) {
        slice.U(0, 1);  // num_ref_idx_active_override_flag
        // The reference is the latest reference picture unless that one is of a higher layer.
        uint32_t latest = 0;
        for (uint32_t j = 0; j < i; j++) {
            latest = IsReference(j, o.layers) ? j : latest;
        }
        const uint32_t ref = RefOf(i, o.layers);
        if (ref == latest) {
            slice.U(0, 1);  // ref_pic_list_modification_flag_l0
        } else {
            slice.U(1, 1);                                                  // ref_pic_list_modification_flag_l0
            slice.Ue(0);                                                    // modification_of_pic_nums_idc: subtract
            slice.Ue(FrameNum(i, o.layers) - FrameNum(ref, o.layers) - 1);  // abs_diff_pic_num_minus1
            slice.Ue(3);                                                    // end
        }
    }
    if (idr) {
        slice.U(0, 1);  // no_output_of_prior_pics_flag
        slice.U(0, 1);  // long_term_reference_flag
    } else if (reference) {
        slice.U(0, 1);  // adaptive_ref_pic_marking_mode_flag
    }
    if (!idr) {
        slice.Ue(0);  // cabac_init_idc
    }
    slice.Se(0);  // slice_qp_delta
    slice.Ue(0);  // disable_deblocking_filter_idc
    slice.Se(0);  // slice_alpha_c0_offset_div2
    slice.Se(0);  // slice_beta_offset_div2
    std::vector<uint8_t> data;
    uint32_t bits = 0;
    Nal({static_cast<uint8_t>((refIdc << 5) | (idr ? 5 : 1))}, slice, false, &data, &bits);
    return Packed(display, context, VAEncPackedHeaderSlice, data, bits, buffers);
}

// H.265 Main profile_tier_level for maxSubLayersMinus1 sub-layers, without sub-layer profiles and levels: Main, level 4.
void HevcProfileTierLevel(Bits* b, uint32_t maxSubLayersMinus1) {
    b->U(0, 2);            // general_profile_space
    b->U(0, 1);            // general_tier_flag
    b->U(1, 5);            // general_profile_idc: Main
    b->U(0x60000000, 32);  // general_profile_compatibility_flag[1], [2]
    b->U(1, 1);            // general_progressive_source_flag
    b->U(0, 1);            // general_interlaced_source_flag
    b->U(0, 1);            // general_non_packed_constraint_flag
    b->U(1, 1);            // general_frame_only_constraint_flag
    b->U(0, 32);           // 43 reserved zero bits and general_inbld_flag
    b->U(0, 12);
    b->U(120, 8);  // general_level_idc: 4
    for (uint32_t i = 0; i < maxSubLayersMinus1; i++) {
        b->U(0, 2);  // sub_layer_profile_present_flag, sub_layer_level_present_flag
    }
    for (uint32_t i = maxSubLayersMinus1; (maxSubLayersMinus1 > 0) && (i < 8); i++) {
        b->U(0, 2);  // reserved_zero_2bits
    }
}

// H.265 Main: VPS, SPS and PPS of the IDR picture (64x64 CTBs, 8x8 coding blocks, 4x4 to 32x32 transforms in trees
// of the full depth, no AMP, SAO or temporal MVP; POC lsb of 8 bits; the layers as sub-layers) and picture i's slice
// segment header with its short-term set: the reference pictures of the last period.
bool HevcPacked(VADisplay display, VAContextID context, const Options& o, uint32_t i, std::vector<VABufferID>* buffers) {
    const uint32_t subLayersMinus1 = o.layers - 1;
    const uint32_t period = 1u << (o.layers - 1);
    if (i == 0) {
        std::vector<uint8_t> data;
        uint32_t bits = 0;
        Bits vps;
        vps.U(0, 4);                // vps_video_parameter_set_id
        vps.U(1, 1);                // vps_base_layer_internal_flag
        vps.U(1, 1);                // vps_base_layer_available_flag
        vps.U(0, 6);                // vps_max_layers_minus1
        vps.U(subLayersMinus1, 3);  // vps_max_sub_layers_minus1
        vps.U(1, 1);                // vps_temporal_id_nesting_flag
        vps.U(0xffff, 16);          // vps_reserved_0xffff_16bits
        HevcProfileTierLevel(&vps, subLayersMinus1);
        vps.U(0, 1);       // vps_sub_layer_ordering_info_present_flag
        vps.Ue(o.layers);  // vps_max_dec_pic_buffering_minus1
        vps.Ue(0);         // vps_max_num_reorder_pics
        vps.Ue(0);         // vps_max_latency_increase_plus1
        vps.U(0, 6);       // vps_max_layer_id
        vps.Ue(0);         // vps_num_layer_sets_minus1
        vps.U(0, 1);       // vps_timing_info_present_flag
        vps.U(0, 1);       // vps_extension_flag
        vps.Trailing();
        Nal({0x40, 0x01}, vps, true, &data, &bits);
        Bits sps;
        sps.U(0, 4);                // sps_video_parameter_set_id
        sps.U(subLayersMinus1, 3);  // sps_max_sub_layers_minus1
        sps.U(1, 1);                // sps_temporal_id_nesting_flag
        HevcProfileTierLevel(&sps, subLayersMinus1);
        sps.Ue(0);  // sps_seq_parameter_set_id
        sps.Ue(1);  // chroma_format_idc: 4:2:0
        sps.Ue(o.width);
        sps.Ue(o.height);
        sps.U(0, 1);       // conformance_window_flag
        sps.Ue(0);         // bit_depth_luma_minus8
        sps.Ue(0);         // bit_depth_chroma_minus8
        sps.Ue(4);         // log2_max_pic_order_cnt_lsb_minus4
        sps.U(0, 1);       // sps_sub_layer_ordering_info_present_flag
        sps.Ue(o.layers);  // sps_max_dec_pic_buffering_minus1
        sps.Ue(0);         // sps_max_num_reorder_pics
        sps.Ue(0);         // sps_max_latency_increase_plus1
        sps.Ue(0);         // log2_min_luma_coding_block_size_minus3
        sps.Ue(3);         // log2_diff_max_min_luma_coding_block_size
        sps.Ue(0);         // log2_min_luma_transform_block_size_minus2
        sps.Ue(3);         // log2_diff_max_min_luma_transform_block_size
        sps.Ue(4);         // max_transform_hierarchy_depth_inter
        sps.Ue(4);         // max_transform_hierarchy_depth_intra
        sps.U(0, 1);       // scaling_list_enabled_flag
        sps.U(0, 1);       // amp_enabled_flag
        sps.U(0, 1);       // sample_adaptive_offset_enabled_flag
        sps.U(0, 1);       // pcm_enabled_flag
        sps.Ue(0);         // num_short_term_ref_pic_sets
        sps.U(0, 1);       // long_term_ref_pics_present_flag
        sps.U(0, 1);       // sps_temporal_mvp_enabled_flag
        sps.U(0, 1);       // strong_intra_smoothing_enabled_flag
        sps.U(0, 1);       // vui_parameters_present_flag
        sps.U(0, 1);       // sps_extension_present_flag
        sps.Trailing();
        Nal({0x42, 0x01}, sps, true, &data, &bits);
        Bits pps;
        pps.Ue(0);    // pps_pic_parameter_set_id
        pps.Ue(0);    // pps_seq_parameter_set_id
        pps.U(0, 1);  // dependent_slice_segments_enabled_flag
        pps.U(0, 1);  // output_flag_present_flag
        pps.U(0, 3);  // num_extra_slice_header_bits
        pps.U(0, 1);  // sign_data_hiding_enabled_flag
        pps.U(0, 1);  // cabac_init_present_flag
        pps.Ue(0);    // num_ref_idx_l0_default_active_minus1
        pps.Ue(0);    // num_ref_idx_l1_default_active_minus1
        pps.Se(static_cast<int32_t>(o.qp) - 26);
        pps.U(0, 1);  // constrained_intra_pred_flag
        pps.U(0, 1);  // transform_skip_enabled_flag
        pps.U(0, 1);  // cu_qp_delta_enabled_flag
        pps.Se(0);    // pps_cb_qp_offset
        pps.Se(0);    // pps_cr_qp_offset
        pps.U(0, 1);  // pps_slice_chroma_qp_offsets_present_flag
        pps.U(0, 1);  // weighted_pred_flag
        pps.U(0, 1);  // weighted_bipred_flag
        pps.U(0, 1);  // transquant_bypass_enabled_flag
        pps.U(0, 1);  // tiles_enabled_flag
        pps.U(0, 1);  // entropy_coding_sync_enabled_flag
        pps.U(0, 1);  // pps_loop_filter_across_slices_enabled_flag
        pps.U(0, 1);  // deblocking_filter_control_present_flag
        pps.U(0, 1);  // pps_scaling_list_data_present_flag
        pps.U(0, 1);  // lists_modification_present_flag
        pps.Ue(0);    // log2_parallel_merge_level_minus2
        pps.U(0, 1);  // slice_segment_header_extension_present_flag
        pps.U(0, 1);  // pps_extension_present_flag
        pps.Trailing();
        Nal({0x44, 0x01}, pps, true, &data, &bits);
        if (!Packed(display, context, VAEncPackedHeaderSequence, data, bits, buffers)) {
            return false;
        }
    }
    const bool idr = (i == 0);
    Bits slice;
    slice.U(1, 1);  // first_slice_segment_in_pic_flag
    if (idr) {
        slice.U(0, 1);  // no_output_of_prior_pics_flag
    }
    slice.Ue(0);            // slice_pic_parameter_set_id
    slice.Ue(idr ? 2 : 1);  // slice_type: I or P
    if (!idr) {
        slice.U(i % 256, 8);  // slice_pic_order_cnt_lsb
        slice.U(0, 1);        // short_term_ref_pic_set_sps_flag
        // The pictures still needed (Needed), latest first; the picture's reference is used.
        std::vector<uint32_t> kept;
        for (uint32_t j = i; j > 0;) {
            j--;
            if ((j + period >= i) && Needed(j, i, o.layers)) {
                kept.push_back(j);
            }
        }
        slice.Ue(static_cast<uint32_t>(kept.size()));  // num_negative_pics
        slice.Ue(0);                                   // num_positive_pics
        uint32_t previous = i;
        for (uint32_t j : kept) {
            slice.Ue(previous - j - 1);                     // delta_poc_s0_minus1
            slice.U((j == RefOf(i, o.layers)) ? 1 : 0, 1);  // used_by_curr_pic_s0_flag
            previous = j;
        }
        slice.U(0, 1);  // num_ref_idx_active_override_flag
        slice.Ue(0);    // five_minus_max_num_merge_cand
    }
    slice.Se(0);       // slice_qp_delta
    slice.Trailing();  // byte_alignment()
    std::vector<uint8_t> data;
    uint32_t bits = 0;
    const uint32_t type = idr ? 19 : (IsReference(i, o.layers) ? 1 : 0);  // IDR_W_RADL, TRAIL_R, TRAIL_N
    Nal({static_cast<uint8_t>(type << 1), static_cast<uint8_t>(LayerOf(i, o.layers) + 1)}, slice, true, &data, &bits);
    return Packed(display, context, VAEncPackedHeaderSlice, data, bits, buffers);
}

void H264Invalid(VAPictureH264* picture) {
    picture->picture_id = VA_INVALID_SURFACE;
    picture->flags = VA_PICTURE_H264_INVALID;
}

// The parameter buffers of picture i of an H.264 stream; surfaces[k] is picture k's reconstruction.
bool H264Picture(VADisplay display, VAContextID context, const Options& o, uint32_t i, const std::vector<VASurfaceID>& recon,
                 VABufferID coded, std::vector<VABufferID>* buffers) {
    const uint32_t widthMbs = o.width / 16;
    const uint32_t heightMbs = o.height / 16;
    if (i == 0) {
        VAEncSequenceParameterBufferH264 seq = {};
        seq.level_idc = 41;
        seq.intra_period = o.frames;
        seq.intra_idr_period = o.frames;
        seq.ip_period = 1;
        seq.bits_per_second = o.bitrates.empty() ? 0 : o.bitrates.back();
        seq.max_num_ref_frames = o.layers;
        seq.picture_width_in_mbs = static_cast<uint16_t>(widthMbs);
        seq.picture_height_in_mbs = static_cast<uint16_t>(heightMbs);
        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.frame_mbs_only_flag = 1;
        seq.seq_fields.bits.direct_8x8_inference_flag = 1;
        seq.seq_fields.bits.log2_max_frame_num_minus4 = 4;
        seq.seq_fields.bits.pic_order_cnt_type = 0;
        seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
        seq.num_units_in_tick = 1;
        seq.time_scale = 2 * (o.fps.empty() ? 30 : o.fps.back());
        if (!Buffer(display, context, VAEncSequenceParameterBufferType, seq, buffers)) {
            return false;
        }
    }
    const auto picture = [&](uint32_t k) {
        VAPictureH264 p = {};
        p.picture_id = recon[k];
        p.frame_idx = FrameNum(k, o.layers);
        p.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        p.TopFieldOrderCnt = static_cast<int32_t>((2 * k) % 256);
        p.BottomFieldOrderCnt = p.TopFieldOrderCnt;
        return p;
    };
    VAEncPictureParameterBufferH264 pic = {};
    pic.CurrPic = picture(i);
    pic.CurrPic.flags = 0;
    for (VAPictureH264& reference : pic.ReferenceFrames) {
        H264Invalid(&reference);
    }
    // The sliding window's reference pictures: the latest max_num_ref_frames.
    uint32_t held = 0;
    for (uint32_t j = i; (j > 0) && (held < o.layers);) {
        j--;
        if (IsReference(j, o.layers)) {
            pic.ReferenceFrames[held++] = picture(j);
        }
    }
    pic.coded_buf = coded;
    pic.frame_num = static_cast<uint16_t>(FrameNum(i, o.layers));
    pic.pic_init_qp = static_cast<uint8_t>(o.qp);
    pic.pic_fields.bits.idr_pic_flag = (i == 0) ? 1 : 0;
    pic.pic_fields.bits.reference_pic_flag = IsReference(i, o.layers) ? 1 : 0;
    pic.pic_fields.bits.entropy_coding_mode_flag = 1;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    if (!Buffer(display, context, VAEncPictureParameterBufferType, pic, buffers)) {
        return false;
    }
    VAEncSliceParameterBufferH264 slice = {};
    slice.macroblock_address = 0;
    slice.num_macroblocks = widthMbs * heightMbs;
    slice.macroblock_info = VA_INVALID_ID;
    slice.slice_type = (i == 0) ? 2 : 0;
    slice.idr_pic_id = 0;
    slice.pic_order_cnt_lsb = static_cast<uint16_t>((2 * i) % 256);
    for (VAPictureH264& reference : slice.RefPicList0) {
        H264Invalid(&reference);
    }
    for (VAPictureH264& reference : slice.RefPicList1) {
        H264Invalid(&reference);
    }
    if (i != 0) {
        slice.RefPicList0[0] = picture(RefOf(i, o.layers));
    }
    return Buffer(display, context, VAEncSliceParameterBufferType, slice, buffers);
}

void HevcInvalid(VAPictureHEVC* picture) {
    picture->picture_id = VA_INVALID_SURFACE;
    picture->flags = VA_PICTURE_HEVC_INVALID;
}

// The parameter buffers of picture i of an H.265 Main stream; surfaces[k] is picture k's reconstruction.
bool HevcPicture(VADisplay display, VAContextID context, const Options& o, uint32_t i, const std::vector<VASurfaceID>& recon,
                 VABufferID coded, std::vector<VABufferID>* buffers) {
    const uint32_t period = 1u << (o.layers - 1);
    if (i == 0) {
        VAEncSequenceParameterBufferHEVC seq = {};
        seq.general_profile_idc = 1;
        seq.general_level_idc = 120;
        seq.intra_period = o.frames;
        seq.intra_idr_period = o.frames;
        seq.ip_period = 1;
        seq.bits_per_second = o.bitrates.empty() ? 0 : o.bitrates.back();
        seq.pic_width_in_luma_samples = static_cast<uint16_t>(o.width);
        seq.pic_height_in_luma_samples = static_cast<uint16_t>(o.height);
        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.low_delay_seq = 1;
        seq.log2_min_luma_coding_block_size_minus3 = 0;
        seq.log2_diff_max_min_luma_coding_block_size = 3;
        seq.log2_min_transform_block_size_minus2 = 0;
        seq.log2_diff_max_min_transform_block_size = 3;
        seq.max_transform_hierarchy_depth_inter = 4;
        seq.max_transform_hierarchy_depth_intra = 4;
        seq.vui_num_units_in_tick = 1;
        seq.vui_time_scale = o.fps.empty() ? 30 : o.fps.back();
        if (!Buffer(display, context, VAEncSequenceParameterBufferType, seq, buffers)) {
            return false;
        }
    }
    VAEncPictureParameterBufferHEVC pic = {};
    pic.decoded_curr_pic.picture_id = recon[i];
    pic.decoded_curr_pic.pic_order_cnt = static_cast<int32_t>(i);
    for (VAPictureHEVC& reference : pic.reference_frames) {
        HevcInvalid(&reference);
    }
    uint32_t held = 0;
    for (uint32_t j = i; j > 0;) {
        j--;
        if ((j + period >= i) && Needed(j, i, o.layers) && (held < 15)) {
            pic.reference_frames[held].picture_id = recon[j];
            pic.reference_frames[held].pic_order_cnt = static_cast<int32_t>(j);
            pic.reference_frames[held].flags = 0;
            held++;
        }
    }
    const bool reference = IsReference(i, o.layers);
    pic.coded_buf = coded;
    pic.collocated_ref_pic_index = 0xff;
    pic.pic_init_qp = static_cast<uint8_t>(o.qp);
    pic.nal_unit_type = (i == 0) ? 19 : (reference ? 1 : 0);  // IDR_W_RADL, TRAIL_R, TRAIL_N
    pic.pic_fields.bits.idr_pic_flag = (i == 0) ? 1 : 0;
    pic.pic_fields.bits.coding_type = (i == 0) ? 1 : 2;
    pic.pic_fields.bits.reference_pic_flag = reference ? 1 : 0;
    if (!Buffer(display, context, VAEncPictureParameterBufferType, pic, buffers)) {
        return false;
    }
    VAEncSliceParameterBufferHEVC slice = {};
    slice.slice_segment_address = 0;
    slice.num_ctu_in_slice = ((o.width + 63) / 64) * ((o.height + 63) / 64);
    slice.slice_type = (i == 0) ? 2 : 1;  // I, P
    for (VAPictureHEVC& ref : slice.ref_pic_list0) {
        HevcInvalid(&ref);
    }
    for (VAPictureHEVC& ref : slice.ref_pic_list1) {
        HevcInvalid(&ref);
    }
    if (i != 0) {
        const uint32_t ref = RefOf(i, o.layers);
        slice.ref_pic_list0[0].picture_id = recon[ref];
        slice.ref_pic_list0[0].pic_order_cnt = static_cast<int32_t>(ref);
        slice.ref_pic_list0[0].flags = 0;
    }
    slice.max_num_merge_cand = 5;
    slice.slice_fields.bits.last_slice_of_pic_flag = 1;
    slice.slice_fields.bits.collocated_from_l0_flag = 1;
    return Buffer(display, context, VAEncSliceParameterBufferType, slice, buffers);
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!ParseOptions(argc, argv, &o)) {
        fprintf(stderr,
                "usage: vkva-layers-encode --codec h264|h265 --device <node> --source <yuv420p> --size WxH (multiples of 16)"
                " --frames N (>= 2) --out <stream> [--layers L (1-4)] [--rc cqp|cbr|vbr] [--bitrates b0,..] [--fps f0,..]"
                " [--qp Q] [--any-driver]\n");
        return 1;
    }
    const size_t frameBytes = static_cast<size_t>(o.width) * o.height * 3 / 2;
    FILE* source = fopen(o.source.c_str(), "rb");
    if (source == nullptr) {
        fprintf(stderr, "cannot open %s\n", o.source.c_str());
        return 1;
    }
    const int fd = open(o.device.c_str(), O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "SKIP: cannot open %s\n", o.device.c_str());
        fclose(source);
        return 77;
    }
    VADisplay display = vaGetDisplayDRM(fd);
    int major = 0;
    int minor = 0;
    if ((display == nullptr) || (vaInitialize(display, &major, &minor) != VA_STATUS_SUCCESS)) {
        fprintf(stderr, "SKIP: no VA driver initializes on %s\n", o.device.c_str());
        fclose(source);
        close(fd);
        return 77;
    }
    const VAProfile profile = (o.codec == "h264") ? VAProfileH264Main : VAProfileHEVCMain;
    int count = vaMaxNumEntrypoints(display);
    std::vector<VAEntrypoint> entrypoints(static_cast<size_t>(count));
    vaQueryConfigEntrypoints(display, profile, entrypoints.data(), &count);
    VAEntrypoint entrypoint = static_cast<VAEntrypoint>(0);
    for (int k = 0; k < count; k++) {
        if ((entrypoints[k] == VAEntrypointEncSlice) || ((entrypoint == 0) && (entrypoints[k] == VAEntrypointEncSliceLP))) {
            entrypoint = entrypoints[k];
        }
    }
    int status = 1;
    VAConfigAttrib ext = {};
    ext.type = VAConfigAttribEncRateControlExt;
    printf("driver: %s\n", vaQueryVendorString(display));
    const bool rateControl = (o.rc != "cqp");
    if (entrypoint == 0) {
        printf("SKIP: no encode entrypoint for %s\n", vaProfileStr(profile));
        status = 77;
    } else {
        vaGetConfigAttributes(display, profile, entrypoint, &ext, 1);
        VAConfigAttribValEncRateControlExt offer = {};
        offer.value = ext.value;
        printf("profile %s entrypoint %s VAConfigAttribEncRateControlExt 0x%x, %u layers, rate control %s\n", vaProfileStr(profile),
               vaEntrypointStr(entrypoint), ext.value, o.layers, o.rc.c_str());
        if ((o.layers > 1) && !o.anyDriver &&
            ((ext.value == VA_ATTRIB_NOT_SUPPORTED) || (offer.bits.max_num_temporal_layers_minus1 + 1u < o.layers) ||
             (rateControl && !offer.bits.temporal_layer_bitrate_control_flag))) {
            printf("SKIP: the driver offers fewer temporal layers, or no rate control per layer\n");
            status = 77;
        }
    }
    if (status == 1) {
        std::vector<VAConfigAttrib> attributes(3);
        attributes[0].type = VAConfigAttribRTFormat;
        attributes[0].value = VA_RT_FORMAT_YUV420;
        attributes[1].type = VAConfigAttribRateControl;
        attributes[1].value = (o.rc == "cbr") ? VA_RC_CBR : (o.rc == "vbr") ? VA_RC_VBR : VA_RC_CQP;
        attributes[2].type = VAConfigAttribEncPackedHeaders;
        attributes[2].value = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE |
                              ((o.layers > 1) && (o.codec == "h264") ? VA_ENC_PACKED_HEADER_RAW_DATA : 0);
        if ((o.layers > 1) && rateControl) {
            VAConfigAttribValEncRateControlExt asked = {};
            asked.bits.max_num_temporal_layers_minus1 = o.layers - 1;
            asked.bits.temporal_layer_bitrate_control_flag = 1;
            attributes.push_back({VAConfigAttribEncRateControlExt, asked.value});
        }
        // The input, then the reconstructions: picture i reconstructs into recon[i], from a ring that outlasts every
        // picture a DPB holds (a picture predicts at most one period back; H.264's sliding window holds the last
        // max_num_ref_frames reference pictures, within two periods).
        const uint32_t ring = 2 * (1u << (o.layers - 1)) + 1;
        std::vector<VASurfaceID> surfaces(1 + ring, VA_INVALID_SURFACE);
        VAConfigID config = VA_INVALID_ID;
        VAContextID context = VA_INVALID_ID;
        VABufferID coded = VA_INVALID_ID;
        bool ok = Ok(vaCreateConfig(display, profile, entrypoint, attributes.data(), static_cast<int>(attributes.size()), &config),
                     "vaCreateConfig") &&
                  Ok(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, o.width, o.height, surfaces.data(),
                                      static_cast<unsigned int>(surfaces.size()), nullptr, 0),
                     "vaCreateSurfaces") &&
                  Ok(vaCreateContext(display, config, static_cast<int>(o.width), static_cast<int>(o.height), VA_PROGRESSIVE,
                                     surfaces.data(), static_cast<int>(surfaces.size()), &context),
                     "vaCreateContext") &&
                  Ok(vaCreateBuffer(display, context, VAEncCodedBufferType, static_cast<unsigned int>(frameBytes * 2), 1, nullptr,
                                    &coded),
                     "vaCreateBuffer coded");
        std::vector<VASurfaceID> recon(o.frames);
        for (uint32_t i = 0; i < o.frames; i++) {
            recon[i] = surfaces[1 + (i % ring)];
        }
        FILE* out = ok ? fopen(o.out.c_str(), "wb") : nullptr;
        ok = ok && (out != nullptr);
        std::vector<uint8_t> frame(frameBytes);
        for (uint32_t i = 0; ok && (i < o.frames); i++) {
            if (fread(frame.data(), 1, frameBytes, source) != frameBytes) {
                rewind(source);
                ok = (fread(frame.data(), 1, frameBytes, source) == frameBytes);
                if (!ok) {
                    fprintf(stderr, "the source holds no frame of %ux%u\n", o.width, o.height);
                    break;
                }
            }
            ok = Upload(display, surfaces[0], o, frame);
            std::vector<VABufferID> buffers;
            ok = ok && ((o.codec == "h264") ? H264Picture(display, context, o, i, recon, coded, &buffers)
                                            : HevcPicture(display, context, o, i, recon, coded, &buffers));
            ok = ok && ((i != 0) || LayerBuffers(display, context, o, &buffers));
            ok = ok && ((o.codec == "h264") ? H264Packed(display, context, o, i, &buffers)
                                            : HevcPacked(display, context, o, i, &buffers));
            ok = ok && Ok(vaBeginPicture(display, context, surfaces[0]), "vaBeginPicture") &&
                 Ok(vaRenderPicture(display, context, buffers.data(), static_cast<int>(buffers.size())), "vaRenderPicture") &&
                 Ok(vaEndPicture(display, context), "vaEndPicture") && Ok(vaSyncSurface(display, surfaces[0]), "vaSyncSurface");
            for (VABufferID buffer : buffers) {
                vaDestroyBuffer(display, buffer);
            }
            void* mapped = nullptr;
            ok = ok && Ok(vaMapBuffer(display, coded, &mapped), "vaMapBuffer coded");
            uint32_t bytes = 0;
            for (VACodedBufferSegment* segment = static_cast<VACodedBufferSegment*>(mapped); ok && (segment != nullptr);
                 segment = static_cast<VACodedBufferSegment*>(segment->next)) {
                ok = (fwrite(segment->buf, 1, segment->size, out) == segment->size);
                bytes += segment->size;
            }
            if (mapped != nullptr) {
                vaUnmapBuffer(display, coded);
            }
            printf("picture %u layer %u reference %d bytes %u\n", i, LayerOf(i, o.layers), IsReference(i, o.layers) ? 1 : 0, bytes);
        }
        if (out != nullptr) {
            fclose(out);
        }
        if (coded != VA_INVALID_ID) {
            vaDestroyBuffer(display, coded);
        }
        if (context != VA_INVALID_ID) {
            vaDestroyContext(display, context);
        }
        if (surfaces[0] != VA_INVALID_SURFACE) {
            vaDestroySurfaces(display, surfaces.data(), static_cast<int>(surfaces.size()));
        }
        if (config != VA_INVALID_ID) {
            vaDestroyConfig(display, config);
        }
        status = ok ? 0 : 1;
        printf("%s: %u pictures of %s to %s\n", ok ? "encoded" : "FAILED", o.frames, o.codec.c_str(), o.out.c_str());
    }
    vaTerminate(display);
    close(fd);
    fclose(source);
    return status;
}

#else

int main() { return 77; }

#endif  // VA_API_SUPPORT
