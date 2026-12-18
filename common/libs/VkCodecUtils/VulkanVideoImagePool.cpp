/*
* Copyright 2020 NVIDIA Corporation.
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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <vector>
#include <queue>
#include <sstream>
#include <string.h>
#include <string>

#include "vulkan_interfaces.h"
#include "VkCodecUtils/HelpersDispatchTable.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVideoCore/VkVideoCoreProfile.h"
#include "VkVideoCore/VulkanVideoCapabilities.h"
#include "VkCodecUtils/VkImageResource.h"
#include "VulkanVideoImagePool.h"
#include "nvidia_utils/vulkan/ycbcrvkinfo.h"

// AddRef/Release are no-ops — lifetime is managed by std::shared_ptr.
// Pool nodes are returned via the custom deleter in GetAvailableImage().

VkResult VulkanVideoImagePoolNode::CreateExternal(
    const VulkanDeviceContext* vkDevCtx,
    VkSharedBaseObj<VkImageResourceView>& imageResourceView,
    VkImageLayout initialLayout,
    VkSharedBaseObj<VulkanVideoImagePoolNode>& outNode)
{
    VulkanVideoImagePoolNode* pNode = new VulkanVideoImagePoolNode();
    if (!pNode) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    pNode->m_vkDevCtx = vkDevCtx;
    pNode->m_imageResourceView = imageResourceView;
    pNode->m_currentImageLayout = initialLayout;
    // m_parent stays nullptr (no pool to return to)
    // m_parentIndex stays -1

    // Fill in VkVideoPictureResourceInfoKHR from the image
    const VkSharedBaseObj<VkImageResource>& imgRes = imageResourceView->GetImageResource();
    const VkImageCreateInfo& createInfo = imgRes->GetImageCreateInfo();

    pNode->m_pictureResourceInfo = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    pNode->m_pictureResourceInfo.codedOffset = {0, 0};
    pNode->m_pictureResourceInfo.codedExtent = {createInfo.extent.width, createInfo.extent.height};
    pNode->m_pictureResourceInfo.baseArrayLayer = 0;
    pNode->m_pictureResourceInfo.imageViewBinding = imageResourceView->GetImageView();

    outNode.reset(pNode);
    return VK_SUCCESS;
}

VkResult VulkanVideoImagePoolNode::CreateImage( const VulkanDeviceContext* vkDevCtx,
                                                const VkImageCreateInfo*   pImageCreateInfo,
                                                VkMemoryPropertyFlags      requiredMemProps,
                                                uint32_t                   imageIndex,
                                                VkSharedBaseObj<VkImageResource>& imageArrayParent,
                                                VkSharedBaseObj<VkImageResourceView>& imageViewArrayParent,
                                                VkImageAspectFlags aspectMask,
                                                bool useLinear)
{
    VkResult result = VK_SUCCESS;

    if (!ImageExist() || m_recreateImage) {

        m_currentImageLayout = pImageCreateInfo->initialLayout;

        VkSharedBaseObj<VkImageResource> imageResource;
        if (!imageArrayParent) {
            result = VkImageResource::Create(vkDevCtx,
                                             pImageCreateInfo,
                                             requiredMemProps,
                                             imageResource);
            if (result != VK_SUCCESS) {
                return result;
            }
        } else {
            // We are using a parent array image
            imageResource = imageArrayParent;
        }

        uint32_t baseArrayLayer = imageArrayParent ? imageIndex : 0;
        if (!imageViewArrayParent) {
            VkImageSubresourceRange subresourceRange = { aspectMask, pImageCreateInfo->mipLevels - 1, 1, baseArrayLayer, 1 };
            result = VkImageResourceView::Create(vkDevCtx, imageResource,
                                                 subresourceRange,
                                                 m_imageResourceView);

            if (result != VK_SUCCESS) {
                return result;
            }

            // The picture resource's baseArrayLayer is an index into the image view's layers
            m_pictureResourceInfo.baseArrayLayer = 0;
        } else {
            m_pictureResourceInfo.baseArrayLayer = baseArrayLayer;
            m_imageResourceView = imageViewArrayParent;
        }
    }

    m_vkDevCtx           = vkDevCtx;
    m_currentImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    m_recreateImage      = false;
    m_pictureResourceInfo.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
    m_pictureResourceInfo.codedOffset.x = 0;
    m_pictureResourceInfo.codedOffset.y = 0;
    m_pictureResourceInfo.codedExtent.width = pImageCreateInfo->extent.width >> (pImageCreateInfo->mipLevels - 1);
    m_pictureResourceInfo.codedExtent.height = pImageCreateInfo->extent.height >> (pImageCreateInfo->mipLevels - 1);
    m_pictureResourceInfo.imageViewBinding = m_imageResourceView->GetImageView();

    return result;
}

VkResult VulkanVideoImagePoolNode::Init(const VulkanDeviceContext* vkDevCtx)
{
    m_vkDevCtx = vkDevCtx;
    return VK_SUCCESS;
}

VkResult VulkanVideoImagePoolNode::SetParent(VkSharedBaseObj<VulkanVideoImagePool> imagePool, int32_t parentIndex)
{
    assert(m_parent == nullptr);
    m_parent      = std::move(imagePool);
    assert(m_parentIndex == -1);
    m_parentIndex = parentIndex;

    return VK_SUCCESS;
}

void VulkanVideoImagePoolNode::Deinit()
{
    m_imageResourceView = nullptr;
    if ((m_timelineSemaphore != VK_NULL_HANDLE) && m_vkDevCtx) {
        m_vkDevCtx->DestroySemaphore(*m_vkDevCtx, m_timelineSemaphore, nullptr);
        m_timelineSemaphore = VK_NULL_HANDLE;
    }
    m_semaphoreSubmitInfo = VkSemaphoreSubmitInfoKHR();
    m_vkDevCtx = nullptr;
}

VkSemaphoreSubmitInfoKHR VulkanVideoImagePoolNode::SetTimelineSemaphoreValue(uint64_t value,
                                                                             VkPipelineStageFlags2 stageMask,
                                                                             uint32_t deviceIndex)
{
    // Check if timeline semaphore support is available
    if (!m_vkDevCtx) {
        return VkSemaphoreSubmitInfoKHR();
    }

    // Create timeline semaphore if it doesn't exist
    if (m_timelineSemaphore == VK_NULL_HANDLE) {
        VkSemaphoreTypeCreateInfo timelineCreateInfo{};
        timelineCreateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        timelineCreateInfo.pNext = nullptr;
        timelineCreateInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        timelineCreateInfo.initialValue = 0;

        VkSemaphoreCreateInfo semaphoreCreateInfo{};
        semaphoreCreateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semaphoreCreateInfo.pNext = &timelineCreateInfo;
        semaphoreCreateInfo.flags = 0;

        VkResult result = m_vkDevCtx->CreateSemaphore(*m_vkDevCtx, &semaphoreCreateInfo, nullptr, &m_timelineSemaphore);
        if (result != VK_SUCCESS) {
            // Timeline semaphore creation failed - feature not supported
            return VkSemaphoreSubmitInfoKHR();
        }

        // Set the semaphore submit info parameters
        m_semaphoreSubmitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        m_semaphoreSubmitInfo.pNext = nullptr;
        m_semaphoreSubmitInfo.semaphore = m_timelineSemaphore;
    }
    m_semaphoreSubmitInfo.value = value;
    m_semaphoreSubmitInfo.stageMask = stageMask;
    m_semaphoreSubmitInfo.deviceIndex = deviceIndex;

    return m_semaphoreSubmitInfo;
}


VkResult VulkanVideoImagePool::GetImageSetNewLayout(uint32_t imageIndex,
                                                    VkImageLayout newImageLayout) {

    VkResult result = VK_SUCCESS;
    // RecreateImage() returns true if image doesn't exist or needs recreation
    bool needsCreation = m_imageResources[imageIndex].RecreateImage();

    if (needsCreation) {
        result = m_imageResources[imageIndex].CreateImage(
                           m_vkDevCtx,
                           &m_imageCreateInfo,
                           m_requiredMemProps,
                           imageIndex,
                           m_imageArray,
                           m_imageViewArray,
                           m_aspectMask,
                           m_usesLinearImage);

        if (result != VK_SUCCESS) {
            return result;
        }
    }

    bool validImage = m_imageResources[imageIndex].SetNewLayout(newImageLayout);
    assert(validImage);
    if (!validImage) {
	return VK_ERROR_INITIALIZATION_FAILED;
    }

    return result;
}

bool VulkanVideoImagePool::GetAvailableImage(VkSharedBaseObj<VulkanVideoImagePoolNode>& imageResource,
                                             VkImageLayout newImageLayout)
{
    int32_t availablePoolNodeIndx = -1;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (m_nextNodeToUse >= m_poolSize) {
            m_nextNodeToUse = 0;
        }
        bool retryFirstPoolPartition = false;
        do {
            for (uint32_t i = m_nextNodeToUse; i < m_poolSize; i++) {
                if (m_availablePoolNodes & (1ULL << i)) {
                    m_nextNodeToUse = i + 1;
                    m_availablePoolNodes &= ~(1ULL << i);
                    availablePoolNodeIndx = i;
                    break;
                }
            }

            if ((availablePoolNodeIndx == -1) && (m_nextNodeToUse > 0)) {
                // Search again the first part of the bit array
                m_nextNodeToUse = 0;
                retryFirstPoolPartition = true;
            } else {
                retryFirstPoolPartition = false;
                break;
            }

        } while (retryFirstPoolPartition);
    }
    if (availablePoolNodeIndx != -1) {
        VkResult result = GetImageSetNewLayout(availablePoolNodeIndx, newImageLayout);
        if (result == VK_SUCCESS) {
            m_imageResources[availablePoolNodeIndx].SetParent(shared_from_this(), availablePoolNodeIndx);
            uint32_t idx = static_cast<uint32_t>(availablePoolNodeIndx);
            auto poolWeak = weak_from_this();
            VulkanVideoImagePool* rawPool = this;
            imageResource = std::shared_ptr<VulkanVideoImagePoolNode>(
                &m_imageResources[idx],
                [poolWeak, rawPool, idx](VulkanVideoImagePoolNode*) {
                    if (auto pool = poolWeak.lock()) {
                        rawPool->m_imageResources[idx].m_companion = nullptr;
                        rawPool->m_imageResources[idx].m_parentIndex = -1;
                        rawPool->m_imageResources[idx].m_parent = nullptr;
                        rawPool->ReleaseImageToPool(idx);
                    }
                });
            return true;
        }
    }
    return false;
}

bool VulkanVideoImagePool::ReleaseImageToPool(uint32_t imageIndex)
{
    std::lock_guard<std::mutex> lock(m_queueMutex);

    assert(!(m_availablePoolNodes & (1ULL << imageIndex)));
    m_availablePoolNodes |= (1ULL << imageIndex);

    return true;
}

VkResult VulkanVideoImagePool::Create(const VulkanDeviceContext* vkDevCtx,
                                      VkSharedBaseObj<VulkanVideoImagePool>& imagePool)
{
    VkSharedBaseObj<VulkanVideoImagePool> _imagePool(new VulkanVideoImagePool());

    if (_imagePool) {
        imagePool = _imagePool;
        return VK_SUCCESS;
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}


VkResult VulkanVideoImagePool::Configure(const VulkanDeviceContext*   vkDevCtx,
                                         uint32_t                     numImages,
                                         VkFormat                     imageFormat,
                                         const VkExtent2D&            maxImageExtent,
                                         VkImageUsageFlags            imageUsage,
                                         uint32_t                     queueFamilyIndex,
                                         VkMemoryPropertyFlags        requiredMemProps,
                                         const VkVideoProfileInfoKHR* pVideoProfile,
                                         VkImageAspectFlags           aspectMask,
                                         bool                         useImageArray,
                                         bool                         useImageViewArray,
                                         bool                         useLinearImage,
                                         uint64_t                     drmFormatModifier,
                                         VkImageLayout                initialLayout)
{
    // One family is the ordinary case and stays EXCLUSIVE.
    return Configure(vkDevCtx, numImages, imageFormat, maxImageExtent,
                     imageUsage, std::vector<uint32_t>{queueFamilyIndex},
                     requiredMemProps, pVideoProfile, aspectMask,
                     useImageArray, useImageViewArray, useLinearImage,
                     drmFormatModifier, initialLayout);
}

VkResult VulkanVideoImagePool::Configure(const VulkanDeviceContext*        vkDevCtx,
                                         uint32_t                          numImages,
                                         VkFormat                          imageFormat,
                                         const VkExtent2D&                 maxImageExtent,
                                         VkImageUsageFlags                 imageUsage,
                                         const std::vector<uint32_t>&      queueFamilyIndices,
                                         VkMemoryPropertyFlags             requiredMemProps,
                                         const VkVideoProfileInfoKHR*      pVideoProfile,
                                         VkImageAspectFlags                aspectMask,
                                         bool                              useImageArray,
                                         bool                              useImageViewArray,
                                         bool                              useLinearImage,
                                         uint64_t                          drmFormatModifier,
                                         VkImageLayout                     initialLayout)
{
    if (queueFamilyIndices.empty()) {
        assert(!"A pool needs at least one queue family");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::lock_guard<std::mutex> lock(m_queueMutex);
    if (numImages > m_imageResources.size()) {
        assert(!"Number of requested images exceeds the max size of the image array");
        return VK_ERROR_TOO_MANY_OBJECTS;
    }

    const bool reconfigureImages = (m_poolSize &&
        (m_imageCreateInfo.sType == VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO)) &&
              ((m_imageCreateInfo.format != imageFormat) ||
               (m_imageCreateInfo.extent.width < maxImageExtent.width) ||
               (m_imageCreateInfo.extent.height < maxImageExtent.height));

    for (uint32_t imageIndex = m_poolSize; imageIndex < numImages; imageIndex++) {
        m_imageResources[imageIndex].Init(vkDevCtx);
        m_availablePoolNodes |= (1ULL << imageIndex);
    }

    if (useImageViewArray) {
        useImageArray = true;
    }

    if (pVideoProfile) {
        m_videoProfile.InitFromProfile(pVideoProfile);
    }

    // Copy and deduplicate. The create info points into this vector, so it
    // has to outlive the call, and a duplicate entry in a CONCURRENT list is
    // VUID-VkImageCreateInfo-sharingMode-01420.
    m_queueFamilyIndices.clear();
    for (uint32_t family : queueFamilyIndices) {
        if (std::find(m_queueFamilyIndices.begin(), m_queueFamilyIndices.end(),
                      family) == m_queueFamilyIndices.end()) {
            m_queueFamilyIndices.push_back(family);
        }
    }
    m_queueFamilyIndex = m_queueFamilyIndices[0];
    m_requiredMemProps = requiredMemProps;

    // Image create info for the images
    m_imageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    m_imageCreateInfo.pNext = pVideoProfile ? m_videoProfile.GetProfileListInfo() : nullptr;
    if (m_downsampledPictureImageInfo.downsampleFactors != 0) {
        m_downsampledPictureImageInfo.pNext = m_imageCreateInfo.pNext;
        m_imageCreateInfo.pNext = &m_downsampledPictureImageInfo;
    }
    m_imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
    m_imageCreateInfo.format = imageFormat;
    m_imageCreateInfo.extent = { maxImageExtent.width, maxImageExtent.height, 1 };
    m_imageCreateInfo.mipLevels = 1;
    // VVS_DEBUG_PICTURE_MIP_LEVEL=<k>, for implementation tests of mipmapped video pictures: the encode
    // input pictures are level k of images whose level 0 is 2^k times the pool's extent. The
    // downsampled-picture pool, DPB pools and linear or modifier images stay single-level.
    // VVS_DEBUG_PICTURE_MIP_TIGHT=1 adds 2^(k+1) - 2 to each even dimension of level 0: the largest
    // level 0 whose level k under the VK_NV_ycbcr_image_mipmaps rule (halve, align down to 2, at
    // least 2) is still the pool's extent, where rounding each level up would give 2 more.
    if ((getenv("VVS_DEBUG_PICTURE_MIP_LEVEL") != nullptr) &&
        ((imageUsage & VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR) != 0) &&
        ((imageUsage & VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR) == 0) &&
        (m_downsampledPictureImageInfo.downsampleFactors == 0) && !useLinearImage &&
        (drmFormatModifier == 0) && !useImageArray) {
        const uint32_t level = (uint32_t)atoi(getenv("VVS_DEBUG_PICTURE_MIP_LEVEL"));
        const bool tight = (level != 0) && (getenv("VVS_DEBUG_PICTURE_MIP_TIGHT") != nullptr);
        const uint32_t pad = tight ? ((2u << level) - 2u) : 0u;
        m_imageCreateInfo.mipLevels = level + 1;
        m_imageCreateInfo.extent.width  = (maxImageExtent.width  << level) + (((maxImageExtent.width  & 1u) == 0) ? pad : 0u);
        m_imageCreateInfo.extent.height = (maxImageExtent.height << level) + (((maxImageExtent.height & 1u) == 0) ? pad : 0u);
        printf("[VVS_DEBUG_PICTURE_MIP_LEVEL] encode input pictures (%u x %u) at level %u of %u x %u images%s\n",
               maxImageExtent.width, maxImageExtent.height, level,
               m_imageCreateInfo.extent.width, m_imageCreateInfo.extent.height, tight ? " (tight)" : "");
    }
    m_imageCreateInfo.arrayLayers = useImageArray ? numImages : 1;
    m_imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    if (drmFormatModifier != 0) {
        m_imageCreateInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    } else {
        m_imageCreateInfo.tiling = useLinearImage ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
    }
    m_imageCreateInfo.usage = imageUsage;
    if (m_queueFamilyIndices.size() > 1) {
        // Written by one family and read by another. CONCURRENT is what makes
        // that legal without the release/acquire pair no caller issues here.
        m_imageCreateInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
        m_imageCreateInfo.queueFamilyIndexCount =
            (uint32_t)m_queueFamilyIndices.size();
        m_imageCreateInfo.pQueueFamilyIndices = m_queueFamilyIndices.data();
    } else {
        m_imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        m_imageCreateInfo.queueFamilyIndexCount = 1;
        m_imageCreateInfo.pQueueFamilyIndices = &m_queueFamilyIndex;
    }
    m_imageCreateInfo.initialLayout = initialLayout;
    m_imageCreateInfo.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

    const bool hasVideoUsage = (imageUsage & (VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR |
                                              VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR |
                                              VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                                              VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR)) != 0;
    if (hasVideoUsage && !pVideoProfile) {
        m_imageCreateInfo.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT
                                |  VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR;
    }
    // An image of a video profile takes only the create flags the profile's format entry offers
    // (VUID-VkImageCreateInfo-pNext-06811): MUTABLE_FORMAT, which only per-plane views need, stays
    // off where the entry does not list it, as for the DPB images of some devices.
    VkImageCreateFlags videoFormatCreateFlags = 0;
    if (hasVideoUsage && (pVideoProfile != nullptr) &&
        VulkanVideoCapabilities::GetVideoFormatCreateFlags(vkDevCtx, m_videoProfile.GetProfileListInfo(), imageUsage,
                                                           imageFormat, m_imageCreateInfo.tiling, &videoFormatCreateFlags) &&
        ((videoFormatCreateFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) == 0)) {
        m_imageCreateInfo.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }

    // STORAGE ON A MULTI-PLANAR FORMAT IS A PER-PLANE-VIEW USAGE, so it has to
    // be validated against the PLANE format and not against the YCbCr format.
    //
    // Neither VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM nor
    // VK_FORMAT_G8_B8R8_2PLANE_420_UNORM advertises
    // VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT in either linear or optimal
    // tiling, while the plane formats VK_FORMAT_R8_UNORM and
    // VK_FORMAT_R8G8_UNORM advertise it in both. So a create that names
    // VK_IMAGE_USAGE_STORAGE_BIT on the YCbCr format without
    // VK_IMAGE_CREATE_EXTENDED_USAGE_BIT is checked against the image format,
    // vkGetPhysicalDeviceImageFormatProperties2 answers
    // VK_ERROR_FORMAT_NOT_SUPPORTED, and vkCreateImage is
    // VUID-VkImageCreateInfo-imageCreateMaxMipLevels-02251.
    //
    // WHY ONLY ONE POOL EVER TRIPPED IT. Every pool with a video usage bit
    // already gets EXTENDED_USAGE from the branch above. The odd one out is
    // VkVideoEncoder::InitEncoder's LINEAR STAGING pool
    // (m_linearInputImagePool), which asks for SAMPLED|STORAGE|TRANSFER_SRC and
    // no video usage at all -- so it got MUTABLE_FORMAT alone and raised 02251
    // once per pool image at session init (24 per session on the file-input
    // lane, in both the 2-plane and the 3-plane shape).
    //
    // MUTABLE_FORMAT, unconditional above, is the other half this needs:
    // EXTENDED_USAGE relaxes the usage check to the VIEW format, and it is
    // MUTABLE_FORMAT that makes an R8/R8G8 per-plane view of a YCbCr image
    // legal to create at all (VUID-VkImageViewCreateInfo-image-01762).
    if ((YcbcrVkFormatInfo(imageFormat) != nullptr) &&
        ((imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) != 0)) {
        m_imageCreateInfo.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    }

    // DRM format modifier pNext chain (must persist through image creation below)
    VkImageDrmFormatModifierListCreateInfoEXT drmModListInfo{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
    VkFormat drmViewFormats[4] = {};
    uint32_t drmViewFormatCount = 0;
    VkImageFormatListCreateInfo drmFormatList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};

    if (drmFormatModifier != 0) {
        drmModListInfo.drmFormatModifierCount = 1;
        drmModListInfo.pDrmFormatModifiers = &drmFormatModifier;

        // VUID-VkImageCreateInfo-tiling-02353: MUTABLE_FORMAT_BIT + DRM requires format list
        drmViewFormats[drmViewFormatCount++] = imageFormat;
        const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(imageFormat);
        if (mpInfo && mpInfo->planesLayout.numberOfExtraPlanes > 0) {
            uint32_t numPlanes = 1 + mpInfo->planesLayout.numberOfExtraPlanes;
            for (uint32_t p = 0; p < numPlanes && p < VK_MAX_NUM_IMAGE_PLANES_EXT; ++p) {
                if (mpInfo->vkPlaneFormat[p] != VK_FORMAT_UNDEFINED &&
                    mpInfo->vkPlaneFormat[p] != imageFormat) {
                    drmViewFormats[drmViewFormatCount++] = mpInfo->vkPlaneFormat[p];
                }
            }
        }
        drmFormatList.viewFormatCount = drmViewFormatCount;
        drmFormatList.pViewFormats = drmViewFormats;

        // Chain: formatList -> drmModList -> videoProfile (existing pNext)
        drmFormatList.pNext = &drmModListInfo;
        drmModListInfo.pNext = m_imageCreateInfo.pNext;
        m_imageCreateInfo.pNext = &drmFormatList;
    }

    if (useImageArray) {
        // Create an image that has the same number of layers as the DPB images required.
        VkResult result = VkImageResource::Create(vkDevCtx,
                                                  &m_imageCreateInfo,
                                                  m_requiredMemProps,
                                                  m_imageArray);
        if (result != VK_SUCCESS) {
            return result;
        }
    } else {
        m_imageArray = nullptr;
    }

    if (useImageViewArray) {
        assert(m_imageArray);
        // Create an image view that has the same number of layers as the image.
        // In that scenario, while specifying the resource, the API must specifically choose the image layer.
        VkImageSubresourceRange subresourceRange = { aspectMask, m_imageCreateInfo.mipLevels - 1, 1, 0, numImages };
        VkResult result = VkImageResourceView::Create(vkDevCtx, m_imageArray,
                                                      subresourceRange,
                                                      m_imageViewArray);

        if (result != VK_SUCCESS) {
            return result;
        }
    }

    uint32_t firstIndex = reconfigureImages ? 0 : m_poolSize;
    uint32_t maxNumImages = std::max(m_poolSize, numImages);
    for (uint32_t imageIndex = firstIndex; imageIndex < maxNumImages; imageIndex++) {

        if (m_imageResources[imageIndex].ImageExist() && reconfigureImages) {

            m_imageResources[imageIndex].RespecImage();

        } else if (!m_imageResources[imageIndex].ImageExist()) {

            VkResult result =
                     m_imageResources[imageIndex].CreateImage(vkDevCtx,
                                                              &m_imageCreateInfo,
                                                              m_requiredMemProps,
                                                              imageIndex,
                                                              m_imageArray,
                                                              m_imageViewArray,
                                                              aspectMask,
                                                              useLinearImage);

            assert(result == VK_SUCCESS);
            if (result != VK_SUCCESS) {
                return result;
            }
        }
    }

    m_vkDevCtx                = vkDevCtx;
    m_poolSize                = numImages;
    m_usesImageArray          = useImageArray;
    m_usesImageViewArray      = useImageViewArray;
    m_aspectMask              = aspectMask;
    m_usesLinearImage         = useLinearImage;

    return VK_SUCCESS;
}

void VulkanVideoImagePool::Deinit()
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    for (size_t ndx = 0; ndx < m_poolSize; ndx++) {
        m_imageResources[ndx].Deinit();
    }

    m_imageViewArray = nullptr;
    m_imageArray     = nullptr;
    m_poolSize = 0;
}
