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

#pragma once

#include <atomic>
#include <vulkan_interfaces.h>
#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "VkCodecUtils/VulkanDeviceMemoryImpl.h"

class VkImageResource : public VkVideoRefCountBase
{
public:
    static VkResult Create(const VulkanDeviceContext* vkDevCtx,
                           const VkImageCreateInfo* pImageCreateInfo,
                           VkMemoryPropertyFlags memoryPropertyFlags,
                           VkSharedBaseObj<VkImageResource>& imageResource);

    /**
     * @brief Create image resource with external memory export support
     *
     * This overload creates an image that can be exported for cross-process sharing
     * via DMA-BUF (Linux) or NT handles (Windows). If a DRM format modifier is specified,
     * the image is created with VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT.
     *
     * @param vkDevCtx              Vulkan device context
     * @param pImageCreateInfo      Image creation parameters (tiling will be overridden if drmFormatModifier != 0)
     * @param memoryPropertyFlags   Required memory property flags
     * @param exportHandleTypes     External memory handle types (e.g., VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
     * @param drmFormatModifier     DRM format modifier (0 for no modifier, non-zero creates with DRM_FORMAT_MODIFIER tiling)
     * @param imageResource         Output image resource
     * @return VK_SUCCESS on success
     */
    static VkResult CreateExportable(const VulkanDeviceContext* vkDevCtx,
                                     const VkImageCreateInfo* pImageCreateInfo,
                                     VkMemoryPropertyFlags memoryPropertyFlags,
                                     VkExternalMemoryHandleTypeFlags exportHandleTypes,
                                     uint64_t drmFormatModifier,
                                     VkSharedBaseObj<VkImageResource>& imageResource);

    /**
     * @brief Create a non-owning wrapper around an externally-managed VkImage
     *
     * This is for the external frame input path: the VkImage and VkDeviceMemory
     * are owned by the caller (e.g. imported from DMA-BUF). This wrapper provides
     * the VkImageResource interface without destroying the resources on release.
     *
     * @param vkDevCtx              Vulkan device context
     * @param image                 Externally-owned VkImage
     * @param memory                Externally-owned VkDeviceMemory (can be VK_NULL_HANDLE)
     * @param pImageCreateInfo      Image creation parameters (for format/extent queries)
     * @param imageResource         Output non-owning image resource wrapper
     * @return VK_SUCCESS on success
     */
    static VkResult CreateFromExternal(const VulkanDeviceContext* vkDevCtx,
                                       VkImage image,
                                       VkDeviceMemory memory,
                                       const VkImageCreateInfo* pImageCreateInfo,
                                       VkSharedBaseObj<VkImageResource>& imageResource);

    /**
     * @brief Create an owning VkImageResource from imported raw handles.
     *
     * Unlike CreateFromExternal (non-owning), this takes ownership of both
     * the VkImage and VkDeviceMemory. When the last VkSharedBaseObj reference
     * is released, the handles are destroyed via vkDestroyImage/vkFreeMemory.
     * Use for DMA-BUF imported images where the test/app created the handles.
     */
    static VkResult CreateFromImport(const VulkanDeviceContext* vkDevCtx,
                                     VkImage image,
                                     VkDeviceMemory memory,
                                     VkDeviceSize memorySize,
                                     const VkImageCreateInfo* pImageCreateInfo,
                                     VkSharedBaseObj<VkImageResource>& imageResource);

    bool IsCompatible ( VkDevice,
                        const VkImageCreateInfo* pImageCreateInfo)
    {

        if (pImageCreateInfo->extent.width > m_imageCreateInfo.extent.width) {
            return false;
        }

        if (pImageCreateInfo->extent.height > m_imageCreateInfo.extent.height) {
            return false;
        }

        if (pImageCreateInfo->arrayLayers > m_imageCreateInfo.arrayLayers) {
            return false;
        }

        if (pImageCreateInfo->tiling != m_imageCreateInfo.tiling) {
            return false;
        }

        if (pImageCreateInfo->imageType != m_imageCreateInfo.imageType) {
            return false;
        }

        if (pImageCreateInfo->format != m_imageCreateInfo.format) {
            return false;
        }

        return true;
    }


    operator VkImage() const { return m_image; }
    VkImage GetImage() const { return m_image; }
    VkDevice GetDevice() const { return *m_vkDevCtx; }
    VkDeviceMemory GetDeviceMemory() const { return m_vulkanDeviceMemory ? (VkDeviceMemory)*m_vulkanDeviceMemory : VK_NULL_HANDLE; }
    VkDeviceMemory GetImageDeviceMemory() const { return m_vulkanDeviceMemory ? (VkDeviceMemory)*m_vulkanDeviceMemory : VK_NULL_HANDLE; }

    VkSharedBaseObj<VulkanDeviceMemoryImpl>& GetMemory() { return m_vulkanDeviceMemory; }

    VkDeviceSize GetImageDeviceMemorySize() const { return m_imageSize; }
    VkDeviceSize GetImageDeviceMemoryOffset() const { return m_imageOffset; }

    const VkImageCreateInfo& GetImageCreateInfo() const { return m_imageCreateInfo; }

    /**
     * @brief Get the image tiling mode
     */
    VkImageTiling GetImageTiling() const { return m_imageCreateInfo.tiling; }
    
    /**
     * @brief Check if this is a linear tiled image
     */
    bool IsLinearImage() const { return m_isLinearImage; }

    const VkSubresourceLayout* GetSubresourceLayout() const {
        return m_isLinearImage ? m_layouts : nullptr;
    }
    
    /**
     * @brief Get plane layout for LINEAR images
     * 
     * For LINEAR images, returns the layout queried via vkGetImageSubresourceLayout.
     * For DRM modifier images, use GetMemoryPlaneLayout() instead.
     * 
     * @param planeIndex The format plane index (0-2)
     * @param layout Output layout structure
     * @return true if layout is available
     */
    bool GetPlaneLayout(uint32_t planeIndex, VkSubresourceLayout& layout) const {
        if (!m_isLinearImage || planeIndex > 2) return false;
        layout = m_layouts[planeIndex];
        return (layout.size > 0 || layout.rowPitch > 0);
    }

    //-------------------------------------------------------------------------
    // External Memory / DRM Format Modifier Support
    //-------------------------------------------------------------------------

    /**
     * @brief Check if this image was created with external memory export support
     */
    bool IsExportable() const;

    /**
     * @brief Get the DRM format modifier for this image (0 if not using DRM modifier tiling)
     *
     * Returns the actual DRM modifier used by the driver, which may differ from what was
     * requested if the driver chose a different compatible modifier from the list.
     */
    uint64_t GetDrmFormatModifier() const { return m_drmFormatModifier; }

    /**
     * @brief Check if this image uses DRM format modifier tiling
     */
    bool UsesDrmFormatModifier() const { return m_usesDrmFormatModifier; }

    /**
     * @brief Get the number of memory planes for this image
     *
     * For images with DRM format modifiers, this is the number of memory planes
     * reported by the driver, which may differ from the number of color planes.
     */
    uint32_t GetMemoryPlaneCount() const { return m_memoryPlaneCount; }

    /**
     * @brief Get plane layout information using MEMORY_PLANE aspect bits
     *
     * For DRM format modifier images, use MEMORY_PLANE aspects (not PLANE aspects).
     * All planes are typically packed in a single memory allocation.
     *
     * @param planeIndex Memory plane index (0-based)
     * @param layout     Output subresource layout
     * @return true if layout was retrieved successfully
     */
    bool GetMemoryPlaneLayout(uint32_t planeIndex, VkSubresourceLayout& layout) const;

    /**
     * @brief Export native handle (DMA-BUF FD on Linux, NT handle on Windows)
     *
     * The image must have been created with CreateExportable() and appropriate handle types.
     * The caller is responsible for closing the returned handle when done.
     *
     * @param handleType The handle type to export (e.g., VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
     * @param outHandle  Output native handle
     * @return VK_SUCCESS on success, VK_ERROR_FEATURE_NOT_PRESENT if not exportable
     */
#ifdef _WIN32
    VkResult ExportNativeHandle(VkExternalMemoryHandleTypeFlagBits handleType, void** outHandle) const;
#else
    VkResult ExportNativeHandle(VkExternalMemoryHandleTypeFlagBits handleType, int* outHandle) const;
#endif

    /**
     * @brief Get the memory type index used for this image's allocation
     *
     * This is needed for cross-process sharing with opaque FD fallback,
     * where the importer must allocate memory with the same parameters.
     */
    uint32_t GetMemoryTypeIndex() const;

private:
    const VkImageCreateInfo m_imageCreateInfo;
    const VulkanDeviceContext* m_vkDevCtx;
    VkImage                 m_image;
    VkDeviceSize            m_imageOffset;
    VkDeviceSize            m_imageSize;
    VkSharedBaseObj<VulkanDeviceMemoryImpl> m_vulkanDeviceMemory;
    VkSubresourceLayout     m_layouts[3]; // per plane layout for linear images
    VkSubresourceLayout     m_memoryPlaneLayouts[4]; // per memory plane layout for DRM modifier images
    uint64_t                m_drmFormatModifier;     // DRM format modifier (0 if not used)
    uint32_t                m_memoryPlaneCount;      // Number of memory planes
    uint32_t                m_isLinearImage : 1;
    uint32_t                m_is16Bit : 1;
    uint32_t                m_isSubsampledX : 1;
    uint32_t                m_isSubsampledY : 1;
    uint32_t                m_usesDrmFormatModifier : 1;
    uint32_t                m_ownsResources : 1; // false for CreateFromExternal() wrappers

    VkImageResource(const VulkanDeviceContext* vkDevCtx,
                    const VkImageCreateInfo* pImageCreateInfo,
                    VkImage image, VkDeviceSize imageOffset, VkDeviceSize imageSize,
                    VkSharedBaseObj<VulkanDeviceMemoryImpl>& vulkanDeviceMemory,
                    uint64_t drmFormatModifier = 0,
                    uint32_t memoryPlaneCount = 0);

    void Destroy();

public:
    virtual ~VkImageResource();
};

class VkImageResourceView : public VkVideoRefCountBase
{
public:
    static VkResult Create(const VulkanDeviceContext* vkDevCtx,
                           VkSharedBaseObj<VkImageResource>& imageResource,
                           VkImageSubresourceRange &imageSubresourceRange,
                           VkSharedBaseObj<VkImageResourceView>& imageResourceView);

    // Overload with optional plane usage override for storage-compatible plane views
    // When planeUsageOverride is non-zero, plane views will be created with VkImageViewUsageCreateInfo
    // specifying that usage. This is needed when the base format doesn't support storage but
    // individual planes (R8, RG8) do via VK_IMAGE_CREATE_EXTENDED_USAGE_BIT.
    static VkResult Create(const VulkanDeviceContext* vkDevCtx,
                           VkSharedBaseObj<VkImageResource>& imageResource,
                           VkImageSubresourceRange &imageSubresourceRange,
                           VkImageUsageFlags planeUsageOverride,
                           VkSharedBaseObj<VkImageResourceView>& imageResourceView);

    /**
     * @brief Create image view with YCbCr sampler conversion support
     *
     * Creates both:
     * 1. A combined YCbCr view with VkSamplerYcbcrConversionInfo attached (for display sampling)
     * 2. Per-plane views with optional usage override (for compute storage)
     *
     * This is needed when an image needs to be both:
     * - Written by a compute shader (storage views per-plane)
     * - Sampled with YCbCr conversion for display (combined sampled view)
     *
     * @param vkDevCtx              Vulkan device context
     * @param imageResource         Image resource to create view for
     * @param imageSubresourceRange Subresource range for the view
     * @param planeUsageOverride    Usage flags for per-plane views (e.g., VK_IMAGE_USAGE_STORAGE_BIT)
     * @param ycbcrConversion       YCbCr sampler conversion object (or VK_NULL_HANDLE if none)
     * @param combinedViewUsage     Usage flags for combined view (e.g., VK_IMAGE_USAGE_SAMPLED_BIT)
     * @param imageResourceView     Output image resource view
     * @return VK_SUCCESS on success
     */
    static VkResult Create(const VulkanDeviceContext* vkDevCtx,
                           VkSharedBaseObj<VkImageResource>& imageResource,
                           VkImageSubresourceRange &imageSubresourceRange,
                           VkImageUsageFlags planeUsageOverride,
                           VkSamplerYcbcrConversion ycbcrConversion,
                           VkImageUsageFlags combinedViewUsage,
                           VkSharedBaseObj<VkImageResourceView>& imageResourceView);

    /**
     * @brief Per-plane views are a PROPERTY OF THE IMAGE, not of the caller.
     *
     * Both Create() overloads that can build per-plane views test
     * VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT on the image's own create info
     * first, and build none without it: a per-plane view reinterprets the
     * image as R8 / R8G8 / ..., which only a mutable-format image permits
     * (VUID-VkImageViewCreateInfo-image-01762). For an image this library
     * allocated the flag is always set; for a registered EXTERNAL image the
     * EXPORTER chose the create flags, so the answer is whatever the
     * descriptor declared -- which is exactly why the encoder's registration
     * path may ask for plane views without having to know, per registration,
     * whether they are legal.
     *
     * When the flag is absent the wrapper still carries its combined view and
     * reports GetNumberOfPlanes() == 0. That is NOT a graceful degradation for
     * every consumer, and the difference matters to callers: VulkanFilter-
     * YuvCompute trims its plane bindings by that count
     * (UpdateImageDescriptorSets), but for a MULTI-PLANAR input it has no
     * combined-view binding to fall back to -- ShaderGenerateImagePlane-
     * Descriptors overwrites m_inputImageAspects with the PLANE bits and
     * clears VK_IMAGE_ASPECT_COLOR_BIT -- so trimming to zero planes writes
     * ZERO input descriptors and the dispatch reads unbound STORAGE_IMAGE
     * bindings. Bad handles are what this avoids; a consumer that needs plane
     * views must CHECK GetNumberOfPlanes() and refuse, which is what
     * VkVideoEncoder::StageInputFrame does for external input.
     *
     * |combinedViewUsage| must be a non-zero subset of the image's usage; for
     * a multi-planar format it must not include STORAGE or SAMPLED
     * (VUID-VkImageViewCreateInfo-pNext-02662 / -usage-06415).
     */

    /**
     * @brief A view of one plane of a multi-planar image, as a single-plane image
     *
     * Creates one VK_IMAGE_VIEW_TYPE_2D view (2D_ARRAY for more than one layer) of the
     * plane |imageSubresourceRange|.aspectMask names (a single VK_IMAGE_ASPECT_PLANE_n_BIT),
     * in that plane's compatible format (R8, R16, R8G8, ...), restricted to |usage|
     * through VkImageViewUsageCreateInfo. GetImageView() and GetPlaneImageView() return it,
     * GetNumberOfPlanes() is 1 and GetImageSubresourceRange() names the plane, so a
     * consumer written for a single-plane image (one that binds GetImageView() and copies
     * with the range's aspect) reads the plane as it reads such an image.
     *
     * The image must be created with VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT
     * (VUID-VkImageViewCreateInfo-image-01762) and, when |usage| is a usage its own
     * format does not support (STORAGE on a Y'CbCr format), with
     * VK_IMAGE_CREATE_EXTENDED_USAGE_BIT. Without the mutable-format flag, or for an
     * aspect that is not one plane of the image's format, it returns
     * VK_ERROR_FORMAT_NOT_SUPPORTED.
     */
    static VkResult CreatePlaneView(const VulkanDeviceContext* vkDevCtx,
                                    VkSharedBaseObj<VkImageResource>& imageResource,
                                    const VkImageSubresourceRange& imageSubresourceRange,
                                    VkImageUsageFlags usage,
                                    VkSharedBaseObj<VkImageResourceView>& imageResourceView);

    operator VkImageView() const {
        // Fall back to first plane view if combined view is null (storage-only case)
        return m_imageViews[0] ? m_imageViews[0] : (m_numPlanes > 0 ? m_imageViews[1] : VK_NULL_HANDLE);
    }
    VkImageView GetImageView() const {
        // Fall back to first plane view if combined view is null (storage-only case)
        return m_imageViews[0] ? m_imageViews[0] : (m_numPlanes > 0 ? m_imageViews[1] : VK_NULL_HANDLE);
    }
    uint32_t GetNumberOfPlanes() const { return m_numPlanes; }
    VkImageView GetPlaneImageView(uint32_t planeIndex = 0) const {
        if (m_numPlanes == 1) {
            // A single-plane image: its 2D_ARRAY plane view where Create() made one.
            return ((m_numViews > 1) && (m_imageViews[1] != VK_NULL_HANDLE)) ? m_imageViews[1] : m_imageViews[0];
        }
        assert(planeIndex < m_numPlanes);
        return m_imageViews[planeIndex + 1];
    }
    VkDevice GetDevice() const { return *m_vkDevCtx; }

    const VkImageSubresourceRange& GetImageSubresourceRange() const
    { return m_imageSubresourceRange; }

    const VkSharedBaseObj<VkImageResource>& GetImageResource() const
    {
        return m_imageResource;
    }

private:
    const VulkanDeviceContext*       m_vkDevCtx;
    VkSharedBaseObj<VkImageResource> m_imageResource;
    VkImageView                      m_imageViews[4];
    VkImageSubresourceRange          m_imageSubresourceRange;
    uint32_t                         m_numViews;
    uint32_t                         m_numPlanes;


    VkImageResourceView(const VulkanDeviceContext* vkDevCtx,
                        VkSharedBaseObj<VkImageResource>& imageResource,
                        uint32_t numViews, uint32_t numPlanes,
                        VkImageView imageViews[4], VkImageSubresourceRange &imageSubresourceRange)
       : m_vkDevCtx(vkDevCtx), m_imageResource(imageResource),
         m_imageViews{VK_NULL_HANDLE}, m_imageSubresourceRange(imageSubresourceRange),
         m_numViews(numViews), m_numPlanes(numPlanes)
    {
        for (uint32_t imageViewIndx = 0; imageViewIndx < m_numViews; imageViewIndx++) {
            m_imageViews[imageViewIndx] = imageViews[imageViewIndx];
        }
    }

public:
    virtual ~VkImageResourceView();
};
