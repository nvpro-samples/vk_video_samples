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
 * VkVaDecodeCodecs.h: the translator of each codec (VkVaDecode.h), one source file each.
 */

#ifndef VK_VA_DECODE_CODECS_H_
#define VK_VA_DECODE_CODECS_H_

#if VA_API_SUPPORT

#include "VkVaDecode.h"
#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

std::unique_ptr<VkVaDecodeTranslator> CreateH264Translator(VAProfile profile);
std::unique_ptr<VkVaDecodeTranslator> CreateH265Translator(VAProfile profile);
std::unique_ptr<VkVaDecodeTranslator> CreateAV1Translator(VAProfile profile);
std::unique_ptr<VkVaDecodeTranslator> CreateVP9Translator(VAProfile profile);

// Fills the packet's reference entries, names and setup from the reference state of the job.
void VkVaFillPacketReferences(VkVaDecodeJob* job);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_DECODE_CODECS_H_
