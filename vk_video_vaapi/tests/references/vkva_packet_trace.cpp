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
 * vkva-packet-trace <capture> [-o <trace>] [--translate]: the packet trace (vkvideo_packet/PacketTrace.h)
 * of a VA capture, device-free. Each picture's packet holds what the reference-state builders make
 * of the VA buffers: the target, the field flags, the setup reference information and coded size,
 * the reference entries and the names. Its picture information, parameter set and bytes lines show
 * "-". With --translate the packets are the driver's translators' (VkVaDecode.h), complete: the
 * picture information, the inline parameter sets and the bytes the decode reads, whose CRC the
 * "bits" line compares with the parser's.
 *
 * The same writer writes the parser's packets (vk-video-adapter-trace --packet-trace), so the two
 * traces of one stream compare line by line: packet_equivalence.py compares the pictures, their
 * setup, their references and their names.
 *
 * A context of a codec continues the decode of the last context of that codec the application
 * destroyed, as in vkva-references-replay.
 */

#if VA_API_SUPPORT

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkVaDecode.h"
#include "VkVaReferences.h"
#include "VkVaTrace.h"
#include "VkVaVideoFormat.h"
#include "vkvideo_packet/PacketTrace.h"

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
    std::unique_ptr<VkVaDecodeTranslator> translator;  // --translate
    VkVaH264References h264;
    VkVaH265References h265;
    VkVaAV1References av1;
    VkVaVP9References vp9;
};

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

VkVideoCodecOperationFlagBitsKHR OperationOf(Codec codec) {
    switch (codec) {
        case Codec::H264:
            return VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        case Codec::H265:
            return VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        case Codec::AV1:
            return VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
        case Codec::VP9:
            return VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
        default:
            return VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    }
}

}  // namespace

int main(int argc, char** argv) {
    const char* input = nullptr;
    const char* output = nullptr;
    bool translate = false;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-o") == 0) && (i + 1 < argc)) {
            output = argv[++i];
        } else if (strcmp(argv[i], "--translate") == 0) {
            translate = true;
        } else {
            input = argv[i];
        }
    }
    if (input == nullptr) {
        fprintf(stderr, "usage: %s <capture.vkvatrace> [-o <trace>] [--translate]\n", argv[0]);
        return 2;
    }
    VkVaTraceReader reader;
    std::string error;
    if (!reader.Open(input, &error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    FILE* out = stdout;
    if (output != nullptr) {
        out = fopen(output, "w");
        if (out == nullptr) {
            fprintf(stderr, "cannot write %s\n", output);
            return 1;
        }
    }
    std::map<uint32_t, std::unique_ptr<Context>> contexts;
    std::map<Codec, std::unique_ptr<Context>> destroyed;
    // One trace per capture: the writer is created with the codec of the first decode context.
    std::unique_ptr<vk::video::packet::PacketTraceWriter> trace;
    Codec traceCodec = Codec::Other;
    int failures = 0;
    // The size each surface was created with: a translator takes its target's.
    std::map<uint32_t, VkExtent2D> surfaceExtents;
    VkVaTraceRecord r;
    while (reader.Next(&r, &error)) {
        if (r.kind == VkVaTraceKind::Surfaces) {
            for (uint32_t surface : r.ids) {
                surfaceExtents[surface] = {r.width, r.height};
            }
            continue;
        }
        if (r.kind == VkVaTraceKind::Context) {
            const Codec codec = CodecOf(r.profile);
            auto previous = destroyed.find(codec);
            if ((codec != Codec::Other) && (previous != destroyed.end())) {
                contexts[r.id] = std::move(previous->second);
                destroyed.erase(previous);
                continue;
            }
            auto context = std::make_unique<Context>();
            context->codec = codec;
            if (translate) {
                context->translator = VkVaDecodeTranslator::Create(static_cast<VAProfile>(r.profile));
            }
            if ((codec != Codec::Other) && !trace) {
                traceCodec = codec;
                trace = std::make_unique<vk::video::packet::PacketTraceWriter>(out, OperationOf(codec));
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
            for (uint32_t surface : r.ids) {
                surfaceExtents.erase(surface);
            }
            std::vector<Context*> all;
            for (auto& [id, context] : contexts) {
                all.push_back(context.get());
            }
            for (auto& [codec, context] : destroyed) {
                all.push_back(context.get());
            }
            for (Context* context : all) {
                for (uint32_t surface : r.ids) {
                    if (context->translator) {
                        context->translator->Forget(surface);
                    }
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
        if ((it == contexts.end()) || (it->second->codec != traceCodec)) {
            continue;
        }
        Context& context = *it->second;

        if (translate) {
            if (!context.translator) {
                fprintf(stderr, "picture %u: no translator for the profile\n", r.pictureIndex);
                failures++;
                continue;
            }
            std::vector<VkVaBufferView> views;
            for (const VkVaTraceBuffer& buffer : r.buffers) {
                views.push_back({static_cast<VABufferType>(buffer.type), buffer.elementSize, buffer.numElements,
                                 buffer.bytes.data(), buffer.bytes.size()});
            }
            auto job = std::make_unique<VkVaDecodeJob>();
            const auto extent = surfaceExtents.find(r.target);
            const VkExtent2D targetExtent = (extent != surfaceExtents.end()) ? extent->second : VkExtent2D{0, 0};
            const VAStatus translated = context.translator->Translate(r.target, targetExtent, views, job.get());
            if (translated != VA_STATUS_SUCCESS) {
                fprintf(stderr, "picture %u: translator status %d\n", r.pictureIndex, translated);
                failures++;
                continue;
            }
            trace->Picture(job->packet, job->bytes.data());
            continue;
        }

        VkVaReferenceState state;
        vk::video::dec::DecodePacket packet;
        packet.picture.target = r.target;
        VAStatus status = VA_STATUS_ERROR_INVALID_PARAMETER;
        if (context.codec == Codec::AV1) {
            const auto av1 = Elements<VADecPictureParameterBufferAV1>(r, VAPictureParameterBufferType);
            if (!av1.empty()) {
                status = context.av1.Build(r.target, av1[0], &state);
                // Film grain writes the shown picture to a surface of its own.
                if (av1[0].film_grain_info.film_grain_info_fields.bits.apply_grain &&
                    (av1[0].current_display_picture != r.target)) {
                    packet.picture.output = av1[0].current_display_picture;
                }
            }
            packet.setup.pStdReferenceInfo = &state.setup.av1;
        } else if (context.codec == Codec::VP9) {
            const auto vp9 = Elements<VADecPictureParameterBufferVP9>(r, VAPictureParameterBufferType);
            if (!vp9.empty()) {
                status = context.vp9.Build(r.target, vp9[0], &state);
            }
        } else if (context.codec == Codec::H264) {
            const auto h264 = Elements<VAPictureParameterBufferH264>(r, VAPictureParameterBufferType);
            Slices<VASliceParameterBufferH264, VkVaH264Slice> slices;
            CollectSlices(r, &slices);
            if (!h264.empty()) {
                status = context.h264.Build(r.target, h264[0], slices.slices.data(), slices.slices.size(), &state);
                packet.picture.flags.fieldPic = h264[0].pic_fields.bits.field_pic_flag;
                packet.picture.flags.bottomField = (h264[0].CurrPic.flags & VA_PICTURE_H264_BOTTOM_FIELD) ? 1 : 0;
                packet.picture.flags.secondField = state.secondField ? 1 : 0;
                packet.picture.flags.refPic = h264[0].pic_fields.bits.reference_pic_flag;
            }
            packet.setup.pStdReferenceInfo = &state.setup.h264;
        } else {
            const auto h265 = Elements<VAPictureParameterBufferHEVC>(r, VAPictureParameterBufferType);
            Slices<VASliceParameterBufferHEVC, VkVaH265Slice> slices;
            CollectSlices(r, &slices);
            if (!h265.empty()) {
                status = context.h265.Build(r.target, h265[0], slices.slices.data(), slices.slices.size(), &state);
            }
            packet.setup.pStdReferenceInfo = &state.setup.h265;
        }
        if (status != VA_STATUS_SUCCESS) {
            fprintf(stderr, "picture %u: builder status %d\n", r.pictureIndex, status);
            failures++;
            continue;
        }
        packet.setup.codedExtent = state.codedExtent;
        packet.referenceCount = state.entryCount;
        memcpy(packet.references, state.entries, sizeof(VvsDpbMapEntry) * state.entryCount);
        memcpy(packet.names.h265StCurrBefore, state.h265StCurrBefore, sizeof(packet.names.h265StCurrBefore));
        memcpy(packet.names.h265StCurrAfter, state.h265StCurrAfter, sizeof(packet.names.h265StCurrAfter));
        memcpy(packet.names.h265LtCurr, state.h265LtCurr, sizeof(packet.names.h265LtCurr));
        memcpy(packet.names.referenceNameEntries, state.referenceNameEntries, sizeof(packet.names.referenceNameEntries));
        trace->Picture(packet);
    }
    if (trace) {
        trace->End();
    }
    if (out != stdout) {
        fclose(out);
    }
    if (!error.empty()) {
        fprintf(stderr, "%s: %s\n", input, error.c_str());
        return 1;
    }
    return failures ? 1 : 0;
}

#endif  // VA_API_SUPPORT
