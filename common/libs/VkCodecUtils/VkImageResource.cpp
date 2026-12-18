/*
* Copyright 2022 NVIDIA Corporation.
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

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "VkCodecUtils/HelpersDispatchTable.h"
#include "VkCodecUtils/Helpers.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "nvidia_utils/vulkan/ycbcrvkinfo.h"
#include "VkImageResource.h"
#include "Logger.h"

VkImageResource::VkImageResource(const VulkanDeviceContext* vkDevCtx,
                const VkImageCreateInfo* pImageCreateInfo,
                VkImage image, VkDeviceSize imageOffset, VkDeviceSize imageSize,
                VkSharedBaseObj<VulkanDeviceMemoryImpl>& vulkanDeviceMemory,
                uint64_t drmFormatModifier,
                uint32_t memoryPlaneCount)
   : m_imageCreateInfo(*pImageCreateInfo), m_vkDevCtx(vkDevCtx)
   , m_image(image), m_imageOffset(imageOffset), m_imageSize(imageSize)
   , m_vulkanDeviceMemory(vulkanDeviceMemory), m_layouts{}, m_memoryPlaneLayouts{}
   , m_drmFormatModifier(drmFormatModifier), m_memoryPlaneCount(memoryPlaneCount)
   , m_isLinearImage(false), m_is16Bit(false), m_isSubsampledX(false), m_isSubsampledY(false)
   , m_usesDrmFormatModifier(drmFormatModifier != 0 || pImageCreateInfo->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
   , m_ownsResources(true) {

    // Query memory plane layouts for DRM format modifier images
    // Per Vulkan spec: For VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, must use
    // VK_IMAGE_ASPECT_MEMORY_PLANE_*_BIT_EXT aspect flags
    //
    // NVIDIA WORKAROUND: For non-disjoint multi-planar images with DRM modifiers,
    // the driver may return all zeros for MEMORY_PLANE_1 and higher because internally
    // it treats the image as having a single memory plane. In this case, we must
    // calculate the plane offsets manually based on the image format and dimensions.
    if (m_usesDrmFormatModifier && m_memoryPlaneCount > 0) {
        static const VkImageAspectFlagBits memoryPlaneAspects[] = {
            VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
            VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT,
            VK_IMAGE_ASPECT_MEMORY_PLANE_2_BIT_EXT,
            VK_IMAGE_ASPECT_MEMORY_PLANE_3_BIT_EXT
        };
        for (uint32_t p = 0; p < m_memoryPlaneCount && p < 4; ++p) {
            VkImageSubresource subRes{};
            subRes.aspectMask = memoryPlaneAspects[p];
            subRes.mipLevel = 0;
            subRes.arrayLayer = 0;
            m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subRes, &m_memoryPlaneLayouts[p]);
        }
        
        // NVIDIA WORKAROUND: If MEMORY_PLANE_1+ returned zeros, calculate offsets manually
        // This happens with non-disjoint multi-planar YCbCr images on NVIDIA
        const VkMpFormatInfo* ycbcrInfo = YcbcrVkFormatInfo(pImageCreateInfo->format);
        if (ycbcrInfo && m_memoryPlaneCount >= 2) {
            uint32_t width = pImageCreateInfo->extent.width;
            uint32_t height = pImageCreateInfo->extent.height;
            
            // Check if plane 1 layout is invalid (all zeros or size=0)
            if (m_memoryPlaneLayouts[1].size == 0 && m_memoryPlaneLayouts[1].rowPitch == 0) {
                // Calculate based on YCbCr format layout
                uint32_t bytesPerPixel = (ycbcrInfo->planesLayout.bpp == YCBCRA_8BPP) ? 1 : 2;
                
                // Plane 0 (Y): Full resolution
                if (m_memoryPlaneLayouts[0].rowPitch == 0) {
                    m_memoryPlaneLayouts[0].rowPitch = width * bytesPerPixel;
                }
                if (m_memoryPlaneLayouts[0].size == 0) {
                    m_memoryPlaneLayouts[0].size = m_memoryPlaneLayouts[0].rowPitch * height;
                }
                m_memoryPlaneLayouts[0].offset = 0;
                
                // Plane 1 (UV/CbCr): Subsampled based on format
                uint32_t chromaWidth = width;
                uint32_t chromaHeight = height;
                if (ycbcrInfo->planesLayout.secondaryPlaneSubsampledX) {
                    chromaWidth = (width + 1) / 2;
                }
                if (ycbcrInfo->planesLayout.secondaryPlaneSubsampledY) {
                    chromaHeight = (height + 1) / 2;
                }
                
                // For semi-planar (NV12, P010, etc.), UV plane has 2 components interleaved
                uint32_t uvBytesPerPixel = bytesPerPixel * 2;  // CbCr interleaved
                
                m_memoryPlaneLayouts[1].offset = m_memoryPlaneLayouts[0].size;
                m_memoryPlaneLayouts[1].rowPitch = chromaWidth * uvBytesPerPixel;
                m_memoryPlaneLayouts[1].size = m_memoryPlaneLayouts[1].rowPitch * chromaHeight;
                m_memoryPlaneLayouts[1].arrayPitch = 0;
                m_memoryPlaneLayouts[1].depthPitch = 0;
                
                // For 3-plane formats (I420, etc.)
                if (m_memoryPlaneCount >= 3 && 
                    m_memoryPlaneLayouts[2].size == 0 && m_memoryPlaneLayouts[2].rowPitch == 0) {
                    // Cb and Cr are separate planes, each single component
                    m_memoryPlaneLayouts[1].rowPitch = chromaWidth * bytesPerPixel;
                    m_memoryPlaneLayouts[1].size = m_memoryPlaneLayouts[1].rowPitch * chromaHeight;
                    
                    m_memoryPlaneLayouts[2].offset = m_memoryPlaneLayouts[1].offset + m_memoryPlaneLayouts[1].size;
                    m_memoryPlaneLayouts[2].rowPitch = chromaWidth * bytesPerPixel;
                    m_memoryPlaneLayouts[2].size = m_memoryPlaneLayouts[2].rowPitch * chromaHeight;
                    m_memoryPlaneLayouts[2].arrayPitch = 0;
                    m_memoryPlaneLayouts[2].depthPitch = 0;
                }
            }
        }
    }

    const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(pImageCreateInfo->format);
    VkImageSubresource subResource = {};
    if (mpInfo == nullptr) {
        m_isLinearImage = (pImageCreateInfo->tiling == VK_IMAGE_TILING_LINEAR);
        if (m_isLinearImage) {
            subResource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[0]);
        }
        return;
    }

    m_isSubsampledX = (mpInfo && mpInfo->planesLayout.secondaryPlaneSubsampledX);
    m_isSubsampledY = (mpInfo && mpInfo->planesLayout.secondaryPlaneSubsampledY);

    // Treat all non 8bpp formats as 16bpp for output to prevent any loss.
    m_is16Bit = (mpInfo->planesLayout.bpp != YCBCRA_8BPP);

    // External/non-owning wrapper (CreateFromExternal) has no VulkanDeviceMemoryImpl
    if (!vulkanDeviceMemory) {
        return;
    }
    VkMemoryPropertyFlags memoryPropertyFlags = vulkanDeviceMemory->GetMemoryPropertyFlags();
    if ((memoryPropertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) {
        return;
    }

    m_isLinearImage = true;
    bool isUnnormalizedRgba = false;
    if (mpInfo && (mpInfo->planesLayout.layout == YCBCR_SINGLE_PLANE_UNNORMALIZED) && !(mpInfo->planesLayout.disjoint)) {
        isUnnormalizedRgba = true;
    }

    if (mpInfo && !isUnnormalizedRgba) {
        switch (mpInfo->planesLayout.layout) {
            case YCBCR_SINGLE_PLANE_UNNORMALIZED:
            case YCBCR_SINGLE_PLANE_INTERLEAVED:
                subResource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
                m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[0]);
                break;
            case YCBCR_SEMI_PLANAR_CBCR_INTERLEAVED:
                subResource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
                m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[0]);
                subResource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
                m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[1]);
                break;
            case YCBCR_PLANAR_CBCR_STRIDE_INTERLEAVED:
            case YCBCR_PLANAR_CBCR_BLOCK_JOINED:
            case YCBCR_PLANAR_STRIDE_PADDED:
                subResource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
                m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[0]);
                subResource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
                m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[1]);
                subResource.aspectMask = VK_IMAGE_ASPECT_PLANE_2_BIT;
                m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[2]);
                break;
            default:
                assert(0);
        }

    } else {
        m_vkDevCtx->GetImageSubresourceLayout(*vkDevCtx, image, &subResource, &m_layouts[0]);
    }
}

VkImageResource::~VkImageResource()
{
    Destroy();
}

// Debug switches for implementation tests of video picture layouts. Each names, by letters, the video
// images it applies to: 'o' decode outputs that are not DPB pictures (the AV1 film-grain outputs
// when the DPB and the output coincide), 'p' decode DPB pictures, 'e' encode DPB pictures.
//   VVS_DEBUG_EXPORT_VIDEO=<letters>: the images are created exportable as OPAQUE_FD
//     (VkExternalMemoryImageCreateInfo); their memory is allocated as usual.
//   VVS_DEBUG_WIDEN_VIDEO=<letters>:<texels>: the images are <texels> wider.
//   VVS_DEBUG_DRM_MODIFIER_LIST=<letters>:<modifier>[,<modifier>...]: the images are created with
//     VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT and the modifier list (hexadecimal, in order of
//     preference), and a format list of the image format and its plane formats.
// Each switch prints one line per image it changes. EXPORT_VIDEO and DRM_MODIFIER_LIST apply only
// where vkGetPhysicalDeviceImageFormatProperties2 reports the image supported with them (the
// export exportable as OPAQUE_FD; of the modifiers, those the query accepts); otherwise the switch
// prints one line and leaves the image as it is.
static bool VideoImageSelected(const char* letters, const VkImageCreateInfo* pImageCreateInfo)
{
    const VkImageUsageFlags usage = pImageCreateInfo->usage;
    for (const char* c = letters; (*c != '\0') && (*c != ':'); c++) {
        if ((*c == 'o') && ((usage & VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR) != 0) &&
            ((usage & VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR) == 0)) {
            return true;
        }
        if ((*c == 'p') && ((usage & VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR) != 0)) {
            return true;
        }
        if ((*c == 'e') && ((usage & VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR) != 0)) {
            return true;
        }
    }
    return false;
}

struct DebugVideoImageInfo {
    VkImageCreateInfo createInfo;
    VkExternalMemoryImageCreateInfo external { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    VkImageDrmFormatModifierListCreateInfoEXT modifierList { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT };
    VkImageFormatListCreateInfo formatList { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
    std::vector<uint64_t> modifiers;
    VkFormat viewFormats[4] {};
};

// Whether the implementation supports *pCreateInfo with the structures in pQueryNext (in front of
// the create info's own chain, which carries the video profile list) and, for an export, exportable
// as handleType.
static bool DebugVideoImageSupported(const VulkanDeviceContext* vkDevCtx, const VkImageCreateInfo* pCreateInfo,
                                     const void* pQueryNext, VkExternalMemoryHandleTypeFlagBits handleType,
                                     VkResult* pResult)
{
    VkPhysicalDeviceImageFormatInfo2 query { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2 };
    query.pNext = pQueryNext;
    query.format = pCreateInfo->format;
    query.type = pCreateInfo->imageType;
    query.tiling = pCreateInfo->tiling;
    query.usage = pCreateInfo->usage;
    query.flags = pCreateInfo->flags;
    VkExternalImageFormatProperties external { VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
    VkImageFormatProperties2 properties { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &external };
    *pResult = vkDevCtx->GetPhysicalDeviceImageFormatProperties2(vkDevCtx->getPhysicalDevice(), &query, &properties);
    if (*pResult != VK_SUCCESS) {
        return false;
    }
    return (handleType == 0) ||
           ((external.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0);
}

// Applies the switches to *pImageCreateInfo; returns the create info to use. The structures of a
// changed create info are never freed: VkImageResource keeps a copy of the create info.
static const VkImageCreateInfo* ApplyDebugVideoImageSwitches(const VulkanDeviceContext* vkDevCtx,
                                                             const VkImageCreateInfo* pImageCreateInfo)
{
    if ((getenv("VVS_DEBUG_EXPORT_VIDEO") == nullptr) && (getenv("VVS_DEBUG_WIDEN_VIDEO") == nullptr) &&
        (getenv("VVS_DEBUG_DRM_MODIFIER_LIST") == nullptr)) {
        return pImageCreateInfo;
    }
    DebugVideoImageInfo& info = *new DebugVideoImageInfo;
    info.createInfo = *pImageCreateInfo;
    bool changed = false;
    if (const char* exportVideo = getenv("VVS_DEBUG_EXPORT_VIDEO")) {
        if (VideoImageSelected(exportVideo, pImageCreateInfo)) {
            VkPhysicalDeviceExternalImageFormatInfo externalQuery { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO };
            externalQuery.pNext = info.createInfo.pNext;
            externalQuery.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
            VkResult queryResult = VK_SUCCESS;
            if (DebugVideoImageSupported(vkDevCtx, &info.createInfo, &externalQuery,
                                         VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, &queryResult)) {
                info.external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
                info.external.pNext = info.createInfo.pNext;
                info.createInfo.pNext = &info.external;
                fprintf(stderr, "[VVS_DEBUG_EXPORT_VIDEO] usage 0x%x %ux%u: exportable as OPAQUE_FD\n",
                        pImageCreateInfo->usage, pImageCreateInfo->extent.width, pImageCreateInfo->extent.height);
                changed = true;
            } else {
                fprintf(stderr, "[VVS_DEBUG_EXPORT_VIDEO] usage 0x%x %ux%u: not supported exportable as OPAQUE_FD "
                                "(vkGetPhysicalDeviceImageFormatProperties2: %d); the image is created as it is\n",
                        pImageCreateInfo->usage, pImageCreateInfo->extent.width, pImageCreateInfo->extent.height,
                        (int)queryResult);
            }
        }
    }
    if (const char* widen = getenv("VVS_DEBUG_WIDEN_VIDEO")) {
        const char* texels = strchr(widen, ':');
        if ((texels != nullptr) && VideoImageSelected(widen, pImageCreateInfo)) {
            info.createInfo.extent.width += (uint32_t)atoi(texels + 1);
            fprintf(stderr, "[VVS_DEBUG_WIDEN_VIDEO] usage 0x%x %ux%u: %u texels wide\n",
                    pImageCreateInfo->usage, pImageCreateInfo->extent.width, pImageCreateInfo->extent.height,
                    info.createInfo.extent.width);
            changed = true;
        }
    }
    if (const char* list = getenv("VVS_DEBUG_DRM_MODIFIER_LIST")) {
        const char* modifiers = strchr(list, ':');
        const bool modifiersEnabled =
            (vkDevCtx->FindRequiredDeviceExtension(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) != nullptr);
        if ((modifiers != nullptr) && VideoImageSelected(list, pImageCreateInfo) && !modifiersEnabled) {
            fprintf(stderr, "[VVS_DEBUG_DRM_MODIFIER_LIST] usage 0x%x: %s is not enabled on this device; "
                            "the image keeps its tiling\n",
                    pImageCreateInfo->usage, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
        } else if ((modifiers != nullptr) && VideoImageSelected(list, pImageCreateInfo)) {
            const bool mutableFormat = ((info.createInfo.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0);
            if (mutableFormat) {
                // VUID-VkImageCreateInfo-tiling-02353
                uint32_t count = 0;
                info.viewFormats[count++] = info.createInfo.format;
                const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(info.createInfo.format);
                if (mpInfo != nullptr) {
                    const uint32_t planes = 1 + mpInfo->planesLayout.numberOfExtraPlanes;
                    for (uint32_t p = 0; (p < planes) && (p < VK_MAX_NUM_IMAGE_PLANES_EXT) && (count < 4); p++) {
                        if ((mpInfo->vkPlaneFormat[p] != VK_FORMAT_UNDEFINED) &&
                            (mpInfo->vkPlaneFormat[p] != info.createInfo.format)) {
                            info.viewFormats[count++] = mpInfo->vkPlaneFormat[p];
                        }
                    }
                }
                info.formatList.viewFormatCount = count;
                info.formatList.pViewFormats = info.viewFormats;
            }
            // The query describes the image as it will be created: DRM-format-modifier tiling, the
            // format list of a mutable-format image and, under EXPORT_VIDEO, the export, whose
            // VkExternalMemoryImageCreateInfo heads the create info's chain and which the query
            // names in VkPhysicalDeviceExternalImageFormatInfo instead.
            const bool exported = (info.external.handleTypes != 0);
            const void* queryChain = exported ? info.external.pNext : info.createInfo.pNext;
            if (mutableFormat) {
                info.formatList.pNext = queryChain;
                queryChain = &info.formatList;
            }
            VkPhysicalDeviceExternalImageFormatInfo externalQuery { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO };
            externalQuery.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
            if (exported) {
                externalQuery.pNext = queryChain;
                queryChain = &externalQuery;
            }
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierQuery { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT };
            modifierQuery.pNext = queryChain;
            modifierQuery.sharingMode = info.createInfo.sharingMode;
            modifierQuery.queueFamilyIndexCount = info.createInfo.queueFamilyIndexCount;
            modifierQuery.pQueueFamilyIndices = info.createInfo.pQueueFamilyIndices;
            VkImageCreateInfo queryInfo = info.createInfo;
            queryInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            uint32_t listed = 0;
            VkResult queryResult = VK_SUCCESS;
            for (const char* m = modifiers + 1; *m != '\0';) {
                char* end = nullptr;
                modifierQuery.drmFormatModifier = strtoull(m, &end, 16);
                listed++;
                if (DebugVideoImageSupported(vkDevCtx, &queryInfo, &modifierQuery,
                                             exported ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
                                                      : (VkExternalMemoryHandleTypeFlagBits)0,
                                             &queryResult)) {
                    info.modifiers.push_back(modifierQuery.drmFormatModifier);
                }
                m = (*end == ',') ? (end + 1) : end;
            }
            if (info.modifiers.empty()) {
                fprintf(stderr, "[VVS_DEBUG_DRM_MODIFIER_LIST] usage 0x%x %ux%u: none of the %u modifiers is "
                                "supported (vkGetPhysicalDeviceImageFormatProperties2: %d); the image keeps its tiling\n",
                        pImageCreateInfo->usage, pImageCreateInfo->extent.width, pImageCreateInfo->extent.height,
                        listed, (int)queryResult);
            } else {
                if (mutableFormat) {
                    info.formatList.pNext = info.createInfo.pNext;
                    info.createInfo.pNext = &info.formatList;
                }
                info.modifierList.drmFormatModifierCount = (uint32_t)info.modifiers.size();
                info.modifierList.pDrmFormatModifiers = info.modifiers.data();
                info.modifierList.pNext = info.createInfo.pNext;
                info.createInfo.pNext = &info.modifierList;
                info.createInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                fprintf(stderr, "[VVS_DEBUG_DRM_MODIFIER_LIST] usage 0x%x %ux%u layers %u: %u of %u modifiers\n",
                        pImageCreateInfo->usage, pImageCreateInfo->extent.width, pImageCreateInfo->extent.height,
                        pImageCreateInfo->arrayLayers, info.modifierList.drmFormatModifierCount, listed);
                changed = true;
            }
        }
    }
    return changed ? &info.createInfo : pImageCreateInfo;
}

// VVS_DEBUG_SPARSE_VIDEO=<letters> creates video pictures with VK_IMAGE_CREATE_SPARSE_BINDING_BIT
// and binds their memory with vkQueueBindSparse (one opaque bind of the whole memory requirement)
// on queue 0 of their video queue family, which must support sparse binding: 'i' the encoder's
// input pictures (VIDEO_ENCODE_SRC), 'p' the encoder's DPB pictures (VIDEO_ENCODE_DPB), 'd' the
// decoder's output and DPB pictures (VIDEO_DECODE_DST/DPB). With 'r' as well, each page of the
// image (the memory requirement's alignment) is bound by its own opaque bind, in reverse: page k of
// the image to page n-1-k of the memory. The device enables every supported core feature,
// sparseBinding included.
static bool SparseVideoImage(const VkImageCreateInfo* pImageCreateInfo)
{
    const char* const selection = getenv("VVS_DEBUG_SPARSE_VIDEO");
    if (selection == nullptr) {
        return false;
    }
    VkImageUsageFlags usage = 0;
    if (strchr(selection, 'i') != nullptr) {
        usage |= VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
    }
    if (strchr(selection, 'p') != nullptr) {
        usage |= VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR;
    }
    if (strchr(selection, 'd') != nullptr) {
        usage |= VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
    }
    return (pImageCreateInfo->usage & usage) != 0;
}

static VkResult BindSparseVideoImage(const VulkanDeviceContext* vkDevCtx, const VkImageCreateInfo& createInfo,
                                     VkImage image, VkDeviceMemory memory, VkDeviceSize size, VkDeviceSize pageSize)
{
    const char* const selection = getenv("VVS_DEBUG_SPARSE_VIDEO");
    const bool reversePages = (selection != nullptr) && (strchr(selection, 'r') != nullptr) && (pageSize != 0) &&
                              ((size % pageSize) == 0);
    const bool encode = (createInfo.usage & (VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR |
                                             VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR)) != 0;
    const int32_t family = encode ? vkDevCtx->GetVideoEncodeQueueFamilyIdx() : vkDevCtx->GetVideoDecodeQueueFamilyIdx();
    uint32_t familyCount = 0;
    vkDevCtx->GetPhysicalDeviceQueueFamilyProperties(vkDevCtx->getPhysicalDevice(), &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkDevCtx->GetPhysicalDeviceQueueFamilyProperties(vkDevCtx->getPhysicalDevice(), &familyCount, families.data());
    if ((family < 0) || (uint32_t(family) >= familyCount) ||
        ((families[family].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) == 0)) {
        fprintf(stderr, "VVS_DEBUG_SPARSE_VIDEO: queue family %d has no sparse binding\n", family);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    std::vector<VkSparseMemoryBind> binds(1);
    binds[0].resourceOffset = 0;
    binds[0].size = size;
    binds[0].memory = memory;
    binds[0].memoryOffset = 0;
    if (reversePages) {
        const VkDeviceSize pages = size / pageSize;
        binds.resize(pages);
        for (VkDeviceSize k = 0; k < pages; k++) {
            binds[k].resourceOffset = k * pageSize;
            binds[k].size = pageSize;
            binds[k].memory = memory;
            binds[k].memoryOffset = (pages - 1 - k) * pageSize;
            binds[k].flags = 0;
        }
    }
    VkSparseImageOpaqueMemoryBindInfo opaque { image, uint32_t(binds.size()), binds.data() };
    VkBindSparseInfo bindInfo { VK_STRUCTURE_TYPE_BIND_SPARSE_INFO };
    bindInfo.imageOpaqueBindCount = 1;
    bindInfo.pImageOpaqueBinds = &opaque;
    VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    VkResult result = vkDevCtx->CreateFence(*vkDevCtx, &fenceInfo, nullptr, &fence);
    if (result != VK_SUCCESS) {
        return result;
    }
    {
        VulkanDeviceContext::MtQueueMutex queue(vkDevCtx, encode ? VulkanDeviceContext::ENCODE : VulkanDeviceContext::DECODE, 0);
        result = vkDevCtx->QueueBindSparse(queue, 1, &bindInfo, fence);
    }
    if (result == VK_SUCCESS) {
        result = vkDevCtx->WaitForFences(*vkDevCtx, 1, &fence, VK_TRUE, UINT64_MAX);
    }
    vkDevCtx->DestroyFence(*vkDevCtx, fence, nullptr);
    fprintf(stderr, "VVS_DEBUG_SPARSE_VIDEO: %s image %ux%u format %d usage 0x%x flags 0x%x, %llu bytes bound on queue family %d (%u binds, alignment %llu): %d\n",
            encode ? ((createInfo.usage & VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR) ? "encode dpb" : "encode input") : "decode",
            createInfo.extent.width, createInfo.extent.height, createInfo.format,
            createInfo.usage, createInfo.flags, (unsigned long long)size, family, uint32_t(binds.size()),
            (unsigned long long)pageSize, result);
    return result;
}

// Whether the implementation requires image to be bound to a dedicated allocation
// (VkMemoryDedicatedRequirements::requiresDedicatedAllocation, VUID-vkBindImageMemory-image-01445): Mesa
// RADV requires it for every image that may be shared, such as one created for export.
static bool RequiresDedicatedAllocation(const VulkanDeviceContext* vkDevCtx, VkDevice device, VkImage image)
{
    VkMemoryDedicatedRequirements dedicatedRequirements{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicatedRequirements};
    const VkImageMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, nullptr, image};
    vkDevCtx->GetImageMemoryRequirements2(device, &info, &requirements);
    return dedicatedRequirements.requiresDedicatedAllocation == VK_TRUE;
}

VkResult VkImageResource::Create(const VulkanDeviceContext* vkDevCtx,
                                 const VkImageCreateInfo* pImageCreateInfo,
                                 VkMemoryPropertyFlags memoryPropertyFlags,
                                 VkSharedBaseObj<VkImageResource>& imageResource)
{
    pImageCreateInfo = ApplyDebugVideoImageSwitches(vkDevCtx, pImageCreateInfo);
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;

    VkDevice device = vkDevCtx->getDevice();
    VkImage image = VK_NULL_HANDLE;

    do {

        VkImageCreateInfo createInfo = *pImageCreateInfo;
        const bool sparse = SparseVideoImage(pImageCreateInfo);
        if (sparse) {
            createInfo.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT;
        }
        result = vkDevCtx->CreateImage(device, &createInfo, nullptr, &image);
        if (result != VK_SUCCESS) {
            if (getenv("VVS_DEBUG_DRM_MODIFIER_LIST") != nullptr) {
                fprintf(stderr, "[VVS_DEBUG_DRM_MODIFIER_LIST] vkCreateImage: %d\n", (int)result);
            }
            assert(!"CreateImage Failed!");
            break;
        }
        if ((pImageCreateInfo->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) &&
            (getenv("VVS_DEBUG_DRM_MODIFIER_LIST") != nullptr)) {
            PFN_vkGetImageDrmFormatModifierPropertiesEXT getModifier =
                (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkDevCtx->GetDeviceProcAddr(
                    device, "vkGetImageDrmFormatModifierPropertiesEXT");
            VkImageDrmFormatModifierPropertiesEXT modifier { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT };
            const VkResult r = (getModifier != nullptr) ? getModifier(device, image, &modifier) : VK_ERROR_EXTENSION_NOT_PRESENT;
            fprintf(stderr, "[VVS_DEBUG_DRM_MODIFIER_LIST] usage 0x%x: modifier 0x%llx (%d GOBs), result %d\n",
                    pImageCreateInfo->usage, (unsigned long long)modifier.drmFormatModifier,
                    1 << (int)(modifier.drmFormatModifier & 0xf), (int)r);
        }

        VkMemoryRequirements memoryRequirements = { };
        vkDevCtx->GetImageMemoryRequirements(device, image, &memoryRequirements);

        // Allocate memory for the image: its own allocation where the implementation requires one.
        VkMemoryDedicatedAllocateInfo dedicatedInfo{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicatedInfo.image = image;
        const bool dedicated = !sparse && RequiresDedicatedAllocation(vkDevCtx, device, image);
        VkSharedBaseObj<VulkanDeviceMemoryImpl> vkDeviceMemory;
        result = VulkanDeviceMemoryImpl::CreateWithExport(vkDevCtx,
                                                          memoryRequirements,
                                                          memoryPropertyFlags,
                                                          dedicated ? &dedicatedInfo : nullptr,
                                                          nullptr,  // pInitializeMemory
                                                          0ULL,     // initializeMemorySize
                                                          false,    // clearMemory
                                                          vkDeviceMemory);
        if (result != VK_SUCCESS) {
            assert(!"Create Memory Failed!");
            break;
        }

        VkDeviceSize imageOffset = 0;
        if (sparse) {
            result = BindSparseVideoImage(vkDevCtx, createInfo, image, *vkDeviceMemory, memoryRequirements.size,
                                          memoryRequirements.alignment);
        } else {
            result = vkDevCtx->BindImageMemory(device, image, *vkDeviceMemory, imageOffset);
        }
        if (result != VK_SUCCESS) {
            assert(!"BindImageMemory Failed!");
            break;
        }

        imageResource = std::shared_ptr<VkImageResource>(new VkImageResource(vkDevCtx,
                                            &createInfo,
                                            image,
                                            imageOffset,
                                            memoryRequirements.size,
                                            vkDeviceMemory));
        if (imageResource == nullptr) {
            break;
        }
        return result;

    } while (0);

    if (device != VK_NULL_HANDLE) {

        if (image != VK_NULL_HANDLE) {
            vkDevCtx->DestroyImage(device, image, nullptr);
        }
    }

    return result;
}

VkResult VkImageResource::CreateExportable(const VulkanDeviceContext* vkDevCtx,
                                           const VkImageCreateInfo* pImageCreateInfo,
                                           VkMemoryPropertyFlags memoryPropertyFlags,
                                           VkExternalMemoryHandleTypeFlags exportHandleTypes,
                                           uint64_t drmFormatModifier,
                                           VkSharedBaseObj<VkImageResource>& imageResource)
{
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;

    VkDevice device = vkDevCtx->getDevice();
    VkImage image = VK_NULL_HANDLE;

    // Build modified image create info with external memory and DRM format modifier
    VkImageCreateInfo modifiedImageInfo = *pImageCreateInfo;

    // Setup DRM format modifier if specified
    VkImageDrmFormatModifierListCreateInfoEXT drmModList{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
    VkExternalMemoryImageCreateInfo extMemImageInfo{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};

    // For MUTABLE_FORMAT_BIT with DRM modifiers, we need VkImageFormatListCreateInfo
    // Include the main format plus plane formats for YCbCr
    VkFormat viewFormats[4] = {};
    uint32_t viewFormatCount = 0;
    VkImageFormatListCreateInfo formatList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};

    // Check if DRM format modifier should be used:
    // - UINT64_MAX = sentinel for "no DRM modifier, use VK_IMAGE_TILING_OPTIMAL with opaque FD"
    // - DMA_BUF handle type requires DRM format modifier (modifier 0 = LINEAR is valid)
    // - Or explicit non-zero modifier was specified
    bool useDrmModifier = (drmFormatModifier != UINT64_MAX) &&
                          ((exportHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) ||
                           (drmFormatModifier != 0));
    
    if (useDrmModifier || exportHandleTypes != 0) {
        extMemImageInfo.handleTypes = exportHandleTypes;

        if (useDrmModifier) {
            // Use DRM format modifier tiling (modifier 0 = DRM_FORMAT_MOD_LINEAR)
            modifiedImageInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            drmModList.drmFormatModifierCount = 1;
            drmModList.pDrmFormatModifiers = &drmFormatModifier;

            // If MUTABLE_FORMAT_BIT is set, we need VkImageFormatListCreateInfo
            // per VUID-VkImageCreateInfo-tiling-02353
            if (pImageCreateInfo->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) {
                // Include the main format
                viewFormats[viewFormatCount++] = pImageCreateInfo->format;
                
                // For multi-planar YCbCr, also include plane formats from vkPlaneFormat[]
                const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(pImageCreateInfo->format);
                if (mpInfo && mpInfo->planesLayout.numberOfExtraPlanes > 0) {
                    // Add plane formats for NV12/NV21 (R8, RG8) or planar (R8, R8, R8) etc.
                    // Plane formats are in vkPlaneFormat[0..numberOfPlanes-1]
                    const uint32_t numPlanes = 1 + mpInfo->planesLayout.numberOfExtraPlanes;
                    for (uint32_t p = 0; p < numPlanes && p < VK_MAX_NUM_IMAGE_PLANES_EXT; ++p) {
                        if (mpInfo->vkPlaneFormat[p] != VK_FORMAT_UNDEFINED &&
                            mpInfo->vkPlaneFormat[p] != pImageCreateInfo->format) {
                            viewFormats[viewFormatCount++] = mpInfo->vkPlaneFormat[p];
                        }
                    }
                }
                
                formatList.viewFormatCount = viewFormatCount;
                formatList.pViewFormats = viewFormats;
                
                // Build pNext chain: formatList -> drmModList -> extMemImageInfo -> original pNext
                formatList.pNext = &drmModList;
                drmModList.pNext = &extMemImageInfo;
                extMemImageInfo.pNext = pImageCreateInfo->pNext;
                modifiedImageInfo.pNext = &formatList;
            } else {
                // No MUTABLE_FORMAT_BIT - no format list needed
                // Build pNext chain: drmModList -> extMemImageInfo -> original pNext
                drmModList.pNext = &extMemImageInfo;
                extMemImageInfo.pNext = pImageCreateInfo->pNext;
                modifiedImageInfo.pNext = &drmModList;
            }
        } else {
            // Just add external memory info
            extMemImageInfo.pNext = pImageCreateInfo->pNext;
            modifiedImageInfo.pNext = &extMemImageInfo;
        }
    }

    do {
        result = vkDevCtx->CreateImage(device, &modifiedImageInfo, nullptr, &image);
        if (result != VK_SUCCESS) {
            LOG_S_ERROR << "[VkImageResource] CreateImage FAILED: result=" << result
                      << " format=" << modifiedImageInfo.format
                      << " extent=" << modifiedImageInfo.extent.width << "x" << modifiedImageInfo.extent.height
                      << " tiling=" << modifiedImageInfo.tiling
                      << " usage=0x" << std::hex << modifiedImageInfo.usage << std::dec
                      << " flags=0x" << std::hex << modifiedImageInfo.flags << std::dec
                      << " drmMod=0x" << std::hex << drmFormatModifier << std::dec
                      << " exportHandle=0x" << std::hex << exportHandleTypes << std::dec
                      << std::endl;
            break;
        }

        // Query the actual DRM format modifier used by the driver
        uint64_t actualDrmModifier = 0;
        uint32_t memoryPlaneCount = 1;  // Default for non-DRM images
        if (modifiedImageInfo.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
            VkImageDrmFormatModifierPropertiesEXT modProps{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
            // Use PFN from device context (inherits from VkInterfaceFunctions)
            PFN_vkGetImageDrmFormatModifierPropertiesEXT pfnGetDrmMod =
                (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkDevCtx->GetDeviceProcAddr(device, "vkGetImageDrmFormatModifierPropertiesEXT");
            if (pfnGetDrmMod) {
                VkResult modResult = pfnGetDrmMod(device, image, &modProps);
                if (modResult == VK_SUCCESS) {
                    actualDrmModifier = modProps.drmFormatModifier;
                    // Warn if the driver returns DRM_FORMAT_MOD_INVALID — indicates a driver bug
                    if (actualDrmModifier == ((1ULL << 56) - 1)) {
                        LOG_S_WARN << "[VkImageResource] vkGetImageDrmFormatModifierPropertiesEXT "
                                  << "returned DRM_FORMAT_MOD_INVALID — using requested modifier 0x"
                                  << std::hex << drmFormatModifier << std::dec << std::endl;
                        actualDrmModifier = drmFormatModifier;
                    }
                } else {
                    actualDrmModifier = drmFormatModifier;
                }
            } else {
                actualDrmModifier = drmFormatModifier; // Fallback to requested value
            }

            // Query plane count from format modifier properties
            // For now, assume same as color plane count (YCbCr formats typically pack in 1-3 memory planes)
            const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(pImageCreateInfo->format);
            if (mpInfo) {
                memoryPlaneCount = 1 + mpInfo->planesLayout.numberOfExtraPlanes;
            }
        }

        VkMemoryRequirements memoryRequirements = { };
        vkDevCtx->GetImageMemoryRequirements(device, image, &memoryRequirements);

        // Build export memory allocate info
        VkExportMemoryAllocateInfo exportMemInfo{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exportMemInfo.handleTypes = exportHandleTypes;

        // Query whether the export handle type requires dedicated allocation
        // (VUID-VkMemoryAllocateInfo-pNext-00639). DMA-BUF on NVIDIA typically
        // reports VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT.
        VkMemoryDedicatedAllocateInfo dedicatedInfo{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicatedInfo.image = image;
        if (exportHandleTypes != 0) {
            VkPhysicalDeviceExternalImageFormatInfo extImageFormatInfo{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
            extImageFormatInfo.handleType = static_cast<VkExternalMemoryHandleTypeFlagBits>(exportHandleTypes);

            // Per VUID-VkPhysicalDeviceImageFormatInfo2-tiling-02249:
            // when tiling is VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, the
            // pNext chain must include VkPhysicalDeviceImageDrmFormatModifierInfoEXT
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModInfo{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
            drmModInfo.drmFormatModifier = actualDrmModifier;
            drmModInfo.sharingMode = modifiedImageInfo.sharingMode;
            drmModInfo.queueFamilyIndexCount = modifiedImageInfo.queueFamilyIndexCount;
            drmModInfo.pQueueFamilyIndices = modifiedImageInfo.pQueueFamilyIndices;

            // Per VUID-VkPhysicalDeviceImageFormatInfo2-tiling-02313:
            // when tiling is DRM_FORMAT_MODIFIER_EXT and MUTABLE_FORMAT_BIT is
            // set, the chain must also include VkImageFormatListCreateInfo with
            // non-zero viewFormatCount. Build a separate copy for the query
            // (the image creation formatList has other structs chained in pNext).
            VkImageFormatListCreateInfo queryFormatList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
            if (modifiedImageInfo.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
                if ((modifiedImageInfo.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
                    viewFormatCount > 0) {
                    queryFormatList.viewFormatCount = viewFormatCount;
                    queryFormatList.pViewFormats = viewFormats;
                    drmModInfo.pNext = &queryFormatList;
                }
                extImageFormatInfo.pNext = &drmModInfo;
            }

            VkPhysicalDeviceImageFormatInfo2 imageFormatQuery{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
            imageFormatQuery.format = modifiedImageInfo.format;
            imageFormatQuery.type = modifiedImageInfo.imageType;
            imageFormatQuery.tiling = modifiedImageInfo.tiling;
            imageFormatQuery.usage = modifiedImageInfo.usage;
            imageFormatQuery.flags = modifiedImageInfo.flags;
            imageFormatQuery.pNext = &extImageFormatInfo;

            VkExternalImageFormatProperties extImageFormatProps{
                VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 imageFormatProps{
                VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            imageFormatProps.pNext = &extImageFormatProps;

            VkResult queryResult = vkDevCtx->GetPhysicalDeviceImageFormatProperties2(
                vkDevCtx->getPhysicalDevice(), &imageFormatQuery, &imageFormatProps);
            if (queryResult == VK_SUCCESS &&
                (extImageFormatProps.externalMemoryProperties.externalMemoryFeatures &
                 VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) {
                exportMemInfo.pNext = &dedicatedInfo;
            }
        }
        if ((exportMemInfo.pNext == nullptr) && RequiresDedicatedAllocation(vkDevCtx, device, image)) {
            exportMemInfo.pNext = &dedicatedInfo;
        }

        // Allocate memory with export capabilities
        VkSharedBaseObj<VulkanDeviceMemoryImpl> vkDeviceMemory;
        result = VulkanDeviceMemoryImpl::CreateWithExport(vkDevCtx,
                                                          memoryRequirements,
                                                          memoryPropertyFlags,
                                                          (exportHandleTypes != 0) ? static_cast<const void*>(&exportMemInfo)
                                                                                   : exportMemInfo.pNext,
                                                          nullptr,  // pInitializeMemory
                                                          0ULL,     // initializeMemorySize
                                                          false,    // clearMemory
                                                          vkDeviceMemory);
        if (result != VK_SUCCESS) {
            assert(!"Create Memory Failed!");
            break;
        }

        VkDeviceSize imageOffset = 0;
        result = vkDevCtx->BindImageMemory(device, image, *vkDeviceMemory, imageOffset);
        if (result != VK_SUCCESS) {
            assert(!"BindImageMemory Failed!");
            break;
        }

        imageResource = std::shared_ptr<VkImageResource>(new VkImageResource(vkDevCtx,
                                            &modifiedImageInfo,
                                            image,
                                            imageOffset,
                                            memoryRequirements.size,
                                            vkDeviceMemory,
                                            actualDrmModifier,
                                            memoryPlaneCount));
        if (imageResource == nullptr) {
            break;
        }
        return result;

    } while (0);

    if (device != VK_NULL_HANDLE) {
        if (image != VK_NULL_HANDLE) {
            vkDevCtx->DestroyImage(device, image, nullptr);
        }
    }

    return result;
}

bool VkImageResource::IsExportable() const
{
    return m_vulkanDeviceMemory && m_vulkanDeviceMemory->IsExportable();
}

bool VkImageResource::GetMemoryPlaneLayout(uint32_t planeIndex, VkSubresourceLayout& layout) const
{
    if (!m_usesDrmFormatModifier || planeIndex >= m_memoryPlaneCount || planeIndex >= 4) {
        return false;
    }
    layout = m_memoryPlaneLayouts[planeIndex];
    return true;
}

#ifdef _WIN32
VkResult VkImageResource::ExportNativeHandle(VkExternalMemoryHandleTypeFlagBits handleType, void** outHandle) const
{
    if (!m_vulkanDeviceMemory) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return m_vulkanDeviceMemory->ExportNativeHandle(handleType, outHandle);
}
#else
VkResult VkImageResource::ExportNativeHandle(VkExternalMemoryHandleTypeFlagBits handleType, int* outHandle) const
{
    if (!m_vulkanDeviceMemory) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return m_vulkanDeviceMemory->ExportNativeHandle(handleType, outHandle);
}
#endif

uint32_t VkImageResource::GetMemoryTypeIndex() const
{
    if (!m_vulkanDeviceMemory) {
        return 0;
    }
    return m_vulkanDeviceMemory->GetMemoryTypeIndex();
}

VkResult VkImageResource::CreateFromExternal(const VulkanDeviceContext* vkDevCtx,
                                              VkImage image,
                                              VkDeviceMemory memory,
                                              const VkImageCreateInfo* pImageCreateInfo,
                                              VkSharedBaseObj<VkImageResource>& imageResource)
{
    // Create a non-owning wrapper: the caller owns the VkImage and VkDeviceMemory.
    // When this VkImageResource is destroyed, it will NOT destroy the VkImage or free the memory.

    VkSharedBaseObj<VulkanDeviceMemoryImpl> nullMemory; // no memory object (non-owning)

    VkImageResource* pImageResource = new VkImageResource(
        vkDevCtx, pImageCreateInfo,
        image,
        0,    // imageOffset
        0,    // imageSize (not known for external, not needed for non-owning)
        nullMemory,
        0,    // drmFormatModifier (not queried for external)
        0     // memoryPlaneCount (not queried for external)
    );

    if (pImageResource == nullptr) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    // Mark as non-owning so Destroy() won't call vkDestroyImage
    pImageResource->m_ownsResources = false;

    imageResource.reset(pImageResource);
    return VK_SUCCESS;
}

VkResult VkImageResource::CreateFromImport(const VulkanDeviceContext* vkDevCtx,
                                            VkImage image,
                                            VkDeviceMemory memory,
                                            VkDeviceSize memorySize,
                                            const VkImageCreateInfo* pImageCreateInfo,
                                            VkSharedBaseObj<VkImageResource>& imageResource)
{
    // Wrap the imported memory in VulkanDeviceMemoryImpl so it gets freed
    // when the VkImageResource ref-count drops to zero.
    VkSharedBaseObj<VulkanDeviceMemoryImpl> deviceMemory;
    if (memory != VK_NULL_HANDLE) {
        deviceMemory = std::make_shared<VulkanDeviceMemoryImpl>(vkDevCtx, memory, memorySize);
    }

    VkImageResource* pImageResource = new VkImageResource(
        vkDevCtx, pImageCreateInfo,
        image,
        0,           // imageOffset
        memorySize,
        deviceMemory,
        0,           // drmFormatModifier
        0            // memoryPlaneCount
    );

    if (pImageResource == nullptr) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    // Owning — Destroy() will call vkDestroyImage and the memory impl will vkFreeMemory
    pImageResource->m_ownsResources = true;

    imageResource.reset(pImageResource);
    return VK_SUCCESS;
}

void VkImageResource::Destroy()
{
    assert(m_vkDevCtx != nullptr);

    if (m_ownsResources) {
        if (m_image != VK_NULL_HANDLE) {
            m_vkDevCtx->DestroyImage(*m_vkDevCtx, m_image, nullptr);
        }
    }
    // Always clear handles regardless of ownership
    m_image = VK_NULL_HANDLE;

    m_vulkanDeviceMemory = nullptr;
    m_vkDevCtx = nullptr;
}

// Overload without planeUsageOverride - calls the full version with 0
VkResult VkImageResourceView::Create(const VulkanDeviceContext* vkDevCtx,
                                     VkSharedBaseObj<VkImageResource>& imageResource,
                                     VkImageSubresourceRange &imageSubresourceRange,
                                     VkSharedBaseObj<VkImageResourceView>& imageResourceView)
{
    return Create(vkDevCtx, imageResource, imageSubresourceRange, 0, imageResourceView);
}

// Full version with optional planeUsageOverride for storage-compatible plane views
VkResult VkImageResourceView::Create(const VulkanDeviceContext* vkDevCtx,
                                     VkSharedBaseObj<VkImageResource>& imageResource,
                                     VkImageSubresourceRange &imageSubresourceRange,
                                     VkImageUsageFlags planeUsageOverride,
                                     VkSharedBaseObj<VkImageResourceView>& imageResourceView)
{
    VkDevice device = vkDevCtx->getDevice();
    VkImageView  imageViews[4];
    uint32_t numViews = 0;
    uint32_t numPlanes = 0;
    VkImageViewCreateInfo viewInfo = VkImageViewCreateInfo();
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.pNext = nullptr;
    viewInfo.image = imageResource->GetImage();
    viewInfo.viewType = (imageSubresourceRange.layerCount > 1) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = imageResource->GetImageCreateInfo().format;
    viewInfo.components = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    viewInfo.subresourceRange = imageSubresourceRange;
    viewInfo.flags = 0;

    const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(viewInfo.format);
    const VkImageCreateInfo& imageCreateInfo = imageResource->GetImageCreateInfo();

    // For multi-planar formats with planeUsageOverride, skip the combined view (index 0)
    // as the combined format may not support the requested usage (e.g., STORAGE).
    // Use the YCbCr overload of Create() when both combined and plane views are needed.
    bool skipCombinedView = (mpInfo != nullptr) && (planeUsageOverride != 0);

    VkImageViewUsageCreateInfo usageCreateInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usageCreateInfo.pNext = nullptr;
    usageCreateInfo.usage = planeUsageOverride;

    // A view may only be created over an image whose usage includes at least
    // one view-compatible bit (VUID-VkImageViewCreateInfo-image-04441).
    // TRANSFER_SRC/DST are NOT among them, so a transfer-only image -- e.g. a
    // staging copy source supplied by a caller, or a host-visible read-back
    // target such as the encoder's --psnr reconstruction copy, consumed
    // solely through its raw VkImage by vkCmdCopyImage and barriers -- gets
    // no view at all, neither the combined view nor the plane views below,
    // rather than an invalid one.
    static const VkImageUsageFlags kViewCompatibleUsage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
        VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR |
        VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR |
        VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR |
        VK_IMAGE_USAGE_VIDEO_ENCODE_QUANTIZATION_DELTA_MAP_BIT_KHR |
        VK_IMAGE_USAGE_VIDEO_ENCODE_EMPHASIS_MAP_BIT_KHR;
    const bool imageHasViewUsage = ((imageCreateInfo.usage & kViewCompatibleUsage) != 0);
    if (!imageHasViewUsage) {
        skipCombinedView = true;
    }

    if (!skipCombinedView) {
        if (mpInfo) {
            VkImageUsageFlags combinedUsage = imageCreateInfo.usage;
            combinedUsage &= ~(VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
            if (combinedUsage == 0) {
                skipCombinedView = true;
            } else {
                usageCreateInfo.usage = combinedUsage;
                viewInfo.pNext = &usageCreateInfo;
            }
        }
    }

    if (!skipCombinedView) {
        VkResult result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
        if (result != VK_SUCCESS) {
            return result;
        }
        numViews++;
        viewInfo.pNext = nullptr;
    } else {
        // Set placeholder for combined view
        imageViews[numViews] = VK_NULL_HANDLE;
        numViews++;
    }

    // Reset usage for plane views
    usageCreateInfo.usage = planeUsageOverride;

    if (mpInfo) { // Is this a YCbCr format

        // Per-plane formats (R8, RG8, etc.) don't support video decode/encode format features.
        // Strip those usage bits for plane views via VkImageViewUsageCreateInfo.
        VkImageViewUsageCreateInfo planeUsageCreateInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        if (planeUsageOverride != 0) {
            planeUsageCreateInfo.usage = planeUsageOverride;
        } else {
            VkImageUsageFlags planeUsage = imageCreateInfo.usage;
            planeUsage &= ~(VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_DECODE_SRC_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_ENCODE_DST_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR);
            planeUsageCreateInfo.usage = planeUsage;
        }
        planeUsageCreateInfo.pNext = nullptr;

        // A per-plane view reinterprets the image as a different format
        // (R8, R8G8, ...), which the image must have been created mutable to
        // permit (VUID-VkImageViewCreateInfo-image-01762). For an image this
        // library allocated that always holds; for one handed in by a caller
        // -- a dma_buf import, where the EXPORTER chose the create flags --
        // it usually does not, and requesting plane views would be invalid.
        // Skip them and keep the combined view, which is all the encode path
        // reads anyway.
        const bool planeViewsPermitted =
            (imageCreateInfo.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0;

        // Skip per-plane views when usage is zero (video-only images like DPB)
        // or the image is transfer-only (see kViewCompatibleUsage above)
        if ((planeUsageCreateInfo.usage != 0) && planeViewsPermitted && imageHasViewUsage) {
            viewInfo.pNext = &planeUsageCreateInfo;

            // Per-plane views are bound as storage images to the YCbCr compute filter,
            // whose generated GLSL declares them image2DArray and addresses them with
            // ivec3(pos, layer). A view's type must match the Dim/Arrayed operands of
            // the shader's OpTypeImage (VUID-vkCmdDispatch-viewType-07752), so a
            // single-layer plane view has to be an ARRAY view of one layer.
            //
            // The 7-argument overload of this function sets the same type on its
            // per-plane views, for the same reason (see the matching comment there).
            //
            // The combined view above is a separate case: its type follows layerCount,
            // because it is also consumed as a sampled image by the presentation and
            // decoder paths, where a 2D view is what is wanted.
            viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;

            // Create separate image views for Y and CbCr planes
            viewInfo.format = mpInfo->vkPlaneFormat[numPlanes];
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT << numPlanes;

            VkResult result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
            if (result != VK_SUCCESS) {
                return result;
            }
            numViews++;
            numPlanes++;

            if (mpInfo->planesLayout.numberOfExtraPlanes > 0) {
                viewInfo.format = mpInfo->vkPlaneFormat[numPlanes];
                viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT << numPlanes;
                result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
                if (result != VK_SUCCESS) {
                    return result;
                }
                numViews++;
                numPlanes++;

                if (mpInfo->planesLayout.numberOfExtraPlanes > 1) {
                    viewInfo.format = mpInfo->vkPlaneFormat[numPlanes];
                    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT << numPlanes;
                    result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
                    if (result != VK_SUCCESS) {
                        return result;
                    }
                    numViews++;
                    numPlanes++;
                }
            }
        }
        // Reset pNext after plane views are created
        viewInfo.pNext = nullptr;
    } else {

        // Is this a plane of YCbCr format

        const VkImageAspectFlags yCbCrAspectMask =
                imageSubresourceRange.aspectMask & (VK_IMAGE_ASPECT_PLANE_0_BIT |
                                                    VK_IMAGE_ASPECT_PLANE_1_BIT |
                                                    VK_IMAGE_ASPECT_PLANE_2_BIT);

        while (yCbCrAspectMask != 0) {

            // possible Single Plane
            bool possibleSinglePlane = false;

            // Handle the Y only and CbCr only images
            switch(viewInfo.format) {
            case VK_FORMAT_R8_UNORM:
            case VK_FORMAT_R16_UNORM:
            case VK_FORMAT_R10X6_UNORM_PACK16:
            case VK_FORMAT_R12X4_UNORM_PACK16:
            case VK_FORMAT_R8G8_UNORM:
            case VK_FORMAT_R16G16_UNORM:
            case VK_FORMAT_R32_UINT:
            case VK_FORMAT_R8_SINT:
            case VK_FORMAT_R8G8_SINT:
                possibleSinglePlane = true;
                break;
            default:
                break;
            }

            if (!possibleSinglePlane) {
                break;
            }

            for (uint32_t planeNum = 0; planeNum < 3; planeNum++) {
                if (yCbCrAspectMask & (VK_IMAGE_ASPECT_PLANE_0_BIT << planeNum)) {
                    numPlanes++;
                }
            }

            // Is this a single plane?
            if (numPlanes > 1) {
                // It is not a single plane.
                // Reset the plane count to 0.
                numPlanes = 0;
            }

            break;
        }
        
        // For regular single-plane formats (RGBA, etc.) that didn't match the YCbCr plane
        // handling above, set numPlanes = 1 since there's effectively one color plane
        if (numPlanes == 0) {
            numPlanes = 1;
        }

        // The compute filter binds an image's planes through GetPlaneImageView() and declares
        // every plane binding image2DArray, which the bound view's type must match
        // (VUID-vkCmdDispatch-viewType-07752). A multi-planar image's plane views are 2D_ARRAY
        // views (above); a single-layer single-plane storage image, whose combined view is
        // VK_IMAGE_VIEW_TYPE_2D, gets a 2D_ARRAY view of its one layer as its plane view.
        if ((numViews == 1) && (imageViews[0] != VK_NULL_HANDLE) && (viewInfo.viewType == VK_IMAGE_VIEW_TYPE_2D) &&
            ((imageCreateInfo.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0)) {
            VkImageViewCreateInfo planeViewInfo = viewInfo;
            planeViewInfo.pNext = nullptr;
            planeViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            VkResult result = vkDevCtx->CreateImageView(device, &planeViewInfo, nullptr, &imageViews[numViews]);
            if (result != VK_SUCCESS) {
                vkDevCtx->DestroyImageView(device, imageViews[0], nullptr);
                return result;
            }
            numViews++;
        }
    }

    imageResourceView = std::shared_ptr<VkImageResourceView>(new VkImageResourceView(vkDevCtx, imageResource,
                                                numViews, numPlanes,
                                                imageViews, imageSubresourceRange));

    return VK_SUCCESS;
}

// Full version with YCbCr sampler conversion support
// Creates both storage-compatible plane views AND a sampled combined view with YCbCr conversion
VkResult VkImageResourceView::Create(const VulkanDeviceContext* vkDevCtx,
                                     VkSharedBaseObj<VkImageResource>& imageResource,
                                     VkImageSubresourceRange &imageSubresourceRange,
                                     VkImageUsageFlags planeUsageOverride,
                                     VkSamplerYcbcrConversion ycbcrConversion,
                                     VkImageUsageFlags combinedViewUsage,
                                     VkSharedBaseObj<VkImageResourceView>& imageResourceView)
{
    VkDevice device = vkDevCtx->getDevice();
    VkImageView  imageViews[4] = {VK_NULL_HANDLE};
    uint32_t numViews = 0;
    uint32_t numPlanes = 0;
    
    VkImageViewCreateInfo viewInfo = VkImageViewCreateInfo();
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.pNext = nullptr;
    viewInfo.image = imageResource->GetImage();
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;  // Combined view is always 2D for display
    viewInfo.format = imageResource->GetImageCreateInfo().format;
    viewInfo.components = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    viewInfo.subresourceRange = imageSubresourceRange;
    viewInfo.subresourceRange.layerCount = 1;  // Combined view uses single layer
    viewInfo.flags = 0;

    const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(viewInfo.format);

    // A multi-planar format has no storage feature of its own: EXTENDED_USAGE lends the image STORAGE
    // for its per-plane views, never for the combined view, which samples the whole picture
    // (VUID-VkImageViewCreateInfo-usage-02275).
    const VkImageUsageFlags imageUsage = imageResource->GetImageCreateInfo().usage;
    if ((mpInfo != nullptr) && ((imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) != 0)) {
        combinedViewUsage = ((combinedViewUsage != 0) ? combinedViewUsage : imageUsage) & ~VK_IMAGE_USAGE_STORAGE_BIT;
    }

    // Create combined view with YCbCr conversion for display sampling
    // Chain: viewInfo -> ycbcrConversionInfo -> usageCreateInfo
    VkSamplerYcbcrConversionInfo ycbcrConversionInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    ycbcrConversionInfo.conversion = ycbcrConversion;
    ycbcrConversionInfo.pNext = nullptr;
    
    VkImageViewUsageCreateInfo combinedUsageInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    combinedUsageInfo.usage = combinedViewUsage;
    combinedUsageInfo.pNext = nullptr;
    
    // Build pNext chain for combined view
    if (ycbcrConversion != VK_NULL_HANDLE) {
        if (combinedViewUsage != 0) {
            ycbcrConversionInfo.pNext = &combinedUsageInfo;
        }
        viewInfo.pNext = &ycbcrConversionInfo;
    } else if (combinedViewUsage != 0) {
        viewInfo.pNext = &combinedUsageInfo;
    }
    
    // Create combined view (index 0)
    VkResult result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
    if (result != VK_SUCCESS) {
        return result;
    }
    numViews++;
    
    // Now create per-plane views for compute storage.
    //
    // A per-plane view reinterprets the image as a different format (R8,
    // R8G8, ...), which the image must have been created MUTABLE_FORMAT to
    // permit (VUID-VkImageViewCreateInfo-image-01762). For an image this
    // library allocated that always holds; for one handed in by a caller --
    // a dma_buf import, where the EXPORTER chose the create flags -- it may
    // not, and this overload used to assume it did. Test the flag, exactly
    // as the planeUsageOverride overload above already does: the rule
    // belongs in Create(), where it holds for every caller, rather than in
    // a private entry point each caller has to remember to pick.
    const bool planeViewsPermitted =
        (imageResource->GetImageCreateInfo().flags &
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0;
    if (mpInfo && planeViewsPermitted) {
        viewInfo.pNext = nullptr;
        // These views are bound as storage images to the YCbCr compute filter, whose
        // generated GLSL declares them as image2DArray and addresses them with
        // ivec3(pos, layer). A view's type must match the Dim/Arrayed operands of the
        // shader's OpTypeImage (VUID-vkCmdDispatch-viewType-07752), so a single-layer
        // view has to be an ARRAY view of one layer rather than a plain 2D view. The
        // mismatch makes the access undefined whatever layer the shader addresses; a
        // layer index that is currently always 0 does not make a 2D view safe.
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        viewInfo.subresourceRange = imageSubresourceRange;
        
        VkImageViewUsageCreateInfo planeUsageInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        if (planeUsageOverride != 0) {
            planeUsageInfo.usage = planeUsageOverride;
        } else {
            VkImageUsageFlags planeUsage = imageResource->GetImageCreateInfo().usage;
            planeUsage &= ~(VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_DECODE_SRC_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_ENCODE_DST_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR |
                            VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR);
            planeUsageInfo.usage = planeUsage;
        }
        planeUsageInfo.pNext = nullptr;
        viewInfo.pNext = &planeUsageInfo;
        
        // Create Y plane view
        viewInfo.format = mpInfo->vkPlaneFormat[numPlanes];
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT << numPlanes;
        result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
        if (result != VK_SUCCESS) {
            // Clean up combined view on failure
            vkDevCtx->DestroyImageView(device, imageViews[0], nullptr);
            return result;
        }
        numViews++;
        numPlanes++;

        // Create additional plane views
        if (mpInfo->planesLayout.numberOfExtraPlanes > 0) {
            viewInfo.format = mpInfo->vkPlaneFormat[numPlanes];
            viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT << numPlanes;
            result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
            if (result != VK_SUCCESS) {
                // Clean up on failure
                for (uint32_t i = 0; i < numViews; i++) {
                    if (imageViews[i]) vkDevCtx->DestroyImageView(device, imageViews[i], nullptr);
                }
                return result;
            }
            numViews++;
            numPlanes++;

            if (mpInfo->planesLayout.numberOfExtraPlanes > 1) {
                viewInfo.format = mpInfo->vkPlaneFormat[numPlanes];
                viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT << numPlanes;
                result = vkDevCtx->CreateImageView(device, &viewInfo, nullptr, &imageViews[numViews]);
                if (result != VK_SUCCESS) {
                    // Clean up on failure
                    for (uint32_t i = 0; i < numViews; i++) {
                        if (imageViews[i]) vkDevCtx->DestroyImageView(device, imageViews[i], nullptr);
                    }
                    return result;
                }
                numViews++;
                numPlanes++;
            }
        }
    }

    imageResourceView = std::shared_ptr<VkImageResourceView>(new VkImageResourceView(vkDevCtx, imageResource,
                                                numViews, numPlanes,
                                                imageViews, imageSubresourceRange));

    return VK_SUCCESS;
}

VkResult VkImageResourceView::CreatePlaneView(const VulkanDeviceContext* vkDevCtx,
                                              VkSharedBaseObj<VkImageResource>& imageResource,
                                              const VkImageSubresourceRange& imageSubresourceRange,
                                              VkImageUsageFlags usage,
                                              VkSharedBaseObj<VkImageResourceView>& imageResourceView)
{
    const VkImageCreateInfo& imageCreateInfo = imageResource->GetImageCreateInfo();
    const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(imageCreateInfo.format);
    if ((mpInfo == nullptr) || ((imageCreateInfo.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) == 0)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    const uint32_t numPlanes = mpInfo->planesLayout.numberOfExtraPlanes + 1;
    uint32_t plane = 0;
    while ((plane < numPlanes) && (imageSubresourceRange.aspectMask != (VkImageAspectFlags)(VK_IMAGE_ASPECT_PLANE_0_BIT << plane))) {
        plane++;
    }
    if (plane == numPlanes) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    VkImageViewUsageCreateInfo usageCreateInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usageCreateInfo.usage = usage;
    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.pNext = &usageCreateInfo;
    viewInfo.image = imageResource->GetImage();
    viewInfo.viewType = (imageSubresourceRange.layerCount > 1) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = mpInfo->vkPlaneFormat[plane];
    viewInfo.components = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
    viewInfo.subresourceRange = imageSubresourceRange;

    VkImageView imageViews[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkResult result = vkDevCtx->CreateImageView(vkDevCtx->getDevice(), &viewInfo, nullptr, &imageViews[0]);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkImageSubresourceRange range = imageSubresourceRange;
    imageResourceView = std::shared_ptr<VkImageResourceView>(new VkImageResourceView(vkDevCtx, imageResource,
                                                1, 1, imageViews, range));
    return VK_SUCCESS;
}

VkImageResourceView::~VkImageResourceView()
{
    for (uint32_t imageViewIndx = 0; imageViewIndx < m_numViews; imageViewIndx++) {
        if (m_imageViews[imageViewIndx] != VK_NULL_HANDLE) {
            m_vkDevCtx->DestroyImageView(*m_vkDevCtx, m_imageViews[imageViewIndx], nullptr);
            m_imageViews[imageViewIndx] = VK_NULL_HANDLE;
        }
    }

    m_imageResource = nullptr;
    m_vkDevCtx = nullptr;
}
