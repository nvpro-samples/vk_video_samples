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

// vk-video-adapter-trace runs the packet parser (VkVideoPacketParser.h) over an H.264, H.265, AV1
// or VP9 stream with no Vulkan device. NvVideoParser parses the stream and builds each picture's
// decode packet, and a recording decoder in place of VkVideoDecoder assigns the DPB slots with the
// slot mapper and writes what the decode would submit: the setup slot, the reference slots with
// their Std reference information, the codec's slot arrays, and the begin-coding list
// VkVideoDecoder builds from them. The recording decoder and its picture pool make the choices of
// VkVideoDecoder and VulkanVideoFrameBuffer that reach the parser: how many pictures there are,
// which free picture a new one takes, and when a new video session resets the DPB.
//
// scripts/slot_oracle.py checks the trace against the DPB slot rules of the Vulkan specification.
// See ../README.md.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "StreamInput.h"
#include "TraceClient.h"
#include "vkvideo_packet/PacketRecord.h"
#include "vkvideo_parser/VkVideoPacketParser.h"

using namespace parser_trace;

namespace {

// VkVideoDecoder: the decode images in flight beyond the parser's minimum number of pictures, and
// VulkanVideoFrameBuffer::maxImages.
constexpr uint32_t kDecodeImagesInFlight = 8;
constexpr uint32_t kMaxImages = 32;
constexpr uint32_t kMaxActiveReferencePictures = vk::video::dec::MaxReferenceSlots;

// The pictures the parser decodes into, managed as VulkanVideoFrameBuffer manages them: a picture
// is free when nothing holds it, and a new picture takes the free one decoded longest ago. The
// consumer takes a displayed picture at once, so display holds no picture.
class PicturePool {
   public:
    explicit PicturePool(FILE* out) : m_out(out) {}

    void Grow(uint32_t count) {
        while (m_pictures.size() < count) {
            m_pictures.push_back(std::make_unique<vkPicBuffBase>());
            m_decodedSinceReserve.push_back(false);
        }
    }

    uint32_t Size() const { return static_cast<uint32_t>(m_pictures.size()); }

    void SetDecodeOrder(int32_t picIdx, uint64_t decodeOrder) {
        if ((picIdx >= 0) && (static_cast<size_t>(picIdx) < m_pictures.size())) {
            m_pictures[picIdx]->m_decodeOrder = decodeOrder;
            m_decodedSinceReserve[picIdx] = true;
        }
    }

    // VulkanVideoFrameBuffer::ReservePictureBuffer: the free picture decoded longest ago.
    vkPicBuffBase* ReservePictureBuffer() {
        int32_t found = -1;
        int64_t minDecodeOrder = std::numeric_limits<int64_t>::max();
        for (uint32_t picIdx = 0; picIdx < m_pictures.size(); picIdx++) {
            const int64_t decodeOrder = static_cast<int64_t>(m_pictures[picIdx]->m_decodeOrder);
            if (m_pictures[picIdx]->IsAvailable() && (decodeOrder < minDecodeOrder)) {
                found = static_cast<int32_t>(picIdx);
                minDecodeOrder = decodeOrder;
            }
        }
        if (found < 0) {
            Line("reserve-failed").Num("pool", Size()).Emit(m_out);
            return nullptr;
        }
        vkPicBuffBase* picture = m_pictures[found].get();
        picture->Reset();
        picture->AddRef();
        picture->m_picIdx = found;
        m_decodedSinceReserve[found] = false;
        return picture;
    }

    int32_t QueueDecodedPictureForDisplay(int8_t picId, VulkanVideoDisplayPictureInfo* pDispInfo) {
        Line("disp").Num("idx", picId).Num("pts", (pDispInfo != nullptr) ? pDispInfo->timestamp : 0).Emit(m_out);
        // A picture no decode wrote since the pool gave it out holds no image of the stream.
        if ((picId >= 0) && (static_cast<size_t>(picId) < m_pictures.size()) && !m_decodedSinceReserve[picId]) {
            Line("disp-undecoded").Num("idx", picId).Emit(m_out);
        }
        m_displayed++;
        return picId;
    }

    uint64_t Displayed() const { return m_displayed; }

   private:
    FILE* m_out;
    std::vector<std::unique_ptr<vkPicBuffBase>> m_pictures;
    std::vector<bool> m_decodedSinceReserve;
    uint64_t m_displayed = 0;
};

// The video session VkVideoDecoder::StartVideoSequence keeps or creates. A new session starts with
// every DPB slot inactive (the decoder resets it before its first decode).
struct Session {
    bool exists = false;
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    VkVideoChromaSubsamplingFlagBitsKHR chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_INVALID_KHR;
    VkVideoComponentBitDepthFlagsKHR lumaBitDepth = 0;
    VkVideoComponentBitDepthFlagsKHR chromaBitDepth = 0;
    uint32_t codecProfile = 0;
    bool canUseFields = false;
    VkExtent2D maxCodedExtent = {};
    uint32_t maxDpbSlots = 0;
    uint32_t maxActiveReferencePictures = 0;
};

const char* CodecName(VkVideoCodecOperationFlagBitsKHR codec) {
    switch (codec) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            return "h264";
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            return "h265";
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
            return "av1";
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
            return "vp9";
        default:
            return "unknown";
    }
}

// The Std reference information in the pNext chain of a reference slot, or nullptr.
template <typename DpbSlotInfo>
const DpbSlotInfo* FindDpbSlotInfo(const VkVideoReferenceSlotInfoKHR& slot, VkStructureType type) {
    const auto* next = static_cast<const VkBaseInStructure*>(slot.pNext);
    while (next != nullptr) {
        if (next->sType == type) {
            return reinterpret_cast<const DpbSlotInfo*>(next);
        }
        next = next->pNext;
    }
    return nullptr;
}

// The bits of a Std flags word that no named member of Flags covers: they must be zero, as the
// Vulkan Video Std headers' reserved bits are. setNamed sets every named member to 1.
template <typename Flags, typename SetNamed>
uint32_t UnnamedFlagBits(const Flags& flags, SetNamed setNamed) {
    static_assert(sizeof(Flags) == sizeof(uint32_t), "a Std flags word");
    Flags named;
    memset(&named, 0, sizeof(named));
    setNamed(named);
    uint32_t namedWord = 0;
    uint32_t word = 0;
    memcpy(&namedWord, &named, sizeof(namedWord));
    memcpy(&word, &flags, sizeof(word));
    return word & ~namedWord;
}

// The unnamed bits of the H.264 or H.265 picture information's and setup reference information's
// flags words a packet hands the decoder; zero for the other codecs.
uint32_t PacketUnnamedFlagBits(const vk::video::dec::DecodePacket& packet) {
    const auto* info = static_cast<const VkBaseInStructure*>(packet.pCodecPictureInfo);
    if (info == nullptr) {
        return 0;
    }
    uint32_t bits = 0;
    if (info->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR) {
        const auto* std = reinterpret_cast<const VkVideoDecodeH264PictureInfoKHR*>(info)->pStdPictureInfo;
        bits |= UnnamedFlagBits(std->flags, [](StdVideoDecodeH264PictureInfoFlags& f) {
            f.field_pic_flag = f.is_intra = f.IdrPicFlag = f.bottom_field_flag = f.is_reference = f.complementary_field_pair = 1;
        });
        if (packet.setup.pStdReferenceInfo != nullptr) {
            const auto* setup = static_cast<const StdVideoDecodeH264ReferenceInfo*>(packet.setup.pStdReferenceInfo);
            bits |= UnnamedFlagBits(setup->flags, [](StdVideoDecodeH264ReferenceInfoFlags& f) {
                f.top_field_flag = f.bottom_field_flag = f.used_for_long_term_reference = f.is_non_existing = 1;
            });
        }
    } else if (info->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR) {
        const auto* std = reinterpret_cast<const VkVideoDecodeH265PictureInfoKHR*>(info)->pStdPictureInfo;
        bits |= UnnamedFlagBits(std->flags, [](StdVideoDecodeH265PictureInfoFlags& f) {
            f.IrapPicFlag = f.IdrPicFlag = f.IsReference = f.short_term_ref_pic_set_sps_flag = 1;
        });
        if (packet.setup.pStdReferenceInfo != nullptr) {
            const auto* setup = static_cast<const StdVideoDecodeH265ReferenceInfo*>(packet.setup.pStdReferenceInfo);
            bits |= UnnamedFlagBits(setup->flags, [](StdVideoDecodeH265ReferenceInfoFlags& f) {
                f.used_for_long_term_reference = f.unused_for_reference = 1;
            });
        }
    }
    return bits;
}

// The recording decoder: what VkVideoDecoder would submit for each picture, as trace lines.
class RecordingDecoder : public vk::video::dec::IDecodeContext {
   public:
    RecordingDecoder(FILE* out, VkVideoCodecOperationFlagBitsKHR codec, PicturePool& pool, uint32_t offsetAlignment,
                     uint32_t sizeAlignment, VkVideoChromaSubsamplingFlagsKHR refusedChroma)
        : m_out(out),
          m_codec(codec),
          m_pool(pool),
          m_offsetAlignment(offsetAlignment),
          m_sizeAlignment(sizeAlignment),
          m_refusedChroma(refusedChroma) {}

    ~RecordingDecoder() {
        if (m_slotMap != nullptr) {
            vvsDpbMapDestroy(m_slotMap, nullptr);
        }
    }

    // VkVideoDecoder::Configure: the number of pictures, and the session.
    // --dpb-slots-zero: the formats name no DPB slot count, as a VA-API client gives none for H.265,
    // VP9 and AV1.
    void SetZeroDpbSlots(bool zero) { m_zeroDpbSlots = zero; }

    VkResult Configure(const vk::video::dec::DecodeFormat& givenFormat, vk::video::dec::ConfigureResult* result) override {
        vk::video::dec::DecodeFormat zeroSlotFormat = givenFormat;
        zeroSlotFormat.dpbSlotCount = 0;
        const vk::video::dec::DecodeFormat& decodeFormat = m_zeroDpbSlots ? zeroSlotFormat : givenFormat;
        // A sequence the device does not decode: VkVideoDecoder refuses it before it allocates a
        // picture or touches the session.
        if ((decodeFormat.chromaSubsampling & m_refusedChroma) != 0) {
            Line("seq-refused")
                .Num("index", static_cast<int64_t>(m_sequences++))
                .Num("chroma", decodeFormat.chromaSubsampling)
                .Emit(m_out);
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        }
        const vk::video::dec::DecodeFormat* format = &decodeFormat;
        // A sequence update reconfigures the format or the coded extent of the last sequence the
        // decoder accepted.
        const bool reconfigureFormat =
            format->sequenceUpdate &&
            ((format->codec != m_accepted.codec) || (format->chromaSubsampling != m_accepted.chromaSubsampling) ||
             (format->lumaBitDepthMinus8 != m_accepted.lumaBitDepthMinus8) ||
             (format->chromaBitDepthMinus8 != m_accepted.chromaBitDepthMinus8) || (format->progressive != m_accepted.progressive));
        const bool reconfigureExtent = format->sequenceUpdate && ((format->codedExtent.width != m_accepted.codedExtent.width) ||
                                                                  (format->codedExtent.height != m_accepted.codedExtent.height));

        const uint32_t numDecodeSurfaces =
            std::min(kMaxImages, std::max(m_pool.Size(), format->minPictureCount + kDecodeImagesInFlight));
        m_pool.Grow(numDecodeSurfaces);

        const uint32_t maxDpbSlots = format->dpbSlotCount;
        // VkVideoDecoder::GetSessionSize, on a device that decodes H.264 up to 4096x4096 with 17 DPB
        // slots and the other codecs up to 8192x8192 with 16: H.264 and H.265 sessions take the
        // stream's size in whole macroblocks or 64x64 coding tree blocks, H.264 the stream's DPB slots
        // (17 when the producer gives none) and H.265 the codec's; VP9 and AV1 sessions the larger of
        // the stream's size and 4096x2304 in each dimension and 8 references and the current picture.
        // One active reference picture per slot up to 16, every one the device allows (here 16) for a
        // session that decodes fields. VulkanVideoSession::IsCompatible is asked with the same counts.
        const uint32_t pictureWidth = std::max(format->displayArea.extent.width, format->codedExtent.width);
        const uint32_t pictureHeight = std::max(format->displayArea.extent.height, format->codedExtent.height);
        const uint32_t deviceMaxExtent = (format->codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) ? 4096 : 8192;
        const uint32_t deviceMaxDpbSlots = (format->codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) ? 17 : 16;
        VkExtent2D maxCodedExtent = {std::min(std::max(pictureWidth, 4096u), deviceMaxExtent),
                                     std::min(std::max(pictureHeight, 2304u), deviceMaxExtent)};
        uint32_t codecDpbSlots = 8 + 1;
        if (format->codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
            maxCodedExtent = {std::min((pictureWidth + 15) & ~15u, deviceMaxExtent),
                              std::min((pictureHeight + 15) & ~15u, deviceMaxExtent)};
            codecDpbSlots = (format->dpbSlotCount != 0) ? format->dpbSlotCount : 16 + 1;
        } else if (format->codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
            maxCodedExtent = {std::min((pictureWidth + 63) & ~63u, deviceMaxExtent),
                              std::min((pictureHeight + 63) & ~63u, deviceMaxExtent)};
            codecDpbSlots = 16;
        }
        const uint32_t sessionMaxDpbSlots = std::min(codecDpbSlots, deviceMaxDpbSlots);
        const uint32_t sessionMaxActiveReferencePictures =
            format->interlaced ? kMaxActiveReferencePictures : std::min(sessionMaxDpbSlots, kMaxActiveReferencePictures);
        const bool compatible =
            m_session.exists && (m_session.codec == format->codec) && (m_session.chromaSubsampling == format->chromaSubsampling) &&
            (m_session.lumaBitDepth == format->lumaBitDepth) && (m_session.chromaBitDepth == format->chromaBitDepth) &&
            (m_session.codecProfile == format->codecProfile) && (m_session.canUseFields == (format->interlaced != 0)) &&
            (maxCodedExtent.width <= m_session.maxCodedExtent.width) &&
            (maxCodedExtent.height <= m_session.maxCodedExtent.height) && (sessionMaxDpbSlots <= m_session.maxDpbSlots) &&
            (sessionMaxActiveReferencePictures <= m_session.maxActiveReferencePictures);
        if (!compatible) {
            m_session.exists = true;
            m_session.codec = format->codec;
            m_session.chromaSubsampling = format->chromaSubsampling;
            m_session.lumaBitDepth = format->lumaBitDepth;
            m_session.chromaBitDepth = format->chromaBitDepth;
            m_session.codecProfile = format->codecProfile;
            m_session.canUseFields = (format->interlaced != 0);
            m_session.maxCodedExtent = maxCodedExtent;
            m_session.maxDpbSlots = sessionMaxDpbSlots;
            m_session.maxActiveReferencePictures = sessionMaxActiveReferencePictures;
        }

        // VkVideoDecoder::StartVideoSequence: the slot mapper takes the sequence's DPB slots, keeping
        // the pictures they hold for a sequence that updates the current one.
        if ((m_slotMap != nullptr) && (m_slotMapCodec != format->codec)) {
            vvsDpbMapDestroy(m_slotMap, nullptr);
            m_slotMap = nullptr;
        }
        if (m_slotMap == nullptr) {
            const VvsDpbMapCreateInfo slotMapInfo = {format->codec, VVS_DPB_MAX_SLOTS};
            if (vvsDpbMapCreate(&slotMapInfo, nullptr, &m_slotMap) != VK_SUCCESS) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            m_slotMapCodec = format->codec;
        }
        // A new session starts the slots over; the pictures they held are reported released with the
        // next picture.
        if (!compatible) {
            for (uint32_t slot = 0; slot < VVS_DPB_MAX_SLOTS; slot++) {
                const uint32_t held = vvsDpbMapGetSlotSurface(m_slotMap, slot);
                if (held != VVS_DPB_MAP_NO_SURFACE) {
                    m_pendingReleases.push_back(held);
                }
            }
        }
        // The stream's slots, at most the session's; none given: the session's.
        const uint32_t mapSlots =
            (format->dpbSlotCount != 0) ? std::min(format->dpbSlotCount, m_session.maxDpbSlots) : m_session.maxDpbSlots;
        if (vvsDpbMapConfigure(m_slotMap, mapSlots, (format->sequenceUpdate && compatible) ? VK_TRUE : VK_FALSE, nullptr) !=
            VK_SUCCESS) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        Line("seq")
            .Num("index", static_cast<int64_t>(m_sequences++))
            .Str("codec", CodecName(format->codec))
            .Num("width", format->codedExtent.width)
            .Num("height", format->codedExtent.height)
            .Num("chroma", format->chromaSubsampling)
            .Num("bitDepth", format->lumaBitDepthMinus8 + 8)
            .Num("profile", format->codecProfile)
            .Flags("flags", {{"update", static_cast<uint32_t>(format->sequenceUpdate)},
                             {"reconfigureFormat", static_cast<uint32_t>(reconfigureFormat)},
                             {"reconfigureExtent", static_cast<uint32_t>(reconfigureExtent)},
                             {"progressive", static_cast<uint32_t>(format->progressive)},
                             {"fields", static_cast<uint32_t>(format->interlaced)}})
            .Num("minDecodeSurfaces", format->minPictureCount)
            .Num("maxDpbSlots", maxDpbSlots)
            .Num("pictures", numDecodeSurfaces)
            .Emit(m_out);
        Line("session")
            .Str("state", compatible ? "kept" : "new")
            .Num("maxDpbSlots", m_session.maxDpbSlots)
            .Num("maxActiveReferencePictures", m_session.maxActiveReferencePictures)
            .Emit(m_out);
        m_accepted = decodeFormat;
        if (result != nullptr) {
            result->pictureCount = numDecodeSurfaces;
            result->sessionRecreated = !compatible;
            result->sessionMaxCodedExtent = m_session.maxCodedExtent;
            result->sessionMaxDpbSlots = m_session.maxDpbSlots;
        }
        return VK_SUCCESS;
    }

    VkResult ReleaseSurface(vk::video::dec::SurfaceId) override { return VK_ERROR_FEATURE_NOT_PRESENT; }
    VkResult Flush() override { return VK_SUCCESS; }

    VkResult SubmitPicture(const vk::video::dec::DecodePacket& packet, vk::video::dec::SubmitResult* result) override {
        if (PacketUnnamedFlagBits(packet) != 0) {
            m_unnamedFlagBitPictures++;
        }
        // The slots VkVideoDecoder::SubmitPicture binds for the packet.
        const vk::video::dec::BoundSlots bound(packet, m_slotMap);
        const int32_t currPicIdx = static_cast<int32_t>(packet.picture.target);
        if (bound.Result() != VK_SUCCESS) {
            Line("pic-refused").Num("idx", currPicIdx).Num("result", bound.Result()).Emit(m_out);
            return bound.Result();
        }
        bound.ReportSlotChanges(result);
        while (!m_pendingReleases.empty() && (result != nullptr) &&
               (result->releasedSurfaceCount < vk::video::dec::MaxBoundSlots)) {
            const uint32_t released = m_pendingReleases.back();
            m_pendingReleases.pop_back();
            bool listed = (released == packet.picture.target);
            for (uint32_t i = 0; i < result->releasedSurfaceCount; i++) {
                listed = listed || (result->releasedSurfaces[i] == released);
            }
            if (!listed) {
                result->releasedSurfaces[result->releasedSurfaceCount++] = released;
            }
        }
        m_pool.SetDecodeOrder(currPicIdx, m_decoded);

        const VkVideoReferenceSlotInfoKHR* setup = bound.SetupSlot();
        Line("pic")
            .Num("index", static_cast<int64_t>(m_decoded))
            .Num("idx", currPicIdx)
            .Num("setup", (setup != nullptr) ? setup->slotIndex : -1)
            .Num("refs", bound.referenceCount)
            .Emit(m_out);
        TracePicture(bound.CodecPictureInfo());
        if (setup != nullptr) {
            TraceSlot("setup", bound, currPicIdx, *setup, true);
        }
        for (uint32_t i = 0; i < bound.referenceCount; i++) {
            TraceSlot("ref", bound, currPicIdx, bound.ReferenceSlots()[i], true);
        }
        for (uint32_t i = 0; i < bound.beginCodingSlotCount; i++) {
            TraceSlot("begin", bound, currPicIdx, bound.BeginCodingSlots()[i], false);
        }
        m_decoded++;
        if (result != nullptr) {
            result->target = packet.picture.target;
        }
        return VK_SUCCESS;
    }

    VkDeviceSize GetBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                    VkDeviceSize minBitstreamBufferSizeAlignment, const uint8_t* pInitializeBufferMemory,
                                    VkDeviceSize initializeBufferMemorySize,
                                    VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer) {
        return m_bitstreamBuffers.Get(size, std::max<VkDeviceSize>(minBitstreamBufferOffsetAlignment, m_offsetAlignment),
                                      std::max<VkDeviceSize>(minBitstreamBufferSizeAlignment, m_sizeAlignment),
                                      pInitializeBufferMemory, initializeBufferMemorySize, bitstreamBuffer);
    }

    uint64_t Decoded() const { return m_decoded; }
    // The packets whose H.264 or H.265 Std flags words have a bit set that no named member covers.
    uint64_t UnnamedFlagBitPictures() const { return m_unnamedFlagBitPictures; }

   private:
    VvsDpbMap m_slotMap = nullptr;
    // The pictures the slots held when the modelled session was recreated, not yet reported released.
    std::vector<uint32_t> m_pendingReleases;
    VkVideoCodecOperationFlagBitsKHR m_slotMapCodec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;

    // The codec's picture information that decides reference picture setup, and its slot arrays.
    void TracePicture(const void* codecPictureInfo) const {
        const auto* next = static_cast<const VkBaseInStructure*>(codecPictureInfo);
        for (; next != nullptr; next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR) {
                const StdVideoDecodeH264PictureInfo& std =
                    *reinterpret_cast<const VkVideoDecodeH264PictureInfoKHR*>(next)->pStdPictureInfo;
                Line("  h264")
                    .Num("frame_num", std.frame_num)
                    .Array("poc", std.PicOrderCnt, 2)
                    .Flags("flags", {{"field", std.flags.field_pic_flag},
                                     {"bottom", std.flags.bottom_field_flag},
                                     {"second", std.flags.complementary_field_pair},
                                     {"ref", std.flags.is_reference},
                                     {"intra", std.flags.is_intra},
                                     {"idr", std.flags.IdrPicFlag}})
                    .Emit(m_out);
                return;
            }
            if (next->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR) {
                const StdVideoDecodeH265PictureInfo& std =
                    *reinterpret_cast<const VkVideoDecodeH265PictureInfoKHR*>(next)->pStdPictureInfo;
                Line("  h265")
                    .Num("poc", std.PicOrderCntVal)
                    .Flags("flags",
                           {{"irap", std.flags.IrapPicFlag}, {"idr", std.flags.IdrPicFlag}, {"isref", std.flags.IsReference}})
                    .Array("before", std.RefPicSetStCurrBefore, STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE)
                    .Array("after", std.RefPicSetStCurrAfter, STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE)
                    .Array("lt", std.RefPicSetLtCurr, STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE)
                    .Emit(m_out);
                return;
            }
            if (next->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR) {
                const auto* info = reinterpret_cast<const VkVideoDecodeAV1PictureInfoKHR*>(next);
                const StdVideoDecodeAV1PictureInfo& std = *info->pStdPictureInfo;
                Line("  av1")
                    .Num("frame_type", std.frame_type)
                    .Num("order_hint", std.OrderHint)
                    .Hex("refresh", std.refresh_frame_flags)
                    .Array("names", info->referenceNameSlotIndices, VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR)
                    .Emit(m_out);
                return;
            }
            if (next->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR) {
                const auto* info = reinterpret_cast<const VkVideoDecodeVP9PictureInfoKHR*>(next);
                const StdVideoDecodeVP9PictureInfo& std = *info->pStdPictureInfo;
                Line("  vp9")
                    .Num("frame_type", std.frame_type)
                    .Flags("flags", {{"intra_only", std.flags.intra_only}})
                    .Hex("refresh", std.refresh_frame_flags)
                    .Array("names", info->referenceNameSlotIndices, VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR)
                    .Emit(m_out);
                return;
            }
        }
        Line("  picture-info").Str("state", "missing").Emit(m_out);
    }

    // The picture a slot's resource belongs to: the current picture for the setup resource, the
    // reference's picture for a reference resource, -1 for none, -2 for any other resource.
    static int32_t ResourcePicture(const vk::video::dec::BoundSlots& bound, int32_t currPicIdx,
                                   const VkVideoPictureResourceInfoKHR* resource) {
        if (resource == nullptr) {
            return -1;
        }
        if (resource == &bound.setupResource) {
            return currPicIdx;
        }
        const VkVideoPictureResourceInfoKHR* first = &bound.referenceResources[0];
        if ((resource >= first) && (resource < first + vk::video::dec::MaxReferenceSlots)) {
            return bound.referencePictureIndexes[resource - first];
        }
        return -2;
    }

    void TraceSlot(const char* tag, const vk::video::dec::BoundSlots& bound, int32_t currPicIdx,
                   const VkVideoReferenceSlotInfoKHR& slot, bool withStd) const {
        std::string text = std::string("  ") + tag;
        Line line(text.c_str());
        if (!withStd) {
            line.Str("role", (slot.pPictureResource == &bound.setupResource) ? "setup" : "ref");
        }
        line.Num("slot", slot.slotIndex).Num("res", ResourcePicture(bound, currPicIdx, slot.pPictureResource));
        // A VP9 or AV1 picture's size changes inside the sequence: each slot's picture resource has its own.
        if (((m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) ||
             (m_codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)) &&
            (slot.pPictureResource != nullptr)) {
            line.Num("width", slot.pPictureResource->codedExtent.width).Num("height", slot.pPictureResource->codedExtent.height);
        }
        if (withStd) {
            TraceStd(line, slot);
        }
        line.Emit(m_out);
    }

    void TraceStd(Line& line, const VkVideoReferenceSlotInfoKHR& slot) const {
        switch (m_codec) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR: {
                const auto* info =
                    FindDpbSlotInfo<VkVideoDecodeH264DpbSlotInfoKHR>(slot, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR);
                if ((info == nullptr) || (info->pStdReferenceInfo == nullptr)) {
                    line.Str("std", "missing");
                    return;
                }
                const StdVideoDecodeH264ReferenceInfo& std = *info->pStdReferenceInfo;
                line.Num("frame_num", std.FrameNum)
                    .Array("poc", std.PicOrderCnt, 2)
                    .Flags("flags", {{"top", std.flags.top_field_flag},
                                     {"bottom", std.flags.bottom_field_flag},
                                     {"lt", std.flags.used_for_long_term_reference},
                                     {"nonexisting", std.flags.is_non_existing}});
                return;
            }
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR: {
                const auto* info =
                    FindDpbSlotInfo<VkVideoDecodeH265DpbSlotInfoKHR>(slot, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR);
                if ((info == nullptr) || (info->pStdReferenceInfo == nullptr)) {
                    line.Str("std", "missing");
                    return;
                }
                const StdVideoDecodeH265ReferenceInfo& std = *info->pStdReferenceInfo;
                line.Num("poc", std.PicOrderCntVal)
                    .Flags("flags", {{"lt", std.flags.used_for_long_term_reference}, {"unused", std.flags.unused_for_reference}});
                return;
            }
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR: {
                const auto* info =
                    FindDpbSlotInfo<VkVideoDecodeAV1DpbSlotInfoKHR>(slot, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR);
                if ((info == nullptr) || (info->pStdReferenceInfo == nullptr)) {
                    line.Str("std", "missing");
                    return;
                }
                const StdVideoDecodeAV1ReferenceInfo& std = *info->pStdReferenceInfo;
                line.Num("frame_type", std.frame_type)
                    .Num("order_hint", std.OrderHint)
                    .Hex("sign_bias", std.RefFrameSignBias)
                    .Array("saved", std.SavedOrderHints, STD_VIDEO_AV1_NUM_REF_FRAMES)
                    .Flags("flags", {{"cdf", std.flags.disable_frame_end_update_cdf}, {"seg", std.flags.segmentation_enabled}});
                return;
            }
            default:
                return;  // VP9 has no Std reference information.
        }
    }

    FILE* m_out;
    VkVideoCodecOperationFlagBitsKHR m_codec;
    PicturePool& m_pool;
    uint32_t m_offsetAlignment;
    uint32_t m_sizeAlignment;
    HostBitstreamBufferPool m_bitstreamBuffers;
    VkVideoChromaSubsamplingFlagsKHR m_refusedChroma;
    bool m_zeroDpbSlots = false;
    Session m_session;
    // The last sequence the decoder accepted.
    vk::video::dec::DecodeFormat m_accepted;
    uint64_t m_sequences = 0;
    uint64_t m_decoded = 0;
    uint64_t m_unnamedFlagBitPictures = 0;
};

// The player: it takes the packet parser's items as VulkanVideoProcessor does, with the recording
// decoder and the picture pool in place of VkVideoDecoder and VulkanVideoFrameBuffer.
class TraceHandler : public vk::video::dec::IParserItemHandler {
   public:
    TraceHandler(RecordingDecoder& decoder, PicturePool& pool) : m_decoder(decoder), m_pool(pool) {}
    virtual ~TraceHandler() {}

    VkResult HandleItem(const vk::video::dec::ParserItem& item, vk::video::dec::ParserItemResult* result) override {
        switch (item.type) {
            case vk::video::dec::ParserItemType::Sequence:
                return m_decoder.Configure(*item.pFormat, &result->configure);
            case vk::video::dec::ParserItemType::ParameterSet:
                return VK_SUCCESS;
            case vk::video::dec::ParserItemType::Picture:
                return m_decoder.SubmitPicture(*item.pPacket, &result->submit);
            case vk::video::dec::ParserItemType::Output: {
                VulkanVideoDisplayPictureInfo displayInfo = {};
                displayInfo.timestamp = item.timestamp;
                const int32_t picIdx = static_cast<int32_t>(item.surface);
                return (m_pool.QueueDecodedPictureForDisplay(static_cast<int8_t>(picIdx), &displayInfo) == picIdx)
                           ? VK_SUCCESS
                           : VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    vkPicBuffBase* AcquirePicture() override { return m_pool.ReservePictureBuffer(); }

    VkDeviceSize AcquireBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                        VkDeviceSize minBitstreamBufferSizeAlignment, const uint8_t* pInitializeBufferMemory,
                                        VkDeviceSize initializeBufferMemorySize,
                                        VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer) override {
        return m_decoder.GetBitstreamBuffer(size, minBitstreamBufferOffsetAlignment, minBitstreamBufferSizeAlignment,
                                            pInitializeBufferMemory, initializeBufferMemorySize, bitstreamBuffer);
    }

   private:
    RecordingDecoder& m_decoder;
    PicturePool& m_pool;
};

// --hold-check N: the picture pool alone, four pictures, with picture 0 held while N pictures are
// reserved, decoded and freed one after the other, as a long-term reference holds its picture.
// Writes how many reservations failed, and exits 1 when one did.
int HoldCheck(uint32_t count) {
    PicturePool pool(stdout);
    pool.Grow(4);
    vkPicBuffBase* held = pool.ReservePictureBuffer();
    pool.SetDecodeOrder(held->m_picIdx, 0);
    uint32_t failed = 0;
    for (uint32_t decodeOrder = 1; decodeOrder <= count; decodeOrder++) {
        vkPicBuffBase* picture = pool.ReservePictureBuffer();
        if (picture == nullptr) {
            failed++;
            continue;
        }
        pool.SetDecodeOrder(picture->m_picIdx, decodeOrder);
        picture->Release();
    }
    held->Release();
    printf("hold-check reserved=%u failed=%u\n", count, failed);
    return (failed == 0) ? 0 : 1;
}

int Usage(const char* program) {
    fprintf(stderr,
            "Usage: %s --codec h264|h265|av1|vp9 --format bytestream|ivf|obu|annexb -i <stream> [-o <trace>]\n"
            "          [--offset-alignment N] [--size-alignment N] [--refuse-chroma 400|420|422|444]...\n"
            "          [--packet-trace <trace>] [--packet-record <record>] [--packet-blobs] [--check-std-flags]\n"
            "          [--dpb-slots-zero]\n"
            "       %s --hold-check N\n"
            "Runs the packet parser over the stream with no Vulkan device, as the decoder sample does, and writes\n"
            "the DPB slots, reference information and begin-coding list of every decode.\n"
            "  --refuse-chroma  refuses every sequence of that chroma format, as a device that does not\n"
            "                   decode it refuses it\n"
            "  bytestream  an H.264 or H.265 Annex B byte stream, given as the decoder sample gives an\n"
            "              elementary stream: the rest of the stream on each call, with partial parsing\n"
            "  ivf         one packet per IVF frame (AV1, VP9)\n"
            "  obu         the AV1 low-overhead OBU format, one packet per temporal unit\n"
            "  annexb      AV1 Annex B, one packet per temporal unit\n"
            "  --hold-check  reserves N pictures from the picture pool while its first picture is held\n"
            "  --packet-trace   also writes the packet trace: what the parser hands the decode context\n"
            "  --packet-record  also writes the packet record, which vk-video-packet-dump turns into the\n"
            "                   same packet trace and the decoder sample replays (--packetReplay)\n"
            "  --packet-blobs   the packet trace adds the bytes of the structures it reports by CRC\n"
            "  --check-std-flags  fails when an H.264 or H.265 packet's Std flags word has a bit set that\n"
            "                   no named member covers\n"
            "  --dpb-slots-zero  configures with no DPB slot count, as a VA-API client does for H.265, VP9\n"
            "                   and AV1: the session's slots\n",
            program, program);
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    const char* codecName = nullptr;
    const char* format = nullptr;
    const char* input = nullptr;
    const char* output = nullptr;
    uint32_t offsetAlignment = 256;
    uint32_t sizeAlignment = 256;
    VkVideoChromaSubsamplingFlagsKHR refusedChroma = 0;
    const char* packetTrace = nullptr;
    const char* packetRecord = nullptr;
    bool packetBlobs = false;
    bool checkStdFlags = false;
    bool zeroDpbSlots = false;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--packet-blobs") {
            packetBlobs = true;
            continue;
        }
        if (arg == "--check-std-flags") {
            checkStdFlags = true;
            continue;
        }
        if (arg == "--dpb-slots-zero") {
            zeroDpbSlots = true;
            continue;
        }
        if (i + 1 >= argc) {
            return Usage(argv[0]);
        }
        if (arg == "--hold-check") {
            return HoldCheck(static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0)));
        } else if (arg == "--codec") {
            codecName = argv[++i];
        } else if (arg == "--format") {
            format = argv[++i];
        } else if (arg == "-i") {
            input = argv[++i];
        } else if (arg == "-o") {
            output = argv[++i];
        } else if (arg == "--packet-trace") {
            packetTrace = argv[++i];
        } else if (arg == "--packet-record") {
            packetRecord = argv[++i];
        } else if (arg == "--offset-alignment") {
            offsetAlignment = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        } else if (arg == "--size-alignment") {
            sizeAlignment = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        } else if (arg == "--refuse-chroma") {
            const std::string chroma = argv[++i];
            if (chroma == "400") {
                refusedChroma |= VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
            } else if (chroma == "420") {
                refusedChroma |= VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
            } else if (chroma == "422") {
                refusedChroma |= VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
            } else if (chroma == "444") {
                refusedChroma |= VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
            } else {
                return Usage(argv[0]);
            }
        } else {
            return Usage(argv[0]);
        }
    }
    if ((codecName == nullptr) || (format == nullptr) || (input == nullptr)) {
        return Usage(argv[0]);
    }
    const CodecInfo* codecInfo = FindCodec(codecName);
    if ((codecInfo == nullptr) || !FormatFits(*codecInfo, format)) {
        return Usage(argv[0]);
    }
    const bool byteStream = (strcmp(format, "bytestream") == 0);

    std::vector<uint8_t> file;
    if (!ReadFile(input, file)) {
        fprintf(stderr, "Cannot read %s\n", input);
        return 1;
    }
    std::vector<Packet> packets;
    std::string error;
    if (!ReadPackets(format, file, packets, error)) {
        fprintf(stderr, "%s: %s\n", input, error.c_str());
        return 1;
    }

    FILE* out = stdout;
    if (output != nullptr) {
        out = fopen(output, "w");
        if (out == nullptr) {
            fprintf(stderr, "Cannot write %s\n", output);
            return 1;
        }
    }

    Line trace("adapter-trace");
    trace.Num("version", 1).Str("codec", codecName).Str("format", format);
    if (byteStream) {
        trace.Num("bytes", static_cast<int64_t>(file.size()));
    } else {
        trace.Num("packets", static_cast<int64_t>(packets.size()));
    }
    trace.Num("offsetAlignment", offsetAlignment).Num("sizeAlignment", sizeAlignment).Emit(out);

    // The pool, the decoder and the handler outlive the parser, which releases the pictures it holds
    // when it is destroyed.
    auto pool = std::make_shared<PicturePool>(out);
    auto decoder =
        std::make_shared<RecordingDecoder>(out, codecInfo->operation, *pool, offsetAlignment, sizeAlignment, refusedChroma);
    decoder->SetZeroDpbSlots(zeroDpbSlots);
    TraceHandler handler(*decoder, *pool);
    int status = 0;
    {
        // The packet recorder, between the parser and the player, as in the decoder sample.
        vk::video::dec::IParserItemHandler* parserHandler = &handler;
        VkSharedBaseObj<VkVideoRefCountBase> recorder;
        if ((packetTrace != nullptr) || (packetRecord != nullptr)) {
            vk::video::packet::PacketRecorderCreateInfo recorderInfo;
            recorderInfo.codec = codecInfo->operation;
            recorderInfo.tracePath = packetTrace;
            recorderInfo.recordPath = packetRecord;
            recorderInfo.traceBlobs = packetBlobs;
            std::string recorderError;
            if (vk::video::packet::CreatePacketRecorder(recorderInfo, parserHandler, recorder, recorderError) != VK_SUCCESS) {
                fprintf(stderr, "%s\n", recorderError.c_str());
                return 1;
            }
        }
        // As VulkanVideoProcessor creates it.
        vk::video::dec::PacketParserCreateInfo createInfo;
        createInfo.codec = codecInfo->operation;
        createInfo.pStdExtensionVersion = &codecInfo->stdExtension;
        createInfo.pHandler = parserHandler;
        createInfo.defaultMinBufferSize = 2 * 1024 * 1024;
        createInfo.bufferOffsetAlignment = offsetAlignment;
        createInfo.bufferSizeAlignment = sizeAlignment;
        VkSharedBaseObj<vk::video::dec::IPacketParser> adapter;
        const VkResult result = CreateVulkanVideoPacketParser(createInfo, adapter);
        if ((result != VK_SUCCESS) || !adapter) {
            fprintf(stderr, "CreateVulkanVideoPacketParser failed: %d\n", static_cast<int>(result));
            status = 1;
        } else {
            vk::video::packet::WrapRecordedParser(recorder, adapter);
            // As VulkanVideoProcessor::ParserProcessNextDataChunk gives the adapter a stream: an
            // elementary stream with partial parsing, advancing by the bytes consumed; a demuxed
            // stream one packet per call, with no flags; then an empty end-of-stream packet.
            if (byteStream) {
                size_t offset = 0;
                for (uint64_t call = 0; offset < file.size(); call++) {
                    VkParserSourceDataPacket packet = {};
                    packet.payload = file.data() + offset;
                    packet.payload_size = file.size() - offset;
                    size_t parsedBytes = 0;
                    const VkResult parsed = adapter->Parse(&packet, &parsedBytes, true);
                    Line("pkt")
                        .Num("index", static_cast<int64_t>(call))
                        .Num("offset", static_cast<int64_t>(offset))
                        .Num("parsed", static_cast<int64_t>(parsedBytes))
                        .Emit(out);
                    if (parsed != VK_SUCCESS) {
                        Line("pkt-error").Num("index", static_cast<int64_t>(call)).Emit(out);
                    }
                    if ((parsedBytes == 0) || (parsedBytes > packet.payload_size)) {
                        Line("pkt-stalled").Num("index", static_cast<int64_t>(call)).Emit(out);
                        break;
                    }
                    offset += parsedBytes;
                }
            }
            for (size_t i = 0; i < packets.size(); i++) {
                Line("pkt")
                    .Num("index", static_cast<int64_t>(i))
                    .Num("bytes", static_cast<int64_t>(packets[i].data.size()))
                    .Emit(out);
                VkParserSourceDataPacket packet = {};
                packet.payload = packets[i].data.data();
                packet.payload_size = packets[i].data.size();
                size_t parsedBytes = 0;
                if (adapter->Parse(&packet, &parsedBytes, false) != VK_SUCCESS) {
                    Line("pkt-error").Num("index", static_cast<int64_t>(i)).Emit(out);
                }
            }
            VkParserSourceDataPacket endOfStream = {};
            endOfStream.flags = VK_PARSER_PKT_ENDOFSTREAM;
            size_t parsedBytes = 0;
            adapter->Parse(&endOfStream, &parsedBytes, byteStream);
            Line("eos")
                .Num("pictures", static_cast<int64_t>(decoder->Decoded()))
                .Num("displayed", static_cast<int64_t>(pool->Displayed()))
                .Emit(out);
            if (checkStdFlags) {
                fprintf(stderr, "std-flags pictures=%llu unnamed-bits=%llu\n", static_cast<unsigned long long>(decoder->Decoded()),
                        static_cast<unsigned long long>(decoder->UnnamedFlagBitPictures()));
                if (decoder->UnnamedFlagBitPictures() > 0) {
                    status = 1;
                }
            }
            const uint64_t refused = adapter->GetRefusedUnitCount();
            if (refused > 0) {
                Line("refused").Num("units", static_cast<int64_t>(refused)).Emit(out);
            }
            const uint64_t unsupported = adapter->GetUnsupportedPictureCount();
            if (unsupported > 0) {
                Line("unsupported").Num("pictures", static_cast<int64_t>(unsupported)).Emit(out);
            }
        }
    }

    if (out != stdout) {
        fclose(out);
    }
    return status;
}
