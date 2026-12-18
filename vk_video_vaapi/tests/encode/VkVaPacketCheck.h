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
 * VkVaPacketCheck.h: the check of the packets a translator accepts in one encode context.
 *
 * Every value of an accepted packet in its range (VkVaValidatePacket, which the translators run
 * themselves before they hand a packet on), and the keys across the context's packets: a setup names a
 * picture key never coded before in the context, and every reference names a picture the context coded.
 */

#ifndef VK_VA_PACKET_CHECK_H_
#define VK_VA_PACKET_CHECK_H_

#if VA_API_SUPPORT

#include <set>
#include <string>

#include "VkVaEncodeInput.h"
#include "VkVaEncodeValidate.h"
#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

class VkVaPacketCheck {
   public:
    explicit VkVaPacketCheck(const VkVaEncodeConfig& config) : m_config(config) {}

    // true when the packet's values are in range and its keys are the context's; else false, with why.
    bool Check(const enc::EncodePacket& p, std::string* why) {
        if (m_coded.count(p.setup) != 0) {
            *why = "the setup key names a picture coded before";
            return false;
        }
        for (uint32_t i = 0; (i < p.referenceCount) && (i < enc::MaxReferenceEntries); i++) {
            if (m_coded.count(p.references[i].picture) == 0) {
                *why = "a reference names a picture the context never coded";
                return false;
            }
        }
        if (!VkVaValidatePacket(m_config, p, why)) {
            return false;
        }
        m_coded.insert(p.setup);
        return true;
    }

   private:
    VkVaEncodeConfig m_config;
    std::set<enc::PictureKey> m_coded;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_PACKET_CHECK_H_
