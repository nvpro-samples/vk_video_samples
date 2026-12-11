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

// Definitions of VK_NV_ycbcr_image_mipmaps (extension 715) for Vulkan headers that do not have
// them yet. They follow the extension's registry entry (specification version 1).

#ifndef VULKAN_YCBCR_IMAGE_MIPMAPS_NV_H_
#define VULKAN_YCBCR_IMAGE_MIPMAPS_NV_H_

#include <vulkan/vulkan.h>

#ifndef VK_NV_ycbcr_image_mipmaps
#define VK_NV_ycbcr_image_mipmaps 1
#define VK_NV_YCBCR_IMAGE_MIPMAPS_SPEC_VERSION 1
#define VK_NV_YCBCR_IMAGE_MIPMAPS_EXTENSION_NAME "VK_NV_ycbcr_image_mipmaps"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_IMAGE_MIPMAPS_FEATURES_NV ((VkStructureType)1000714000)
#define VK_STRUCTURE_TYPE_YCBCR_IMAGE_MIPMAPS_IMAGE_FORMAT_PROPERTIES_NV ((VkStructureType)1000714001)

typedef struct VkPhysicalDeviceYcbcrImageMipmapsFeaturesNV {
    VkStructureType sType;
    void* pNext;
    VkBool32 ycbcrImageMipmaps;
} VkPhysicalDeviceYcbcrImageMipmapsFeaturesNV;

typedef struct VkYcbcrImageMipmapsImageFormatPropertiesNV {
    VkStructureType sType;
    void* pNext;
    VkBool32 multiLevelViews;
    VkBool32 multiLevelYcbcrConversion;
    VkBool32 preciseLevelDimensions;
} VkYcbcrImageMipmapsImageFormatPropertiesNV;
#endif  // VK_NV_ycbcr_image_mipmaps

#endif  // VULKAN_YCBCR_IMAGE_MIPMAPS_NV_H_
