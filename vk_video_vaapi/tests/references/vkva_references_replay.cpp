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
 * vkva-references-replay <capture>: replays a VA capture through the reference-state builders and
 * the slot mapper (vvs_dpb_map.h), the decode context's path short of Vulkan, and writes every
 * picture's slots and Std reference information, device-free.
 *
 * The lines use the syntax of vk-video-adapter-trace, so the two traces of one stream compare field
 * by field. Surfaces are named S0, S1, ... in the order they first appear as a picture's target, so
 * two captures of one stream print alike whatever ids the driver issued:
 *
 *   pic index=<n> context=<c> target=S<k>
 *     h264 frame_num=<n> poc=[<top>,<bottom>] flags=field|bottom|second|ref
 *     setup slot=<s> frame_num=<n> poc=[<top>,<bottom>] flags=top|bottom|lt
 *     ref slot=<s> res=S<k> frame_num=<n> poc=[<top>,<bottom>] flags=top|bottom|lt|nonexisting
 *
 *     h265 poc=<p> before=[<slots>] after=[<slots>] lt=[<slots>]
 *     setup slot=<s> poc=<p> flags=-
 *     ref slot=<s> res=S<k> poc=<p> flags=lt|unused
 *
 *     av1 frame_type=<t> order_hint=<h> names=[<slots>]
 *     setup slot=<s> res=S<k> width=<w> height=<h> frame_type=<t> order_hint=<h> sign_bias=<mask>
 *           saved=[<hints>] flags=cdf|seg
 *     ref slot=<s> res=S<k> width=<w> height=<h> frame_type=... (as setup)
 *
 *     vp9 frame_type=<t> flags=intra_only names=[<slots>]
 *     setup slot=<s> res=S<k> width=<w> height=<h>
 *     ref slot=<s> res=S<k> width=<w> height=<h>
 *
 *     note <what the builder derived>
 *
 * A picture the builder or the mapper refuses prints "error" with the status and sets the exit
 * status to 1.
 *
 * A context of a codec continues the decode of the last context of that codec the application
 * destroyed, as the driver keeps one stream's session, slots and records across the contexts an
 * application recreates: FFmpeg recreates its context at every VP9 size change, and the first
 * picture of the new context references the old context's pictures. The replay prints
 *
 *   context index=<n> continues=<m>
 */

#if VA_API_SUPPORT

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkVaReferences.h"
#include "VkVaTrace.h"
#include "VkVaVideoFormat.h"

using namespace vk::video::vaapi;

namespace {

enum class Codec { Other, H264, H265, AV1, VP9 };

Codec CodecOf(int32_t profile) {
    switch (profile) {
        case VAProfileH264ConstrainedBaseline:
        case VAProfileH264Main:
        case VAProfileH264High:
        case VkVaProfileH264High10:
        case VkVaProfileH264High422:
        case VAProfileH264MultiviewHigh:
        case VAProfileH264StereoHigh:
            return Codec::H264;
        case VAProfileHEVCMain:
        case VAProfileHEVCMain10:
        case VAProfileHEVCMain12:
        case VAProfileHEVCMain422_10:
        case VAProfileHEVCMain422_12:
        case VAProfileHEVCMain444:
        case VAProfileHEVCMain444_10:
        case VAProfileHEVCMain444_12:
            return Codec::H265;
        case VAProfileAV1Profile0:
        case VAProfileAV1Profile1:
            return Codec::AV1;
        case VAProfileVP9Profile0:
        case VAProfileVP9Profile1:
        case VAProfileVP9Profile2:
        case VAProfileVP9Profile3:
            return Codec::VP9;
        default:
            return Codec::Other;
    }
}

struct Context {
    Codec codec = Codec::Other;
    uint32_t number = 0;
    VkVaH264References h264;
    VkVaH265References h265;
    VkVaAV1References av1;
    VkVaVP9References vp9;
    VvsDpbMap map = nullptr;

    ~Context() {
        if (map) {
            vvsDpbMapDestroy(map, nullptr);
        }
    }
};

class Names {
   public:
    std::string Target(uint32_t surface) {
        auto it = m_names.find(surface);
        if (it == m_names.end()) {
            it = m_names.emplace(surface, "S" + std::to_string(m_names.size())).first;
        }
        return it->second;
    }
    std::string Resource(uint32_t surface) const {
        if (surface == VVS_DPB_MAP_NO_SURFACE) {
            return "-";
        }
        auto it = m_names.find(surface);
        return (it == m_names.end()) ? "?" : it->second;
    }

   private:
    std::map<uint32_t, std::string> m_names;
};

std::string Flags(std::initializer_list<std::pair<const char*, bool>> flags) {
    std::string text;
    for (const auto& [name, set] : flags) {
        if (set) {
            text += text.empty() ? "" : "|";
            text += name;
        }
    }
    return text.empty() ? "-" : text;
}

std::string Slots(const uint8_t* slots, size_t count) {
    std::string text = "[";
    for (size_t i = 0; i < count; i++) {
        text += (i ? "," : "") + std::to_string(slots[i]);
    }
    return text + "]";
}

// The buffers of one type, as the structure type, element by element.
template <typename T>
std::vector<T> Elements(const VkVaTraceRecord& picture, uint32_t type) {
    std::vector<T> elements;
    for (const VkVaTraceBuffer& buffer : picture.buffers) {
        if ((buffer.type != type) || (buffer.elementSize < sizeof(T))) {
            continue;
        }
        for (uint32_t i = 0; i < buffer.numElements; i++) {
            T element;
            memcpy(&element, buffer.bytes.data() + static_cast<size_t>(i) * buffer.elementSize, sizeof(T));
            elements.push_back(element);
        }
    }
    return elements;
}

// The H.264 or H.265 slices of a picture: the k-th slice parameter buffer goes with the k-th slice
// data buffer, as applications render them in pairs; every element of a parameter buffer points
// into its data buffer.
template <typename Parameters, typename Slice>
struct Slices {
    std::vector<Parameters> parameters;
    std::vector<Slice> slices;
};

template <typename Parameters, typename Slice>
void CollectSlices(const VkVaTraceRecord& picture, Slices<Parameters, Slice>* out) {
    std::vector<const VkVaTraceBuffer*> parameterBuffers, dataBuffers;
    for (const VkVaTraceBuffer& buffer : picture.buffers) {
        if ((buffer.type == VASliceParameterBufferType) && (buffer.elementSize >= sizeof(Parameters))) {
            parameterBuffers.push_back(&buffer);
        } else if (buffer.type == VASliceDataBufferType) {
            dataBuffers.push_back(&buffer);
        }
    }
    std::vector<const VkVaTraceBuffer*> dataOf;
    for (size_t k = 0; k < parameterBuffers.size(); k++) {
        const VkVaTraceBuffer& buffer = *parameterBuffers[k];
        for (uint32_t i = 0; i < buffer.numElements; i++) {
            Parameters element;
            memcpy(&element, buffer.bytes.data() + static_cast<size_t>(i) * buffer.elementSize, sizeof(element));
            out->parameters.push_back(element);
            dataOf.push_back((k < dataBuffers.size()) ? dataBuffers[k] : nullptr);
        }
    }
    for (size_t i = 0; i < out->parameters.size(); i++) {
        Slice slice;
        slice.parameters = &out->parameters[i];
        if (dataOf[i] != nullptr) {
            slice.data = dataOf[i]->bytes.data();
            slice.dataSize = dataOf[i]->bytes.size();
        }
        out->slices.push_back(slice);
    }
}

void PrintH264(const VAPictureParameterBufferH264& p, const VkVaReferenceState& state, const VvsDpbMapDecodeResult& result,
               const Names& names) {
    printf("  h264 frame_num=%u poc=[%d,%d] flags=%s\n", p.frame_num, p.CurrPic.TopFieldOrderCnt, p.CurrPic.BottomFieldOrderCnt,
           Flags({{"field", p.pic_fields.bits.field_pic_flag},
                  {"bottom", p.CurrPic.flags & VA_PICTURE_H264_BOTTOM_FIELD},
                  {"second", result.complementaryFieldPair},
                  {"ref", p.pic_fields.bits.reference_pic_flag}})
               .c_str());
    const StdVideoDecodeH264ReferenceInfo& s = state.setup.h264;
    printf(
        "  setup slot=%d frame_num=%u poc=[%d,%d] flags=%s\n", result.setupSlotIndex, s.FrameNum, s.PicOrderCnt[0],
        s.PicOrderCnt[1],
        Flags(
            {{"top", s.flags.top_field_flag}, {"bottom", s.flags.bottom_field_flag}, {"lt", s.flags.used_for_long_term_reference}})
            .c_str());
    for (uint32_t i = 0; i < result.referenceCount; i++) {
        const VvsDpbMapReference& ref = result.references[i];
        const StdVideoDecodeH264ReferenceInfo& r = ref.stdReferenceInfo.h264;
        printf("  ref slot=%d res=%s frame_num=%u poc=[%d,%d] flags=%s\n", ref.slotIndex,
               names.Resource(ref.resourceSurface).c_str(), r.FrameNum, r.PicOrderCnt[0], r.PicOrderCnt[1],
               Flags({{"top", r.flags.top_field_flag},
                      {"bottom", r.flags.bottom_field_flag},
                      {"lt", r.flags.used_for_long_term_reference},
                      {"nonexisting", r.flags.is_non_existing}})
                   .c_str());
    }
}

void PrintH265(const VAPictureParameterBufferHEVC& p, const VkVaReferenceState& state, const VvsDpbMapDecodeResult& result,
               const Names& names) {
    const size_t n = STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE;
    printf("  h265 poc=%d before=%s after=%s lt=%s\n", p.CurrPic.pic_order_cnt, Slots(result.h265StCurrBefore, n).c_str(),
           Slots(result.h265StCurrAfter, n).c_str(), Slots(result.h265LtCurr, n).c_str());
    printf("  setup slot=%d poc=%d flags=-\n", result.setupSlotIndex, state.setup.h265.PicOrderCntVal);
    for (uint32_t i = 0; i < result.referenceCount; i++) {
        const VvsDpbMapReference& ref = result.references[i];
        const StdVideoDecodeH265ReferenceInfo& r = ref.stdReferenceInfo.h265;
        printf("  ref slot=%d res=%s poc=%d flags=%s\n", ref.slotIndex, names.Resource(ref.resourceSurface).c_str(),
               r.PicOrderCntVal,
               Flags({{"lt", r.flags.used_for_long_term_reference}, {"unused", r.flags.unused_for_reference}}).c_str());
    }
}

std::string Hints(const uint8_t* hints, size_t count) {
    std::string text = "[";
    for (size_t i = 0; i < count; i++) {
        text += (i ? "," : "") + std::to_string(hints[i]);
    }
    return text + "]";
}

std::string NameSlots(const int32_t* slots, size_t count) {
    std::string text = "[";
    for (size_t i = 0; i < count; i++) {
        text += (i ? "," : "") + std::to_string(slots[i]);
    }
    return text + "]";
}

std::string AV1Info(const VkExtent2D& extent, const StdVideoDecodeAV1ReferenceInfo& r) {
    char text[256];
    snprintf(text, sizeof(text), "width=%u height=%u frame_type=%u order_hint=%u sign_bias=0x%x saved=%s flags=%s", extent.width,
             extent.height, r.frame_type, r.OrderHint, r.RefFrameSignBias,
             Hints(r.SavedOrderHints, STD_VIDEO_AV1_NUM_REF_FRAMES).c_str(),
             Flags({{"cdf", r.flags.disable_frame_end_update_cdf}, {"seg", r.flags.segmentation_enabled}}).c_str());
    return text;
}

void PrintAV1(const VADecPictureParameterBufferAV1& p, uint32_t target, const VkVaReferenceState& state,
              const VvsDpbMapDecodeResult& result, const Names& names) {
    printf("  av1 frame_type=%u order_hint=%u names=%s\n", p.pic_info_fields.bits.frame_type, p.order_hint,
           NameSlots(result.referenceNameSlotIndices, STD_VIDEO_AV1_REFS_PER_FRAME).c_str());
    printf("  setup slot=%d res=%s %s\n", result.setupSlotIndex, names.Resource(target).c_str(),
           AV1Info(state.codedExtent, state.setup.av1).c_str());
    for (uint32_t i = 0; i < result.referenceCount; i++) {
        const VvsDpbMapReference& ref = result.references[i];
        printf("  ref slot=%d res=%s %s\n", ref.slotIndex, names.Resource(ref.resourceSurface).c_str(),
               AV1Info(ref.codedExtent, ref.stdReferenceInfo.av1).c_str());
    }
}

void PrintVP9(const VADecPictureParameterBufferVP9& p, uint32_t target, const VkVaReferenceState& state,
              const VvsDpbMapDecodeResult& result, const Names& names) {
    printf("  vp9 frame_type=%u flags=%s names=%s\n", p.pic_fields.bits.frame_type,
           Flags({{"intra_only", p.pic_fields.bits.intra_only}}).c_str(),
           NameSlots(result.referenceNameSlotIndices, STD_VIDEO_VP9_REFS_PER_FRAME).c_str());
    printf("  setup slot=%d res=%s width=%u height=%u\n", result.setupSlotIndex, names.Resource(target).c_str(),
           state.codedExtent.width, state.codedExtent.height);
    for (uint32_t i = 0; i < result.referenceCount; i++) {
        const VvsDpbMapReference& ref = result.references[i];
        printf("  ref slot=%d res=%s width=%u height=%u\n", ref.slotIndex, names.Resource(ref.resourceSurface).c_str(),
               ref.codedExtent.width, ref.codedExtent.height);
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
    std::map<uint32_t, std::unique_ptr<Context>> contexts;
    std::map<Codec, std::unique_ptr<Context>> destroyed;
    uint32_t contextCount = 0;
    Names names;
    int failures = 0;
    VkVaTraceRecord r;
    while (reader.Next(&r, &error)) {
        if (r.kind == VkVaTraceKind::Context) {
            const Codec codec = CodecOf(r.profile);
            auto previous = destroyed.find(codec);
            if ((codec != Codec::Other) && (previous != destroyed.end())) {
                printf("context index=%u continues=%u\n", contextCount, previous->second->number);
                previous->second->number = contextCount++;
                contexts[r.id] = std::move(previous->second);
                destroyed.erase(previous);
                continue;
            }
            auto context = std::make_unique<Context>();
            context->codec = codec;
            context->number = contextCount++;
            if (context->codec != Codec::Other) {
                // The device maximum, as the driver creates its sessions: VA gives no DPB size.
                VvsDpbMapCreateInfo info = {};
                switch (context->codec) {
                    case Codec::H264:
                        info.codecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
                        info.maxSlots = 17;
                        break;
                    case Codec::H265:
                        info.codecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
                        info.maxSlots = 16;
                        break;
                    case Codec::AV1:
                        info.codecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
                        info.maxSlots = 9;  // the eight reference frames and the picture being decoded
                        break;
                    default:
                        info.codecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
                        info.maxSlots = 9;
                        break;
                }
                uint32_t slots = 0;
                if ((vvsDpbMapCreate(&info, nullptr, &context->map) != VK_SUCCESS) ||
                    (vvsDpbMapConfigure(context->map, info.maxSlots, VK_FALSE, &slots) != VK_SUCCESS)) {
                    fprintf(stderr, "cannot create the slot mapper\n");
                    return 1;
                }
            }
            contexts[r.id] = std::move(context);
            continue;
        }
        if (r.kind == VkVaTraceKind::DestroyContext) {
            auto it = contexts.find(r.id);
            if ((it != contexts.end()) && (it->second->codec != Codec::Other)) {
                destroyed[it->second->codec] = std::move(it->second);
            }
            if (it != contexts.end()) {
                contexts.erase(it);
            }
            continue;
        }
        if (r.kind == VkVaTraceKind::DestroySurfaces) {
            std::vector<Context*> all;
            for (auto& [id, context] : contexts) {
                all.push_back(context.get());
            }
            for (auto& [codec, context] : destroyed) {
                all.push_back(context.get());
            }
            for (Context* context : all) {
                for (uint32_t surface : r.ids) {
                    context->h264.Forget(surface);
                    context->h265.Forget(surface);
                    context->av1.Forget(surface);
                }
            }
            continue;
        }
        if (r.kind != VkVaTraceKind::Picture) {
            continue;
        }
        auto it = contexts.find(r.id);
        if ((it == contexts.end()) || (it->second->codec == Codec::Other)) {
            continue;
        }
        Context& context = *it->second;
        const std::string target = names.Target(r.target);
        printf("pic index=%u context=%u target=%s\n", r.pictureIndex, context.number, target.c_str());

        VkVaReferenceState state;
        VvsDpbMapDecodeInfo info = {};
        info.targetSurface = r.target;
        VAStatus status = VA_STATUS_ERROR_INVALID_PARAMETER;
        std::vector<VAPictureParameterBufferH264> h264;
        std::vector<VAPictureParameterBufferHEVC> h265;
        std::vector<VADecPictureParameterBufferAV1> av1;
        std::vector<VADecPictureParameterBufferVP9> vp9;
        if (context.codec == Codec::AV1) {
            av1 = Elements<VADecPictureParameterBufferAV1>(r, VAPictureParameterBufferType);
            if (!av1.empty()) {
                status = context.av1.Build(r.target, av1[0], &state);
            }
            info.pAV1SetupReferenceInfo = &state.setup.av1;
            info.setupCodedExtent = state.codedExtent;
        } else if (context.codec == Codec::VP9) {
            vp9 = Elements<VADecPictureParameterBufferVP9>(r, VAPictureParameterBufferType);
            if (!vp9.empty()) {
                status = context.vp9.Build(r.target, vp9[0], &state);
            }
            info.setupCodedExtent = state.codedExtent;
        } else if (context.codec == Codec::H264) {
            h264 = Elements<VAPictureParameterBufferH264>(r, VAPictureParameterBufferType);
            Slices<VASliceParameterBufferH264, VkVaH264Slice> slices;
            CollectSlices(r, &slices);
            if (!h264.empty()) {
                status = context.h264.Build(r.target, h264[0], slices.slices.data(), slices.slices.size(), &state);
                if (h264[0].pic_fields.bits.field_pic_flag) {
                    info.flags |= VVS_DPB_MAP_PICTURE_FIELD_BIT;
                    if (h264[0].CurrPic.flags & VA_PICTURE_H264_BOTTOM_FIELD) {
                        info.flags |= VVS_DPB_MAP_PICTURE_BOTTOM_FIELD_BIT;
                    }
                }
                info.frameNum = h264[0].frame_num;
            }
        } else {
            h265 = Elements<VAPictureParameterBufferHEVC>(r, VAPictureParameterBufferType);
            Slices<VASliceParameterBufferHEVC, VkVaH265Slice> slices;
            CollectSlices(r, &slices);
            if (!h265.empty()) {
                status = context.h265.Build(r.target, h265[0], slices.slices.data(), slices.slices.size(), &state);
            }
        }
        if (status != VA_STATUS_SUCCESS) {
            printf("  error builder status=%d\n", status);
            failures++;
            continue;
        }
        info.entryCount = state.entryCount;
        info.pEntries = state.entries;
        memcpy(info.h265StCurrBefore, state.h265StCurrBefore, sizeof(info.h265StCurrBefore));
        memcpy(info.h265StCurrAfter, state.h265StCurrAfter, sizeof(info.h265StCurrAfter));
        memcpy(info.h265LtCurr, state.h265LtCurr, sizeof(info.h265LtCurr));
        memcpy(info.referenceNameEntries, state.referenceNameEntries, sizeof(info.referenceNameEntries));
        VvsDpbMapDecodeResult result = {};
        const VkResult mapped = vvsDpbMapDecodePicture(context.map, &info, &result);
        if (mapped != VK_SUCCESS) {
            printf("  error mapper result=%d\n", mapped);
            failures++;
            continue;
        }
        switch (context.codec) {
            case Codec::H264:
                PrintH264(h264[0], state, result, names);
                break;
            case Codec::H265:
                PrintH265(h265[0], state, result, names);
                break;
            case Codec::AV1:
                PrintAV1(av1[0], r.target, state, result, names);
                break;
            default:
                PrintVP9(vp9[0], r.target, state, result, names);
                break;
        }
        for (const std::string& note : state.notes) {
            printf("  note %s\n", note.c_str());
        }
    }
    if (!error.empty()) {
        fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
        return 1;
    }
    return failures ? 1 : 0;
}

#endif  // VA_API_SUPPORT
