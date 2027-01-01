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
 * vkva-rir-encode: a VA encode client with rolling intra refresh by rows (VAEncMiscParameterTypeRIR), for any VA
 * driver (LIBVA_DRIVER_NAME, LIBVA_DRIVERS_PATH).
 *
 *   vkva-rir-encode --codec h264|h265 --device <render node> --source <yuv420p file> --size WxH --frames N
 *       --out <Annex B stream> [--rows R] [--qp Q] [--gray-first] [--no-rir] [--driver-headers]
 *
 * One IDR picture, then P pictures, each predicting from the one before, at a constant QP (CQP). The client writes the
 * parameter sets (H.264 SPS and PPS; H.265 VPS, SPS and PPS) and each slice header as packed headers, as FFmpeg does,
 * so every driver codes the same syntax; --driver-headers sends none and leaves them to the driver. The H.265 syntax
 * follows the driver's attributes, as libva-utils' hevcencode and FFmpeg do: the block sizes from
 * VAConfigAttribEncHEVCBlockSizes, each tool of VAConfigAttribEncHEVCFeatures on only where the driver requires it,
 * and P pictures coded as B slices with equal lists where VAConfigAttribPredictionDirection says a B slice's list 1
 * must not be empty. Every P picture carries a RIR buffer: rows of R
 * macroblock rows (16 pixels, va.h) refreshed per picture, the region moving down the picture, so a cycle is
 * ceil(rows / R) pictures. --gray-first codes a flat gray first picture in place of the source's; with intra
 * refresh the decoded pictures of that stream meet those of the source's stream once a cycle has refreshed every
 * row, which tests/gpu/vkva_rir_check.sh measures. --no-rir sends no RIR buffer (the control).
 *
 * Prints the driver, the entrypoint, VAConfigAttribEncIntraRefresh, the cycle and the H.265 syntax chosen. Exit 0 encoded, 1
 * failed, 77 skipped: no node, no encode entrypoint, or no rolling row refresh in VAConfigAttribEncIntraRefresh.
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
    uint32_t rows = 2;
    uint32_t qp = 30;
    bool grayFirst = false;
    bool rir = true;
    bool packed = true;
};

// The H.265 syntax the driver's attributes allow: sizes as log2, a tool on where the driver requires it, P pictures
// as B slices with list 1 equal to list 0 (generalized P and B) where the driver takes no P slice.
struct HevcShape {
    uint32_t ctbLog2 = 6;
    uint32_t minCbLog2 = 3;
    uint32_t minTbLog2 = 2;
    uint32_t maxTbLog2 = 5;
    uint32_t depthInter = 2;
    uint32_t depthIntra = 2;
    bool amp = false;
    bool sao = false;
    bool temporalMvp = false;
    bool strongIntraSmoothing = false;
    bool signDataHiding = false;
    bool transformSkip = false;
    bool cuQpDelta = false;
    bool pAsB = false;
};

bool Ok(VAStatus status, const char* what) {
    if (status != VA_STATUS_SUCCESS) {
        fprintf(stderr, "%s: %s\n", what, vaErrorStr(status));
        return false;
    }
    return true;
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
        } else if ((a == "--rows") && value) {
            o->rows = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if ((a == "--qp") && value) {
            o->qp = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (a == "--gray-first") {
            o->grayFirst = true;
        } else if (a == "--no-rir") {
            o->rir = false;
        } else if (a == "--driver-headers") {
            o->packed = false;
        } else {
            return false;
        }
    }
    return ((o->codec == "h264") || (o->codec == "h265")) && !o->device.empty() && !o->source.empty() && !o->out.empty() &&
           (o->width != 0) && (o->height != 0) && ((o->width % 16) == 0) && ((o->height % 16) == 0) && (o->frames >= 2) &&
           (o->rows != 0) && (o->qp <= 51);
}

// Writes one yuv420p frame (or a flat gray one) into the surface through an NV12 image.
bool Upload(VADisplay display, VASurfaceID surface, const Options& o, const std::vector<uint8_t>& frame, bool gray) {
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
            uint8_t* dst = base + image.offsets[0] + static_cast<size_t>(row) * image.pitches[0];
            if (gray) {
                memset(dst, 128, o.width);
            } else {
                memcpy(dst, y + static_cast<size_t>(row) * o.width, o.width);
            }
        }
        for (uint32_t row = 0; row < o.height / 2; row++) {
            uint8_t* dst = base + image.offsets[1] + static_cast<size_t>(row) * image.pitches[1];
            for (uint32_t x = 0; x < o.width / 2; x++) {
                dst[2 * x] = gray ? 128 : u[static_cast<size_t>(row) * (o.width / 2) + x];
                dst[2 * x + 1] = gray ? 128 : v[static_cast<size_t>(row) * (o.width / 2) + x];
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

bool RirBuffer(VADisplay display, VAContextID context, uint32_t location, uint32_t size, std::vector<VABufferID>* buffers) {
    // VAEncMiscParameterBuffer's type, then the parameter where its flexible data member starts.
    VAEncMiscParameterRIR rir = {};
    rir.rir_flags.bits.enable_rir_row = 1;
    rir.intra_insertion_location = static_cast<uint16_t>(location);
    rir.intra_insert_size = static_cast<uint16_t>(size);
    rir.qp_delta_for_inserted_intra = 0;
    std::vector<uint8_t> misc(offsetof(VAEncMiscParameterBuffer, data) + sizeof(rir), 0);
    const uint32_t type = VAEncMiscParameterTypeRIR;
    memcpy(misc.data(), &type, sizeof(type));
    memcpy(misc.data() + offsetof(VAEncMiscParameterBuffer, data), &rir, sizeof(rir));
    VABufferID id = VA_INVALID_ID;
    if (!Ok(vaCreateBuffer(display, context, VAEncMiscParameterBufferType, static_cast<unsigned int>(misc.size()), 1, misc.data(),
                           &id),
            "vaCreateBuffer RIR")) {
        return false;
    }
    buffers->push_back(id);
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

// H.264 Main: the SPS and PPS of the IDR picture, and picture i's slice header (frame_num and POC lsb of 8 bits).
bool H264Packed(VADisplay display, VAContextID context, const Options& o, uint32_t i, std::vector<VABufferID>* buffers) {
    if (i == 0) {
        std::vector<uint8_t> data;
        uint32_t bits = 0;
        Bits sps;
        sps.U(77, 8);  // profile_idc: Main
        sps.U(0, 8);   // constraint flags, reserved
        sps.U(41, 8);  // level_idc
        sps.Ue(0);     // seq_parameter_set_id
        sps.Ue(4);     // log2_max_frame_num_minus4
        sps.Ue(0);     // pic_order_cnt_type
        sps.Ue(4);     // log2_max_pic_order_cnt_lsb_minus4
        sps.Ue(1);     // max_num_ref_frames
        sps.U(0, 1);   // gaps_in_frame_num_value_allowed_flag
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
    Bits slice;
    slice.Ue(0);            // first_mb_in_slice
    slice.Ue(idr ? 7 : 5);  // slice_type: I or P, all slices
    slice.Ue(0);            // pic_parameter_set_id
    slice.U(i % 256, 8);    // frame_num
    if (idr) {
        slice.Ue(0);  // idr_pic_id
    }
    slice.U((2 * i) % 256, 8);  // pic_order_cnt_lsb
    if (!idr) {
        slice.U(0, 1);  // num_ref_idx_active_override_flag
        slice.U(0, 1);  // ref_pic_list_modification_flag_l0
    }
    if (idr) {
        slice.U(0, 1);  // no_output_of_prior_pics_flag
        slice.U(0, 1);  // long_term_reference_flag
    } else {
        slice.U(0, 1);  // adaptive_ref_pic_marking_mode_flag
        slice.Ue(0);    // cabac_init_idc
    }
    slice.Se(0);  // slice_qp_delta
    slice.Ue(0);  // disable_deblocking_filter_idc
    slice.Se(0);  // slice_alpha_c0_offset_div2
    slice.Se(0);  // slice_beta_offset_div2
    std::vector<uint8_t> data;
    uint32_t bits = 0;
    Nal({static_cast<uint8_t>(idr ? 0x65 : 0x41)}, slice, false, &data, &bits);
    return Packed(display, context, VAEncPackedHeaderSlice, data, bits, buffers);
}

// H.265 Main profile_tier_level for one layer: Main, level 4.
void HevcProfileTierLevel(Bits* b) {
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
}

// H.265 Main: VPS, SPS and PPS of the IDR picture (the block sizes and tools of the shape; POC lsb of 8 bits) and
// picture i's slice segment header, each P picture predicting from the one before through a short-term set in the
// slice header.
bool HevcPacked(VADisplay display, VAContextID context, const Options& o, const HevcShape& h, uint32_t i,
                std::vector<VABufferID>* buffers) {
    if (i == 0) {
        std::vector<uint8_t> data;
        uint32_t bits = 0;
        Bits vps;
        vps.U(0, 4);        // vps_video_parameter_set_id
        vps.U(1, 1);        // vps_base_layer_internal_flag
        vps.U(1, 1);        // vps_base_layer_available_flag
        vps.U(0, 6);        // vps_max_layers_minus1
        vps.U(0, 3);        // vps_max_sub_layers_minus1
        vps.U(1, 1);        // vps_temporal_id_nesting_flag
        vps.U(0xffff, 16);  // vps_reserved_0xffff_16bits
        HevcProfileTierLevel(&vps);
        vps.U(0, 1);  // vps_sub_layer_ordering_info_present_flag
        vps.Ue(1);    // vps_max_dec_pic_buffering_minus1
        vps.Ue(0);    // vps_max_num_reorder_pics
        vps.Ue(0);    // vps_max_latency_increase_plus1
        vps.U(0, 6);  // vps_max_layer_id
        vps.Ue(0);    // vps_num_layer_sets_minus1
        vps.U(0, 1);  // vps_timing_info_present_flag
        vps.U(0, 1);  // vps_extension_flag
        vps.Trailing();
        Nal({0x40, 0x01}, vps, true, &data, &bits);
        Bits sps;
        sps.U(0, 4);  // sps_video_parameter_set_id
        sps.U(0, 3);  // sps_max_sub_layers_minus1
        sps.U(1, 1);  // sps_temporal_id_nesting_flag
        HevcProfileTierLevel(&sps);
        sps.Ue(0);  // sps_seq_parameter_set_id
        sps.Ue(1);  // chroma_format_idc: 4:2:0
        sps.Ue(o.width);
        sps.Ue(o.height);
        sps.U(0, 1);                               // conformance_window_flag
        sps.Ue(0);                                 // bit_depth_luma_minus8
        sps.Ue(0);                                 // bit_depth_chroma_minus8
        sps.Ue(4);                                 // log2_max_pic_order_cnt_lsb_minus4
        sps.U(0, 1);                               // sps_sub_layer_ordering_info_present_flag
        sps.Ue(1);                                 // sps_max_dec_pic_buffering_minus1
        sps.Ue(0);                                 // sps_max_num_reorder_pics
        sps.Ue(0);                                 // sps_max_latency_increase_plus1
        sps.Ue(h.minCbLog2 - 3);                   // log2_min_luma_coding_block_size_minus3
        sps.Ue(h.ctbLog2 - h.minCbLog2);           // log2_diff_max_min_luma_coding_block_size
        sps.Ue(h.minTbLog2 - 2);                   // log2_min_luma_transform_block_size_minus2
        sps.Ue(h.maxTbLog2 - h.minTbLog2);         // log2_diff_max_min_luma_transform_block_size
        sps.Ue(h.depthInter);                      // max_transform_hierarchy_depth_inter
        sps.Ue(h.depthIntra);                      // max_transform_hierarchy_depth_intra
        sps.U(0, 1);                               // scaling_list_enabled_flag
        sps.U(h.amp ? 1 : 0, 1);                   // amp_enabled_flag
        sps.U(h.sao ? 1 : 0, 1);                   // sample_adaptive_offset_enabled_flag
        sps.U(0, 1);                               // pcm_enabled_flag
        sps.Ue(0);                                 // num_short_term_ref_pic_sets
        sps.U(0, 1);                               // long_term_ref_pics_present_flag
        sps.U(h.temporalMvp ? 1 : 0, 1);           // sps_temporal_mvp_enabled_flag
        sps.U(h.strongIntraSmoothing ? 1 : 0, 1);  // strong_intra_smoothing_enabled_flag
        sps.U(0, 1);                               // vui_parameters_present_flag
        sps.U(0, 1);                               // sps_extension_present_flag
        sps.Trailing();
        Nal({0x42, 0x01}, sps, true, &data, &bits);
        Bits pps;
        pps.Ue(0);                           // pps_pic_parameter_set_id
        pps.Ue(0);                           // pps_seq_parameter_set_id
        pps.U(0, 1);                         // dependent_slice_segments_enabled_flag
        pps.U(0, 1);                         // output_flag_present_flag
        pps.U(0, 3);                         // num_extra_slice_header_bits
        pps.U(h.signDataHiding ? 1 : 0, 1);  // sign_data_hiding_enabled_flag
        pps.U(0, 1);                         // cabac_init_present_flag
        pps.Ue(0);                           // num_ref_idx_l0_default_active_minus1
        pps.Ue(0);                           // num_ref_idx_l1_default_active_minus1
        pps.Se(static_cast<int32_t>(o.qp) - 26);
        pps.U(0, 1);                        // constrained_intra_pred_flag
        pps.U(h.transformSkip ? 1 : 0, 1);  // transform_skip_enabled_flag
        pps.U(h.cuQpDelta ? 1 : 0, 1);      // cu_qp_delta_enabled_flag
        if (h.cuQpDelta) {
            pps.Ue(0);  // diff_cu_qp_delta_depth
        }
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
    slice.Ue(0);  // slice_pic_parameter_set_id
    const bool b = !idr && h.pAsB;
    slice.Ue(idr ? 2 : (b ? 0 : 1));  // slice_type: I, P, or B with equal lists
    if (!idr) {
        slice.U(i % 256, 8);  // slice_pic_order_cnt_lsb
        slice.U(0, 1);        // short_term_ref_pic_set_sps_flag
        slice.Ue(1);          // num_negative_pics
        slice.Ue(0);          // num_positive_pics
        slice.Ue(0);          // delta_poc_s0_minus1[0]
        slice.U(1, 1);        // used_by_curr_pic_s0_flag[0]
        if (h.temporalMvp) {
            slice.U(1, 1);  // slice_temporal_mvp_enabled_flag
        }
    }
    if (h.sao) {
        slice.U(1, 1);  // slice_sao_luma_flag
        slice.U(1, 1);  // slice_sao_chroma_flag
    }
    if (!idr) {
        slice.U(0, 1);  // num_ref_idx_active_override_flag: one entry in each list
        if (b) {
            slice.U(0, 1);  // mvd_l1_zero_flag
        }
        if (h.temporalMvp && b) {
            slice.U(1, 1);  // collocated_from_l0_flag; collocated_ref_idx is 0 with one entry
        }
        slice.Ue(0);  // five_minus_max_num_merge_cand
    }
    slice.Se(0);       // slice_qp_delta
    slice.Trailing();  // byte_alignment()
    std::vector<uint8_t> data;
    uint32_t bits = 0;
    Nal({static_cast<uint8_t>(idr ? (19 << 1) : (1 << 1)), 0x01}, slice, true, &data, &bits);
    return Packed(display, context, VAEncPackedHeaderSlice, data, bits, buffers);
}

void H264Invalid(VAPictureH264* picture) {
    picture->picture_id = VA_INVALID_SURFACE;
    picture->flags = VA_PICTURE_H264_INVALID;
}

// The parameter buffers of picture i of an H.264 stream: IDR at 0, else a P picture predicting from i - 1.
bool H264Picture(VADisplay display, VAContextID context, const Options& o, uint32_t i, VASurfaceID recon, VASurfaceID previous,
                 VABufferID coded, std::vector<VABufferID>* buffers) {
    const uint32_t widthMbs = o.width / 16;
    const uint32_t heightMbs = o.height / 16;
    if (i == 0) {
        VAEncSequenceParameterBufferH264 seq = {};
        seq.level_idc = 41;
        seq.intra_period = o.frames;
        seq.intra_idr_period = o.frames;
        seq.ip_period = 1;
        seq.max_num_ref_frames = 1;
        seq.picture_width_in_mbs = static_cast<uint16_t>(widthMbs);
        seq.picture_height_in_mbs = static_cast<uint16_t>(heightMbs);
        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.frame_mbs_only_flag = 1;
        seq.seq_fields.bits.direct_8x8_inference_flag = 1;
        seq.seq_fields.bits.log2_max_frame_num_minus4 = 4;
        seq.seq_fields.bits.pic_order_cnt_type = 0;
        seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
        seq.num_units_in_tick = 1;
        seq.time_scale = 60;
        if (!Buffer(display, context, VAEncSequenceParameterBufferType, seq, buffers)) {
            return false;
        }
    }
    const uint32_t poc = (2 * i) % 256;
    VAEncPictureParameterBufferH264 pic = {};
    pic.CurrPic.picture_id = recon;
    pic.CurrPic.frame_idx = i % 256;
    pic.CurrPic.TopFieldOrderCnt = static_cast<int32_t>(poc);
    pic.CurrPic.BottomFieldOrderCnt = static_cast<int32_t>(poc);
    for (VAPictureH264& reference : pic.ReferenceFrames) {
        H264Invalid(&reference);
    }
    if (i != 0) {
        pic.ReferenceFrames[0].picture_id = previous;
        pic.ReferenceFrames[0].frame_idx = (i - 1) % 256;
        pic.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        pic.ReferenceFrames[0].TopFieldOrderCnt = static_cast<int32_t>((2 * (i - 1)) % 256);
        pic.ReferenceFrames[0].BottomFieldOrderCnt = pic.ReferenceFrames[0].TopFieldOrderCnt;
    }
    pic.coded_buf = coded;
    pic.frame_num = static_cast<uint16_t>(i % 256);
    pic.pic_init_qp = static_cast<uint8_t>(o.qp);
    pic.pic_fields.bits.idr_pic_flag = (i == 0) ? 1 : 0;
    pic.pic_fields.bits.reference_pic_flag = 1;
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
    slice.pic_order_cnt_lsb = static_cast<uint16_t>(poc);
    for (VAPictureH264& reference : slice.RefPicList0) {
        H264Invalid(&reference);
    }
    for (VAPictureH264& reference : slice.RefPicList1) {
        H264Invalid(&reference);
    }
    if (i != 0) {
        slice.RefPicList0[0] = pic.ReferenceFrames[0];
    }
    return Buffer(display, context, VAEncSliceParameterBufferType, slice, buffers);
}

void HevcInvalid(VAPictureHEVC* picture) {
    picture->picture_id = VA_INVALID_SURFACE;
    picture->flags = VA_PICTURE_HEVC_INVALID;
}

// The parameter buffers of picture i of an H.265 Main stream of the given syntax: IDR at 0, else a P picture (or a B
// with equal lists) predicting from i - 1.
bool HevcPicture(VADisplay display, VAContextID context, const Options& o, const HevcShape& h, uint32_t i, VASurfaceID recon,
                 VASurfaceID previous, VABufferID coded, std::vector<VABufferID>* buffers) {
    if (i == 0) {
        VAEncSequenceParameterBufferHEVC seq = {};
        seq.general_profile_idc = 1;
        seq.general_level_idc = 120;
        seq.intra_period = o.frames;
        seq.intra_idr_period = o.frames;
        seq.ip_period = 1;
        seq.pic_width_in_luma_samples = static_cast<uint16_t>(o.width);
        seq.pic_height_in_luma_samples = static_cast<uint16_t>(o.height);
        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.low_delay_seq = 1;
        seq.seq_fields.bits.amp_enabled_flag = h.amp ? 1 : 0;
        seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = h.sao ? 1 : 0;
        seq.seq_fields.bits.sps_temporal_mvp_enabled_flag = h.temporalMvp ? 1 : 0;
        seq.seq_fields.bits.strong_intra_smoothing_enabled_flag = h.strongIntraSmoothing ? 1 : 0;
        seq.log2_min_luma_coding_block_size_minus3 = static_cast<uint8_t>(h.minCbLog2 - 3);
        seq.log2_diff_max_min_luma_coding_block_size = static_cast<uint8_t>(h.ctbLog2 - h.minCbLog2);
        seq.log2_min_transform_block_size_minus2 = static_cast<uint8_t>(h.minTbLog2 - 2);
        seq.log2_diff_max_min_transform_block_size = static_cast<uint8_t>(h.maxTbLog2 - h.minTbLog2);
        seq.max_transform_hierarchy_depth_inter = static_cast<uint8_t>(h.depthInter);
        seq.max_transform_hierarchy_depth_intra = static_cast<uint8_t>(h.depthIntra);
        seq.vui_num_units_in_tick = 1;
        seq.vui_time_scale = 30;
        if (!Buffer(display, context, VAEncSequenceParameterBufferType, seq, buffers)) {
            return false;
        }
    }
    VAEncPictureParameterBufferHEVC pic = {};
    pic.decoded_curr_pic.picture_id = recon;
    pic.decoded_curr_pic.pic_order_cnt = static_cast<int32_t>(i);
    for (VAPictureHEVC& reference : pic.reference_frames) {
        HevcInvalid(&reference);
    }
    if (i != 0) {
        pic.reference_frames[0].picture_id = previous;
        pic.reference_frames[0].pic_order_cnt = static_cast<int32_t>(i - 1);
        pic.reference_frames[0].flags = 0;
    }
    pic.coded_buf = coded;
    pic.collocated_ref_pic_index = 0xff;
    pic.pic_init_qp = static_cast<uint8_t>(o.qp);
    pic.nal_unit_type = (i == 0) ? 19 : 1;  // IDR_W_RADL, TRAIL_R
    pic.pic_fields.bits.idr_pic_flag = (i == 0) ? 1 : 0;
    pic.pic_fields.bits.coding_type = (i == 0) ? 1 : 2;
    pic.pic_fields.bits.reference_pic_flag = 1;
    pic.pic_fields.bits.sign_data_hiding_enabled_flag = h.signDataHiding ? 1 : 0;
    pic.pic_fields.bits.transform_skip_enabled_flag = h.transformSkip ? 1 : 0;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag = h.cuQpDelta ? 1 : 0;
    if (!Buffer(display, context, VAEncPictureParameterBufferType, pic, buffers)) {
        return false;
    }
    const uint32_t ctb = 1u << h.ctbLog2;
    const uint32_t ctbs = ((o.width + ctb - 1) / ctb) * ((o.height + ctb - 1) / ctb);
    VAEncSliceParameterBufferHEVC slice = {};
    slice.slice_segment_address = 0;
    slice.num_ctu_in_slice = ctbs;
    slice.slice_type = (i == 0) ? 2 : (h.pAsB ? 0 : 1);  // I, P, or B with equal lists
    for (VAPictureHEVC& reference : slice.ref_pic_list0) {
        HevcInvalid(&reference);
    }
    for (VAPictureHEVC& reference : slice.ref_pic_list1) {
        HevcInvalid(&reference);
    }
    if (i != 0) {
        slice.ref_pic_list0[0] = pic.reference_frames[0];
        if (h.pAsB) {
            slice.ref_pic_list1[0] = pic.reference_frames[0];
        }
    }
    slice.max_num_merge_cand = 5;
    slice.slice_fields.bits.slice_sao_luma_flag = h.sao ? 1 : 0;
    slice.slice_fields.bits.slice_sao_chroma_flag = h.sao ? 1 : 0;
    slice.slice_fields.bits.slice_temporal_mvp_enabled_flag = (h.temporalMvp && (i != 0)) ? 1 : 0;
    slice.slice_fields.bits.last_slice_of_pic_flag = 1;
    slice.slice_fields.bits.collocated_from_l0_flag = 1;
    return Buffer(display, context, VAEncSliceParameterBufferType, slice, buffers);
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!ParseOptions(argc, argv, &o)) {
        fprintf(stderr,
                "usage: vkva-rir-encode --codec h264|h265 --device <node> --source <yuv420p> --size WxH (multiples of 16)"
                " --frames N (>= 2) --out <stream> [--rows R] [--qp Q] [--gray-first] [--no-rir] [--driver-headers]\n");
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
    VAConfigAttrib refresh = {};
    refresh.type = VAConfigAttribEncIntraRefresh;
    const uint32_t rows = o.height / 16;
    const uint32_t cycle = (rows + o.rows - 1) / o.rows;
    printf("driver: %s\n", vaQueryVendorString(display));
    if (entrypoint == 0) {
        printf("SKIP: no encode entrypoint for %s\n", vaProfileStr(profile));
        status = 77;
    } else {
        vaGetConfigAttributes(display, profile, entrypoint, &refresh, 1);
        printf(
            "profile %s entrypoint %s VAConfigAttribEncIntraRefresh 0x%x, %u rows of macroblocks, %u per picture: a cycle of "
            "%u pictures\n",
            vaProfileStr(profile), vaEntrypointStr(entrypoint), refresh.value, rows, o.rows, cycle);
        if (o.rir && ((refresh.value == VA_ATTRIB_NOT_SUPPORTED) || !(refresh.value & VA_ENC_INTRA_REFRESH_ROLLING_ROW))) {
            printf("SKIP: the driver offers no rolling intra refresh by rows\n");
            status = 77;
        }
    }
    HevcShape shape;
    if ((status == 1) && (o.codec == "h265")) {
        VAConfigAttrib hevc[3] = {};
        hevc[0].type = VAConfigAttribEncHEVCBlockSizes;
        hevc[1].type = VAConfigAttribEncHEVCFeatures;
        hevc[2].type = VAConfigAttribPredictionDirection;
        vaGetConfigAttributes(display, profile, entrypoint, hevc, 3);
        if (hevc[0].value != VA_ATTRIB_NOT_SUPPORTED) {
            VAConfigAttribValEncHEVCBlockSizes sizes = {};
            sizes.value = hevc[0].value;
            shape.ctbLog2 = sizes.bits.log2_max_coding_tree_block_size_minus3 + 3;
            shape.minCbLog2 = sizes.bits.log2_min_luma_coding_block_size_minus3 + 3;
            shape.minTbLog2 = sizes.bits.log2_min_luma_transform_block_size_minus2 + 2;
            shape.maxTbLog2 = sizes.bits.log2_max_luma_transform_block_size_minus2 + 2;
            shape.depthInter = sizes.bits.max_max_transform_hierarchy_depth_inter;
            shape.depthIntra = sizes.bits.max_max_transform_hierarchy_depth_intra;
        }
        if (hevc[1].value != VA_ATTRIB_NOT_SUPPORTED) {
            VAConfigAttribValEncHEVCFeatures features = {};
            features.value = hevc[1].value;
            shape.amp = (features.bits.amp == VA_FEATURE_REQUIRED);
            shape.sao = (features.bits.sao == VA_FEATURE_REQUIRED);
            shape.temporalMvp = (features.bits.temporal_mvp == VA_FEATURE_REQUIRED);
            shape.strongIntraSmoothing = (features.bits.strong_intra_smoothing == VA_FEATURE_REQUIRED);
            shape.signDataHiding = (features.bits.sign_data_hiding == VA_FEATURE_REQUIRED);
            shape.transformSkip = (features.bits.transform_skip == VA_FEATURE_REQUIRED);
            shape.cuQpDelta = (features.bits.cu_qp_delta == VA_FEATURE_REQUIRED);
        }
        shape.pAsB = (hevc[2].value != VA_ATTRIB_NOT_SUPPORTED) && (hevc[2].value & VA_PREDICTION_DIRECTION_BI_NOT_EMPTY);
        printf(
            "h265: block sizes 0x%x features 0x%x prediction 0x%x: CTB %u, CB %u, TB %u-%u, depths %u/%u, amp %d sao %d "
            "tmvp %d strong %d sdh %d tskip %d cuqpd %d, P as B %d\n",
            hevc[0].value, hevc[1].value, hevc[2].value, 1u << shape.ctbLog2, 1u << shape.minCbLog2, 1u << shape.minTbLog2,
            1u << shape.maxTbLog2, shape.depthInter, shape.depthIntra, shape.amp, shape.sao, shape.temporalMvp,
            shape.strongIntraSmoothing, shape.signDataHiding, shape.transformSkip, shape.cuQpDelta, shape.pAsB);
        if ((shape.ctbLog2 < shape.minCbLog2) || (shape.maxTbLog2 < shape.minTbLog2) || (shape.maxTbLog2 > shape.ctbLog2) ||
            (shape.minTbLog2 >= shape.minCbLog2) || ((o.width % (1u << shape.minCbLog2)) != 0) ||
            ((o.height % (1u << shape.minCbLog2)) != 0)) {
            printf("SKIP: the driver's H.265 block sizes do not fit the picture or each other\n");
            status = 77;
        }
    }
    if (status == 1) {
        VAConfigAttrib attributes[3] = {};
        attributes[0].type = VAConfigAttribRTFormat;
        attributes[0].value = VA_RT_FORMAT_YUV420;
        attributes[1].type = VAConfigAttribRateControl;
        attributes[1].value = VA_RC_CQP;
        attributes[2].type = VAConfigAttribEncPackedHeaders;
        attributes[2].value = o.packed ? (VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE) : VA_ENC_PACKED_HEADER_NONE;
        VAConfigID config = VA_INVALID_ID;
        VAContextID context = VA_INVALID_ID;
        VASurfaceID surfaces[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};  // input, two reconstructions
        VABufferID coded = VA_INVALID_ID;
        bool ok =
            Ok(vaCreateConfig(display, profile, entrypoint, attributes, 3, &config), "vaCreateConfig") &&
            Ok(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, o.width, o.height, surfaces, 3, nullptr, 0), "vaCreateSurfaces") &&
            Ok(vaCreateContext(display, config, static_cast<int>(o.width), static_cast<int>(o.height), VA_PROGRESSIVE, surfaces, 3,
                               &context),
               "vaCreateContext") &&
            Ok(vaCreateBuffer(display, context, VAEncCodedBufferType, static_cast<unsigned int>(frameBytes * 2), 1, nullptr,
                              &coded),
               "vaCreateBuffer coded");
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
            ok = Upload(display, surfaces[0], o, frame, o.grayFirst && (i == 0));
            const VASurfaceID recon = surfaces[1 + (i % 2)];
            const VASurfaceID previous = surfaces[1 + ((i + 1) % 2)];
            std::vector<VABufferID> buffers;
            ok = ok && ((o.codec == "h264") ? H264Picture(display, context, o, i, recon, previous, coded, &buffers)
                                            : HevcPicture(display, context, o, shape, i, recon, previous, coded, &buffers));
            if (ok && o.packed) {
                ok = (o.codec == "h264") ? H264Packed(display, context, o, i, &buffers)
                                         : HevcPacked(display, context, o, shape, i, &buffers);
            }
            if (ok && o.rir && (i != 0)) {
                ok = RirBuffer(display, context, ((i - 1) * o.rows) % rows, o.rows, &buffers);
            }
            ok = ok && Ok(vaBeginPicture(display, context, surfaces[0]), "vaBeginPicture") &&
                 Ok(vaRenderPicture(display, context, buffers.data(), static_cast<int>(buffers.size())), "vaRenderPicture") &&
                 Ok(vaEndPicture(display, context), "vaEndPicture") && Ok(vaSyncSurface(display, surfaces[0]), "vaSyncSurface");
            for (VABufferID buffer : buffers) {
                vaDestroyBuffer(display, buffer);
            }
            void* mapped = nullptr;
            ok = ok && Ok(vaMapBuffer(display, coded, &mapped), "vaMapBuffer coded");
            for (VACodedBufferSegment* segment = static_cast<VACodedBufferSegment*>(mapped); ok && (segment != nullptr);
                 segment = static_cast<VACodedBufferSegment*>(segment->next)) {
                ok = (fwrite(segment->buf, 1, segment->size, out) == segment->size);
            }
            if (mapped != nullptr) {
                vaUnmapBuffer(display, coded);
            }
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
            vaDestroySurfaces(display, surfaces, 3);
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
