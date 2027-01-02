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
 * VkVaDecodeH264.cpp: an H.264 VA picture as a decode packet (VkVaDecode.h).
 *
 * The Std SPS and PPS come from VAPictureParameterBufferH264 and VAIQMatrixBufferH264, field by
 * field. Two values VA leaves out are found in
 * the slice header:
 *  - num_ref_idx_l0/l1_default_active_minus1, which the decoder reads to parse the slice header
 *    itself: a P, SP or B slice with num_ref_idx_active_override_flag 0 uses the PPS default, so
 *    its VA num_ref_idx_lX_active_minus1 is the default. A picture whose slices all override keeps
 *    the defaults the context found last.
 *  - IdrPicFlag and idr_pic_id.
 * level_idc is 6.2 when VA's MinLumaBiPredSize8x8 says the level is 3.1 or higher, else 3.0: the
 * one decoding rule that depends on the level (A.3.3.2) holds the same either way.
 */

#if VA_API_SUPPORT

#include <algorithm>
#include <cstring>

#include "VkVaDecodeCodecs.h"
#include "VkVaHeaderBits.h"

namespace vk {
namespace video {
namespace vaapi {
namespace {

// The DPB slots of an H.264 session at most: max_num_ref_frames is at most MaxDpbFrames, which is at
// most 16 (A.3.1), and the picture being decoded takes one more.
constexpr uint32_t kMaxH264DpbSlots = 17;

// The raster position of each coefficient of a 4x4 block in zig-zag order (H.264 Table 8-12).
constexpr uint8_t kZigzag4x4[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
// The raster position of each coefficient of an 8x8 block in frame zig-zag order (Table 8-13).
constexpr uint8_t kZigzag8x8[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

enum SliceType : uint32_t { kSliceP = 0, kSliceB = 1, kSliceI = 2, kSliceSP = 3, kSliceSI = 4 };

StdVideoH264ProfileIdc StdProfileOf(VAProfile profile) {
    // As an integer: the profiles of VkVaVideoFormat.h may be no enumerators of the headers' VAProfile.
    switch (static_cast<int>(profile)) {
        case VAProfileH264ConstrainedBaseline:
            return STD_VIDEO_H264_PROFILE_IDC_BASELINE;
        case VAProfileH264Main:
            return STD_VIDEO_H264_PROFILE_IDC_MAIN;
        case VkVaProfileH264High10:
            return STD_VIDEO_H264_PROFILE_IDC_HIGH_10;
        case VkVaProfileH264High422:
            return STD_VIDEO_H264_PROFILE_IDC_HIGH_422;
        default:
            return STD_VIDEO_H264_PROFILE_IDC_HIGH;
    }
}

// The PPS's initial QPs as H.264 codes them, without QpBdOffsetY. VA-API does not say which form its
// fields have above 8 bits: GStreamer and Chromium copy the coded values, libavcodec adds the offset to
// both. H.264 codes pic_init_qp_minus26 from -(26 + QpBdOffsetY) to 25 (7.4.2.2), so a value above 25
// includes the offset and one below -26 does not. Between these the numbers do not tell, and a positive
// pic_init_qs_minus26 is taken to include it: only SP and SI slices use that one, no High profile has
// them, and encoders code values close to 0 there, 12 less than libavcodec's at 10 bits.
void SetInitialQps(const VAPictureParameterBufferH264& picture, StdVideoH264PictureParameterSet* pps) {
    const int32_t qp = picture.pic_init_qp_minus26;
    const int32_t qs = picture.pic_init_qs_minus26;
    const bool offsetAdded = (qp > 25) || ((qp >= -26) && (qs > 0));
    const int32_t qpBdOffset = offsetAdded ? 6 * picture.bit_depth_luma_minus8 : 0;
    pps->pic_init_qp_minus26 = static_cast<int8_t>(qp - qpBdOffset);
    pps->pic_init_qs_minus26 = static_cast<int8_t>(qs - qpBdOffset);
}

// What the translator reads of a slice header (7.3.3), up to num_ref_idx_active_override_flag.
struct SliceHeader {
    uint32_t nalUnitType = 0;
    uint32_t idrPicId = 0;
    bool overridePresent = false;  // a P, SP or B slice
    uint32_t overrideFlag = 0;
};

bool ReadSliceHeader(const VAPictureParameterBufferH264& picture, const uint8_t* nal, size_t size, SliceHeader* header) {
    if ((size >= 3) && (nal[0] == 0) && (nal[1] == 0) && (nal[2] == 1)) {
        nal += 3;
        size -= 3;
    }
    VkVaHeaderBits bits(nal, size);
    uint32_t value = 0;
    if (!bits.Read(8, &value)) {
        return false;
    }
    header->nalUnitType = value & 0x1f;
    if ((header->nalUnitType != 1) && (header->nalUnitType != 5)) {
        return false;  // a coded slice of a non-IDR or an IDR picture; SVC and MVC slices are not decoded
    }
    uint32_t sliceType = 0;
    if (!bits.ReadUe(&value) || !bits.ReadUe(&sliceType) || !bits.ReadUe(&value)) {
        return false;
    }
    sliceType %= 5;
    const auto& seq = picture.seq_fields.bits;
    const auto& pic = picture.pic_fields.bits;
    if (seq.residual_colour_transform_flag && !bits.Read(2, &value)) {  // colour_plane_id
        return false;
    }
    if (!bits.Read(seq.log2_max_frame_num_minus4 + 4, &value)) {  // frame_num
        return false;
    }
    uint32_t fieldPic = 0;
    if (!seq.frame_mbs_only_flag) {
        if (!bits.Read(1, &fieldPic) || (fieldPic && !bits.Read(1, &value))) {
            return false;
        }
    }
    if ((header->nalUnitType == 5) && !bits.ReadUe(&header->idrPicId)) {
        return false;
    }
    int32_t signedValue = 0;
    if (seq.pic_order_cnt_type == 0) {
        if (!bits.Read(seq.log2_max_pic_order_cnt_lsb_minus4 + 4, &value)) {
            return false;
        }
        if (pic.pic_order_present_flag && !fieldPic && !bits.ReadSe(&signedValue)) {
            return false;
        }
    }
    if ((seq.pic_order_cnt_type == 1) && !seq.delta_pic_order_always_zero_flag) {
        if (!bits.ReadSe(&signedValue)) {
            return false;
        }
        if (pic.pic_order_present_flag && !fieldPic && !bits.ReadSe(&signedValue)) {
            return false;
        }
    }
    if (pic.redundant_pic_cnt_present_flag && !bits.ReadUe(&value)) {
        return false;
    }
    if ((sliceType == kSliceB) && !bits.Read(1, &value)) {  // direct_spatial_mv_pred_flag
        return false;
    }
    header->overridePresent = (sliceType == kSliceP) || (sliceType == kSliceSP) || (sliceType == kSliceB);
    return !header->overridePresent || bits.Read(1, &header->overrideFlag);
}

// True when every list holds only 16, the flat matrices of a stream that sends none.
bool FlatScalingLists(const VAIQMatrixBufferH264& iq, bool transform8x8) {
    for (const auto& list : iq.ScalingList4x4) {
        for (uint8_t value : list) {
            if (value != 16) {
                return false;
            }
        }
    }
    if (transform8x8) {
        for (const auto& list : iq.ScalingList8x8) {
            for (uint8_t value : list) {
                if (value != 16) {
                    return false;
                }
            }
        }
    }
    return true;
}

class VkVaH264Translator final : public VkVaDecodeTranslator {
   public:
    explicit VkVaH264Translator(VAProfile profile) : m_profile(profile) {}

    VAStatus Translate(VASurfaceID target, VkExtent2D targetExtent, const std::vector<VkVaBufferView>& buffers,
                       VkVaDecodeJob* job) override;

    void Forget(VASurfaceID surface) override { m_references.Forget(surface); }

   private:
    const VAProfile m_profile;
    VkVaH264References m_references;
    // The PPS defaults the last slice without an override showed.
    uint8_t m_l0Default = 0;
    uint8_t m_l1Default = 0;
    uint64_t m_pictureCount = 0;
};

VAStatus VkVaH264Translator::Translate(VASurfaceID target, VkExtent2D /*targetExtent*/, const std::vector<VkVaBufferView>& buffers,
                                       VkVaDecodeJob* job) {
    const VkVaBufferView* pictureBuffer =
        VkVaFindBuffer(buffers, VAPictureParameterBufferType, sizeof(VAPictureParameterBufferH264));
    if (pictureBuffer == nullptr) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VAPictureParameterBufferH264 picture;
    memcpy(&picture, pictureBuffer->data, sizeof(picture));
    const auto& seq = picture.seq_fields.bits;
    const auto& pic = picture.pic_fields.bits;
    // Slice groups (FMO), which libva marks deprecated: Vulkan's Std has none.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    const bool sliceGroups = picture.num_slice_groups_minus1 > 0;
#pragma GCC diagnostic pop
    if (sliceGroups) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    std::vector<VASliceParameterBufferH264> sliceStorage;
    const auto slices = VkVaCollectSlices(buffers, sizeof(VASliceParameterBufferH264), &sliceStorage);
    if (slices.empty()) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    std::vector<VkVaH264Slice> referenceSlices(slices.size());
    for (size_t i = 0; i < slices.size(); i++) {
        referenceSlices[i].parameters = slices[i].parameters;
        if (slices[i].data != nullptr) {
            referenceSlices[i].data = slices[i].data->data;
            referenceSlices[i].dataSize = slices[i].data->size;
        }
    }
    VAStatus status = m_references.Build(target, picture, referenceSlices.data(), referenceSlices.size(), &job->references);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    bool intra = true;
    bool idr = false;
    uint32_t idrPicId = 0;
    for (size_t i = 0; i < slices.size(); i++) {
        const VASliceParameterBufferH264& slice = *slices[i].parameters;
        const VkVaBufferView* data = slices[i].data;
        if (data == nullptr) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        const uint32_t sliceType = slice.slice_type % 5;
        intra = intra && ((sliceType == kSliceI) || (sliceType == kSliceSI));
        if ((slice.slice_data_flag == VA_SLICE_DATA_FLAG_ALL) || (slice.slice_data_flag == VA_SLICE_DATA_FLAG_BEGIN)) {
            SliceHeader header;
            if ((static_cast<uint64_t>(slice.slice_data_offset) + slice.slice_data_size <= data->size) &&
                ReadSliceHeader(picture, data->data + slice.slice_data_offset, slice.slice_data_size, &header)) {
                if (i == 0) {
                    idr = (header.nalUnitType == 5);
                    idrPicId = header.idrPicId;
                }
                if (header.overridePresent && !header.overrideFlag) {
                    m_l0Default = slice.num_ref_idx_l0_active_minus1;
                    if (sliceType == kSliceB) {
                        m_l1Default = slice.num_ref_idx_l1_active_minus1;
                    }
                }
            }
        }
        if (!VkVaAppendSlice(*data, slice.slice_data_offset, slice.slice_data_size, slice.slice_data_flag, &job->bytes,
                             &job->offsets)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }

    VkVaH264Picture& h264 = job->h264;
    StdVideoH264SequenceParameterSet& sps = h264.sps;
    sps = {};
    sps.flags.constraint_set1_flag = (m_profile == VAProfileH264ConstrainedBaseline) ? 1 : 0;
    sps.flags.direct_8x8_inference_flag = seq.direct_8x8_inference_flag;
    sps.flags.mb_adaptive_frame_field_flag = seq.mb_adaptive_frame_field_flag;
    sps.flags.frame_mbs_only_flag = seq.frame_mbs_only_flag;
    sps.flags.delta_pic_order_always_zero_flag = seq.delta_pic_order_always_zero_flag;
    sps.flags.separate_colour_plane_flag = seq.residual_colour_transform_flag;
    sps.flags.gaps_in_frame_num_value_allowed_flag = seq.gaps_in_frame_num_value_allowed_flag;
    sps.profile_idc = StdProfileOf(m_profile);
    sps.level_idc = seq.MinLumaBiPredSize8x8 ? STD_VIDEO_H264_LEVEL_IDC_6_2 : STD_VIDEO_H264_LEVEL_IDC_3_0;
    sps.chroma_format_idc = static_cast<StdVideoH264ChromaFormatIdc>(seq.chroma_format_idc);
    sps.bit_depth_luma_minus8 = picture.bit_depth_luma_minus8;
    sps.bit_depth_chroma_minus8 = picture.bit_depth_chroma_minus8;
    sps.log2_max_frame_num_minus4 = seq.log2_max_frame_num_minus4;
    sps.pic_order_cnt_type = static_cast<StdVideoH264PocType>(seq.pic_order_cnt_type);
    sps.log2_max_pic_order_cnt_lsb_minus4 = seq.log2_max_pic_order_cnt_lsb_minus4;
    sps.max_num_ref_frames = picture.num_ref_frames;
    sps.pic_width_in_mbs_minus1 = picture.picture_width_in_mbs_minus1;
    // VA gives the frame height; the SPS counts map units, which are field macroblock pairs when
    // frame_mbs_only_flag is 0.
    sps.pic_height_in_map_units_minus1 = (picture.picture_height_in_mbs_minus1 + 1u) / (2u - seq.frame_mbs_only_flag) - 1u;

    StdVideoH264PictureParameterSet& pps = h264.pps;
    pps = {};
    pps.flags.transform_8x8_mode_flag = pic.transform_8x8_mode_flag;
    pps.flags.redundant_pic_cnt_present_flag = pic.redundant_pic_cnt_present_flag;
    pps.flags.constrained_intra_pred_flag = pic.constrained_intra_pred_flag;
    pps.flags.deblocking_filter_control_present_flag = pic.deblocking_filter_control_present_flag;
    pps.flags.weighted_pred_flag = pic.weighted_pred_flag;
    pps.flags.bottom_field_pic_order_in_frame_present_flag = pic.pic_order_present_flag;
    pps.flags.entropy_coding_mode_flag = pic.entropy_coding_mode_flag;
    pps.num_ref_idx_l0_default_active_minus1 = m_l0Default;
    pps.num_ref_idx_l1_default_active_minus1 = m_l1Default;
    pps.weighted_bipred_idc = static_cast<StdVideoH264WeightedBipredIdc>(pic.weighted_bipred_idc);
    SetInitialQps(picture, &pps);
    pps.chroma_qp_index_offset = picture.chroma_qp_index_offset;
    pps.second_chroma_qp_index_offset = picture.second_chroma_qp_index_offset;

    // VA sends the lists the picture uses, after the SPS/PPS choice and the fall-back rules, in
    // raster order. They go in the PPS, every list present, in the coded (zig-zag) order.
    const VkVaBufferView* iqBuffer = VkVaFindBuffer(buffers, VAIQMatrixBufferType, sizeof(VAIQMatrixBufferH264));
    if (iqBuffer != nullptr) {
        VAIQMatrixBufferH264 iq;
        memcpy(&iq, iqBuffer->data, sizeof(iq));
        if (!FlatScalingLists(iq, pic.transform_8x8_mode_flag)) {
            StdVideoH264ScalingLists& lists = h264.scalingLists;
            lists = {};
            lists.scaling_list_present_mask = pic.transform_8x8_mode_flag ? 0xFF : 0x3F;
            for (uint32_t i = 0; i < STD_VIDEO_H264_SCALING_LIST_4X4_NUM_LISTS; i++) {
                for (uint32_t k = 0; k < STD_VIDEO_H264_SCALING_LIST_4X4_NUM_ELEMENTS; k++) {
                    lists.ScalingList4x4[i][k] = iq.ScalingList4x4[i][kZigzag4x4[k]];
                }
            }
            for (uint32_t i = 0; i < 2; i++) {
                for (uint32_t k = 0; k < STD_VIDEO_H264_SCALING_LIST_8X8_NUM_ELEMENTS; k++) {
                    lists.ScalingList8x8[i][k] = iq.ScalingList8x8[i][kZigzag8x8[k]];
                }
            }
            pps.flags.pic_scaling_matrix_present_flag = 1;
            pps.pScalingLists = &lists;
        }
    }

    StdVideoDecodeH264PictureInfo& std = h264.std;
    std = {};
    std.flags.field_pic_flag = pic.field_pic_flag;
    std.flags.is_intra = intra ? 1 : 0;
    std.flags.IdrPicFlag = idr ? 1 : 0;
    std.flags.bottom_field_flag = (pic.field_pic_flag && (picture.CurrPic.flags & VA_PICTURE_H264_BOTTOM_FIELD)) ? 1 : 0;
    std.flags.is_reference = pic.reference_pic_flag;
    std.flags.complementary_field_pair = job->references.secondField ? 1 : 0;
    std.frame_num = picture.frame_num;
    std.idr_pic_id = static_cast<uint16_t>(idrPicId);
    std.PicOrderCnt[0] = picture.CurrPic.TopFieldOrderCnt;
    std.PicOrderCnt[1] = picture.CurrPic.BottomFieldOrderCnt;

    h264.inlineParameters = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_INLINE_SESSION_PARAMETERS_INFO_KHR, nullptr, &sps, &pps};
    h264.info = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR, &h264.inlineParameters, &std,
                 static_cast<uint32_t>(job->offsets.size()), job->offsets.data()};

    const VkExtent2D codedExtent = {(picture.picture_width_in_mbs_minus1 + 1u) * 16u,
                                    (picture.picture_height_in_mbs_minus1 + 1u) * 16u};
    vk::video::dec::DecodePacket& packet = job->packet;
    packet.picture.target = target;
    packet.picture.displayWidth = static_cast<int32_t>(codedExtent.width);
    packet.picture.displayHeight = static_cast<int32_t>(codedExtent.height);
    packet.picture.flags.progressiveFrame = !pic.field_pic_flag && seq.frame_mbs_only_flag;
    packet.picture.flags.fieldPic = pic.field_pic_flag;
    packet.picture.flags.bottomField = std.flags.bottom_field_flag;
    packet.picture.flags.secondField = job->references.secondField ? 1 : 0;
    packet.picture.flags.topFieldFirst = (picture.CurrPic.TopFieldOrderCnt <= picture.CurrPic.BottomFieldOrderCnt) ? 1 : 0;
    packet.picture.flags.refPic = pic.reference_pic_flag;
    packet.picture.decodePicCount = m_pictureCount++;
    packet.parameterSets.inlineParameterSets = true;
    packet.pCodecPictureInfo = &h264.info;
    packet.setup.pStdReferenceInfo = &job->references.setup.h264;
    VkVaFillPacketReferences(job);
    packet.bitstream.size = job->bytes.size();
    packet.bitstream.sliceCount = static_cast<uint32_t>(job->offsets.size());

    vk::video::dec::DecodeFormat& format = job->format;
    format.codec = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
    format.codecProfile = sps.profile_idc;
    format.chromaSubsampling = VkVaChromaOfFormatIdc(seq.chroma_format_idc);
    format.lumaBitDepth = VkVaBitDepthFlag(picture.bit_depth_luma_minus8 + 8u);
    format.chromaBitDepth = VkVaBitDepthFlag(picture.bit_depth_chroma_minus8 + 8u);
    format.lumaBitDepthMinus8 = picture.bit_depth_luma_minus8;
    format.chromaBitDepthMinus8 = picture.bit_depth_chroma_minus8;
    format.interlaced = !seq.frame_mbs_only_flag;
    format.codedExtent = codedExtent;
    format.displayArea = {{0, 0}, codedExtent};
    format.minPictureCount = picture.num_ref_frames + 1u;
    // The SPS's max_num_ref_frames references and the picture being decoded: VA clients send the
    // active SPS's value with every picture.
    format.dpbSlotCount = std::min<uint32_t>(picture.num_ref_frames + 1u, kMaxH264DpbSlots);
    format.progressive = seq.frame_mbs_only_flag;
    return VA_STATUS_SUCCESS;
}

}  // namespace

std::unique_ptr<VkVaDecodeTranslator> CreateH264Translator(VAProfile profile) {
    return std::make_unique<VkVaH264Translator>(profile);
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
