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
 * vvs_dpb_map_test.c: device-free test of the DPB slot mapper.
 *
 * Random reference states for each codec, checked after every picture against the mapper's
 * invariants:
 * - a surface holds at most one slot, and the setup slot holds the target;
 * - every slot holds the target or a picture the reference state lists;
 * - begin-coding binds each slot once: the references' slots are distinct, and the setup slot is
 *   none of them unless the target is one of the references (an H.264 second field);
 * - a reference's slot holds the reference's picture, except an H.264 gap frame, whose slot index is
 *   free and whose picture is a decoded reference's;
 * - the same inputs give the same results, and a call that fails changes nothing.
 * Then the cases the mapper decides from the reference state alone.
 */
#include "vkvideo_dpb/vvs_dpb_map.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, ...)                                                             \
    do {                                                                             \
        if (!(cond)) {                                                               \
            g_failures++;                                                            \
            fprintf(stderr, "%s:%d: check failed: %s: ", __FILE__, __LINE__, #cond); \
            fprintf(stderr, __VA_ARGS__);                                            \
            fprintf(stderr, "\n");                                                   \
        }                                                                            \
    } while (0)

/* A small deterministic generator, so a failure reproduces. */
static uint32_t g_seed = 1;
static uint32_t Rand(void) {
    g_seed = g_seed * 1103515245U + 12345U;
    return (g_seed >> 16) & 0x7fff;
}
static uint32_t RandBelow(uint32_t n) { return (n == 0) ? 0 : Rand() % n; }

static VvsDpbMap CreateMap(VkVideoCodecOperationFlagBitsKHR op, uint32_t slots) {
    VvsDpbMapCreateInfo info;
    VvsDpbMap map = NULL;
    uint32_t count = 0;
    memset(&info, 0, sizeof(info));
    info.codecOperation = op;
    info.maxSlots = VVS_DPB_MAX_SLOTS;
    CHECK(vvsDpbMapCreate(&info, NULL, &map) == VK_SUCCESS, "create");
    CHECK(vvsDpbMapConfigure(map, slots, VK_FALSE, &count) == VK_SUCCESS, "configure");
    CHECK(count == slots, "slot count %u", count);
    return map;
}

static void EmptyNames(VvsDpbMapDecodeInfo* info) {
    uint32_t i;
    for (i = 0; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
        info->h265StCurrBefore[i] = VVS_DPB_MAP_NO_ENTRY;
        info->h265StCurrAfter[i] = VVS_DPB_MAP_NO_ENTRY;
        info->h265LtCurr[i] = VVS_DPB_MAP_NO_ENTRY;
    }
    for (i = 0; i < VVS_DPB_MAP_MAX_REFERENCE_NAMES; i++) {
        info->referenceNameEntries[i] = -1;
    }
}

static int Lists(VkVideoCodecOperationFlagBitsKHR op, const VvsDpbMapDecodeInfo* info, uint32_t surface) {
    uint32_t i;
    for (i = 0; i < info->entryCount; i++) {
        const VvsDpbMapEntry* e = &info->pEntries[i];
        if ((e->surface == surface) &&
            !((op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) && (e->flags & VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT))) {
            return 1;
        }
    }
    return 0;
}

/* The invariants after one picture. */
static void CheckPicture(VkVideoCodecOperationFlagBitsKHR op, VvsDpbMap map, uint32_t slotCount, const VvsDpbMapDecodeInfo* info,
                         const VvsDpbMapDecodeResult* r, uint32_t picture) {
    uint32_t s, t, i, j;
    uint32_t inUse = 0;
    for (s = 0; s < slotCount; s++) {
        const uint32_t surface = vvsDpbMapGetSlotSurface(map, s);
        if (surface == VVS_DPB_MAP_NO_SURFACE) {
            continue;
        }
        inUse |= 1U << s;
        for (t = s + 1; t < slotCount; t++) {
            CHECK(vvsDpbMapGetSlotSurface(map, t) != surface, "picture %u: surface %u in slots %u and %u", picture, surface, s, t);
        }
        CHECK((surface == info->targetSurface) || Lists(op, info, surface),
              "picture %u: slot %u holds surface %u, which the state does not list", picture, s, surface);
    }
    CHECK(r->setupSlotIndex >= 0, "picture %u: no setup slot", picture);
    if (r->setupSlotIndex >= 0) {
        CHECK(vvsDpbMapGetSlotSurface(map, (uint32_t)r->setupSlotIndex) == info->targetSurface,
              "picture %u: the setup slot does not hold the target", picture);
    }
    for (i = 0; i < r->referenceCount; i++) {
        const VvsDpbMapReference* ref = &r->references[i];
        const int gap = (op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) && ref->stdReferenceInfo.h264.flags.is_non_existing;
        CHECK(ref->entryIndex < info->entryCount, "picture %u: reference %u entry %u", picture, i, ref->entryIndex);
        CHECK((ref->slotIndex >= 0) && ((uint32_t)ref->slotIndex < slotCount), "picture %u: reference %u slot %d", picture, i,
              ref->slotIndex);
        if (gap) {
            CHECK((inUse & (1U << ref->slotIndex)) == 0, "picture %u: gap frame %u in a slot a picture holds", picture, i);
            CHECK(ref->resourceSurface != VVS_DPB_MAP_NO_SURFACE, "picture %u: gap frame %u has no stand-in", picture, i);
        } else {
            CHECK(vvsDpbMapGetSlotSurface(map, (uint32_t)ref->slotIndex) == ref->resourceSurface,
                  "picture %u: reference %u slot %d does not hold its picture", picture, i, ref->slotIndex);
            CHECK(ref->resourceSurface == info->pEntries[ref->entryIndex].surface, "picture %u: reference %u resource", picture, i);
        }
        for (j = i + 1; j < r->referenceCount; j++) {
            CHECK(r->references[j].slotIndex != ref->slotIndex, "picture %u: references %u and %u share slot %d", picture, i, j,
                  ref->slotIndex);
        }
        if (ref->slotIndex == r->setupSlotIndex) {
            CHECK(ref->resourceSurface == info->targetSurface, "picture %u: reference %u in the setup slot", picture, i);
        }
    }
}

/* Compares two results field by field (the unions may hold stale bytes in their unused members). */
static int SameResult(VkVideoCodecOperationFlagBitsKHR op, const VvsDpbMapDecodeResult* a, const VvsDpbMapDecodeResult* b) {
    uint32_t i;
    if ((a->setupSlotIndex != b->setupSlotIndex) || (a->referenceCount != b->referenceCount) ||
        (a->complementaryFieldPair != b->complementaryFieldPair) ||
        memcmp(a->h265StCurrBefore, b->h265StCurrBefore, sizeof(a->h265StCurrBefore)) ||
        memcmp(a->h265StCurrAfter, b->h265StCurrAfter, sizeof(a->h265StCurrAfter)) ||
        memcmp(a->h265LtCurr, b->h265LtCurr, sizeof(a->h265LtCurr)) ||
        memcmp(a->referenceNameSlotIndices, b->referenceNameSlotIndices, sizeof(a->referenceNameSlotIndices))) {
        return 0;
    }
    for (i = 0; i < a->referenceCount; i++) {
        const VvsDpbMapReference* x = &a->references[i];
        const VvsDpbMapReference* y = &b->references[i];
        size_t size = (op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)   ? sizeof(x->stdReferenceInfo.h264)
                      : (op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) ? sizeof(x->stdReferenceInfo.h265)
                      : (op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)  ? sizeof(x->stdReferenceInfo.av1)
                                                                             : 0;
        if ((x->slotIndex != y->slotIndex) || (x->entryIndex != y->entryIndex) || (x->resourceSurface != y->resourceSurface) ||
            ((size > 0) && memcmp(&x->stdReferenceInfo, &y->stdReferenceInfo, size))) {
            return 0;
        }
    }
    return 1;
}

/* Random streams: each picture lists some of the pictures decoded before it. */
static void RandomStream(VkVideoCodecOperationFlagBitsKHR op, uint32_t slotCount, uint32_t pictures, uint32_t seed) {
    VvsDpbMap map = CreateMap(op, slotCount);
    VvsDpbMap twin = CreateMap(op, slotCount);
    const int h264 = (op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR);
    const int h265 = (op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR);
    const int av1 = (op == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    const uint32_t maxState = h264 || h265 ? slotCount - 1 : 8;
    uint32_t state[VVS_DPB_MAP_MAX_ENTRIES];
    uint32_t stateCount = 0;
    uint32_t nextSurface = 100;
    uint32_t p, i;
    StdVideoDecodeAV1ReferenceInfo av1Info[VVS_DPB_MAP_MAX_ENTRIES];
    StdVideoDecodeAV1ReferenceInfo setupInfo;
    g_seed = seed;
    for (p = 0; p < pictures; p++) {
        VvsDpbMapEntry entries[VVS_DPB_MAP_MAX_ENTRIES];
        VvsDpbMapDecodeInfo info;
        VvsDpbMapDecodeResult r, rt;
        uint32_t target = nextSurface++;
        memset(&info, 0, sizeof(info));
        memset(entries, 0, sizeof(entries));
        EmptyNames(&info);
        memset(&setupInfo, 0, sizeof(setupInfo));
        setupInfo.OrderHint = (uint8_t)p;
        info.targetSurface = target;
        info.frameNum = p & 0xffff;
        info.pAV1SetupReferenceInfo = &setupInfo;
        info.entryCount = stateCount;
        info.pEntries = entries;
        for (i = 0; i < stateCount; i++) {
            entries[i].surface = state[i];
            entries[i].frameIdx = (p - i - 1) & 0xffff;
            entries[i].picOrderCnt[0] = (int32_t)(2 * (p - i - 1));
            entries[i].picOrderCnt[1] = entries[i].picOrderCnt[0] + 1;
            if (Rand() % 7 == 0) {
                entries[i].flags |= VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
            }
            memset(&av1Info[i], 0, sizeof(av1Info[i]));
            av1Info[i].OrderHint = (uint8_t)i;
            entries[i].pAV1ReferenceInfo = &av1Info[i];
            if (av1 && (Rand() % 3 == 0)) {
                entries[i].flags |= VVS_DPB_MAP_ENTRY_INHERIT_BIT;
            }
        }
        /* An H.264 gap frame, or an H.265 missing reference, now and then. */
        if ((h264 || h265) && (info.entryCount < maxState) && (Rand() % 5 == 0)) {
            VvsDpbMapEntry* gap = &entries[info.entryCount++];
            gap->surface = VVS_DPB_MAP_NO_SURFACE;
            gap->flags = h264 ? VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT : 0;
            gap->frameIdx = (p + 1000) & 0xffff;
            gap->picOrderCnt[0] = (int32_t)RandBelow(200);
            gap->picOrderCnt[1] = gap->picOrderCnt[0] + 1;
        }
        if (h265) {
            for (i = 0; (i < info.entryCount) && (i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE); i++) {
                info.h265StCurrBefore[i] = (uint8_t)RandBelow(info.entryCount);
            }
        }
        if (!h264 && !h265 && (info.entryCount > 0)) {
            const uint32_t names = av1 ? STD_VIDEO_AV1_REFS_PER_FRAME : STD_VIDEO_VP9_REFS_PER_FRAME;
            for (i = 0; i < names; i++) {
                info.referenceNameEntries[i] = (int8_t)((Rand() % 4 == 0) ? -1 : (int32_t)RandBelow(info.entryCount));
            }
        }
        CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_SUCCESS, "seed %u picture %u", seed, p);
        CHECK(vvsDpbMapDecodePicture(twin, &info, &rt) == VK_SUCCESS, "seed %u picture %u twin", seed, p);
        CHECK(SameResult(op, &r, &rt), "seed %u picture %u: the same inputs give other results", seed, p);
        CheckPicture(op, map, slotCount, &info, &r, p);

        /* A call that fails changes nothing. */
        {
            uint32_t before[VVS_DPB_MAX_SLOTS], s;
            VvsDpbMapDecodeInfo bad = info;
            bad.entryCount = VVS_DPB_MAP_MAX_ENTRIES + 1;
            for (s = 0; s < slotCount; s++) {
                before[s] = vvsDpbMapGetSlotSurface(map, s);
            }
            CHECK(vvsDpbMapDecodePicture(map, &bad, &r) == VK_ERROR_VALIDATION_FAILED, "bad entry count");
            for (s = 0; s < slotCount; s++) {
                CHECK(vvsDpbMapGetSlotSurface(map, s) == before[s], "a failed call changed slot %u", s);
            }
        }

        /* The next state: some of this one, and the target, at most maxState. */
        {
            uint32_t next[VVS_DPB_MAP_MAX_ENTRIES], n = 0;
            for (i = 0; i < stateCount; i++) {
                if ((Rand() % 4 != 0) && (n < maxState - 1)) {
                    next[n++] = state[i];
                }
            }
            if (av1 || (op == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)) {
                /* A reference frame map: 8 entries, the target refreshing some, duplicates allowed. */
                n = 0;
                for (i = 0; i < 8; i++) {
                    next[n++] = ((stateCount == 8) && (Rand() % 2)) ? state[i] : target;
                }
            } else if (Rand() % 4 != 0) {
                next[n++] = target;
            }
            memcpy(state, next, n * sizeof(next[0]));
            stateCount = n;
        }
    }
    vvsDpbMapDestroy(map, NULL);
    vvsDpbMapDestroy(twin, NULL);
}

static VvsDpbMapDecodeResult Decode(VvsDpbMap map, uint32_t target, uint32_t flags, uint32_t frameNum,
                                    const VvsDpbMapEntry* entries, uint32_t count) {
    VvsDpbMapDecodeInfo info;
    VvsDpbMapDecodeResult r;
    StdVideoDecodeAV1ReferenceInfo setup;
    memset(&info, 0, sizeof(info));
    memset(&setup, 0, sizeof(setup));
    EmptyNames(&info);
    info.targetSurface = target;
    info.flags = flags;
    info.frameNum = frameNum;
    info.pAV1SetupReferenceInfo = &setup;
    info.entryCount = count;
    info.pEntries = entries;
    CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_SUCCESS, "decode %u", target);
    return r;
}

static VvsDpbMapEntry Entry(uint32_t surface, uint32_t flags, uint32_t frameIdx, int32_t poc) {
    VvsDpbMapEntry e;
    memset(&e, 0, sizeof(e));
    e.surface = surface;
    e.flags = flags;
    e.frameIdx = frameIdx;
    e.picOrderCnt[0] = poc;
    e.picOrderCnt[1] = poc;
    return e;
}

/* H.264: a frame_num gap gets a free slot index and the nearest decoded picture. */
static void CaseH264Gap(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 17);
    VvsDpbMapEntry e[3];
    VvsDpbMapDecodeResult r;
    e[0] = Entry(1, 0, 0, 0);
    Decode(map, 1, 0, 0, NULL, 0);
    e[1] = Entry(2, 0, 1, 20);
    Decode(map, 2, 0, 1, e, 1);
    /* Frame 3 follows a gap: frame 2 is inferred, with order count 18. */
    e[2] = Entry(VVS_DPB_MAP_NO_SURFACE, VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT, 2, 18);
    r = Decode(map, 3, 0, 3, e, 3);
    CHECK(r.referenceCount == 3, "references %u", r.referenceCount);
    CHECK(r.references[2].stdReferenceInfo.h264.flags.is_non_existing == 1, "gap frame flag");
    CHECK(r.references[2].resourceSurface == 2, "gap frame stands in for surface %u", r.references[2].resourceSurface);
    CHECK(vvsDpbMapGetSlotSurface(map, (uint32_t)r.references[2].slotIndex) == VVS_DPB_MAP_NO_SURFACE, "gap slot is free");
    vvsDpbMapDestroy(map, NULL);
}

/* H.264: the other forms of a gap frame: a surface never decoded here, and a second entry on a surface. */
static void CaseH264GapForms(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 17);
    VvsDpbMapEntry e[3];
    VvsDpbMapDecodeResult r;
    Decode(map, 1, 0, 0, NULL, 0);
    e[0] = Entry(1, 0, 0, 0);
    e[1] = Entry(1, 0, 1, 2); /* a second entry on surface 1 */
    e[2] = Entry(9, 0, 2, 4); /* surface 9, never decoded here */
    r = Decode(map, 2, 0, 3, e, 3);
    CHECK(r.referenceCount == 3, "references %u", r.referenceCount);
    CHECK(!r.references[0].stdReferenceInfo.h264.flags.is_non_existing, "the decoded frame");
    CHECK(r.references[1].stdReferenceInfo.h264.flags.is_non_existing, "the second entry on a surface is a gap");
    CHECK(r.references[2].stdReferenceInfo.h264.flags.is_non_existing, "a surface never decoded is a gap");
    CHECK(r.references[1].slotIndex != r.references[0].slotIndex, "the gap has a slot index of its own");
    vvsDpbMapDestroy(map, NULL);
}

/* H.264: with no decoded reference, a gap frame has no stand-in and the picture no reference. */
static void CaseH264OnlyGaps(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 17);
    VvsDpbMapEntry e = Entry(VVS_DPB_MAP_NO_SURFACE, VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT, 5, 10);
    VvsDpbMapDecodeResult r = Decode(map, 7, 0, 6, &e, 1);
    CHECK(r.referenceCount == 0, "references %u", r.referenceCount);
    vvsDpbMapDestroy(map, NULL);
}

/* H.264: the second field of a pair keeps its first field's slot when the first field is a reference. */
static void CaseH264FieldPair(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 17);
    VvsDpbMapEntry first = Entry(5, VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT, 0, 0);
    VvsDpbMapDecodeResult top = Decode(map, 5, VVS_DPB_MAP_PICTURE_FIELD_BIT, 0, NULL, 0);
    VvsDpbMapDecodeResult bottom =
        Decode(map, 5, VVS_DPB_MAP_PICTURE_FIELD_BIT | VVS_DPB_MAP_PICTURE_BOTTOM_FIELD_BIT, 0, &first, 1);
    CHECK(!top.complementaryFieldPair, "first field");
    CHECK(bottom.complementaryFieldPair, "second field");
    CHECK(bottom.setupSlotIndex == top.setupSlotIndex, "slot %d then %d", top.setupSlotIndex, bottom.setupSlotIndex);
    CHECK((bottom.referenceCount == 1) && bottom.references[0].stdReferenceInfo.h264.flags.top_field_flag,
          "the first field is a top field reference");
    vvsDpbMapDestroy(map, NULL);
}

/* H.264: the second field of a pair takes its first field's slot also when the first field is not a
 * reference, so the reference state does not list it. */
static void CaseH264NonReferenceFieldPair(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 17);
    VvsDpbMapEntry other = Entry(8, 0, 0, 0);
    VvsDpbMapDecodeResult top, bottom;
    Decode(map, 8, 0, 0, NULL, 0);
    top = Decode(map, 5, VVS_DPB_MAP_PICTURE_FIELD_BIT, 1, &other, 1);
    bottom = Decode(map, 5, VVS_DPB_MAP_PICTURE_FIELD_BIT | VVS_DPB_MAP_PICTURE_BOTTOM_FIELD_BIT, 1, &other, 1);
    CHECK(bottom.complementaryFieldPair, "second field");
    CHECK(bottom.setupSlotIndex == top.setupSlotIndex, "slot %d then %d", top.setupSlotIndex, bottom.setupSlotIndex);
    CHECK(bottom.releasedSurfaceCount == 0, "nothing released");
    vvsDpbMapDestroy(map, NULL);
}

/* H.265: a reference with no decoded picture is no reference picture, in its place. */
static void CaseH265Missing(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, 16);
    VvsDpbMapEntry e[2];
    VvsDpbMapDecodeInfo info;
    VvsDpbMapDecodeResult r;
    Decode(map, 1, 0, 0, NULL, 0);
    e[0] = Entry(VVS_DPB_MAP_NO_SURFACE, 0, 0, -4);
    e[1] = Entry(1, 0, 0, 0);
    memset(&info, 0, sizeof(info));
    EmptyNames(&info);
    info.targetSurface = 2;
    info.entryCount = 2;
    info.pEntries = e;
    info.h265StCurrBefore[0] = 0;
    info.h265StCurrBefore[1] = 1;
    CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_SUCCESS, "decode");
    CHECK(r.h265StCurrBefore[0] == STD_VIDEO_H265_NO_REFERENCE_PICTURE, "missing reference: %u", r.h265StCurrBefore[0]);
    CHECK(r.h265StCurrBefore[1] != STD_VIDEO_H265_NO_REFERENCE_PICTURE, "decoded reference");
    CHECK(r.referenceCount == 1, "references %u", r.referenceCount);
    vvsDpbMapDestroy(map, NULL);
}

/* AV1: an entry may inherit the reference information saved at its picture's decode. */
static void CaseAV1Inherit(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, 9);
    VvsDpbMapDecodeInfo info;
    VvsDpbMapDecodeResult r;
    StdVideoDecodeAV1ReferenceInfo setup;
    VvsDpbMapEntry e;
    memset(&info, 0, sizeof(info));
    memset(&setup, 0, sizeof(setup));
    EmptyNames(&info);
    setup.OrderHint = 42;
    info.targetSurface = 1;
    info.pAV1SetupReferenceInfo = &setup;
    CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_SUCCESS, "key frame");
    e = Entry(1, VVS_DPB_MAP_ENTRY_INHERIT_BIT, 0, 0);
    setup.OrderHint = 43;
    info.targetSurface = 2;
    info.entryCount = 1;
    info.pEntries = &e;
    info.referenceNameEntries[0] = 0;
    CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_SUCCESS, "inter frame");
    CHECK((r.referenceCount == 1) && (r.references[0].stdReferenceInfo.av1.OrderHint == 42), "inherited order hint");
    CHECK(r.referenceNameSlotIndices[0] == r.references[0].slotIndex, "LAST names the reference's slot");
    CHECK(r.referenceNameSlotIndices[1] == -1, "an unused name");
    vvsDpbMapDestroy(map, NULL);
}

/* The setup takes the lowest free slot: a released slot is reused before a higher one. */
static void CaseLowestFree(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 17);
    VvsDpbMapEntry e[2];
    VvsDpbMapDecodeResult r;
    Decode(map, 1, 0, 0, NULL, 0);
    e[0] = Entry(1, 0, 0, 0);
    r = Decode(map, 2, 0, 1, e, 1);
    CHECK(r.setupSlotIndex == 1, "second picture slot %d", r.setupSlotIndex);
    e[0] = Entry(2, 0, 1, 2);
    r = Decode(map, 3, 0, 2, e, 1);
    CHECK(r.setupSlotIndex == 0, "the released slot 0 is reused: %d", r.setupSlotIndex);
    CHECK((r.releasedSurfaceCount == 1) && (r.releasedSurfaces[0] == 1), "surface 1 released");
    CHECK(r.releasedSlotMask == 1U, "slot 0 released even though reused by the setup");
    vvsDpbMapDestroy(map, NULL);
}

/* AV1, VP9: a name that selects a surface never decoded here refuses the picture and changes nothing. */
static void CaseNamedWithoutState(void) {
    const VkVideoCodecOperationFlagBitsKHR ops[2] = {VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR,
                                                     VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR};
    uint32_t c;
    for (c = 0; c < 2; c++) {
        VvsDpbMap map = CreateMap(ops[c], 9);
        VvsDpbMapDecodeInfo info;
        VvsDpbMapDecodeResult r;
        StdVideoDecodeAV1ReferenceInfo setup, refInfo;
        VvsDpbMapEntry e[2];
        memset(&info, 0, sizeof(info));
        memset(&setup, 0, sizeof(setup));
        memset(&refInfo, 0, sizeof(refInfo));
        EmptyNames(&info);
        info.targetSurface = 1;
        info.pAV1SetupReferenceInfo = &setup;
        CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_SUCCESS, "key frame");
        e[0] = Entry(1, 0, 0, 0);
        e[1] = Entry(7, 0, 0, 0); /* never decoded here */
        e[0].pAV1ReferenceInfo = &refInfo;
        e[1].pAV1ReferenceInfo = &refInfo;
        info.targetSurface = 2;
        info.entryCount = 2;
        info.pEntries = e;
        info.referenceNameEntries[0] = 0;
        info.referenceNameEntries[1] = 1;
        CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_ERROR_FORMAT_NOT_SUPPORTED, "refused");
        CHECK(vvsDpbMapGetSlotSurface(map, 1) == VVS_DPB_MAP_NO_SURFACE, "the refused picture took no slot");
        info.referenceNameEntries[1] = -1; /* an entry no name selects may lack state */
        CHECK(vvsDpbMapDecodePicture(map, &info, &r) == VK_SUCCESS, "unnamed entry without state");
        vvsDpbMapDestroy(map, NULL);
    }
}

/* Configure: a larger count adds slots; keepSlots keeps the pictures. */
static void CaseConfigure(void) {
    VvsDpbMap map = CreateMap(VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, 4);
    uint32_t count = 0;
    VvsDpbMapDecodeResult r = Decode(map, 9, 0, 0, NULL, 0);
    CHECK(vvsDpbMapConfigure(map, 8, VK_TRUE, &count) == VK_SUCCESS && (count == 8), "grow to %u", count);
    CHECK(vvsDpbMapGetSlotSurface(map, (uint32_t)r.setupSlotIndex) == 9, "kept the picture");
    CHECK(vvsDpbMapConfigure(map, 2, VK_TRUE, &count) == VK_SUCCESS && (count == 8), "a smaller count keeps %u", count);
    CHECK(vvsDpbMapConfigure(map, 8, VK_FALSE, &count) == VK_SUCCESS, "start over");
    CHECK(vvsDpbMapGetSlotSurface(map, (uint32_t)r.setupSlotIndex) == VVS_DPB_MAP_NO_SURFACE, "started over");
    CHECK(vvsDpbMapConfigure(map, 18, VK_TRUE, &count) == VK_ERROR_VALIDATION_FAILED, "too many slots");
    vvsDpbMapDestroy(map, NULL);
}

int main(void) {
    const VkVideoCodecOperationFlagBitsKHR ops[4] = {
        VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
        VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR};
    const uint32_t slots[4] = {17, 16, 9, 9};
    uint32_t c, seed;
    for (c = 0; c < 4; c++) {
        for (seed = 1; seed <= 200; seed++) {
            RandomStream(ops[c], slots[c], 300, seed * 7919U + c);
        }
    }
    CaseH264Gap();
    CaseH264GapForms();
    CaseH264OnlyGaps();
    CaseH264FieldPair();
    CaseH264NonReferenceFieldPair();
    CaseH265Missing();
    CaseAV1Inherit();
    CaseConfigure();
    CaseLowestFree();
    CaseNamedWithoutState();
    if (g_failures != 0) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    printf("vvs_dpb_map: 800 random streams of 300 pictures and 10 cases passed\n");
    return 0;
}
