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
 *
 * The encode entry: its rules case by case for each encode codec, then reference-state sequences
 * from a model of each codec's reference marking (H.264 sliding window and long-term marking, H.265
 * hierarchical-B reference picture sets, AV1 reference frame updates), checked after every picture:
 * - a surface holds at most one slot, and every slot holds the setup or a listed picture;
 * - the setup slot holds the setup surface and no entry's slot is the setup slot;
 * - every entry maps to the slot that holds its surface, each slot below the configured count;
 * - the released surfaces are exactly the ones whose slots the picture freed, so the client's surface
 *   pool neither leaks nor reuses a surface a slot still holds, over 10,000 pictures.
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

/* ---- The encode entry ---- */

static const VkVideoCodecOperationFlagBitsKHR g_encodeOps[3] = {VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
                                                                VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR,
                                                                VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR};
static const uint32_t g_encodeSlots[3] = {17, 16, 9};

static VkResult EncodeCall(VvsDpbMap map, uint32_t setup, const VvsDpbMapEntry* entries, uint32_t count, VvsDpbMapEncodeResult* r) {
    VvsDpbMapEncodeInfo info;
    memset(&info, 0, sizeof(info));
    info.setupSurface = setup;
    info.entryCount = count;
    info.pEntries = entries;
    return vvsDpbMapEncodePicture(map, &info, r);
}

static VvsDpbMapEncodeResult Encode(VvsDpbMap map, uint32_t setup, const VvsDpbMapEntry* entries, uint32_t count) {
    VvsDpbMapEncodeResult r;
    CHECK(EncodeCall(map, setup, entries, count, &r) == VK_SUCCESS, "encode %u", setup);
    return r;
}

static void SnapshotSlots(VvsDpbMap map, uint32_t slotCount, uint32_t* surfaces) {
    uint32_t s;
    for (s = 0; s < slotCount; s++) {
        surfaces[s] = vvsDpbMapGetSlotSurface(map, s);
    }
}

static int SameSlots(VvsDpbMap map, uint32_t slotCount, const uint32_t* surfaces) {
    uint32_t s;
    for (s = 0; s < slotCount; s++) {
        if (vvsDpbMapGetSlotSurface(map, s) != surfaces[s]) {
            return 0;
        }
    }
    return 1;
}

/* Create accepts the encode operations and still refuses what is neither. */
static void CaseEncodeCreate(void) {
    VvsDpbMapCreateInfo info;
    VvsDpbMap map = NULL;
    uint32_t c;
    memset(&info, 0, sizeof(info));
    info.maxSlots = VVS_DPB_MAX_SLOTS;
    for (c = 0; c < 3; c++) {
        info.codecOperation = g_encodeOps[c];
        map = NULL;
        CHECK(vvsDpbMapCreate(&info, NULL, &map) == VK_SUCCESS, "encode op %u", c);
        vvsDpbMapDestroy(map, NULL);
    }
    info.codecOperation = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    CHECK(vvsDpbMapCreate(&info, NULL, &map) == VK_ERROR_FEATURE_NOT_PRESENT, "no operation");
    info.codecOperation = (VkVideoCodecOperationFlagBitsKHR)(VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                                                             VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR);
    CHECK(vvsDpbMapCreate(&info, NULL, &map) == VK_ERROR_FEATURE_NOT_PRESENT, "two operations");
}

/* An encode map refuses the decode call and a decode map the encode call, and neither changes a slot. */
static void CaseEncodeDecodeRefusal(void) {
    uint32_t c;
    for (c = 0; c < 3; c++) {
        VvsDpbMap enc = CreateMap(g_encodeOps[c], g_encodeSlots[c]);
        VvsDpbMapDecodeInfo dinfo;
        VvsDpbMapDecodeResult dr;
        StdVideoDecodeAV1ReferenceInfo setup;
        Encode(enc, 1, NULL, 0);
        memset(&dinfo, 0, sizeof(dinfo));
        memset(&setup, 0, sizeof(setup));
        EmptyNames(&dinfo);
        dinfo.targetSurface = 2;
        dinfo.pAV1SetupReferenceInfo = &setup;
        CHECK(vvsDpbMapDecodePicture(enc, &dinfo, &dr) == VK_ERROR_VALIDATION_FAILED, "decode on an encode map %u", c);
        CHECK(vvsDpbMapGetSlotSurface(enc, 1) == VVS_DPB_MAP_NO_SURFACE, "the refused decode took no slot");
        CHECK(vvsDpbMapGetSlotSurface(enc, 0) == 1, "the refused decode released nothing");
        vvsDpbMapDestroy(enc, NULL);
    }
    {
        const VkVideoCodecOperationFlagBitsKHR decodeOps[4] = {
            VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
            VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR};
        for (c = 0; c < 4; c++) {
            VvsDpbMap dec = CreateMap(decodeOps[c], 9);
            VvsDpbMapEncodeResult er;
            Decode(dec, 1, 0, 0, NULL, 0);
            CHECK(EncodeCall(dec, 2, NULL, 0, &er) == VK_ERROR_VALIDATION_FAILED, "encode on a decode map %u", c);
            CHECK(vvsDpbMapGetSlotSurface(dec, 0) == 1, "the refused encode released nothing");
            CHECK(vvsDpbMapGetSlotSurface(dec, 1) == VVS_DPB_MAP_NO_SURFACE, "the refused encode took no slot");
            vvsDpbMapDestroy(dec, NULL);
        }
    }
}

/* The setup takes the lowest free slot; a released slot is reused before a higher one; the entries
 * map to the slots their surfaces hold. */
static void CaseEncodeLowestFree(uint32_t c) {
    VvsDpbMap map = CreateMap(g_encodeOps[c], g_encodeSlots[c]);
    VvsDpbMapEntry e[2];
    VvsDpbMapEncodeResult r;
    uint32_t i;
    r = Encode(map, 10, NULL, 0);
    CHECK(r.setupSlotIndex == 0, "op %u: first setup %d", c, r.setupSlotIndex);
    for (i = 0; i < VVS_DPB_MAP_MAX_ENTRIES; i++) {
        CHECK(r.entrySlotIndices[i] == -1, "op %u: entry slot %u past the count", c, i);
    }
    e[0] = Entry(10, 0, 0, 0);
    r = Encode(map, 11, e, 1);
    CHECK(r.setupSlotIndex == 1, "op %u: second setup %d", c, r.setupSlotIndex);
    CHECK(r.entrySlotIndices[0] == 0 && r.entrySlotIndices[1] == -1, "op %u: entry slots %d %d", c, r.entrySlotIndices[0],
          r.entrySlotIndices[1]);
    e[0] = Entry(10, 0, 0, 0);
    e[1] = Entry(11, 0, 0, 0);
    r = Encode(map, 12, e, 2);
    CHECK(r.setupSlotIndex == 2 && r.releasedSurfaceCount == 0, "op %u: third setup %d", c, r.setupSlotIndex);
    /* 10 leaves: its slot 0 is the lowest free one. */
    e[0] = Entry(12, 0, 0, 0);
    e[1] = Entry(11, 0, 0, 0);
    r = Encode(map, 13, e, 2);
    CHECK(r.setupSlotIndex == 0, "op %u: the released slot 0 is reused: %d", c, r.setupSlotIndex);
    CHECK(r.releasedSurfaceCount == 1 && r.releasedSurfaces[0] == 10, "op %u: surface 10 released", c);
    CHECK(r.entrySlotIndices[0] == 2 && r.entrySlotIndices[1] == 1, "op %u: entries keep their slots: %d %d", c,
          r.entrySlotIndices[0], r.entrySlotIndices[1]);
    /* Releases come in increasing surface order. */
    r = Encode(map, 5, NULL, 0);
    CHECK(r.releasedSurfaceCount == 3 && r.releasedSurfaces[0] == 11 && r.releasedSurfaces[1] == 12 && r.releasedSurfaces[2] == 13,
          "op %u: releases in surface order", c);
    CHECK(r.setupSlotIndex == 0, "op %u: an empty state starts at slot 0: %d", c, r.setupSlotIndex);
    vvsDpbMapDestroy(map, NULL);
}

/* A non-reference picture has a setup slot and leaves it at the next picture; a setup surface the map
 * still holds but the state does not list keeps its slot. */
static void CaseEncodeNonReference(uint32_t c) {
    VvsDpbMap map = CreateMap(g_encodeOps[c], g_encodeSlots[c]);
    VvsDpbMapEntry e[1];
    VvsDpbMapEncodeResult r;
    Encode(map, 1, NULL, 0);
    e[0] = Entry(1, 0, 0, 0);
    r = Encode(map, 2, e, 1); /* not a reference: the next state does not list it */
    CHECK(r.setupSlotIndex == 1, "op %u: a non-reference picture has a setup slot: %d", c, r.setupSlotIndex);
    r = Encode(map, 3, e, 1);
    CHECK(r.releasedSurfaceCount == 1 && r.releasedSurfaces[0] == 2, "op %u: the non-reference picture leaves", c);
    CHECK(r.setupSlotIndex == 1, "op %u: its slot is the next setup's: %d", c, r.setupSlotIndex);
    /* Surface 3 again as the setup, unlisted: it keeps slot 1 and is not released. */
    r = Encode(map, 3, e, 1);
    CHECK(r.setupSlotIndex == 1 && r.releasedSurfaceCount == 0, "op %u: the setup surface keeps its slot: %d", c, r.setupSlotIndex);
    vvsDpbMapDestroy(map, NULL);
}

/* Long-term entries map as any other; the long-term flag is the only one an encode entry takes. */
static void CaseEncodeLongTerm(uint32_t c) {
    VvsDpbMap map = CreateMap(g_encodeOps[c], g_encodeSlots[c]);
    VvsDpbMapEntry e[2];
    VvsDpbMapEncodeResult r;
    Encode(map, 1, NULL, 0);
    e[0] = Entry(1, VVS_DPB_MAP_ENTRY_LONG_TERM_BIT, 0, 0);
    Encode(map, 2, e, 1);
    e[1] = Entry(2, 0, 1, 2);
    r = Encode(map, 3, e, 2);
    CHECK(r.entrySlotIndices[0] == 0 && r.entrySlotIndices[1] == 1 && r.setupSlotIndex == 2, "op %u: long-term %d %d %d", c,
          r.entrySlotIndices[0], r.entrySlotIndices[1], r.setupSlotIndex);
    vvsDpbMapDestroy(map, NULL);
}

/* Every validation error, and that each fails without changing a slot. */
static void CaseEncodeErrors(uint32_t c) {
    VvsDpbMap map = CreateMap(g_encodeOps[c], g_encodeSlots[c]);
    const uint32_t slotCount = g_encodeSlots[c];
    const VvsDpbMapEntryFlags badFlags[4] = {VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT, VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT,
                                             VVS_DPB_MAP_ENTRY_BOTTOM_FIELD_BIT, VVS_DPB_MAP_ENTRY_INHERIT_BIT};
    uint32_t before[VVS_DPB_MAX_SLOTS];
    VvsDpbMapEntry e[VVS_DPB_MAP_MAX_ENTRIES + 1];
    VvsDpbMapEncodeInfo info;
    VvsDpbMapEncodeResult r;
    uint32_t i;
    Encode(map, 1, NULL, 0);
    e[0] = Entry(1, 0, 0, 0);
    Encode(map, 2, e, 1);
    e[1] = Entry(2, 0, 0, 0);
    Encode(map, 3, e, 2); /* slots: 1, 2, 3 */
    SnapshotSlots(map, slotCount, before);

    e[0] = Entry(1, 0, 0, 0);
    e[1] = Entry(3, 0, 0, 0);
    CHECK(EncodeCall(map, VVS_DPB_MAP_NO_SURFACE, e, 2, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: no setup surface", c);
    CHECK(EncodeCall(map, 9, NULL, 1, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: entries with no array", c);
    e[1] = Entry(VVS_DPB_MAP_NO_SURFACE, 0, 0, 0);
    CHECK(EncodeCall(map, 9, e, 2, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: an entry with no surface", c);
    e[1] = Entry(1, 0, 0, 0);
    CHECK(EncodeCall(map, 9, e, 2, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: a surface listed twice", c);
    e[1] = Entry(1, VVS_DPB_MAP_ENTRY_LONG_TERM_BIT, 0, 0);
    CHECK(EncodeCall(map, 9, e, 2, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: a surface listed twice, once long-term", c);
    e[1] = Entry(3, 0, 0, 0);
    CHECK(EncodeCall(map, 3, e, 2, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: the setup surface is an entry", c);
    for (i = 0; i < 4; i++) {
        e[1] = Entry(3, badFlags[i], 0, 0);
        CHECK(EncodeCall(map, 9, e, 2, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: entry flag 0x%x", c, badFlags[i]);
    }
    for (i = 0; i < VVS_DPB_MAP_MAX_ENTRIES + 1; i++) {
        e[i] = Entry(100 + i, 0, 0, 0);
    }
    CHECK(EncodeCall(map, 9, e, VVS_DPB_MAP_MAX_ENTRIES + 1, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: too many entries", c);
    e[0] = Entry(1, 0, 0, 0);
    e[1] = Entry(7, 0, 0, 0); /* never a setup surface */
    CHECK(EncodeCall(map, 9, e, 2, &r) == VK_ERROR_FORMAT_NOT_SUPPORTED, "op %u: an entry the map does not hold", c);
    CHECK(vvsDpbMapEncodePicture(map, NULL, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: no info", c);
    memset(&info, 0, sizeof(info));
    info.setupSurface = 9;
    CHECK(vvsDpbMapEncodePicture(map, &info, NULL) == VK_ERROR_VALIDATION_FAILED, "op %u: no result", c);
    CHECK(vvsDpbMapEncodePicture(NULL, &info, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: no map", c);
    CHECK(SameSlots(map, slotCount, before), "op %u: a failed call changed a slot", c);

    /* The map does not hold a released surface: listing it again is an entry the map does not hold. */
    e[0] = Entry(3, 0, 0, 0);
    r = Encode(map, 4, e, 1);
    CHECK(r.releasedSurfaceCount == 2, "op %u: 1 and 2 released", c);
    e[1] = Entry(1, 0, 0, 0);
    CHECK(EncodeCall(map, 5, e, 2, &r) == VK_ERROR_FORMAT_NOT_SUPPORTED, "op %u: a released surface", c);
    vvsDpbMapDestroy(map, NULL);

    /* No slot configured. */
    {
        VvsDpbMapCreateInfo create;
        VvsDpbMap bare = NULL;
        memset(&create, 0, sizeof(create));
        create.codecOperation = g_encodeOps[c];
        create.maxSlots = 4;
        CHECK(vvsDpbMapCreate(&create, NULL, &bare) == VK_SUCCESS, "op %u: create", c);
        CHECK(EncodeCall(bare, 1, NULL, 0, &r) == VK_ERROR_VALIDATION_FAILED, "op %u: no slots configured", c);
        vvsDpbMapDestroy(bare, NULL);
    }
}

/* A reference state that fills every slot leaves none for the setup: the call fails, setupSlotIndex
 * -1, and no slot changes, not even the releases the call would have made. */
static void CaseEncodeExhaustion(uint32_t c) {
    VvsDpbMap map = CreateMap(g_encodeOps[c], 3);
    VvsDpbMapEntry e[3];
    VvsDpbMapEncodeResult r;
    uint32_t before[3];
    Encode(map, 1, NULL, 0);
    e[0] = Entry(1, 0, 0, 0);
    Encode(map, 2, e, 1);
    e[1] = Entry(2, 0, 0, 0);
    Encode(map, 3, e, 2);
    e[2] = Entry(3, 0, 0, 0);
    SnapshotSlots(map, 3, before);
    r.setupSlotIndex = 77;
    CHECK(EncodeCall(map, 4, e, 3, &r) == VK_ERROR_TOO_MANY_OBJECTS, "op %u: three references in three slots", c);
    CHECK(r.setupSlotIndex == -1, "op %u: setupSlotIndex %d", c, r.setupSlotIndex);
    CHECK(SameSlots(map, 3, before), "op %u: the failed call changed a slot", c);
    /* Dropping one reference frees its slot for the setup. */
    r = Encode(map, 4, &e[1], 2);
    CHECK(r.setupSlotIndex == 0 && r.releasedSurfaceCount == 1 && r.releasedSurfaces[0] == 1, "op %u: setup %d", c,
          r.setupSlotIndex);
    vvsDpbMapDestroy(map, NULL);
}

/* Configure: a larger count adds slots and keeps the pictures, so a full state finds a setup slot; a
 * smaller count keeps the larger one; starting over frees every slot. */
static void CaseEncodeConfigure(uint32_t c) {
    VvsDpbMap map = CreateMap(g_encodeOps[c], 2);
    VvsDpbMapEntry e[2];
    VvsDpbMapEncodeResult r;
    uint32_t count = 0;
    Encode(map, 1, NULL, 0);
    e[0] = Entry(1, 0, 0, 0);
    Encode(map, 2, e, 1);
    e[1] = Entry(2, 0, 0, 0);
    CHECK(EncodeCall(map, 3, e, 2, &r) == VK_ERROR_TOO_MANY_OBJECTS, "op %u: two slots are full", c);
    CHECK(vvsDpbMapConfigure(map, 4, VK_TRUE, &count) == VK_SUCCESS && count == 4, "op %u: grow to %u", c, count);
    r = Encode(map, 3, e, 2);
    CHECK(r.setupSlotIndex == 2 && r.entrySlotIndices[0] == 0 && r.entrySlotIndices[1] == 1, "op %u: grown setup %d", c,
          r.setupSlotIndex);
    CHECK(vvsDpbMapConfigure(map, 2, VK_TRUE, &count) == VK_SUCCESS && count == 4, "op %u: a smaller count keeps %u", c, count);
    CHECK(vvsDpbMapConfigure(map, 3, VK_FALSE, &count) == VK_SUCCESS && count == 3, "op %u: start over %u", c, count);
    CHECK(vvsDpbMapGetSlotSurface(map, 0) == VVS_DPB_MAP_NO_SURFACE && vvsDpbMapGetSlotSurface(map, 2) == VVS_DPB_MAP_NO_SURFACE,
          "op %u: started over", c);
    CHECK(EncodeCall(map, 4, e, 1, &r) == VK_ERROR_FORMAT_NOT_SUPPORTED, "op %u: after a start over, nothing is held", c);
    r = Encode(map, 4, NULL, 0);
    CHECK(r.setupSlotIndex == 0 && r.releasedSurfaceCount == 0, "op %u: first picture of the new sequence", c);
    vvsDpbMapDestroy(map, NULL);
}

/* ---- Encode sequences from a reference marking model ---- */

/* The client's side: a pool of surfaces, the reference state, and the checks after every picture. */
typedef struct EncodeStream {
    VvsDpbMap map;
    uint32_t slotCount;
    /* The surface pool: a surface is free, or held by a slot of the map. */
    uint32_t surfaceCount;
    uint8_t held[64];
    /* The reference state, as surfaces, with their long-term flags. */
    uint32_t stateCount;
    uint32_t state[VVS_DPB_MAP_MAX_ENTRIES];
    uint32_t stateFlags[VVS_DPB_MAP_MAX_ENTRIES];
    uint32_t pictures;
    uint32_t maxHeld;
    const char* name;
} EncodeStream;

static void StreamBegin(EncodeStream* st, VkVideoCodecOperationFlagBitsKHR op, uint32_t slotCount, const char* name) {
    memset(st, 0, sizeof(*st));
    st->map = CreateMap(op, slotCount);
    st->slotCount = slotCount;
    /* A VA-style surface pool: enough for the slots and a few pictures in flight. */
    st->surfaceCount = slotCount + 4;
    st->name = name;
}

static uint32_t StreamAcquire(EncodeStream* st) {
    uint32_t s;
    /* The lowest free surface, as a pool that recycles them would: reuse is the case to test. */
    for (s = 0; s < st->surfaceCount; s++) {
        if (!st->held[s]) {
            return s;
        }
    }
    CHECK(0, "%s: picture %u: the surface pool is exhausted", st->name, st->pictures);
    return 0;
}

/* Encodes one picture into setup with the current state, checks the invariants and the releases.
 * Returns the setup slot. */
static int32_t StreamPicture(EncodeStream* st, uint32_t setup) {
    VvsDpbMapEntry entries[VVS_DPB_MAP_MAX_ENTRIES];
    VvsDpbMapEncodeResult r;
    uint32_t heldBefore[VVS_DPB_MAX_SLOTS];
    uint32_t i, s, t, heldCount = 0;
    const uint32_t p = st->pictures++;
    for (i = 0; i < st->stateCount; i++) {
        entries[i] = Entry(st->state[i], st->stateFlags[i], i, (int32_t)i);
    }
    SnapshotSlots(st->map, st->slotCount, heldBefore);
    if (EncodeCall(st->map, setup, entries, st->stateCount, &r) != VK_SUCCESS) {
        CHECK(0, "%s: picture %u: encode failed, %u entries in %u slots", st->name, p, st->stateCount, st->slotCount);
        return -1;
    }
    CHECK((r.setupSlotIndex >= 0) && ((uint32_t)r.setupSlotIndex < st->slotCount), "%s: picture %u: setup slot %d", st->name, p,
          r.setupSlotIndex);
    if (r.setupSlotIndex >= 0) {
        CHECK(vvsDpbMapGetSlotSurface(st->map, (uint32_t)r.setupSlotIndex) == setup, "%s: picture %u: setup slot holds %u",
              st->name, p, vvsDpbMapGetSlotSurface(st->map, (uint32_t)r.setupSlotIndex));
    }
    for (i = 0; i < VVS_DPB_MAP_MAX_ENTRIES; i++) {
        if (i >= st->stateCount) {
            CHECK(r.entrySlotIndices[i] == -1, "%s: picture %u: entry slot %u past the count", st->name, p, i);
            continue;
        }
        CHECK((r.entrySlotIndices[i] >= 0) && ((uint32_t)r.entrySlotIndices[i] < st->slotCount), "%s: picture %u: entry %u slot %d",
              st->name, p, i, r.entrySlotIndices[i]);
        CHECK(r.entrySlotIndices[i] != r.setupSlotIndex, "%s: picture %u: entry %u in the setup slot", st->name, p, i);
        if ((r.entrySlotIndices[i] >= 0) && ((uint32_t)r.entrySlotIndices[i] < st->slotCount)) {
            CHECK(vvsDpbMapGetSlotSurface(st->map, (uint32_t)r.entrySlotIndices[i]) == st->state[i],
                  "%s: picture %u: entry %u slot does not hold its surface", st->name, p, i);
            /* A reference keeps the slot it had. */
            CHECK(heldBefore[r.entrySlotIndices[i]] == st->state[i], "%s: picture %u: entry %u moved", st->name, p, i);
        }
    }
    for (s = 0; s < st->slotCount; s++) {
        const uint32_t surface = vvsDpbMapGetSlotSurface(st->map, s);
        int listed = (surface == setup);
        if (surface == VVS_DPB_MAP_NO_SURFACE) {
            continue;
        }
        heldCount++;
        for (t = s + 1; t < st->slotCount; t++) {
            CHECK(vvsDpbMapGetSlotSurface(st->map, t) != surface, "%s: picture %u: surface %u in slots %u and %u", st->name, p,
                  surface, s, t);
        }
        for (i = 0; i < st->stateCount; i++) {
            listed |= (st->state[i] == surface);
        }
        CHECK(listed, "%s: picture %u: slot %u holds unlisted surface %u", st->name, p, s, surface);
    }
    CHECK(heldCount == st->stateCount + 1, "%s: picture %u: %u slots held for %u entries and the setup", st->name, p, heldCount,
          st->stateCount);
    /* The releases: exactly the surfaces held before and not now, in increasing order. */
    {
        uint32_t expected = 0;
        for (s = 0; s < st->slotCount; s++) {
            int stillHeld = 0;
            if (heldBefore[s] == VVS_DPB_MAP_NO_SURFACE) {
                continue;
            }
            for (t = 0; t < st->slotCount; t++) {
                stillHeld |= (vvsDpbMapGetSlotSurface(st->map, t) == heldBefore[s]);
            }
            expected += stillHeld ? 0U : 1U;
        }
        CHECK(r.releasedSurfaceCount == expected, "%s: picture %u: %u released, %u expected", st->name, p, r.releasedSurfaceCount,
              expected);
    }
    for (i = 0; i < r.releasedSurfaceCount; i++) {
        const uint32_t surface = r.releasedSurfaces[i];
        CHECK((i == 0) || (r.releasedSurfaces[i - 1] < surface), "%s: picture %u: releases out of order", st->name, p);
        CHECK((surface < st->surfaceCount) && st->held[surface], "%s: picture %u: released surface %u was not held", st->name, p,
              surface);
        if (surface < st->surfaceCount) {
            st->held[surface] = 0;
        }
    }
    CHECK(setup < st->surfaceCount, "%s: setup %u", st->name, setup);
    if (setup < st->surfaceCount) {
        st->held[setup] = 1;
    }
    /* The client's held set and the map's slots agree: no leak. */
    {
        uint32_t clientHeld = 0;
        for (s = 0; s < st->surfaceCount; s++) {
            clientHeld += st->held[s];
        }
        CHECK(clientHeld == heldCount, "%s: picture %u: the client holds %u surfaces, the map %u", st->name, p, clientHeld,
              heldCount);
    }
    if (heldCount > st->maxHeld) {
        st->maxHeld = heldCount;
    }
    return r.setupSlotIndex;
}

/* An empty state releases every surface but the last setup's. */
static void StreamEnd(EncodeStream* st) {
    uint32_t s, clientHeld = 0;
    st->stateCount = 0;
    StreamPicture(st, StreamAcquire(st));
    for (s = 0; s < st->surfaceCount; s++) {
        clientHeld += st->held[s];
    }
    CHECK(clientHeld == 1, "%s: %u surfaces held at the end", st->name, clientHeld);
    vvsDpbMapDestroy(st->map, NULL);
}

static void StateRemove(EncodeStream* st, uint32_t index) {
    uint32_t i;
    for (i = index + 1; i < st->stateCount; i++) {
        st->state[i - 1] = st->state[i];
        st->stateFlags[i - 1] = st->stateFlags[i];
    }
    st->stateCount--;
}

static void StateAdd(EncodeStream* st, uint32_t surface, uint32_t flags) {
    st->state[st->stateCount] = surface;
    st->stateFlags[st->stateCount] = flags;
    st->stateCount++;
}

/* H.264, max_num_ref_frames numRef: the sliding window; every fourth picture is not a reference, an
 * IDR every 97 pictures. With longTerm, long-term marking as MMCO does it: a short-term reference
 * becomes long-term (MMCO 3), a long-term one is unmarked (MMCO 2), and now and then everything is
 * unmarked but the current picture (MMCO 5), with at most numRef / 2 long-term references. */
static void SequenceH264(uint32_t numRef, int longTerm, uint32_t pictures, uint32_t seed) {
    EncodeStream st;
    char name[64];
    uint32_t p;
    g_seed = seed;
    snprintf(name, sizeof(name), "h264 refs %u%s", numRef, longTerm ? " long-term" : "");
    StreamBegin(&st, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, numRef + 1, name);
    for (p = 0; p < pictures; p++) {
        const uint32_t setup = StreamAcquire(&st);
        const int idr = (p % 97) == 0;
        const int reference = idr || ((p % 4) != 3);
        uint32_t i, longCount = 0;
        if (idr) {
            st.stateCount = 0;
        }
        StreamPicture(&st, setup);
        if (!reference) {
            continue;
        }
        if (longTerm && !idr) {
            const uint32_t op = RandBelow(10);
            for (i = 0; i < st.stateCount; i++) {
                longCount += (st.stateFlags[i] & VVS_DPB_MAP_ENTRY_LONG_TERM_BIT) ? 1U : 0U;
            }
            if ((op == 0) && (st.stateCount > longCount) && (longCount < numRef / 2)) {
                /* MMCO 3: a short-term picture becomes long-term. */
                for (i = 0; i < st.stateCount; i++) {
                    if (!(st.stateFlags[i] & VVS_DPB_MAP_ENTRY_LONG_TERM_BIT)) {
                        st.stateFlags[i] |= VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
                        break;
                    }
                }
            } else if ((op == 1) && (longCount > 0)) {
                /* MMCO 2: a long-term picture is unmarked. */
                for (i = 0; i < st.stateCount; i++) {
                    if (st.stateFlags[i] & VVS_DPB_MAP_ENTRY_LONG_TERM_BIT) {
                        StateRemove(&st, i);
                        break;
                    }
                }
            } else if ((op == 2) && (RandBelow(20) == 0)) {
                /* MMCO 5: every reference is unmarked. */
                st.stateCount = 0;
            }
        }
        /* The sliding window: the oldest short-term reference leaves when the DPB is full. */
        if (st.stateCount == numRef) {
            for (i = 0; i < st.stateCount; i++) {
                if (!(st.stateFlags[i] & VVS_DPB_MAP_ENTRY_LONG_TERM_BIT)) {
                    StateRemove(&st, i);
                    break;
                }
            }
        }
        CHECK(st.stateCount < numRef, "%s: picture %u: no room in the window", name, p);
        StateAdd(&st, setup, 0);
    }
    CHECK(st.maxHeld == numRef + 1, "%s: the window filled %u of %u slots", name, st.maxHeld, numRef + 1);
    StreamEnd(&st);
}

/* H.265 hierarchical B: GOP size gop (8 or 16), the anchors (POC multiples of gop) coded first in each
 * GOP, then the midpoints level by level; the highest level is not a reference. Each picture references
 * the nearest coded reference before and after it in output order. The RPS of a picture holds the
 * coded references that it or a later picture references, the minimum a decoder needs. */
#define H265_MAX_PICTURES 10017U
static void SequenceH265(uint32_t gop, uint32_t gops) {
    static uint32_t order[H265_MAX_PICTURES];   /* POC by coding order */
    static uint32_t level[H265_MAX_PICTURES];   /* level by POC */
    static uint32_t codedAt[H265_MAX_PICTURES]; /* coding order by POC */
    static uint32_t lastUse[H265_MAX_PICTURES]; /* by coding order: the last picture that references it */
    static uint32_t surfaceOf[H265_MAX_PICTURES];
    EncodeStream st;
    char name[64];
    const uint32_t total = gop * gops + 1;
    uint32_t count = 0, g, step, k, j, maxRps = 0, depth = 0;
    snprintf(name, sizeof(name), "h265 hierarchical-B GOP %u", gop);
    CHECK(total <= H265_MAX_PICTURES, "%s: %u pictures", name, total);
    for (step = gop; step > 1; step /= 2) {
        depth++;
    }
    /* Coding order and levels. */
    order[count++] = 0;
    level[0] = 0;
    for (g = 0; g < gops; g++) {
        const uint32_t base = g * gop;
        uint32_t l = 1;
        order[count++] = base + gop;
        level[base + gop] = 0;
        for (step = gop / 2; step >= 1; step /= 2, l++) {
            uint32_t poc;
            for (poc = base + step; poc < base + gop; poc += 2 * step) {
                order[count++] = poc;
                level[poc] = l;
            }
        }
    }
    CHECK(count == total, "%s: %u pictures", name, count);
    for (k = 0; k < total; k++) {
        codedAt[order[k]] = k;
        lastUse[k] = 0;
    }
    /* References: the nearest coded reference picture before and after, in output order. A reference
     * lies within the picture's GOP or on its anchors, so the search goes back two GOPs. */
    for (k = 0; k < total; k++) {
        const uint32_t poc = order[k];
        int32_t before = -1, after = -1;
        for (j = (k > 2 * gop) ? k - 2 * gop : 0; j < k; j++) {
            const uint32_t q = order[j];
            if (level[q] == depth) {
                continue; /* not a reference */
            }
            if ((q < poc) && ((before < 0) || (q > (uint32_t)before))) {
                before = (int32_t)q;
            }
            if ((q > poc) && ((after < 0) || (q < (uint32_t)after))) {
                after = (int32_t)q;
            }
        }
        if (before >= 0) {
            lastUse[codedAt[before]] = k;
        }
        if (after >= 0) {
            lastUse[codedAt[after]] = k;
        }
    }
    /* The largest RPS sizes the DPB: sps_max_dec_pic_buffering = RPS + the current picture. */
    for (k = 0; k < total; k++) {
        uint32_t size = 0;
        for (j = 0; j < k; j++) {
            size += (lastUse[j] >= k) ? 1U : 0U;
        }
        if (size > maxRps) {
            maxRps = size;
        }
    }
    StreamBegin(&st, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, maxRps + 1, name);
    for (k = 0; k < total; k++) {
        const uint32_t setup = StreamAcquire(&st);
        st.stateCount = 0;
        for (j = 0; j < k; j++) {
            if (lastUse[j] >= k) {
                StateAdd(&st, surfaceOf[j], 0);
            }
        }
        surfaceOf[k] = setup;
        StreamPicture(&st, setup);
    }
    CHECK(st.maxHeld == maxRps + 1, "%s: %u of %u slots used", name, st.maxHeld, maxRps + 1);
    StreamEnd(&st);
}

/* AV1: 8 reference buffers, 7 reference names. A key frame refreshes every buffer; other frames refresh
 * a random set (often one buffer, sometimes none: a frame that is not a reference, sometimes several).
 * The reference state is the distinct surfaces the buffers hold, each once. */
static void SequenceAV1(uint32_t pictures, uint32_t seed) {
    EncodeStream st;
    uint32_t buffers[8];
    uint32_t p, b, i;
    g_seed = seed;
    memset(buffers, 0, sizeof(buffers));
    StreamBegin(&st, VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR, 9, "av1");
    for (p = 0; p < pictures; p++) {
        const uint32_t setup = StreamAcquire(&st);
        const int key = (p % 211) == 0;
        uint32_t refresh;
        if (key) {
            refresh = 0xFF;
        } else {
            const uint32_t pattern = RandBelow(8);
            refresh = (pattern < 2)   ? 0U                   /* not a reference */
                      : (pattern < 6) ? (1U << RandBelow(8)) /* one buffer */
                      : (pattern < 7) ? (1U << (p % 8))      /* a round robin */
                                      : (Rand() & 0xFFU);    /* several */
        }
        st.stateCount = 0;
        if (!key) {
            for (b = 0; b < 8; b++) {
                int seen = 0;
                for (i = 0; i < st.stateCount; i++) {
                    seen |= (st.state[i] == buffers[b]);
                }
                if (!seen) {
                    StateAdd(&st, buffers[b], 0);
                }
            }
        }
        StreamPicture(&st, setup);
        for (b = 0; b < 8; b++) {
            if (refresh & (1U << b)) {
                buffers[b] = setup;
            }
        }
    }
    CHECK(st.maxHeld == 9, "av1: %u of 9 slots used", st.maxHeld);
    StreamEnd(&st);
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

    CaseEncodeCreate();
    CaseEncodeDecodeRefusal();
    for (c = 0; c < 3; c++) {
        CaseEncodeLowestFree(c);
        CaseEncodeNonReference(c);
        CaseEncodeLongTerm(c);
        CaseEncodeErrors(c);
        CaseEncodeExhaustion(c);
        CaseEncodeConfigure(c);
    }
    for (c = 1; c <= 16; c++) {
        SequenceH264(c, 0, 10000, 1000 + c);
        SequenceH264(c, 1, 10000, 2000 + c);
    }
    SequenceH265(8, 10000 / 8 + 1);
    SequenceH265(16, 10000 / 16 + 1);
    for (seed = 1; seed <= 4; seed++) {
        SequenceAV1(10000, seed);
    }
    if (g_failures != 0) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    printf("vvs_dpb_map: 800 random streams of 300 pictures and 10 cases passed\n");
    printf("vvs_dpb_map encode: 20 cases, 32 H.264 sequences, 2 H.265 sequences and 4 AV1 sequences passed\n");
    return 0;
}
