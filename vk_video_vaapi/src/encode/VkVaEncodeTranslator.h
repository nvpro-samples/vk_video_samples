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
 * VkVaEncodeTranslator.h: the encode translator of a VA encode configuration's codec, H.264, H.265 or
 * AV1, behind one interface, and the VA status of the encode context's results.
 */

#ifndef VK_VA_ENCODE_TRANSLATOR_H_
#define VK_VA_ENCODE_TRANSLATOR_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include <memory>
#include <set>
#include <string>
#include <vector>

#include "VkVaAV1Encode.h"
#include "VkVaEncodeInput.h"
#include "VkVaH264Encode.h"
#include "VkVaH265Encode.h"
#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

class VkVaEncodeTranslator {
   public:
    // The translator of the configuration's profile; null for a profile no translator encodes.
    static std::unique_ptr<VkVaEncodeTranslator> Create(const VkVaEncodeConfig& config) {
        std::unique_ptr<VkVaEncodeTranslator> translator(new VkVaEncodeTranslator());
        if (VkVaIsH264Profile(config.profile)) {
            translator->m_h264 = std::make_unique<VkVaH264EncodeTranslator>(config);
        } else if (VkVaIsH265Profile(config.profile)) {
            translator->m_h265 = std::make_unique<VkVaH265EncodeTranslator>(config);
        } else if (config.profile == VAProfileAV1Profile0) {
            translator->m_av1 = std::make_unique<VkVaAV1EncodeTranslator>(config);
        } else {
            return nullptr;
        }
        return translator;
    }

    VAStatus Translate(const VkVaEncodeInput& in, enc::EncodePacket* packet, std::string* reason) {
        return m_h264   ? m_h264->Translate(in, packet, reason)
               : m_h265 ? m_h265->Translate(in, packet, reason)
                        : m_av1->Translate(in, packet, reason);
    }

    // The application destroyed a surface: a later surface with its id is another picture.
    void Forget(VASurfaceID surface) {
        if (m_h264) {
            m_h264->Forget(surface);
        } else if (m_h265) {
            m_h265->Forget(surface);
        } else {
            m_av1->Forget(surface);
        }
    }

    const std::vector<std::string>& Notes() const { return m_h264 ? m_h264->Notes() : m_h265 ? m_h265->Notes() : m_av1->Notes(); }

   private:
    VkVaEncodeTranslator() = default;

    std::unique_ptr<VkVaH264EncodeTranslator> m_h264;
    std::unique_ptr<VkVaH265EncodeTranslator> m_h265;
    std::unique_ptr<VkVaAV1EncodeTranslator> m_av1;
};

// Which notes of a translator go to the log. Notes() holds one picture's. A client can cause the same note at every
// picture, and some notes name the picture, so the log gets each text once and at most kMaxTexts texts.
class VkVaEncodeNoteLog {
   public:
    static constexpr size_t kMaxTexts = 64;

    // The notes of a picture that the log does not have yet, in their order.
    std::vector<std::string> New(const std::vector<std::string>& notes) {
        std::vector<std::string> fresh;
        for (const std::string& note : notes) {
            if ((m_logged.size() < kMaxTexts) && m_logged.insert(note).second) {
                fresh.push_back(note);
            }
        }
        return fresh;
    }

   private:
    std::set<std::string> m_logged;
};

// The VA status of an encode context's result: its refusals and the device's errors.
inline VAStatus VkVaEncodeStatusOf(VkResult result) {
    switch (result) {
        case VK_SUCCESS:
            return VA_STATUS_SUCCESS;
        case VK_ERROR_FORMAT_NOT_SUPPORTED:
        case VK_ERROR_VALIDATION_FAILED:
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        case VK_ERROR_TOO_MANY_OBJECTS:
            // The device's encode sessions are all in use: NVIDIA's driver refuses a session past its limit
            // with this result when the context creates its session.
            return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
        case VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR:
        case VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR:
        case VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR:
        case VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR:
        case VK_ERROR_VIDEO_STD_VERSION_NOT_SUPPORTED_KHR:
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
        case VK_ERROR_OUT_OF_HOST_MEMORY:
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        default:
            return VA_STATUS_ERROR_OPERATION_FAILED;
    }
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_TRANSLATOR_H_
