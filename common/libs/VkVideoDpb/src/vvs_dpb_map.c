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
 * vvs_dpb_map.c: the DPB slot mapper. See vvs_dpb_map.h.
 */
#include "vkvideo_dpb/vvs_dpb_map.h"

#include <stdlib.h>
#include <string.h>

/* What a slot holds. */
typedef struct VvsDpbMapSlot {
    uint32_t surface; /* VVS_DPB_MAP_NO_SURFACE when the slot is free */
    /* H.264: the surface's last decode was a field. */
    VkBool32 fieldCoded;
    /* AV1: the surface's setup reference information, for entries that inherit it. */
    StdVideoDecodeAV1ReferenceInfo av1ReferenceInfo;
    /* AV1, VP9: the size the surface was coded at. */
    VkExtent2D codedExtent;
} VvsDpbMapSlot;

struct VvsDpbMap_T {
    VkVideoCodecOperationFlagBitsKHR codecOperation;
    uint32_t maxSlots;
    uint32_t slotCount; /* the configured sequence's, 0 before vvsDpbMapConfigure */
    VvsDpbMapSlot slots[VVS_DPB_MAX_SLOTS];
    /* H.264: the previous picture, for field pairs. */
    VkBool32 hasPrevious;
    uint32_t previousTarget;
    VkBool32 previousField;
    VkBool32 previousBottom;
    uint32_t previousFrameNum;
};

static void* MapAlloc(const VkAllocationCallbacks* pAllocator, size_t size) {
    if (pAllocator != NULL) {
        return pAllocator->pfnAllocation(pAllocator->pUserData, size, sizeof(void*), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    }
    return malloc(size);
}

static void MapFree(const VkAllocationCallbacks* pAllocator, void* p) {
    if (pAllocator != NULL) {
        pAllocator->pfnFree(pAllocator->pUserData, p);
    } else {
        free(p);
    }
}

static int IsDecodeOperation(VkVideoCodecOperationFlagBitsKHR op) {
    return (op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) || (op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) ||
           (op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) || (op == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR);
}

static int IsEncodeOperation(VkVideoCodecOperationFlagBitsKHR op) {
    return (op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) || (op == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ||
           (op == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR);
}

/* The lowest free slot, -1 when every slot holds a picture. */
static int32_t AllocateSlot(VvsDpbMap map) {
    uint32_t slot;
    for (slot = 0; slot < map->slotCount; slot++) {
        if (map->slots[slot].surface == VVS_DPB_MAP_NO_SURFACE) {
            return (int32_t)slot;
        }
    }
    return -1;
}

static void ClearSlot(VvsDpbMapSlot* slot) {
    memset(slot, 0, sizeof(*slot));
    slot->surface = VVS_DPB_MAP_NO_SURFACE;
}

static int32_t FindSlot(VvsDpbMap map, uint32_t surface) {
    uint32_t slot;
    if (surface == VVS_DPB_MAP_NO_SURFACE) {
        return -1;
    }
    for (slot = 0; slot < map->slotCount; slot++) {
        if (map->slots[slot].surface == surface) {
            return (int32_t)slot;
        }
    }
    return -1;
}

VkResult vvsDpbMapCreate(const VvsDpbMapCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VvsDpbMap* pMap) {
    VvsDpbMap map;
    uint32_t slot;
    if ((pCreateInfo == NULL) || (pMap == NULL) || (pCreateInfo->maxSlots == 0) || (pCreateInfo->maxSlots > VVS_DPB_MAX_SLOTS)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    if (!IsDecodeOperation(pCreateInfo->codecOperation) && !IsEncodeOperation(pCreateInfo->codecOperation)) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    map = (VvsDpbMap)MapAlloc(pAllocator, sizeof(*map));
    if (map == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    memset(map, 0, sizeof(*map));
    map->codecOperation = pCreateInfo->codecOperation;
    map->maxSlots = pCreateInfo->maxSlots;
    for (slot = 0; slot < VVS_DPB_MAX_SLOTS; slot++) {
        ClearSlot(&map->slots[slot]);
    }
    *pMap = map;
    return VK_SUCCESS;
}

void vvsDpbMapDestroy(VvsDpbMap map, const VkAllocationCallbacks* pAllocator) {
    if (map != NULL) {
        MapFree(pAllocator, map);
    }
}

VkResult vvsDpbMapConfigure(VvsDpbMap map, uint32_t slotCount, VkBool32 keepSlots, uint32_t* pSlotCount) {
    uint32_t slot;
    if ((map == NULL) || (slotCount == 0) || (slotCount > map->maxSlots)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    if (!keepSlots) {
        for (slot = 0; slot < VVS_DPB_MAX_SLOTS; slot++) {
            ClearSlot(&map->slots[slot]);
        }
        map->slotCount = slotCount;
        map->hasPrevious = VK_FALSE;
    } else if (slotCount > map->slotCount) {
        for (slot = map->slotCount; slot < slotCount; slot++) {
            ClearSlot(&map->slots[slot]);
        }
        map->slotCount = slotCount;
    }
    if (pSlotCount != NULL) {
        *pSlotCount = map->slotCount;
    }
    return VK_SUCCESS;
}

uint32_t vvsDpbMapGetSlotSurface(VvsDpbMap map, uint32_t slotIndex) {
    if ((map == NULL) || (slotIndex >= map->slotCount)) {
        return VVS_DPB_MAP_NO_SURFACE;
    }
    return map->slots[slotIndex].surface;
}

/* An entry the reference state lists with a picture. */
static int ListsPicture(VvsDpbMap map, const VvsDpbMapEntry* entry) {
    if (entry->surface == VVS_DPB_MAP_NO_SURFACE) {
        return 0;
    }
    if ((map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) &&
        ((entry->flags & VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT) != 0)) {
        return 0;
    }
    return 1;
}

static VkResult ValidateDecodeInfo(VvsDpbMap map, const VvsDpbMapDecodeInfo* info) {
    uint32_t i;
    if ((info->entryCount > VVS_DPB_MAP_MAX_ENTRIES) || ((info->entryCount > 0) && (info->pEntries == NULL)) ||
        (info->targetSurface == VVS_DPB_MAP_NO_SURFACE)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    if (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        for (i = 0; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
            if (((info->h265StCurrBefore[i] != VVS_DPB_MAP_NO_ENTRY) && (info->h265StCurrBefore[i] >= info->entryCount)) ||
                ((info->h265StCurrAfter[i] != VVS_DPB_MAP_NO_ENTRY) && (info->h265StCurrAfter[i] >= info->entryCount)) ||
                ((info->h265LtCurr[i] != VVS_DPB_MAP_NO_ENTRY) && (info->h265LtCurr[i] >= info->entryCount))) {
                return VK_ERROR_VALIDATION_FAILED;
            }
        }
    }
    if ((map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ||
        (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)) {
        for (i = 0; i < VVS_DPB_MAP_MAX_REFERENCE_NAMES; i++) {
            if ((info->referenceNameEntries[i] >= 0) && ((uint32_t)info->referenceNameEntries[i] >= info->entryCount)) {
                return VK_ERROR_VALIDATION_FAILED;
            }
        }
    }
    if (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
        if (info->pAV1SetupReferenceInfo == NULL) {
            return VK_ERROR_VALIDATION_FAILED;
        }
        for (i = 0; i < info->entryCount; i++) {
            const VvsDpbMapEntry* entry = &info->pEntries[i];
            if ((entry->surface != VVS_DPB_MAP_NO_SURFACE) && ((entry->flags & VVS_DPB_MAP_ENTRY_INHERIT_BIT) == 0) &&
                (entry->pAV1ReferenceInfo == NULL)) {
                return VK_ERROR_VALIDATION_FAILED;
            }
        }
    }
    return VK_SUCCESS;
}

/* Releases every slot whose picture the reference state does not list, in increasing surface order. */
static void ReleaseUnlisted(VvsDpbMap map, const VvsDpbMapDecodeInfo* info, VvsDpbMapDecodeResult* result) {
    uint32_t release[VVS_DPB_MAX_SLOTS];
    uint32_t releaseCount = 0;
    uint32_t slot, i, j;
    /* H.265 keeps a slot its target already holds, and so does the second field of an H.264 field
     * pair: both fields of a frame are one picture in one slot. */
    const int keepTarget =
        (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) || (result->complementaryFieldPair == VK_TRUE);
    for (slot = 0; slot < map->slotCount; slot++) {
        const uint32_t surface = map->slots[slot].surface;
        int listed = 0;
        if (surface == VVS_DPB_MAP_NO_SURFACE) {
            continue;
        }
        if (keepTarget && (surface == info->targetSurface)) {
            listed = 1;
        }
        for (i = 0; (i < info->entryCount) && !listed; i++) {
            if (ListsPicture(map, &info->pEntries[i]) && (info->pEntries[i].surface == surface)) {
                listed = 1;
            }
        }
        if (!listed) {
            /* Insert in increasing surface order. */
            for (j = releaseCount; (j > 0) && (map->slots[release[j - 1]].surface > surface); j--) {
                release[j] = release[j - 1];
            }
            release[j] = slot;
            releaseCount++;
        }
    }
    for (i = 0; i < releaseCount; i++) {
        result->releasedSurfaces[result->releasedSurfaceCount++] = map->slots[release[i]].surface;
        ClearSlot(&map->slots[release[i]]);
    }
}

static uint32_t InUseMask(VvsDpbMap map) {
    uint32_t mask = 0, slot;
    for (slot = 0; slot < map->slotCount; slot++) {
        if (map->slots[slot].surface != VVS_DPB_MAP_NO_SURFACE) {
            mask |= 1U << slot;
        }
    }
    return mask;
}

/* H.264: the fields of an entry that are references, 1 top, 2 bottom, 3 both. */
static uint32_t H264EntryFields(const VvsDpbMapEntry* entry) {
    uint32_t fields = 0;
    if (entry->flags & VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT) {
        fields |= 1;
    }
    if (entry->flags & VVS_DPB_MAP_ENTRY_BOTTOM_FIELD_BIT) {
        fields |= 2;
    }
    return (fields == 0) ? 3 : fields;
}

static void MapH264References(VvsDpbMap map, const VvsDpbMapDecodeInfo* info, VvsDpbMapDecodeResult* result) {
    int32_t entrySlot[VVS_DPB_MAP_MAX_ENTRIES];
    uint32_t used[VVS_DPB_MAP_MAX_ENTRIES];
    int32_t order0[VVS_DPB_MAP_MAX_ENTRIES];
    int32_t order1[VVS_DPB_MAP_MAX_ENTRIES];
    VkBool32 fieldRef[VVS_DPB_MAP_MAX_ENTRIES];
    uint32_t i, j, existingCount = 0, inUse, cursor = 0;
    uint32_t standIn = info->targetSurface;
    int32_t minFrameNumDiff = 0x10000;

    for (i = 0; i < info->entryCount; i++) {
        const VvsDpbMapEntry* entry = &info->pEntries[i];
        const uint32_t fields = H264EntryFields(entry);
        entrySlot[i] = ListsPicture(map, entry) ? FindSlot(map, entry->surface) : -1;
        /* A frame is one entry: a second entry on a surface stands for a frame with no picture. */
        for (j = 0; (j < i) && (entrySlot[i] >= 0); j++) {
            if (info->pEntries[j].surface == entry->surface) {
                entrySlot[i] = -1;
            }
        }
        /* A field reference: a decoded picture whose last decode was a field, or a gap frame with one
         * field a reference. A frame reference has both fields. */
        fieldRef[i] = (entrySlot[i] >= 0) ? map->slots[entrySlot[i]].fieldCoded : (VkBool32)(fields != 3);
        used[i] = fieldRef[i] ? fields : 3;
        order0[i] = entry->picOrderCnt[used[i] == 2];
        order1[i] = entry->picOrderCnt[used[i] != 1];
        if (entrySlot[i] >= 0) {
            int32_t frameNumDiff = (int32_t)info->frameNum - (int32_t)(uint16_t)entry->frameIdx;
            existingCount++;
            if (frameNumDiff <= 0) {
                frameNumDiff = 0xffff;
            }
            if (frameNumDiff < minFrameNumDiff) {
                standIn = entry->surface;
                minFrameNumDiff = frameNumDiff;
            } else if (standIn == info->targetSurface) {
                standIn = entry->surface;
            }
        }
    }
    /* With no decoded reference, the picture has no reference: a gap frame has no picture to stand in. */
    if (existingCount == 0) {
        return;
    }
    inUse = InUseMask(map);
    for (i = 0; i < info->entryCount; i++) {
        const VvsDpbMapEntry* entry = &info->pEntries[i];
        VvsDpbMapReference* reference = &result->references[result->referenceCount];
        StdVideoDecodeH264ReferenceInfo* std = &reference->stdReferenceInfo.h264;
        int32_t slot = entrySlot[i];
        uint32_t resource = entry->surface;
        const VkBool32 gapFrame = (entrySlot[i] < 0) ? VK_TRUE : VK_FALSE;
        if (slot < 0) {
            /* A gap frame: the next slot index no picture holds, bound to the decoded reference nearest
             * in order count whose reference fields include the gap frame's. */
            uint32_t minOrderDiff = 0x7fff;
            while ((cursor < map->slotCount) && (slot < 0)) {
                if ((inUse & (1U << cursor)) == 0) {
                    slot = (int32_t)cursor;
                }
                cursor++;
            }
            resource = standIn;
            for (j = 0; j < info->entryCount; j++) {
                if ((entrySlot[j] >= 0) && ((used[j] & used[i]) == used[i])) {
                    const uint32_t orderDiff = (uint32_t)abs(order0[j] - order0[i]);
                    if (orderDiff <= minOrderDiff) {
                        minOrderDiff = orderDiff;
                        resource = info->pEntries[j].surface;
                    }
                }
            }
        }
        reference->slotIndex = slot;
        reference->entryIndex = i;
        reference->resourceSurface = resource;
        memset(std, 0, sizeof(*std));
        std->FrameNum = (uint16_t)entry->frameIdx;
        std->PicOrderCnt[0] = order0[i];
        std->PicOrderCnt[1] = order1[i];
        std->flags.used_for_long_term_reference = (entry->flags & VVS_DPB_MAP_ENTRY_LONG_TERM_BIT) ? 1U : 0U;
        std->flags.is_non_existing = gapFrame ? 1U : 0U;
        std->flags.top_field_flag = (fieldRef[i] && (used[i] & 1)) ? 1 : 0;
        std->flags.bottom_field_flag = (fieldRef[i] && (used[i] & 2)) ? 1 : 0;
        result->referenceCount++;
    }
}

static void MapH265References(VvsDpbMap map, const VvsDpbMapDecodeInfo* info, VvsDpbMapDecodeResult* result) {
    int32_t entrySlot[VVS_DPB_MAP_MAX_ENTRIES];
    uint32_t i;
    for (i = 0; i < info->entryCount; i++) {
        const VvsDpbMapEntry* entry = &info->pEntries[i];
        VvsDpbMapReference* reference = &result->references[result->referenceCount];
        /* An entry with no decoded picture is no reference picture: it binds no slot. */
        entrySlot[i] = FindSlot(map, entry->surface);
        if (entrySlot[i] < 0) {
            continue;
        }
        reference->slotIndex = entrySlot[i];
        reference->entryIndex = i;
        reference->resourceSurface = entry->surface;
        memset(&reference->stdReferenceInfo.h265, 0, sizeof(reference->stdReferenceInfo.h265));
        reference->stdReferenceInfo.h265.PicOrderCntVal = entry->picOrderCnt[0];
        reference->stdReferenceInfo.h265.flags.used_for_long_term_reference =
            (entry->flags & VVS_DPB_MAP_ENTRY_LONG_TERM_BIT) ? 1U : 0U;
        result->referenceCount++;
    }
    for (i = 0; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
        const uint8_t before = info->h265StCurrBefore[i];
        const uint8_t after = info->h265StCurrAfter[i];
        const uint8_t lt = info->h265LtCurr[i];
        result->h265StCurrBefore[i] = ((before != VVS_DPB_MAP_NO_ENTRY) && (entrySlot[before] >= 0))
                                          ? (uint8_t)entrySlot[before]
                                          : STD_VIDEO_H265_NO_REFERENCE_PICTURE;
        result->h265StCurrAfter[i] = ((after != VVS_DPB_MAP_NO_ENTRY) && (entrySlot[after] >= 0))
                                         ? (uint8_t)entrySlot[after]
                                         : STD_VIDEO_H265_NO_REFERENCE_PICTURE;
        result->h265LtCurr[i] =
            ((lt != VVS_DPB_MAP_NO_ENTRY) && (entrySlot[lt] >= 0)) ? (uint8_t)entrySlot[lt] : STD_VIDEO_H265_NO_REFERENCE_PICTURE;
    }
}

/* AV1, VP9: the pictures the reference names select are the references, each once, in entry order. */
static void MapNamedReferences(VvsDpbMap map, const VvsDpbMapDecodeInfo* info, VvsDpbMapDecodeResult* result) {
    const uint32_t nameCount = (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ? STD_VIDEO_AV1_REFS_PER_FRAME
                                                                                                    : STD_VIDEO_VP9_REFS_PER_FRAME;
    uint32_t i, j, k;
    for (i = 0; i < info->entryCount; i++) {
        const VvsDpbMapEntry* entry = &info->pEntries[i];
        const int32_t slot = FindSlot(map, entry->surface);
        int seen = 0, named = 0;
        if (slot < 0) {
            continue;
        }
        for (k = 0; k < i; k++) {
            if (info->pEntries[k].surface == entry->surface) {
                seen = 1;
            }
        }
        for (j = 0; j < nameCount; j++) {
            const int8_t name = info->referenceNameEntries[j];
            if ((name >= 0) && (info->pEntries[name].surface == entry->surface)) {
                named = 1;
            }
        }
        if (seen || !named) {
            continue;
        }
        {
            VvsDpbMapReference* reference = &result->references[result->referenceCount];
            reference->slotIndex = slot;
            reference->entryIndex = i;
            reference->resourceSurface = entry->surface;
            reference->codedExtent = ((entry->codedExtent.width != 0) || (entry->codedExtent.height != 0))
                                         ? entry->codedExtent
                                         : map->slots[slot].codedExtent;
            memset(&reference->stdReferenceInfo, 0, sizeof(reference->stdReferenceInfo));
            if (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
                reference->stdReferenceInfo.av1 =
                    (entry->flags & VVS_DPB_MAP_ENTRY_INHERIT_BIT) ? map->slots[slot].av1ReferenceInfo : *entry->pAV1ReferenceInfo;
            }
            result->referenceCount++;
        }
    }
    for (j = 0; j < nameCount; j++) {
        const int8_t name = info->referenceNameEntries[j];
        result->referenceNameSlotIndices[j] = (name >= 0) ? FindSlot(map, info->pEntries[name].surface) : -1;
    }
}

VkResult vvsDpbMapDecodePicture(VvsDpbMap map, const VvsDpbMapDecodeInfo* pDecodeInfo, VvsDpbMapDecodeResult* pResult) {
    VkResult result;
    int32_t setupSlot;
    uint32_t i;
    const int isH264 = (map != NULL) && (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR);
    VkBool32 field, bottom;
    if ((map == NULL) || (pDecodeInfo == NULL) || (pResult == NULL) || (map->slotCount == 0) ||
        !IsDecodeOperation(map->codecOperation)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    result = ValidateDecodeInfo(map, pDecodeInfo);
    if (result != VK_SUCCESS) {
        return result;
    }
    /* AV1, VP9: a reference name that selects a picture the mapper never decoded has no reference
     * state to decode from. */
    if ((map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ||
        (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)) {
        for (i = 0; i < VVS_DPB_MAP_MAX_REFERENCE_NAMES; i++) {
            const int8_t name = pDecodeInfo->referenceNameEntries[i];
            if ((name >= 0) && (pDecodeInfo->pEntries[name].surface != VVS_DPB_MAP_NO_SURFACE) &&
                (FindSlot(map, pDecodeInfo->pEntries[name].surface) < 0)) {
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
        }
    }

    memset(pResult, 0, sizeof(*pResult));
    pResult->setupSlotIndex = -1;
    for (i = 0; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
        pResult->h265StCurrBefore[i] = STD_VIDEO_H265_NO_REFERENCE_PICTURE;
        pResult->h265StCurrAfter[i] = STD_VIDEO_H265_NO_REFERENCE_PICTURE;
        pResult->h265LtCurr[i] = STD_VIDEO_H265_NO_REFERENCE_PICTURE;
    }
    for (i = 0; i < VVS_DPB_MAP_MAX_REFERENCE_NAMES; i++) {
        pResult->referenceNameSlotIndices[i] = -1;
    }

    field = isH264 && ((pDecodeInfo->flags & VVS_DPB_MAP_PICTURE_FIELD_BIT) != 0);
    bottom = field && ((pDecodeInfo->flags & VVS_DPB_MAP_PICTURE_BOTTOM_FIELD_BIT) != 0);
    /* H.264: the second field of a pair follows its first field, the other parity of the same frame. */
    pResult->complementaryFieldPair = field && map->hasPrevious && map->previousField &&
                                      (map->previousTarget == pDecodeInfo->targetSurface) && (map->previousBottom != bottom) &&
                                      (map->previousFrameNum == pDecodeInfo->frameNum);

    ReleaseUnlisted(map, pDecodeInfo, pResult);

    /* The setup slot: the one the target holds, or a free one. */
    setupSlot = FindSlot(map, pDecodeInfo->targetSurface);
    if (setupSlot < 0) {
        setupSlot = AllocateSlot(map);
    }
    if (setupSlot >= 0) {
        VvsDpbMapSlot* slot = &map->slots[setupSlot];
        slot->surface = pDecodeInfo->targetSurface;
        slot->fieldCoded = field;
        slot->codedExtent = pDecodeInfo->setupCodedExtent;
        if (map->codecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
            slot->av1ReferenceInfo = *pDecodeInfo->pAV1SetupReferenceInfo;
        }
    }
    pResult->setupSlotIndex = setupSlot;

    switch (map->codecOperation) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            MapH264References(map, pDecodeInfo, pResult);
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            MapH265References(map, pDecodeInfo, pResult);
            break;
        default:
            MapNamedReferences(map, pDecodeInfo, pResult);
            break;
    }

    map->hasPrevious = VK_TRUE;
    map->previousTarget = pDecodeInfo->targetSurface;
    map->previousField = field;
    map->previousBottom = bottom;
    map->previousFrameNum = pDecodeInfo->frameNum;
    return VK_SUCCESS;
}

/* Encode: every entry names a surface, once, with no flag but long-term, and the setup surface is
 * none of them. */
static VkResult ValidateEncodeInfo(const VvsDpbMapEncodeInfo* info) {
    uint32_t i, j;
    if ((info->setupSurface == VVS_DPB_MAP_NO_SURFACE) || (info->entryCount > VVS_DPB_MAP_MAX_ENTRIES) ||
        ((info->entryCount > 0) && (info->pEntries == NULL))) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    for (i = 0; i < info->entryCount; i++) {
        const VvsDpbMapEntry* entry = &info->pEntries[i];
        if ((entry->surface == VVS_DPB_MAP_NO_SURFACE) || (entry->surface == info->setupSurface) ||
            ((entry->flags & ~(VvsDpbMapEntryFlags)VVS_DPB_MAP_ENTRY_LONG_TERM_BIT) != 0)) {
            return VK_ERROR_VALIDATION_FAILED;
        }
        for (j = 0; j < i; j++) {
            if (info->pEntries[j].surface == entry->surface) {
                return VK_ERROR_VALIDATION_FAILED;
            }
        }
    }
    return VK_SUCCESS;
}

VkResult vvsDpbMapEncodePicture(VvsDpbMap map, const VvsDpbMapEncodeInfo* pEncodeInfo, VvsDpbMapEncodeResult* pResult) {
    VkResult result;
    int32_t entrySlot[VVS_DPB_MAP_MAX_ENTRIES];
    uint32_t release[VVS_DPB_MAX_SLOTS];
    uint32_t releaseCount = 0;
    uint32_t slot, i, j;
    int32_t setupSlot = -1;
    if ((map == NULL) || (pEncodeInfo == NULL) || (pResult == NULL) || (map->slotCount == 0) ||
        !IsEncodeOperation(map->codecOperation)) {
        return VK_ERROR_VALIDATION_FAILED;
    }
    result = ValidateEncodeInfo(pEncodeInfo);
    if (result != VK_SUCCESS) {
        return result;
    }
    /* Every entry is a picture the map holds: an encoder references only what it reconstructed. */
    for (i = 0; i < pEncodeInfo->entryCount; i++) {
        entrySlot[i] = FindSlot(map, pEncodeInfo->pEntries[i].surface);
        if (entrySlot[i] < 0) {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }
    /* The slots to release, in increasing surface order, and the setup slot: the one the setup
     * surface holds, or the lowest slot that is free or released. Decided before any slot changes, so
     * that a picture with no slot for its setup fails and changes nothing. */
    for (slot = 0; slot < map->slotCount; slot++) {
        const uint32_t surface = map->slots[slot].surface;
        int listed = 0;
        if (surface == pEncodeInfo->setupSurface) {
            setupSlot = (int32_t)slot;
            continue;
        }
        if (surface == VVS_DPB_MAP_NO_SURFACE) {
            continue;
        }
        for (i = 0; (i < pEncodeInfo->entryCount) && !listed; i++) {
            listed = (pEncodeInfo->pEntries[i].surface == surface);
        }
        if (!listed) {
            for (j = releaseCount; (j > 0) && (map->slots[release[j - 1]].surface > surface); j--) {
                release[j] = release[j - 1];
            }
            release[j] = slot;
            releaseCount++;
        }
    }
    if (setupSlot < 0) {
        for (slot = 0; (slot < map->slotCount) && (setupSlot < 0); slot++) {
            int released = 0;
            for (i = 0; i < releaseCount; i++) {
                released |= (release[i] == slot);
            }
            if ((map->slots[slot].surface == VVS_DPB_MAP_NO_SURFACE) || released) {
                setupSlot = (int32_t)slot;
            }
        }
    }
    if (setupSlot < 0) {
        pResult->setupSlotIndex = -1;
        return VK_ERROR_TOO_MANY_OBJECTS;
    }

    memset(pResult, 0, sizeof(*pResult));
    for (i = 0; i < releaseCount; i++) {
        pResult->releasedSurfaces[pResult->releasedSurfaceCount++] = map->slots[release[i]].surface;
        ClearSlot(&map->slots[release[i]]);
    }
    map->slots[setupSlot].surface = pEncodeInfo->setupSurface;
    pResult->setupSlotIndex = setupSlot;
    for (i = 0; i < VVS_DPB_MAP_MAX_ENTRIES; i++) {
        pResult->entrySlotIndices[i] = (i < pEncodeInfo->entryCount) ? entrySlot[i] : -1;
    }
    return VK_SUCCESS;
}
