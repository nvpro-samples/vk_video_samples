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
 * VkVaDecodeVP9.cpp: a VP9 VA picture as a decode packet (VkVaDecode.h).
 *
 * VA sends the decoder's view of a VP9 frame: per-segment quantizer scales and loop filter levels,
 * not base_q_idx, the delta_q values, the loop filter deltas or the segmentation feature data that
 * Vulkan's Std picture information carries (research/decode-av1-vp9-mapping.md section 3). The
 * slice data holds the whole frame, uncompressed header first, so the translator reads that header
 * (VP9 6.2) as NvVideoParser's VulkanVP9Decoder does, and keeps what it carries from frame to frame:
 * the loop filter deltas, the segmentation features and probabilities, and the size and visibility
 * of the previous frame, which decide UsePrevFrameMvs. VA's own fields cross-check the read.
 *
 * refresh_frame_flags is 0xFF: every picture sets up its DPB slot, and a slot is released when its
 * surface leaves reference_frames.
 */

#if VA_API_SUPPORT

#include <cstring>

#include "VkVaDecodeCodecs.h"

namespace vk {
namespace video {
namespace vaapi {
namespace {

// A VP9 header's bits. VP9 has no emulation prevention.
class BitReader {
   public:
    BitReader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

    bool Read(uint32_t count, uint32_t* value) {
        *value = 0;
        if ((count > 32) || (m_position + count > m_size * 8)) {
            return false;
        }
        for (uint32_t i = 0; i < count; i++, m_position++) {
            *value = (*value << 1) | ((m_data[m_position >> 3] >> (7 - (m_position & 7))) & 1u);
        }
        return true;
    }
    uint32_t Bit() {
        uint32_t value = 0;
        m_ok = m_ok && Read(1, &value);
        return value;
    }
    uint32_t Bits(uint32_t count) {
        uint32_t value = 0;
        m_ok = m_ok && Read(count, &value);
        return value;
    }
    bool Ok() const { return m_ok; }
    size_t Position() const { return m_position; }

   private:
    const uint8_t* m_data;
    size_t m_size;
    size_t m_position = 0;
    bool m_ok = true;
};

constexpr uint8_t kMaxProbability = 255;

class VkVaVP9Translator final : public VkVaDecodeTranslator {
   public:
    VAStatus Translate(VASurfaceID target, VkExtent2D targetExtent, const std::vector<VkVaBufferView>& buffers,
                       VkVaDecodeJob* job) override;
    void Forget(VASurfaceID) override {}

   private:
    // Reads the uncompressed header into the job's Std structures. headerSize is its size in bytes,
    // compressedSize the compressed header's.
    bool ReadHeader(const VADecPictureParameterBufferVP9& picture, const uint8_t* frame, size_t size, VkVaVP9Picture* vp9,
                    uint32_t* headerSize, uint32_t* compressedSize);
    void ColorConfig(BitReader& bits, uint32_t profile, StdVideoVP9ColorConfig* color);

    VkVaVP9References m_references;
    // What the header carries from frame to frame (VP9 7.2, setup_past_independence).
    int8_t m_refDeltas[STD_VIDEO_VP9_MAX_REF_FRAMES] = {1, 0, -1, -1};
    int8_t m_modeDeltas[STD_VIDEO_VP9_LOOP_FILTER_ADJUSTMENTS] = {0, 0};
    StdVideoVP9Segmentation m_segmentation = {};
    StdVideoVP9ColorConfig m_color = {};
    bool m_haveLast = false;
    uint32_t m_lastWidth = 0;
    uint32_t m_lastHeight = 0;
    bool m_lastShowFrame = false;
    uint64_t m_pictureCount = 0;
};

void VkVaVP9Translator::ColorConfig(BitReader& bits, uint32_t profile, StdVideoVP9ColorConfig* color) {
    color->BitDepth = (profile >= 2) ? (bits.Bit() ? 12 : 10) : 8;
    color->color_space = static_cast<StdVideoVP9ColorSpace>(bits.Bits(3));
    if (color->color_space != STD_VIDEO_VP9_COLOR_SPACE_RGB) {
        color->flags.color_range = bits.Bit();
        if ((profile == 1) || (profile == 3)) {
            color->subsampling_x = static_cast<uint8_t>(bits.Bit());
            color->subsampling_y = static_cast<uint8_t>(bits.Bit());
            bits.Bit();  // reserved_zero
        } else {
            color->subsampling_x = 1;
            color->subsampling_y = 1;
        }
    } else {
        color->flags.color_range = 1;
        if ((profile == 1) || (profile == 3)) {
            color->subsampling_x = 0;
            color->subsampling_y = 0;
            bits.Bit();  // reserved_zero
        }
    }
}

bool VkVaVP9Translator::ReadHeader(const VADecPictureParameterBufferVP9& picture, const uint8_t* frame, size_t size,
                                   VkVaVP9Picture* vp9, uint32_t* headerSize, uint32_t* compressedSize) {
    BitReader bits(frame, size);
    StdVideoDecodeVP9PictureInfo& std = vp9->std;
    std = {};
    if (bits.Bits(2) != 2) {  // frame_marker
        return false;
    }
    uint32_t profile = bits.Bit();
    profile |= bits.Bit() << 1;
    if ((profile == 3) && bits.Bit()) {
        return false;
    }
    std.profile = static_cast<StdVideoVP9Profile>(profile);
    if (bits.Bit()) {
        return false;  // show_existing_frame: the application shows it, with no decode
    }
    std.frame_type = static_cast<StdVideoVP9FrameType>(bits.Bit());
    std.flags.show_frame = bits.Bit();
    std.flags.error_resilient_mode = bits.Bit();
    std.interpolation_filter = STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP;
    bool intra = false;
    uint32_t width = 0;
    uint32_t height = 0;
    auto frameSize = [&]() {
        width = bits.Bits(16) + 1;
        height = bits.Bits(16) + 1;
    };
    auto renderSize = [&]() {
        if (bits.Bit()) {  // render_and_frame_size_different
            bits.Bits(32);
        }
    };
    auto syncCode = [&]() { return bits.Bits(24) == 0x498342; };
    if (std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY) {
        if (!syncCode()) {
            return false;
        }
        ColorConfig(bits, profile, &m_color);
        frameSize();
        renderSize();
        intra = true;
    } else {
        std.flags.intra_only = std.flags.show_frame ? 0 : bits.Bit();
        std.reset_frame_context = static_cast<uint8_t>(std.flags.error_resilient_mode ? 0 : bits.Bits(2));
        if (std.flags.intra_only) {
            if (!syncCode()) {
                return false;
            }
            if (profile > 0) {
                ColorConfig(bits, profile, &m_color);
            } else {
                m_color = {};
                m_color.color_space = STD_VIDEO_VP9_COLOR_SPACE_BT_601;
                m_color.subsampling_x = 1;
                m_color.subsampling_y = 1;
                m_color.BitDepth = 8;
            }
            bits.Bits(8);  // refresh_frame_flags
            frameSize();
            renderSize();
            intra = true;
        } else {
            bits.Bits(8);  // refresh_frame_flags
            for (uint32_t i = 0; i < STD_VIDEO_VP9_REFS_PER_FRAME; i++) {
                bits.Bits(3);  // ref_frame_idx, which VA sends as last/golden/alt_ref_frame
                std.ref_frame_sign_bias_mask |= static_cast<uint8_t>(bits.Bit() << (STD_VIDEO_VP9_REFERENCE_NAME_LAST_FRAME + i));
            }
            // frame_size_with_refs: a size taken from a reference is VA's frame size.
            bool foundReference = false;
            for (uint32_t i = 0; (i < STD_VIDEO_VP9_REFS_PER_FRAME) && !foundReference; i++) {
                foundReference = bits.Bit();
            }
            if (foundReference) {
                width = picture.frame_width;
                height = picture.frame_height;
            } else {
                frameSize();
            }
            renderSize();
            std.flags.allow_high_precision_mv = bits.Bit();
            if (bits.Bit()) {  // is_filter_switchable
                std.interpolation_filter = STD_VIDEO_VP9_INTERPOLATION_FILTER_SWITCHABLE;
            } else {
                static const StdVideoVP9InterpolationFilter kLiteralToType[4] = {
                    STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SMOOTH, STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP,
                    STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SHARP, STD_VIDEO_VP9_INTERPOLATION_FILTER_BILINEAR};
                std.interpolation_filter = kLiteralToType[bits.Bits(2)];
            }
        }
    }
    if (!std.flags.error_resilient_mode) {
        std.flags.refresh_frame_context = bits.Bit();
        std.flags.frame_parallel_decoding_mode = bits.Bit();
    } else {
        std.flags.frame_parallel_decoding_mode = 1;
    }
    std.frame_context_idx = static_cast<uint8_t>(bits.Bits(2));
    if (intra || std.flags.error_resilient_mode) {
        // setup_past_independence: segmentation features and loop filter deltas to their defaults.
        memset(m_segmentation.FeatureEnabled, 0, sizeof(m_segmentation.FeatureEnabled));
        memset(m_segmentation.FeatureData, 0, sizeof(m_segmentation.FeatureData));
        const int8_t refDeltas[STD_VIDEO_VP9_MAX_REF_FRAMES] = {1, 0, -1, -1};
        memcpy(m_refDeltas, refDeltas, sizeof(m_refDeltas));
        memset(m_modeDeltas, 0, sizeof(m_modeDeltas));
        std.frame_context_idx = 0;
    }

    // loop_filter_params
    StdVideoVP9LoopFilter& loopFilter = vp9->loopFilter;
    loopFilter = {};
    loopFilter.loop_filter_level = static_cast<uint8_t>(bits.Bits(6));
    loopFilter.loop_filter_sharpness = static_cast<uint8_t>(bits.Bits(3));
    loopFilter.flags.loop_filter_delta_enabled = bits.Bit();
    if (loopFilter.flags.loop_filter_delta_enabled) {
        loopFilter.flags.loop_filter_delta_update = bits.Bit();
        if (loopFilter.flags.loop_filter_delta_update) {
            for (uint32_t i = 0; i < STD_VIDEO_VP9_MAX_REF_FRAMES; i++) {
                if (bits.Bit()) {
                    loopFilter.update_ref_delta |= static_cast<uint8_t>(1u << i);
                    const int32_t value = static_cast<int32_t>(bits.Bits(6));
                    m_refDeltas[i] = static_cast<int8_t>(bits.Bit() ? -value : value);
                }
            }
            for (uint32_t i = 0; i < STD_VIDEO_VP9_LOOP_FILTER_ADJUSTMENTS; i++) {
                if (bits.Bit()) {
                    loopFilter.update_mode_delta |= static_cast<uint8_t>(1u << i);
                    const int32_t value = static_cast<int32_t>(bits.Bits(6));
                    m_modeDeltas[i] = static_cast<int8_t>(bits.Bit() ? -value : value);
                }
            }
        }
    }
    memcpy(loopFilter.loop_filter_ref_deltas, m_refDeltas, sizeof(m_refDeltas));
    memcpy(loopFilter.loop_filter_mode_deltas, m_modeDeltas, sizeof(m_modeDeltas));

    // quantization_params
    auto deltaQ = [&]() -> int8_t {
        if (!bits.Bit()) {
            return 0;
        }
        const int32_t value = static_cast<int32_t>(bits.Bits(4));
        return static_cast<int8_t>(bits.Bit() ? -value : value);
    };
    std.base_q_idx = static_cast<uint8_t>(bits.Bits(8));
    std.delta_q_y_dc = deltaQ();
    std.delta_q_uv_dc = deltaQ();
    std.delta_q_uv_ac = deltaQ();

    // segmentation_params
    m_segmentation.flags.segmentation_update_map = 0;
    m_segmentation.flags.segmentation_temporal_update = 0;
    m_segmentation.flags.segmentation_update_data = 0;
    std.flags.segmentation_enabled = bits.Bit();
    if (std.flags.segmentation_enabled) {
        m_segmentation.flags.segmentation_update_map = bits.Bit();
        if (m_segmentation.flags.segmentation_update_map) {
            for (uint32_t i = 0; i < STD_VIDEO_VP9_MAX_SEGMENTATION_TREE_PROBS; i++) {
                m_segmentation.segmentation_tree_probs[i] = static_cast<uint8_t>(bits.Bit() ? bits.Bits(8) : kMaxProbability);
            }
            m_segmentation.flags.segmentation_temporal_update = bits.Bit();
            for (uint32_t i = 0; i < STD_VIDEO_VP9_MAX_SEGMENTATION_PRED_PROB; i++) {
                m_segmentation.segmentation_pred_prob[i] = kMaxProbability;
                if (m_segmentation.flags.segmentation_temporal_update && bits.Bit()) {
                    m_segmentation.segmentation_pred_prob[i] = static_cast<uint8_t>(bits.Bits(8));
                }
            }
        }
        m_segmentation.flags.segmentation_update_data = bits.Bit();
        if (m_segmentation.flags.segmentation_update_data) {
            m_segmentation.flags.segmentation_abs_or_delta_update = bits.Bit();
            memset(m_segmentation.FeatureEnabled, 0, sizeof(m_segmentation.FeatureEnabled));
            memset(m_segmentation.FeatureData, 0, sizeof(m_segmentation.FeatureData));
            static const uint32_t kFeatureBits[STD_VIDEO_VP9_SEG_LVL_MAX] = {8, 6, 2, 0};
            static const bool kFeatureSigned[STD_VIDEO_VP9_SEG_LVL_MAX] = {true, true, false, false};
            for (uint32_t i = 0; i < STD_VIDEO_VP9_MAX_SEGMENTS; i++) {
                for (uint32_t j = 0; j < STD_VIDEO_VP9_SEG_LVL_MAX; j++) {
                    if (bits.Bit()) {
                        m_segmentation.FeatureEnabled[i] |= static_cast<uint8_t>(1u << j);
                        const int32_t value = static_cast<int32_t>(bits.Bits(kFeatureBits[j]));
                        m_segmentation.FeatureData[i][j] = static_cast<int16_t>((kFeatureSigned[j] && bits.Bit()) ? -value : value);
                    }
                }
            }
        }
    }
    vp9->segmentation = m_segmentation;

    // tile_info
    const uint32_t sb64Cols = (((width + 7) >> 3) + 7) >> 3;
    uint32_t minLog2 = 0;
    while ((64u << minLog2) < sb64Cols) {
        minLog2++;
    }
    uint32_t maxLog2 = 1;
    while ((sb64Cols >> maxLog2) >= 4) {
        maxLog2++;
    }
    maxLog2--;
    uint32_t colsLog2 = minLog2;
    while ((colsLog2 < maxLog2) && bits.Bit()) {
        colsLog2++;
    }
    uint32_t rowsLog2 = bits.Bit();
    if (rowsLog2) {
        rowsLog2 += bits.Bit();
    }
    std.tile_cols_log2 = static_cast<uint8_t>(colsLog2);
    std.tile_rows_log2 = static_cast<uint8_t>(rowsLog2);
    *compressedSize = bits.Bits(16);  // header_size_in_bytes
    *headerSize = static_cast<uint32_t>((bits.Position() + 7) / 8);
    if (!bits.Ok() || (width != picture.frame_width) || (height != picture.frame_height)) {
        return false;
    }

    std.flags.UsePrevFrameMvs = (m_haveLast && (width == m_lastWidth) && (height == m_lastHeight) && m_lastShowFrame &&
                                 !std.flags.error_resilient_mode && !intra)
                                    ? 1
                                    : 0;
    m_haveLast = true;
    m_lastWidth = width;
    m_lastHeight = height;
    m_lastShowFrame = std.flags.show_frame;
    return true;
}

VAStatus VkVaVP9Translator::Translate(VASurfaceID target, VkExtent2D /*targetExtent*/, const std::vector<VkVaBufferView>& buffers,
                                      VkVaDecodeJob* job) {
    const VkVaBufferView* pictureBuffer =
        VkVaFindBuffer(buffers, VAPictureParameterBufferType, sizeof(VADecPictureParameterBufferVP9));
    if (pictureBuffer == nullptr) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VADecPictureParameterBufferVP9 picture;
    memcpy(&picture, pictureBuffer->data, sizeof(picture));
    if (!picture.pic_fields.bits.subsampling_x || !picture.pic_fields.bits.subsampling_y) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;  // 4:2:2 and 4:4:4 (profiles 1 and 3) are not offered
    }
    std::vector<VASliceParameterBufferVP9> sliceStorage;
    const auto slices = VkVaCollectSlices(buffers, sizeof(VASliceParameterBufferVP9), &sliceStorage);
    if ((slices.size() != 1) || (slices[0].data == nullptr) ||
        (static_cast<uint64_t>(slices[0].parameters->slice_data_offset) + slices[0].parameters->slice_data_size >
         slices[0].data->size)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const uint8_t* frame = slices[0].data->data + slices[0].parameters->slice_data_offset;
    const uint32_t frameSize = slices[0].parameters->slice_data_size;

    VAStatus status = m_references.Build(target, picture, &job->references);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    VkVaVP9Picture& vp9 = job->vp9;
    uint32_t headerSize = 0;
    uint32_t compressedSize = 0;
    if (!ReadHeader(picture, frame, frameSize, &vp9, &headerSize, &compressedSize) ||
        (static_cast<uint64_t>(headerSize) + compressedSize > frameSize)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    vp9.colorConfig = m_color;
    vp9.colorConfig.BitDepth = picture.bit_depth;
    vp9.colorConfig.subsampling_x = static_cast<uint8_t>(picture.pic_fields.bits.subsampling_x);
    vp9.colorConfig.subsampling_y = static_cast<uint8_t>(picture.pic_fields.bits.subsampling_y);
    StdVideoDecodeVP9PictureInfo& std = vp9.std;
    std.refresh_frame_flags = 0xff;
    std.pColorConfig = &vp9.colorConfig;
    std.pLoopFilter = &vp9.loopFilter;
    std.pSegmentation = &vp9.segmentation;

    job->bytes.assign(frame, frame + frameSize);
    vp9.info = {VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR};
    vp9.info.pStdPictureInfo = &std;
    for (uint32_t i = 0; i < VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR; i++) {
        vp9.info.referenceNameSlotIndices[i] = -1;
    }
    vp9.info.uncompressedHeaderOffset = 0;
    vp9.info.compressedHeaderOffset = headerSize;
    vp9.info.tilesOffset = headerSize + compressedSize;

    const VkExtent2D codedExtent = job->references.codedExtent;
    vk::video::dec::DecodePacket& packet = job->packet;
    packet.picture.target = target;
    packet.picture.displayWidth = static_cast<int32_t>(codedExtent.width);
    packet.picture.displayHeight = static_cast<int32_t>(codedExtent.height);
    packet.picture.flags.progressiveFrame = 1;
    packet.picture.flags.refPic = 1;
    packet.picture.decodePicCount = m_pictureCount++;
    packet.parameterSets.inlineParameterSets = true;
    packet.pCodecPictureInfo = &vp9.info;
    packet.setup.codedExtent = codedExtent;
    VkVaFillPacketReferences(job);
    packet.bitstream.size = job->bytes.size();
    packet.bitstream.sliceCount = 1;

    vk::video::dec::DecodeFormat& format = job->format;
    format.codec = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    format.codecProfile = picture.profile;
    format.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    format.lumaBitDepth = VkVaBitDepthFlag(picture.bit_depth);
    format.chromaBitDepth = VkVaBitDepthFlag(picture.bit_depth);
    format.lumaBitDepthMinus8 = static_cast<uint8_t>(picture.bit_depth - 8);
    format.chromaBitDepthMinus8 = static_cast<uint8_t>(picture.bit_depth - 8);
    format.codedExtent = codedExtent;
    format.displayArea = {{0, 0}, codedExtent};
    format.minPictureCount = STD_VIDEO_VP9_NUM_REF_FRAMES + 1;
    format.progressive = true;
    return VA_STATUS_SUCCESS;
}

}  // namespace

std::unique_ptr<VkVaDecodeTranslator> CreateVP9Translator(VAProfile) { return std::make_unique<VkVaVP9Translator>(); }

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
