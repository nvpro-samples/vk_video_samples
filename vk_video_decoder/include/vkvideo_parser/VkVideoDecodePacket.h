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
 * VkVideoDecodePacket.h: the input of one picture decode, and the decode context that takes it.
 *
 * A producer, the packet parser or a VA-API translator, builds one DecodePacket per picture and
 * hands it to IDecodeContext::SubmitPicture. The packet holds the Vulkan data of the picture: its
 * pictures, parameter sets, codec picture information, reference state and bitstream. It holds no
 * DPB slot and no image, image view or other Vulkan handle: the decode context's slot mapper
 * (vkvideo-dpb, vvs_dpb_map.h) assigns the slots, and the decode context binds the images.
 *
 * The reference state lists every picture that is still a reference before the picture is decoded,
 * as a VA-API picture's ReferenceFrames or ref_frame_map does, not only the references the picture
 * uses. A picture the state stops listing loses its slot.
 */

#ifndef VK_VIDEO_DECODE_PACKET_H_
#define VK_VIDEO_DECODE_PACKET_H_

#include <cstdint>
#include <cstring>

#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "VulkanVideoParserParams.h"
#include "vkvideo_dpb/vvs_dpb_map.h"

namespace vk {
namespace video {
namespace dec {

// A picture of the decode device (VkVideoDecodeDevice.h): a 32-bit id, the size of a VASurfaceID,
// unique on the device. A context created with implicitSurfaces takes the producer's own picture ids
// instead and maps them to device surfaces. A context with neither takes the index of a picture in
// the frame buffer it was created with.
using SurfaceId = uint32_t;
constexpr SurfaceId NoSurface = VVS_DPB_MAP_NO_SURFACE;

// The references one picture lists, and the slots a decode binds: the references and the setup picture.
constexpr uint32_t MaxReferenceSlots = 16;
constexpr uint32_t MaxBoundSlots = MaxReferenceSlots + 1;
// The pictures a reference state lists.
constexpr uint32_t MaxReferenceEntries = VVS_DPB_MAP_MAX_ENTRIES;

// The picture a decode writes, and what the frame buffer and the display path need to know about it.
struct PacketPicture {
    SurfaceId target = NoSurface;  // the setup picture, and the output when DPB and output coincide
    // The picture the decode outputs when it is not the target: the AV1 film-grain output. NoSurface
    // for the target.
    SurfaceId output = NoSurface;
    int32_t displayWidth = 0;
    int32_t displayHeight = 0;
    VkParserFieldFlags flags = {};  // frame or field, parity, film grain and field synchronization
    VkParserFrameSyncinfo frameSyncInfo = {};
    uint64_t decodePicCount = 0;
    VkVideotimestamp timestamp = 0;
    uint16_t viewId = 0;
};

// The parameter sets the picture uses. The objects belong to the producer and stay valid for the
// duration of SubmitPicture.
struct PacketParameterSets {
    const StdVideoPictureParametersSet* pVps = nullptr;
    const StdVideoPictureParametersSet* pSps = nullptr;
    const StdVideoPictureParametersSet* pPps = nullptr;
    // The codec picture information chains the parameter sets inline (VK_KHR_video_maintenance2).
    bool inlineParameterSets = false;
};

// The picture's setup: what its DPB slot records about it.
struct PacketSetup {
    // StdVideoDecode{H264,H265,AV1}ReferenceInfo, or nullptr for VP9.
    const void* pStdReferenceInfo = nullptr;
    // A VP9 or AV1 picture's own size; zero for the other codecs.
    VkExtent2D codedExtent = {};
};

// One picture of the reference state: surface (NoSurface for none), flags (VvsDpbMapEntryFlagBits:
// LONG_TERM, NON_EXISTING, TOP_FIELD, BOTTOM_FIELD, INHERIT), the H.264 frameIdx and field order
// counts or the H.265 PicOrderCntVal, the AV1 reference information, and the AV1 or VP9 coded extent.
// vvs_dpb_map.h describes each field.
using PacketReference = VvsDpbMapEntry;

// The reference names, as indices into the reference state.
struct PacketNames {
    PacketNames() {
        memset(h265StCurrBefore, VVS_DPB_MAP_NO_ENTRY, sizeof(h265StCurrBefore));
        memset(h265StCurrAfter, VVS_DPB_MAP_NO_ENTRY, sizeof(h265StCurrAfter));
        memset(h265LtCurr, VVS_DPB_MAP_NO_ENTRY, sizeof(h265LtCurr));
        memset(referenceNameEntries, -1, sizeof(referenceNameEntries));
    }
    // H.265: RefPicSetStCurrBefore, RefPicSetStCurrAfter and RefPicSetLtCurr; VVS_DPB_MAP_NO_ENTRY where
    // the list has no reference picture.
    uint8_t h265StCurrBefore[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265StCurrAfter[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265LtCurr[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    // AV1 (LAST to ALTREF, 7) and VP9 (LAST, GOLDEN, ALTREF): the entry each name selects, -1 for none.
    int8_t referenceNameEntries[VVS_DPB_MAP_MAX_REFERENCE_NAMES];
};

// The bytes of the picture: a range of a bitstream buffer, and its slices or tiles.
struct PacketBitstream {
    VkSharedBaseObj<VulkanBitstreamBuffer> buffer;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
    uint32_t firstSliceIndex = 0;
    uint32_t sliceCount = 0;
};

struct DecodePacket {
    PacketPicture picture;
    PacketParameterSets parameterSets;
    // VkVideoDecode{H264,H265,AV1,VP9}PictureInfoKHR, the head of VkVideoDecodeInfoKHR::pNext. The
    // decode context copies it and writes the DPB slots into its copy: H.264 complementary_field_pair,
    // the H.265 RefPicSet lists and the AV1 and VP9 referenceNameSlotIndices.
    const void* pCodecPictureInfo = nullptr;
    PacketSetup setup;
    uint32_t referenceCount = 0;
    PacketReference references[MaxReferenceEntries] = {};
    PacketNames names;
    PacketBitstream bitstream;
};

// What SubmitPicture reports for a picture. The slot changes are reported once the slot mapper has
// run, even when the decode fails after it.
struct SubmitResult {
    SurfaceId target = NoSurface;
    // The surface the picture's output was written to when it is not the target (the AV1 film-grain
    // output), in the ids SubmitResult::target uses; NoSurface otherwise.
    SurfaceId output = NoSurface;
    // The value of the decoder's frame-complete timeline that the picture's last stage signals.
    uint64_t completeTimelineValue = 0;
    // The slot mapper ran: the fields below are valid.
    bool slotsMapped = false;
    // The target is in a DPB slot.
    bool targetInSlot = false;
    // The surfaces whose DPB slots the picture released: no slot holds them any more.
    uint32_t releasedSurfaceCount = 0;
    SurfaceId releasedSurfaces[MaxBoundSlots] = {};
};

struct DecodeFormat;
struct ConfigureResult;

// The decode context: it takes one packet per picture, records its decode and submits it. It owns
// the session, the slot mapper and the timeline its decodes signal.
class IDecodeContext : public VkVideoRefCountBase {
   public:
    // A sequence starts or changes (VkVideoDecodeDevice.h). The context recreates its session when
    // the format needs a session the current one is not compatible with.
    virtual VkResult Configure(const DecodeFormat& format, ConfigureResult* pResult) = 0;
    virtual VkResult SubmitPicture(const DecodePacket& packet, SubmitResult* pResult) = 0;
    // Returns an implicit surface to the context's pool once its last job, slot and export are done.
    virtual VkResult ReleaseSurface(SurfaceId id) = 0;
    // Waits for this context's submitted decodes, and no other context's.
    virtual VkResult Flush() = 0;

    virtual ~IDecodeContext() {}
};

// The Vulkan structures that bind a packet's pictures to DPB slots: the slot mapper's slots for the
// packet, the setup slot, the reference slots with their DPB slot information, the codec picture
// information with the slots written in, and the list vkCmdBeginVideoCodingKHR binds. The slots
// point at this object's members, so it neither copies nor moves. The decode context fills the
// resources' image views.
class BoundSlots {
   public:
    // Runs the slot mapper for the packet. Result() is its result; the structures are valid when it
    // is VK_SUCCESS.
    BoundSlots(const DecodePacket& packet, VvsDpbMap slotMap) {
        m_codecOperation = CodecOperation(packet.pCodecPictureInfo);
        if ((slotMap == nullptr) || (m_codecOperation == VK_VIDEO_CODEC_OPERATION_NONE_KHR)) {
            m_result = VK_ERROR_INITIALIZATION_FAILED;
            return;
        }
        VvsDpbMapDecodeInfo info = {};
        info.targetSurface = packet.picture.target;
        if (packet.picture.flags.fieldPic) {
            info.flags |= VVS_DPB_MAP_PICTURE_FIELD_BIT;
            if (packet.picture.flags.bottomField) {
                info.flags |= VVS_DPB_MAP_PICTURE_BOTTOM_FIELD_BIT;
            }
        }
        info.entryCount = packet.referenceCount;
        info.pEntries = packet.references;
        memcpy(info.h265StCurrBefore, packet.names.h265StCurrBefore, sizeof(info.h265StCurrBefore));
        memcpy(info.h265StCurrAfter, packet.names.h265StCurrAfter, sizeof(info.h265StCurrAfter));
        memcpy(info.h265LtCurr, packet.names.h265LtCurr, sizeof(info.h265LtCurr));
        memcpy(info.referenceNameEntries, packet.names.referenceNameEntries, sizeof(info.referenceNameEntries));
        info.setupCodedExtent = packet.setup.codedExtent;
        CopyCodecPictureInfo(packet.pCodecPictureInfo);
        if (m_codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
            info.frameNum = m_std.h264.frame_num;
        } else if (m_codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
            info.pAV1SetupReferenceInfo = static_cast<const StdVideoDecodeAV1ReferenceInfo*>(packet.setup.pStdReferenceInfo);
        }

        m_result = vvsDpbMapDecodePicture(slotMap, &info, &m_mapped);
        if (m_result != VK_SUCCESS) {
            return;
        }
        WriteCodecSlots();

        setupResource.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
        setupResource.codedExtent = packet.setup.codedExtent;

        referenceCount = m_mapped.referenceCount;
        for (uint32_t i = 0; i < referenceCount; i++) {
            const VvsDpbMapReference& reference = m_mapped.references[i];
            referenceResources[i].sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
            referenceResources[i].codedExtent = reference.codedExtent;
            referencePictureIndexes[i] = static_cast<int8_t>(reference.resourceSurface);
            referenceSurfaces[i] = reference.resourceSurface;
            slots[i].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
            slots[i].pNext = DpbSlotInfo(i, &reference.stdReferenceInfo);
            slots[i].slotIndex = reference.slotIndex;
            slots[i].pPictureResource = &referenceResources[i];
        }

        hasSetup = (m_mapped.setupSlotIndex >= 0);
        beginCodingSlotCount = referenceCount;
        if (hasSetup) {
            setupSlot.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
            setupSlot.pNext = DpbSlotInfo(MaxReferenceSlots, packet.setup.pStdReferenceInfo);
            setupSlot.slotIndex = m_mapped.setupSlotIndex;
            setupSlot.pPictureResource = &setupResource;

            // The begin-coding list: the reference slots, then the setup picture with slot index -1.
            // The decode activates the setup slot, so begin-coding cannot name it yet
            // (VUID-vkCmdBeginVideoCodingKHR-slotIndex-07239). A picture is bound once
            // (VkVideoBeginCodingInfoKHR 07238): a setup picture a reference already binds, the
            // second field of a pair whose first field is one of its references, is not added.
            bool setupPictureBound = false;
            for (uint32_t i = 0; i < referenceCount; i++) {
                if (m_mapped.references[i].resourceSurface == packet.picture.target) {
                    setupPictureBound = true;
                }
            }
            if (!setupPictureBound) {
                slots[beginCodingSlotCount] = setupSlot;
                slots[beginCodingSlotCount].slotIndex = -1;
                beginCodingSlotCount++;
            }
        }
    }

    BoundSlots(const BoundSlots&) = delete;
    BoundSlots& operator=(const BoundSlots&) = delete;

    VkResult Result() const { return m_result; }
    uint32_t ReleasedSlotMask() const { return m_mapped.releasedSlotMask; }
    // Writes the slot changes of a picture the mapper took into pResult.
    void ReportSlotChanges(SubmitResult* pResult) const {
        if ((pResult == nullptr) || (m_result != VK_SUCCESS)) {
            return;
        }
        pResult->slotsMapped = true;
        pResult->targetInSlot = (m_mapped.setupSlotIndex >= 0);
        pResult->releasedSurfaceCount = m_mapped.releasedSurfaceCount;
        for (uint32_t i = 0; i < m_mapped.releasedSurfaceCount; i++) {
            pResult->releasedSurfaces[i] = m_mapped.releasedSurfaces[i];
        }
    }
    // The codec picture information with the slots written in: VkVideoDecodeInfoKHR::pNext.
    const void* CodecPictureInfo() const { return &m_vk; }
    const VkVideoReferenceSlotInfoKHR* SetupSlot() const { return hasSetup ? &setupSlot : nullptr; }
    const VkVideoReferenceSlotInfoKHR* ReferenceSlots() const { return (referenceCount > 0) ? slots : nullptr; }
    const VkVideoReferenceSlotInfoKHR* BeginCodingSlots() const { return (beginCodingSlotCount > 0) ? slots : nullptr; }

    VkVideoPictureResourceInfoKHR setupResource = {};
    VkVideoPictureResourceInfoKHR referenceResources[MaxReferenceSlots] = {};
    // The frame buffer index of each reference resource, for a context made on a frame buffer.
    int8_t referencePictureIndexes[MaxReferenceSlots] = {};
    // The surface of each reference resource.
    SurfaceId referenceSurfaces[MaxReferenceSlots] = {};
    uint32_t referenceCount = 0;
    uint32_t beginCodingSlotCount = 0;

   private:
    static VkVideoCodecOperationFlagBitsKHR CodecOperation(const void* pCodecPictureInfo) {
        const VkBaseInStructure* info = static_cast<const VkBaseInStructure*>(pCodecPictureInfo);
        if (info == nullptr) {
            return VK_VIDEO_CODEC_OPERATION_NONE_KHR;
        }
        switch (info->sType) {
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR:
                return VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR:
                return VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR:
                return VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
            case VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR:
                return VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
            default:
                return VK_VIDEO_CODEC_OPERATION_NONE_KHR;
        }
    }

    // Copies the codec picture information and its Std picture information, which the slots are
    // written into. The rest of the chain is the producer's.
    void CopyCodecPictureInfo(const void* pCodecPictureInfo) {
        switch (m_codecOperation) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
                m_vk.h264 = *static_cast<const VkVideoDecodeH264PictureInfoKHR*>(pCodecPictureInfo);
                m_std.h264 = *m_vk.h264.pStdPictureInfo;
                m_vk.h264.pStdPictureInfo = &m_std.h264;
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
                m_vk.h265 = *static_cast<const VkVideoDecodeH265PictureInfoKHR*>(pCodecPictureInfo);
                m_std.h265 = *m_vk.h265.pStdPictureInfo;
                m_vk.h265.pStdPictureInfo = &m_std.h265;
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
                m_vk.av1 = *static_cast<const VkVideoDecodeAV1PictureInfoKHR*>(pCodecPictureInfo);
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
                m_vk.vp9 = *static_cast<const VkVideoDecodeVP9PictureInfoKHR*>(pCodecPictureInfo);
                break;
            default:
                break;
        }
    }

    void WriteCodecSlots() {
        switch (m_codecOperation) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
                m_std.h264.flags.complementary_field_pair = m_mapped.complementaryFieldPair ? 1 : 0;
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
                memcpy(m_std.h265.RefPicSetStCurrBefore, m_mapped.h265StCurrBefore, sizeof(m_std.h265.RefPicSetStCurrBefore));
                memcpy(m_std.h265.RefPicSetStCurrAfter, m_mapped.h265StCurrAfter, sizeof(m_std.h265.RefPicSetStCurrAfter));
                memcpy(m_std.h265.RefPicSetLtCurr, m_mapped.h265LtCurr, sizeof(m_std.h265.RefPicSetLtCurr));
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
                for (uint32_t i = 0; i < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; i++) {
                    m_vk.av1.referenceNameSlotIndices[i] = m_mapped.referenceNameSlotIndices[i];
                }
                break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
                for (uint32_t i = 0; i < VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR; i++) {
                    m_vk.vp9.referenceNameSlotIndices[i] = m_mapped.referenceNameSlotIndices[i];
                }
                break;
            default:
                break;
        }
    }

    // The codec's DPB slot information for slot i (MaxReferenceSlots for the setup slot), chained to
    // the Std reference information. VP9 has none.
    const void* DpbSlotInfo(uint32_t i, const void* pStdReferenceInfo) {
        switch (m_codecOperation) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
                m_dpbSlotInfo[i].h264 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, nullptr,
                                         static_cast<const StdVideoDecodeH264ReferenceInfo*>(pStdReferenceInfo)};
                return &m_dpbSlotInfo[i].h264;
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
                m_dpbSlotInfo[i].h265 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, nullptr,
                                         static_cast<const StdVideoDecodeH265ReferenceInfo*>(pStdReferenceInfo)};
                return &m_dpbSlotInfo[i].h265;
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
                m_dpbSlotInfo[i].av1 = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR, nullptr,
                                        static_cast<const StdVideoDecodeAV1ReferenceInfo*>(pStdReferenceInfo)};
                return &m_dpbSlotInfo[i].av1;
            default:
                return nullptr;
        }
    }

    VkResult m_result = VK_SUCCESS;
    VkVideoCodecOperationFlagBitsKHR m_codecOperation = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    VvsDpbMapDecodeResult m_mapped = {};
    union {
        VkVideoDecodeH264PictureInfoKHR h264;
        VkVideoDecodeH265PictureInfoKHR h265;
        VkVideoDecodeAV1PictureInfoKHR av1;
        VkVideoDecodeVP9PictureInfoKHR vp9;
    } m_vk = {};
    union {
        StdVideoDecodeH264PictureInfo h264;
        StdVideoDecodeH265PictureInfo h265;
    } m_std = {};
    union DpbSlotInfoUnion {
        VkVideoDecodeH264DpbSlotInfoKHR h264;
        VkVideoDecodeH265DpbSlotInfoKHR h265;
        VkVideoDecodeAV1DpbSlotInfoKHR av1;
    } m_dpbSlotInfo[MaxBoundSlots] = {};
    bool hasSetup = false;
    VkVideoReferenceSlotInfoKHR setupSlot = {};
    // The reference slots, then the begin-coding list's setup entry.
    VkVideoReferenceSlotInfoKHR slots[MaxBoundSlots] = {};
};

}  // namespace dec
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_DECODE_PACKET_H_
