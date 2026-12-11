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

// VK_NV_video_encode_downsampled_pictures, for Vulkan-Headers that do not yet
// carry it.
//
// The definitions are those of the extension's registry entry (extension
// number 716, specification version 1). When the Vulkan headers define the
// extension this file contributes nothing.

#ifndef VULKAN_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_NV_H_
#define VULKAN_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_NV_H_

#ifndef VK_NV_video_encode_downsampled_pictures
#define VK_NV_video_encode_downsampled_pictures 1
#define VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_SPEC_VERSION 1
#define VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_EXTENSION_NAME "VK_NV_video_encode_downsampled_pictures"

#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_FEATURES_NV ((VkStructureType)1000715000)
#define VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITIES_NV ((VkStructureType)1000715001)
#define VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_DOWNSAMPLED_PICTURES_PROPERTIES_NV ((VkStructureType)1000715002)
#define VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_INFO_NV ((VkStructureType)1000715003)
#define VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_SESSION_CREATE_INFO_NV ((VkStructureType)1000715005)
#define VK_STRUCTURE_TYPE_VIDEO_ENCODE_DOWNSAMPLED_PICTURE_IMAGE_CREATE_INFO_NV ((VkStructureType)1000715006)
#define VK_VIDEO_SESSION_CREATE_ALLOW_ENCODE_DOWNSAMPLED_PICTURES_BIT_NV ((VkVideoSessionCreateFlagBitsKHR)0x00000080)

typedef enum VkVideoEncodeDownsamplingFilterClassNV {
    VK_VIDEO_ENCODE_DOWNSAMPLING_FILTER_CLASS_LOW_PASS_NV = 0,
    VK_VIDEO_ENCODE_DOWNSAMPLING_FILTER_CLASS_POINT_SAMPLED_NV = 1,
    VK_VIDEO_ENCODE_DOWNSAMPLING_FILTER_CLASS_MAX_ENUM_NV = 0x7FFFFFFF
} VkVideoEncodeDownsamplingFilterClassNV;

typedef enum VkVideoEncodeDownsampledPicturesCapabilityFlagBitsNV {
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_DOWNSAMPLED_INPUT_BIT_NV = 0x00000001,
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_IMPLEMENTATION_DOWNSAMPLING_BIT_NV = 0x00000002,
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_ENCODE_INPUT_MARGIN_READ_BIT_NV = 0x00000004,
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_DOWNSAMPLED_MARGIN_READ_BIT_NV = 0x00000008,
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_FLAG_BITS_MAX_ENUM_NV = 0x7FFFFFFF
} VkVideoEncodeDownsampledPicturesCapabilityFlagBitsNV;
typedef VkFlags VkVideoEncodeDownsampledPicturesCapabilityFlagsNV;

typedef enum VkVideoEncodeDownsampledReferenceSourceFlagBitsNV {
    VK_VIDEO_ENCODE_DOWNSAMPLED_REFERENCE_SOURCE_NONE_NV = 0,
    VK_VIDEO_ENCODE_DOWNSAMPLED_REFERENCE_SOURCE_IMPLEMENTATION_BIT_NV = 0x00000004,
    VK_VIDEO_ENCODE_DOWNSAMPLED_REFERENCE_SOURCE_FLAG_BITS_MAX_ENUM_NV = 0x7FFFFFFF
} VkVideoEncodeDownsampledReferenceSourceFlagBitsNV;
typedef VkFlags VkVideoEncodeDownsampledReferenceSourceFlagsNV;

typedef enum VkVideoEncodeDownsampleFactorFlagBitsNV {
    VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_2X2_BIT_NV = 0x00000001,
    VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_4X4_BIT_NV = 0x00000002,
    VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_8X8_BIT_NV = 0x00000004,
    VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_16X16_BIT_NV = 0x00000008,
    VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_FLAG_BITS_MAX_ENUM_NV = 0x7FFFFFFF
} VkVideoEncodeDownsampleFactorFlagBitsNV;
typedef VkFlags VkVideoEncodeDownsampleFactorFlagsNV;

typedef enum VkVideoEncodeDownsampledPictureComponentFlagBitsNV {
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURE_COMPONENT_LUMA_BIT_NV = 0x00000001,
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURE_COMPONENT_CHROMA_BIT_NV = 0x00000002,
    VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURE_COMPONENT_FLAG_BITS_MAX_ENUM_NV = 0x7FFFFFFF
} VkVideoEncodeDownsampledPictureComponentFlagBitsNV;
typedef VkFlags VkVideoEncodeDownsampledPictureComponentFlagsNV;

typedef struct VkPhysicalDeviceVideoEncodeDownsampledPicturesFeaturesNV {
    VkStructureType sType;
    void* pNext;
    VkBool32 videoEncodeDownsampledPictures;
} VkPhysicalDeviceVideoEncodeDownsampledPicturesFeaturesNV;

typedef struct VkVideoEncodeDownsampledPicturesCapabilitiesNV {
    VkStructureType sType;
    void* pNext;
    VkVideoEncodeDownsampledPicturesCapabilityFlagsNV flags;
    VkVideoEncodeDownsampledReferenceSourceFlagsNV supportedReferenceSources;
    VkExtent2D minEncodeInputCodedExtent;
    VkVideoEncodeDownsampleFactorFlagsNV supportedDownsampleFactors;
    VkVideoEncodeDownsampledPictureComponentFlagsNV requiredComponents;
    VkExtent2D downsampledPictureGranularity;
} VkVideoEncodeDownsampledPicturesCapabilitiesNV;

typedef struct VkVideoEncodeQualityLevelDownsampledPicturesPropertiesNV {
    VkStructureType sType;
    void* pNext;
    VkBool32 prefersDownsampledPictures;
    VkVideoEncodeDownsampledReferenceSourceFlagBitsNV preferredReferenceSource;
    VkVideoEncodeDownsampleFactorFlagsNV usedDownsampleFactors;
} VkVideoEncodeQualityLevelDownsampledPicturesPropertiesNV;

typedef struct VkVideoEncodeDownsampledPicturesInfoNV {
    VkStructureType sType;
    const void* pNext;
    VkVideoEncodeDownsampleFactorFlagsNV downsampleFactors;
    uint32_t downsampledInputPictureCount;
    const VkVideoPictureResourceInfoKHR* pDownsampledInputPictures;
    VkVideoEncodeDownsamplingFilterClassNV filterClass;
    VkVideoEncodeDownsampledReferenceSourceFlagBitsNV referenceSource;
    VkVideoEncodeDownsampledPictureComponentFlagsNV components;
} VkVideoEncodeDownsampledPicturesInfoNV;

typedef struct VkVideoEncodeDownsampledPicturesSessionCreateInfoNV {
    VkStructureType sType;
    const void* pNext;
    VkVideoEncodeDownsampleFactorFlagsNV downsampleFactors;
} VkVideoEncodeDownsampledPicturesSessionCreateInfoNV;

typedef struct VkVideoEncodeDownsampledPictureImageCreateInfoNV {
    VkStructureType sType;
    const void* pNext;
    VkVideoEncodeDownsampleFactorFlagsNV downsampleFactors;
} VkVideoEncodeDownsampledPictureImageCreateInfoNV;
#endif  // VK_NV_video_encode_downsampled_pictures

#endif  // VULKAN_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_NV_H_
