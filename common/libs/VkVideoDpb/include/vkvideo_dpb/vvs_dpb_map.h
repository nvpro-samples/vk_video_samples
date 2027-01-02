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
 * vvs_dpb_map.h: the DPB slot mapper of vkvideo-dpb.
 *
 * The client decides the references: for each picture it gives the whole reference state, the
 * pictures that are still references before the picture is decoded, as entries that name the
 * client's pictures (surfaces). The mapper keeps each reference picture in a Vulkan DPB slot, gives
 * the picture its setup slot, and writes the slots and the Std reference information the video
 * commands take. It runs no reference marking process: a picture stays in its slot as long as the
 * client lists it.
 *
 * A stream, in calls:
 *
 *   vvsDpbMapCreate          once: the codec operation and the most slots
 *   vvsDpbMapConfigure       for each sequence the session accepts: the sequence's slot count
 *   vvsDpbMapDecodePicture   once per picture, in decode order
 *   vvsDpbMapDestroy         once
 *
 * Per picture, vvsDpbMapDecodePicture:
 * 1. releases every slot whose picture the reference state no longer lists;
 * 2. gives the picture being decoded its setup slot: the slot it holds, or the lowest free one. The
 *    second field of an H.264 field pair takes its first field's slot, reference or not;
 * 3. resolves each entry to a slot: a picture the mapper holds keeps its slot; an H.264 entry with
 *    no decoded picture (a frame_num gap: no surface, the NON_EXISTING flag, a surface the mapper
 *    never decoded, or a second entry on a surface) gets a free slot index bound to the decoded
 *    reference nearest in order count; an H.265 entry with no decoded picture is no reference
 *    picture;
 * 4. writes the references, their Std reference information, the codec's slot arrays (H.265
 *    RefPicSetStCurrBefore, RefPicSetStCurrAfter and RefPicSetLtCurr; AV1 and VP9
 *    referenceNameSlotIndices) and, for H.264, complementary_field_pair.
 *
 * The decode handles H.264, H.265, AV1 and VP9. The entry and the result are not specific to
 * decode, so that an encoder that chooses its references explicitly can use the same slots later.
 *
 * The rules of vvs_dpb.h hold: one allocation, in vvsDpbMapCreate; no static or global variables; a
 * call that fails changes nothing; the same inputs give the same slots.
 */
#ifndef VVS_DPB_MAP_H_
#define VVS_DPB_MAP_H_ 1

#include "vvs_dpb.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VvsDpbMap_T* VvsDpbMap;

/* A surface: a client's picture. */
#define VVS_DPB_MAP_NO_SURFACE 0xFFFFFFFFU
/* The most entries a reference state lists: H.264 and H.265 16, AV1 and VP9 8. */
#define VVS_DPB_MAP_MAX_ENTRIES 16U
/* An entry index for no entry in the H.265 RefPicSet lists. */
#define VVS_DPB_MAP_NO_ENTRY 0xFFU
/* The reference names of AV1 (7) and VP9 (3). */
#define VVS_DPB_MAP_MAX_REFERENCE_NAMES 7U

typedef enum VvsDpbMapEntryFlagBits {
    /* H.264, H.265: a long-term reference. */
    VVS_DPB_MAP_ENTRY_LONG_TERM_BIT = 0x00000001,
    /* H.264: a frame the decoding process infers for a gap in frame_num, with no decoded picture. */
    VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT = 0x00000002,
    /* H.264: the top field is a reference. With neither field bit, both fields are. */
    VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT = 0x00000004,
    /* H.264: the bottom field is a reference. */
    VVS_DPB_MAP_ENTRY_BOTTOM_FIELD_BIT = 0x00000008,
    /* AV1: the reference information is the one saved when the surface was decoded, its setup
     * reference information; pAV1ReferenceInfo is ignored. */
    VVS_DPB_MAP_ENTRY_INHERIT_BIT = 0x00000010,
    VVS_DPB_MAP_ENTRY_FLAG_BITS_MAX_ENUM = 0x7FFFFFFF
} VvsDpbMapEntryFlagBits;
typedef uint32_t VvsDpbMapEntryFlags;

/* One picture of the reference state. */
typedef struct VvsDpbMapEntry {
    /* The picture, or VVS_DPB_MAP_NO_SURFACE: an H.264 frame_num gap, a missing H.265 reference, an
     * empty AV1 or VP9 reference frame. */
    uint32_t surface;
    VvsDpbMapEntryFlags flags;
    /* H.264: FrameNum of a short-term reference, LongTermFrameIdx of a long-term one. */
    uint32_t frameIdx;
    /* H.264: TopFieldOrderCnt and BottomFieldOrderCnt. H.265: PicOrderCntVal in [0]. */
    int32_t picOrderCnt[2];
    /* AV1: the picture's reference information, unless VVS_DPB_MAP_ENTRY_INHERIT_BIT. */
    const StdVideoDecodeAV1ReferenceInfo* pAV1ReferenceInfo;
    /* AV1, VP9: the size the picture was coded at; zero for the size its setup had, which the mapper
     * keeps. */
    VkExtent2D codedExtent;
} VvsDpbMapEntry;

typedef enum VvsDpbMapPictureFlagBits {
    /* H.264: a field picture. */
    VVS_DPB_MAP_PICTURE_FIELD_BIT = 0x00000001,
    /* H.264: the bottom field. */
    VVS_DPB_MAP_PICTURE_BOTTOM_FIELD_BIT = 0x00000002,
    VVS_DPB_MAP_PICTURE_FLAG_BITS_MAX_ENUM = 0x7FFFFFFF
} VvsDpbMapPictureFlagBits;
typedef uint32_t VvsDpbMapPictureFlags;

typedef struct VvsDpbMapDecodeInfo {
    /* The picture being decoded. */
    uint32_t targetSurface;
    VvsDpbMapPictureFlags flags;
    /* H.264: frame_num of the picture. */
    uint32_t frameNum;
    /* AV1: the picture's setup reference information, which later entries can inherit. */
    const StdVideoDecodeAV1ReferenceInfo* pAV1SetupReferenceInfo;
    /* AV1, VP9: the size the picture is coded at, which later entries can take as theirs. */
    VkExtent2D setupCodedExtent;
    /* The reference state. */
    uint32_t entryCount;
    const VvsDpbMapEntry* pEntries;
    /* H.265: RefPicSetStCurrBefore, RefPicSetStCurrAfter and RefPicSetLtCurr as entry indices,
     * VVS_DPB_MAP_NO_ENTRY where the list has no reference picture. */
    uint8_t h265StCurrBefore[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265StCurrAfter[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265LtCurr[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    /* AV1 (7 names) and VP9 (3): the entry each reference name selects, -1 for none. A picture the
     * reference state lists but no name selects stays in its slot and is not a reference. */
    int8_t referenceNameEntries[VVS_DPB_MAP_MAX_REFERENCE_NAMES];
} VvsDpbMapDecodeInfo;

/* One reference of the picture. */
typedef struct VvsDpbMapReference {
    int32_t slotIndex;
    /* The entry it comes from. */
    uint32_t entryIndex;
    /* The surface whose picture the slot binds: the entry's, or for an H.264 frame_num gap the decoded
     * reference whose picture stands in for it. */
    uint32_t resourceSurface;
    /* AV1, VP9: the size the picture was coded at: the entry's, or the one its setup had. */
    VkExtent2D codedExtent;
    union {
        StdVideoDecodeH264ReferenceInfo h264;
        StdVideoDecodeH265ReferenceInfo h265;
        StdVideoDecodeAV1ReferenceInfo av1;
    } stdReferenceInfo;
} VvsDpbMapReference;

typedef struct VvsDpbMapDecodeResult {
    /* The picture's setup slot, -1 when no slot was free. */
    int32_t setupSlotIndex;
    /* H.264: the picture is the second field of a complementary field pair. */
    VkBool32 complementaryFieldPair;
    uint32_t referenceCount;
    VvsDpbMapReference references[VVS_DPB_MAP_MAX_ENTRIES];
    /* H.265: the RefPicSet lists as slots, STD_VIDEO_H265_NO_REFERENCE_PICTURE for none. */
    uint8_t h265StCurrBefore[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265StCurrAfter[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    uint8_t h265LtCurr[STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE];
    /* AV1, VP9: the slot of each reference name, -1 for none. */
    int32_t referenceNameSlotIndices[VVS_DPB_MAP_MAX_REFERENCE_NAMES];
    /* The surfaces whose slots this picture released, in increasing surface order: a client that
     * keeps a surface's picture while a slot holds it can let it go. */
    uint32_t releasedSurfaceCount;
    uint32_t releasedSurfaces[VVS_DPB_MAX_SLOTS];
    /* The slots those surfaces held before the setup picture took its slot. */
    uint32_t releasedSlotMask;
} VvsDpbMapDecodeResult;

typedef struct VvsDpbMapCreateInfo {
    /* A decode operation: VK_VIDEO_CODEC_OPERATION_DECODE_{H264,H265,AV1,VP9}_BIT_KHR. */
    VkVideoCodecOperationFlagBitsKHR codecOperation;
    /* The most slots any sequence of the stream uses, at most VVS_DPB_MAX_SLOTS. */
    uint32_t maxSlots;
} VvsDpbMapCreateInfo;

/* VK_ERROR_VALIDATION_FAILED: no create info or handle, maxSlots 0 or above VVS_DPB_MAX_SLOTS.
 * VK_ERROR_FEATURE_NOT_PRESENT: an operation that is not a decode. VK_ERROR_OUT_OF_HOST_MEMORY. */
VVS_DPB_API VkResult vvsDpbMapCreate(const VvsDpbMapCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
                                     VvsDpbMap* pMap);
VVS_DPB_API void vvsDpbMapDestroy(VvsDpbMap map, const VkAllocationCallbacks* pAllocator);

/* Sets the slots a sequence uses. keepSlots VK_FALSE starts over: every slot is free.
 * keepSlots VK_TRUE keeps the pictures the slots hold and adds the slots a larger count brings; a
 * smaller count keeps the current one. Returns the slot count in effect.
 * VK_ERROR_VALIDATION_FAILED: slotCount 0 or above the context's maxSlots. */
VVS_DPB_API VkResult vvsDpbMapConfigure(VvsDpbMap map, uint32_t slotCount, VkBool32 keepSlots, uint32_t* pSlotCount);

/* Maps one picture. VK_ERROR_VALIDATION_FAILED: a NULL pointer, no slots configured, more than
 * VVS_DPB_MAP_MAX_ENTRIES entries, or an entry index out of range. VK_ERROR_FORMAT_NOT_SUPPORTED: an
 * AV1 or VP9 reference name selects a surface the mapper never decoded; the picture has no reference
 * state to decode from. */
VVS_DPB_API VkResult vvsDpbMapDecodePicture(VvsDpbMap map, const VvsDpbMapDecodeInfo* pDecodeInfo, VvsDpbMapDecodeResult* pResult);

/* The surface a slot holds, VVS_DPB_MAP_NO_SURFACE for a free slot or one out of range. */
VVS_DPB_API uint32_t vvsDpbMapGetSlotSurface(VvsDpbMap map, uint32_t slotIndex);

#ifdef __cplusplus
}
#endif

#endif /* VVS_DPB_MAP_H_ */
