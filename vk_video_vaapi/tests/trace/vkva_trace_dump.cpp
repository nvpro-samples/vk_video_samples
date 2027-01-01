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
 * vkva-trace-dump <capture>: one line per record of a VA capture (VkVaTrace.h), with each picture's
 * buffers by type and size. Ids are printed as captured.
 */

#if VA_API_SUPPORT

#include <va/va.h>

#include <cstdio>
#include <string>

#include "VkVaTrace.h"
#include "VkVaVideoFormat.h"

using namespace vk::video::vaapi;

namespace {

const char* ProfileName(int32_t profile) {
    switch (profile) {
        case VAProfileH264ConstrainedBaseline:
            return "H264ConstrainedBaseline";
        case VAProfileH264Main:
            return "H264Main";
        case VAProfileH264High:
            return "H264High";
        case VkVaProfileH264High10:
            return "H264High10";
        case VkVaProfileH264High422:
            return "H264High422";
        case VkVaProfileH264High444Predictive:
            return "H264High444Predictive";
        case VAProfileHEVCMain:
            return "HEVCMain";
        case VAProfileHEVCMain10:
            return "HEVCMain10";
        case VAProfileHEVCMain12:
            return "HEVCMain12";
        case VAProfileHEVCMain422_10:
            return "HEVCMain422_10";
        case VAProfileHEVCMain422_12:
            return "HEVCMain422_12";
        case VAProfileHEVCMain444:
            return "HEVCMain444";
        case VAProfileHEVCMain444_10:
            return "HEVCMain444_10";
        case VAProfileHEVCMain444_12:
            return "HEVCMain444_12";
        case VAProfileVP9Profile0:
            return "VP9Profile0";
        case VAProfileVP9Profile2:
            return "VP9Profile2";
        case VAProfileAV1Profile0:
            return "AV1Profile0";
        default:
            return "profile?";
    }
}

const char* BufferTypeName(uint32_t type) {
    switch (type) {
        case VAPictureParameterBufferType:
            return "picture";
        case VAIQMatrixBufferType:
            return "iq-matrix";
        case VASliceParameterBufferType:
            return "slice-params";
        case VASliceDataBufferType:
            return "slice-data";
        case VAProbabilityBufferType:
            return "probability";
        case VAHuffmanTableBufferType:
            return "huffman";
        case VAEncSequenceParameterBufferType:
            return "enc-sequence";
        case VAEncPictureParameterBufferType:
            return "enc-picture";
        case VAEncSliceParameterBufferType:
            return "enc-slice";
        case VAEncPackedHeaderParameterBufferType:
            return "packed-params";
        case VAEncPackedHeaderDataBufferType:
            return "packed-data";
        case VAEncMiscParameterBufferType:
            return "misc";
        case VAEncQPBufferType:
            return "qp";
        default:
            return nullptr;
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <capture.vkvatrace>\n", argv[0]);
        return 2;
    }
    VkVaTraceReader reader;
    std::string error;
    if (!reader.Open(argv[1], &error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    VkVaTraceRecord r;
    while (reader.Next(&r, &error)) {
        switch (r.kind) {
            case VkVaTraceKind::Comment:
                printf("comment %s\n", r.text.c_str());
                break;
            case VkVaTraceKind::Config:
                printf("config 0x%08x %s(%d) entrypoint=%d rt=0x%x attributes=%zu\n", r.id, ProfileName(r.profile), r.profile,
                       r.entrypoint, r.rtFormat, r.attributes.size());
                break;
            case VkVaTraceKind::Surfaces:
                printf("surfaces rt=0x%x fourcc=%.4s %ux%u count=%zu first=0x%08x\n", r.rtFormat,
                       reinterpret_cast<const char*>(&r.fourcc), r.width, r.height, r.ids.size(), r.ids.empty() ? 0u : r.ids[0]);
                break;
            case VkVaTraceKind::Context:
                printf("context 0x%08x config=0x%08x %s %ux%u flags=0x%x render-targets=%zu\n", r.id, r.configId,
                       ProfileName(r.profile), r.width, r.height, r.flags, r.ids.size());
                break;
            case VkVaTraceKind::Picture: {
                printf("picture %u context=0x%08x target=0x%08x", r.pictureIndex, r.id, r.target);
                for (const VkVaTraceBuffer& b : r.buffers) {
                    const char* name = BufferTypeName(b.type);
                    if (name) {
                        printf(" %s:%ux%u", name, b.elementSize, b.numElements);
                    } else {
                        printf(" type%u:%ux%u", b.type, b.elementSize, b.numElements);
                    }
                }
                printf("\n");
                break;
            }
            case VkVaTraceKind::DestroySurfaces:
                printf("destroy-surfaces count=%zu\n", r.ids.size());
                break;
            case VkVaTraceKind::DestroyContext:
                printf("destroy-context 0x%08x\n", r.id);
                break;
            case VkVaTraceKind::CodedBuffer:
                printf("coded-buffer 0x%08x context=0x%08x size=%u\n", r.id, r.contextId, r.size);
                break;
            case VkVaTraceKind::Upload:
                printf("upload surface=0x%08x fourcc=%.4s %ux%u hash=%016llx\n", r.target, reinterpret_cast<const char*>(&r.fourcc),
                       r.width, r.height, static_cast<unsigned long long>(r.hash));
                break;
        }
    }
    if (!error.empty()) {
        fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
        return 1;
    }
    return 0;
}

#endif  // VA_API_SUPPORT
