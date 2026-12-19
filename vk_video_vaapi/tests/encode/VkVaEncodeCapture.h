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
 * VkVaEncodeCapture.h: the encoders of a VA encode capture as its records create them: each encode
 * context's configuration and its codec's translator, and the encode input of a picture record. The
 * encode tools replay captures through it.
 */

#ifndef VK_VA_ENCODE_CAPTURE_H_
#define VK_VA_ENCODE_CAPTURE_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkVaEncodeInput.h"
#include "VkVaEncodeTranslator.h"
#include "VkVaTrace.h"

namespace vk {
namespace video {
namespace vaapi {

enum class VkVaCaptureCodec { Unset, H264, H265, AV1 };

// The codec of a VA encode configuration; Unset for a decode entry point or another codec.
inline VkVaCaptureCodec VkVaCaptureCodecOf(int32_t profile, int32_t entrypoint) {
    if ((entrypoint != VAEntrypointEncSlice) && (entrypoint != VAEntrypointEncSliceLP)) {
        return VkVaCaptureCodec::Unset;
    }
    if ((profile == VAProfileH264ConstrainedBaseline) || (profile == VAProfileH264Main) || (profile == VAProfileH264High)) {
        return VkVaCaptureCodec::H264;
    }
    if ((profile == VAProfileHEVCMain) || (profile == VAProfileHEVCMain10)) {
        return VkVaCaptureCodec::H265;
    }
    if ((profile == VAProfileAV1Profile0) || (profile == VAProfileAV1Profile1)) {
        return VkVaCaptureCodec::AV1;
    }
    return VkVaCaptureCodec::Unset;
}

// One encode context of a capture: its configuration and its codec's translator.
struct VkVaCaptureEncoder {
    VkVaCaptureCodec codec = VkVaCaptureCodec::Unset;
    VkVaEncodeConfig config;
    std::unique_ptr<VkVaEncodeTranslator> translator;

    VAStatus Translate(const VkVaEncodeInput& in, enc::EncodePacket* packet, std::string* reason) {
        return translator->Translate(in, packet, reason);
    }
    void Forget(VASurfaceID surface) { translator->Forget(surface); }
    const std::vector<std::string>& Notes() const { return translator->Notes(); }
};

// Sets up *encoder for a Context record and the Config record it names: false for a context that
// encodes none of the three codecs.
inline bool VkVaCaptureEncoderOf(const VkVaTraceRecord& context, const std::map<uint32_t, VkVaTraceRecord>& configs,
                                 VkVaCaptureEncoder* encoder) {
    encoder->codec = VkVaCaptureCodecOf(context.profile, context.entrypoint);
    if (encoder->codec == VkVaCaptureCodec::Unset) {
        return false;
    }
    VkVaEncodeConfig& config = encoder->config;
    config.profile = static_cast<VAProfile>(context.profile);
    config.entrypoint = static_cast<VAEntrypoint>(context.entrypoint);
    config.width = context.width;
    config.height = context.height;
    const auto found = configs.find(context.configId);
    if (found != configs.end()) {
        config.rtFormat = found->second.rtFormat;
        for (const auto& [type, value] : found->second.attributes) {
            if (type == VAConfigAttribRateControl) {
                config.rateControl = value;
            } else if (type == VAConfigAttribEncPackedHeaders) {
                config.packedHeaders = value;
            } else if (type == VAConfigAttribEncQualityRange) {
                config.qualityLevels = value;
            }
        }
    }
    encoder->translator = VkVaEncodeTranslator::Create(config);
    return encoder->translator != nullptr;
}

// The encode input of a Picture record; its buffers point into the record.
inline VkVaEncodeInput VkVaCaptureInputOf(const VkVaTraceRecord& picture) {
    VkVaEncodeInput in;
    in.input = picture.target;
    for (const VkVaTraceBuffer& b : picture.buffers) {
        VkVaEncodeBuffer buffer;
        buffer.type = b.type;
        buffer.elementSize = b.elementSize;
        buffer.numElements = b.numElements;
        buffer.data = b.bytes.data();
        in.buffers.push_back(buffer);
    }
    return in;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_CAPTURE_H_
