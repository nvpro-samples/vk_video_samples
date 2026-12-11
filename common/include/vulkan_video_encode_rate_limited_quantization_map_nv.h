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

// VK_NV_video_encode_rate_limited_quantization_map, for Vulkan-Headers that do not
// yet carry it.
//
// The definitions are those of the extension's registry entry (extension
// number 718, specification version 1). When the Vulkan headers define the
// extension this file contributes nothing.

#ifndef VULKAN_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_NV_H_
#define VULKAN_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_NV_H_

#ifndef VK_NV_video_encode_rate_limited_quantization_map
#define VK_NV_video_encode_rate_limited_quantization_map 1
#define VK_NV_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_SPEC_VERSION 1
#define VK_NV_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_EXTENSION_NAME "VK_NV_video_encode_rate_limited_quantization_map"

#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_FEATURES_NV ((VkStructureType)1000717000)
#define VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_CAPABILITIES_NV ((VkStructureType)1000717001)
#define VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_INFO_NV ((VkStructureType)1000717002)

typedef enum VkVideoEncodeRateLimitedQuantizationMapFlagBitsNV {
    VK_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_LIMIT_NEGATIVE_DELTAS_BIT_NV = 0x00000001,
    VK_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_LIMIT_POSITIVE_DELTAS_BIT_NV = 0x00000002,
    VK_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_FLAG_BITS_MAX_ENUM_NV = 0x7FFFFFFF
} VkVideoEncodeRateLimitedQuantizationMapFlagBitsNV;
typedef VkFlags VkVideoEncodeRateLimitedQuantizationMapFlagsNV;

typedef struct VkPhysicalDeviceVideoEncodeRateLimitedQuantizationMapFeaturesNV {
    VkStructureType sType;
    void* pNext;
    VkBool32 videoEncodeRateLimitedQuantizationMap;
} VkPhysicalDeviceVideoEncodeRateLimitedQuantizationMapFeaturesNV;

typedef struct VkVideoEncodeRateLimitedQuantizationMapCapabilitiesNV {
    VkStructureType sType;
    void* pNext;
    VkVideoEncodeRateLimitedQuantizationMapFlagsNV rateLimitedDeltaFlags;
} VkVideoEncodeRateLimitedQuantizationMapCapabilitiesNV;

// Extends VkVideoEncodeInfoKHR.
typedef struct VkVideoEncodeRateLimitedQuantizationMapInfoNV {
    VkStructureType sType;
    const void* pNext;
    VkBool32 rateLimited;
} VkVideoEncodeRateLimitedQuantizationMapInfoNV;

#endif  // VK_NV_video_encode_rate_limited_quantization_map

#endif  // VULKAN_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_NV_H_
