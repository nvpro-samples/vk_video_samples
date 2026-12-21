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
 * VkVaEncodeValidate.h: the last check of an encode packet before a translator hands it on.
 *
 * A translator builds its packet's Std values from the client's packed headers and from VA's parameter
 * buffers, whose fields are wider than the syntax they fill. VkVaValidatePacket checks every value of a
 * packet against the range its codec's syntax gives it (H.264 7.4, H.265 7.4, AV1 6) and the Vulkan
 * valid usage that bounds it, and the packet's own structure: the format, the reference state and the
 * lists that index it, the rate control, the quantization delta map, the intra refresh and the output
 * units. Each translator calls it before its state moves on and refuses the picture with the first value
 * out of range, so an invalid input becomes VA_STATUS_ERROR_INVALID_PARAMETER, never an out-of-range Std
 * value.
 *
 * The check holds for any device: it uses the codec's limits, not a device's capabilities, which the
 * encode context checks when it records. A value the implementation may override (the AV1 superblock
 * size) is not checked. No Vulkan call.
 */

#ifndef VK_VA_ENCODE_VALIDATE_H_
#define VK_VA_ENCODE_VALIDATE_H_

#if VA_API_SUPPORT

#include <string>

#include "VkVaEncodeInput.h"
#include "vkvideo_encoder/VkVideoEncodePacket.h"

namespace vk {
namespace video {
namespace vaapi {

// true when every value of the packet is in its range; else false, with the first value that is not.
bool VkVaValidatePacket(const VkVaEncodeConfig& config, const enc::EncodePacket& packet, std::string* why);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_VALIDATE_H_
