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
 * VkVaEnumBits.h: the enum fields of libva's structures as plain 32-bit values.
 *
 * An application may write any 32 bits into such a field, and the driver's private attribute types
 * (va_vulkan.h) are outside VAConfigAttribType's range. C++ gives no meaning to an enum object that holds a
 * value outside its range, so the driver reads and writes these fields as bytes, and keeps and compares the
 * values as integers.
 */

#ifndef VK_VA_ENUM_BITS_H_
#define VK_VA_ENUM_BITS_H_

#if VA_API_SUPPORT

#include <cstdint>
#include <cstring>
#include <type_traits>

namespace vk {
namespace video {
namespace vaapi {

template <typename Enum>
uint32_t VkVaEnumBits(const Enum& field) {
    static_assert(std::is_enum_v<Enum> && (sizeof(Enum) == sizeof(uint32_t)), "a VA enum is 32 bits");
    uint32_t value = 0;
    memcpy(&value, &field, sizeof(value));
    return value;
}

template <typename Enum>
void VkVaSetEnumBits(Enum* field, uint32_t value) {
    static_assert(std::is_enum_v<Enum> && (sizeof(Enum) == sizeof(uint32_t)), "a VA enum is 32 bits");
    memcpy(field, &value, sizeof(value));
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENUM_BITS_H_
