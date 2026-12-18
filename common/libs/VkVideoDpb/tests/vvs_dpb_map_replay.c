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
 * vvs_dpb_map_replay.c: runs the DPB slot mapper over a recorded H.264 or H.265 reference state.
 *
 *   vkvideo-dpb-map-replay --codec h264|h265 [--slots N] -i <refs> [-o <trace>]
 *
 * The input is a reference-state recording, one block per picture:
 *
 *   pic index=<n> context=<c> target=S<k>
 *     h264 frame_num=<f> poc=[<top>,<bottom>] flags=<field|bottom|second|ref|...>
 *     h265 poc=<p> before=[<poc>,...] after=[...] lt=[...]
 *     setup ...
 *     ref surface=S<k>|- frame_num=<f> poc=[<top>,<bottom>] flags=<lt|top|bottom|nonexisting|->
 *     ref surface=S<k>|- poc=<p> flags=<lt|nonexisting|->
 *
 * H.265 lists name their pictures by order count. A new context starts a new mapper. The output has
 * per picture its setup slot and, for H.264, complementary_field_pair, then each reference's entry,
 * slot and the surface whose picture the slot binds, and the H.265 lists as slots:
 *
 *   pic index=<n> target=S<k> setup=<slot> pair=<0|1>
 *     ref entry=<e> surface=S<k>|- slot=<slot> res=S<k> gap=<0|1>
 *     lists before=[...] after=[...] lt=[...]
 */
#include "vkvideo_dpb/vvs_dpb_map.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_LIST 8

typedef struct Picture {
    int valid;
    unsigned index;
    unsigned context;
    uint32_t target;
    uint32_t flags; /* VvsDpbMapPictureFlags */
    uint32_t frameNum;
    unsigned entryCount;
    VvsDpbMapEntry entries[VVS_DPB_MAP_MAX_ENTRIES];
    int listCount[3];
    int32_t listPoc[3][MAX_LIST];
} Picture;

static uint32_t ParseSurface(const char* text) {
    if ((text[0] == 'S') && (text[1] >= '0') && (text[1] <= '9')) {
        return (uint32_t)strtoul(text + 1, NULL, 10);
    }
    return VVS_DPB_MAP_NO_SURFACE;
}

static const char* Field(const char* line, const char* name) {
    const char* p = strstr(line, name);
    return (p != NULL) ? p + strlen(name) : NULL;
}

static int HasFlag(const char* flags, const char* flag) {
    size_t n = strlen(flag);
    const char* p = flags;
    while ((p = strstr(p, flag)) != NULL) {
        if (((p == flags) || (p[-1] == '|')) && ((p[n] == '|') || (p[n] == '\0') || (p[n] == ' ') || (p[n] == '\n'))) {
            return 1;
        }
        p += n;
    }
    return 0;
}

static int ParseList(const char* text, int32_t* out) {
    int count = 0;
    if ((text == NULL) || (*text != '[')) {
        return 0;
    }
    text++;
    while ((*text != ']') && (*text != '\0') && (count < MAX_LIST)) {
        char* end;
        out[count++] = (int32_t)strtol(text, &end, 10);
        text = (*end == ',') ? end + 1 : end;
    }
    return count;
}

static void PrintSurface(FILE* out, uint32_t surface) {
    if (surface == VVS_DPB_MAP_NO_SURFACE) {
        fprintf(out, "-");
    } else {
        fprintf(out, "S%u", surface);
    }
}

static int Decode(FILE* out, VvsDpbMap* pMap, unsigned* pContext, VkVideoCodecOperationFlagBitsKHR op, uint32_t slots,
                  const Picture* pic) {
    VvsDpbMapDecodeInfo info;
    VvsDpbMapDecodeResult r;
    unsigned i, l;
    VkResult result;
    if ((*pMap == NULL) || (*pContext != pic->context)) {
        VvsDpbMapCreateInfo createInfo;
        if (*pMap != NULL) {
            vvsDpbMapDestroy(*pMap, NULL);
        }
        createInfo.codecOperation = op;
        createInfo.maxSlots = VVS_DPB_MAX_SLOTS;
        if ((vvsDpbMapCreate(&createInfo, NULL, pMap) != VK_SUCCESS) ||
            (vvsDpbMapConfigure(*pMap, slots, VK_FALSE, NULL) != VK_SUCCESS)) {
            fprintf(stderr, "cannot create a mapper with %u slots\n", slots);
            return 1;
        }
        *pContext = pic->context;
    }
    memset(&info, 0, sizeof(info));
    info.targetSurface = pic->target;
    info.flags = pic->flags;
    info.frameNum = pic->frameNum;
    info.entryCount = pic->entryCount;
    info.pEntries = pic->entries;
    memset(info.h265StCurrBefore, VVS_DPB_MAP_NO_ENTRY, sizeof(info.h265StCurrBefore));
    memset(info.h265StCurrAfter, VVS_DPB_MAP_NO_ENTRY, sizeof(info.h265StCurrAfter));
    memset(info.h265LtCurr, VVS_DPB_MAP_NO_ENTRY, sizeof(info.h265LtCurr));
    memset(info.referenceNameEntries, -1, sizeof(info.referenceNameEntries));
    for (l = 0; l < 3; l++) {
        uint8_t* list = (l == 0) ? info.h265StCurrBefore : (l == 1) ? info.h265StCurrAfter : info.h265LtCurr;
        for (i = 0; (int)i < pic->listCount[l]; i++) {
            unsigned e;
            for (e = 0; e < pic->entryCount; e++) {
                if (pic->entries[e].picOrderCnt[0] == pic->listPoc[l][i]) {
                    list[i] = (uint8_t)e;
                    break;
                }
            }
        }
    }
    result = vvsDpbMapDecodePicture(*pMap, &info, &r);
    if (result != VK_SUCCESS) {
        fprintf(out, "pic index=%u target=", pic->index);
        PrintSurface(out, pic->target);
        fprintf(out, " refused=%d\n", (int)result);
        return 0;
    }
    fprintf(out, "pic index=%u target=", pic->index);
    PrintSurface(out, pic->target);
    fprintf(out, " setup=%d pair=%u\n", r.setupSlotIndex, r.complementaryFieldPair ? 1U : 0U);
    for (i = 0; i < r.referenceCount; i++) {
        const VvsDpbMapReference* ref = &r.references[i];
        const int gap = (op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) && ref->stdReferenceInfo.h264.flags.is_non_existing;
        fprintf(out, "  ref entry=%u surface=", ref->entryIndex);
        PrintSurface(out, pic->entries[ref->entryIndex].surface);
        fprintf(out, " slot=%d res=", ref->slotIndex);
        PrintSurface(out, ref->resourceSurface);
        if (op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
            fprintf(out, " frame_num=%u", (unsigned)ref->stdReferenceInfo.h264.FrameNum);
        }
        fprintf(out, " gap=%d\n", gap);
    }
    if (op == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        const uint8_t* lists[3] = {r.h265StCurrBefore, r.h265StCurrAfter, r.h265LtCurr};
        const char* names[3] = {"before", "after", "lt"};
        fprintf(out, "  lists");
        for (l = 0; l < 3; l++) {
            fprintf(out, " %s=[", names[l]);
            for (i = 0; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
                fprintf(out, "%s%u", (i > 0) ? "," : "", lists[l][i]);
            }
            fprintf(out, "]");
        }
        fprintf(out, "\n");
    }
    return 0;
}

int main(int argc, char** argv) {
    const char* input = NULL;
    const char* output = NULL;
    VkVideoCodecOperationFlagBitsKHR op = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    uint32_t slots = 0;
    FILE* in;
    FILE* out = stdout;
    char line[1024];
    Picture pic;
    VvsDpbMap map = NULL;
    unsigned context = 0;
    int i, failed = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--codec") && (i + 1 < argc)) {
            i++;
            op = !strcmp(argv[i], "h264")   ? VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR
                 : !strcmp(argv[i], "h265") ? VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR
                                            : VK_VIDEO_CODEC_OPERATION_NONE_KHR;
        } else if (!strcmp(argv[i], "--slots") && (i + 1 < argc)) {
            slots = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "-i") && (i + 1 < argc)) {
            input = argv[++i];
        } else if (!strcmp(argv[i], "-o") && (i + 1 < argc)) {
            output = argv[++i];
        } else {
            input = NULL;
            break;
        }
    }
    if ((input == NULL) || (op == VK_VIDEO_CODEC_OPERATION_NONE_KHR)) {
        fprintf(stderr, "usage: %s --codec h264|h265 [--slots N] -i <refs> [-o <trace>]\n", argv[0]);
        return 2;
    }
    if (slots == 0) {
        slots = (op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) ? 17 : 16;
    }
    in = fopen(input, "r");
    if ((in == NULL) || ((output != NULL) && ((out = fopen(output, "w")) == NULL))) {
        fprintf(stderr, "cannot open %s\n", (in == NULL) ? input : output);
        return 2;
    }
    memset(&pic, 0, sizeof(pic));
    while (fgets(line, sizeof(line), in) != NULL) {
        const char* v;
        if (!strncmp(line, "pic ", 4)) {
            if (pic.valid) {
                failed |= Decode(out, &map, &context, op, slots, &pic);
            }
            memset(&pic, 0, sizeof(pic));
            pic.valid = 1;
            pic.index = (unsigned)strtoul(Field(line, "index=") ? Field(line, "index=") : "0", NULL, 10);
            pic.context = (unsigned)strtoul(Field(line, "context=") ? Field(line, "context=") : "0", NULL, 10);
            pic.target = ParseSurface(Field(line, "target=") ? Field(line, "target=") : "-");
        } else if (!strncmp(line, "  h264 ", 7)) {
            const char* flags = Field(line, "flags=");
            pic.frameNum = (uint32_t)strtoul(Field(line, "frame_num=") ? Field(line, "frame_num=") : "0", NULL, 10);
            if ((flags != NULL) && HasFlag(flags, "field")) {
                pic.flags |= VVS_DPB_MAP_PICTURE_FIELD_BIT;
                if (HasFlag(flags, "bottom")) {
                    pic.flags |= VVS_DPB_MAP_PICTURE_BOTTOM_FIELD_BIT;
                }
            }
        } else if (!strncmp(line, "  h265 ", 7)) {
            pic.listCount[0] = ParseList(Field(line, "before="), pic.listPoc[0]);
            pic.listCount[1] = ParseList(Field(line, "after="), pic.listPoc[1]);
            pic.listCount[2] = ParseList(Field(line, "lt="), pic.listPoc[2]);
        } else if (!strncmp(line, "  ref ", 6) && (pic.entryCount < VVS_DPB_MAP_MAX_ENTRIES)) {
            VvsDpbMapEntry* e = &pic.entries[pic.entryCount++];
            const char* flags = Field(line, "flags=");
            memset(e, 0, sizeof(*e));
            e->surface = ParseSurface(Field(line, "surface=") ? Field(line, "surface=") : "-");
            if ((v = Field(line, "frame_num=")) != NULL) {
                e->frameIdx = (uint32_t)strtoul(v, NULL, 10);
            }
            if ((v = Field(line, "poc=")) != NULL) {
                if (*v == '[') {
                    int32_t poc[MAX_LIST];
                    int n = ParseList(v, poc);
                    e->picOrderCnt[0] = (n > 0) ? poc[0] : 0;
                    e->picOrderCnt[1] = (n > 1) ? poc[1] : e->picOrderCnt[0];
                } else {
                    e->picOrderCnt[0] = (int32_t)strtol(v, NULL, 10);
                }
            }
            if (flags != NULL) {
                if (HasFlag(flags, "lt")) {
                    e->flags |= VVS_DPB_MAP_ENTRY_LONG_TERM_BIT;
                }
                if (HasFlag(flags, "nonexisting")) {
                    e->flags |= VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT;
                }
                if (HasFlag(flags, "top")) {
                    e->flags |= VVS_DPB_MAP_ENTRY_TOP_FIELD_BIT;
                }
                if (HasFlag(flags, "bottom")) {
                    e->flags |= VVS_DPB_MAP_ENTRY_BOTTOM_FIELD_BIT;
                }
            }
        }
    }
    if (pic.valid) {
        failed |= Decode(out, &map, &context, op, slots, &pic);
    }
    if (map != NULL) {
        vvsDpbMapDestroy(map, NULL);
    }
    fclose(in);
    if (out != stdout) {
        fclose(out);
    }
    return failed;
}
