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
 * VkVaEncodeSession.h: the encode side of the Vulkan device backend.
 *
 * VkVaProbeEncode asks a device what it encodes, for the capability table (VkVaEncodeCaps.h). A
 * VkVaEncodeSession serves one VA encode context: each vaEndPicture goes through the codec's
 * translator into an encode packet, which the session's encode context (VkVideoEncodeContext.h)
 * encodes on the device; the picture's coded buffer then answers vaSyncBuffer and vaMapBuffer from
 * that encode's feedback.
 *
 * The backend owns the surfaces. For each picture it gives the session the input surface's image,
 * layout and last writer; after the submit it records the encode as the surface's writer, at the
 * timeline value the session returns, so that later work on the surface waits for the encode's read.
 */

#ifndef VK_VA_ENCODE_SESSION_H_
#define VK_VA_ENCODE_SESSION_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include <memory>
#include <functional>
#include <mutex>
#include <vector>

#include "VkVaEncodeCaps.h"
#include "VkVaEncodeTranslator.h"
#include "VkVaObjects.h"
#include "vkvideo_encoder/VkVideoEncodeContext.h"

class VulkanDeviceContext;

namespace vk {
namespace video {
namespace vaapi {

class VkVaDriver;

// The encode probes of a device: each of the profiles it encodes, with its capabilities and input
// formats. The VA device asks for the profiles of every configuration (VkVaEncodeProfiles) and filters
// the inputs by the layout and usages of its own surfaces. A session asks for its own profile and leaves
// the filter empty.
std::vector<VkVaEncodeProbe> VkVaProbeEncode(const VulkanDeviceContext& dev, const std::vector<VkVaEncodeProfile>& profiles,
                                             const std::function<bool(const VkVideoFormatPropertiesKHR&)>& accepts = {});

class VkVaEncodeSession {
   public:
    // The session of a VA encode context. VA_STATUS_ERROR_UNSUPPORTED_PROFILE for a profile no
    // translator encodes.
    static VAStatus Create(const VulkanDeviceContext* dev, const VkVaContext& context, std::unique_ptr<VkVaEncodeSession>* session);

    // vaEndPicture: the picture's encode, from input (the target surface's image, layout and last
    // writer). On success *submission holds the timeline value the encode signals when it completes,
    // which the backend records as the surface's writer; *result is the device's error, for the
    // backend's device-lost handling.
    VAStatus EndPicture(VkVaDriver& driver, const VkVaPicture& picture, const enc::EncodeInputPicture& input,
                        enc::EncodeSubmission* submission, VkResult* result);

    // vaDestroySurfaces: a later surface with the id is another picture.
    void Forget(VASurfaceID surface);

    // The coded buffers of the backend's coded-buffer calls (VkVaBackend.h).
    static VAStatus CreateCodedBuffer(VkVaBuffer& buffer);
    static VAStatus MapCodedBuffer(VkVaBuffer& buffer, void** segments);
    static VAStatus SyncCodedBuffer(VkVaBuffer& buffer, uint64_t timeoutNs);

   private:
    VkVaEncodeSession() = default;

    std::mutex m_mutex;
    VAProfile m_profile = VAProfileNone;
    std::unique_ptr<VkVaEncodeTranslator> m_translator;
    VkVaEncodeNoteLog m_noteLog;
    VkSharedBaseObj<enc::IEncodeContext> m_context;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_SESSION_H_
