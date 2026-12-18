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

#ifndef _VULKANVIDEOFRAMEBUFFER_H_
#define _VULKANVIDEOFRAMEBUFFER_H_

#include <assert.h>
#include <stdint.h>

#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "vkvideo_parser/PictureBufferBase.h"
#include "vkvideo_parser/VulkanVideoParserParams.h"
#include "vulkan_interfaces.h"
#include "VkCodecUtils/VkImageResource.h"
#include "VkCodecUtils/VulkanDecodedFrame.h"
#include "VkVideoCore/DecodeFrameBufferIf.h"

// Overload the equality operator
inline bool operator==(const VkExtent3D& lhs, const VkExtent3D& rhs) {
    return (lhs.width == rhs.width) &&
           (lhs.height == rhs.height) &&
           (lhs.depth == rhs.depth);
}

// Overload the inequality operator
inline bool operator!=(const VkExtent3D& lhs, const VkExtent3D& rhs) {
    return !(lhs == rhs);
}

struct DecodedFrameRelease {
    int32_t pictureIndex;
    VkVideotimestamp timestamp;
    uint32_t hasConsummerSignalFence : 1;
    uint32_t hasConsummerSignalSemaphore : 1;
    // For debugging
    uint64_t displayOrder;
    uint64_t decodeOrder;
};

class VkParserVideoPictureParameters;

class VulkanVideoFrameBuffer : public VkVideoRefCountBase {
public:

    static constexpr size_t maxImages = 32;

    enum class InitType : uint8_t {
            INIT_INVALIDATE_IMAGES_LAYOUT = 0,      // Only invalidate image layouts, don't recreate or add images.
            INIT_RECREATE_IMAGES          = 1 << 1, // Recreate images because their formats or extent has increased
            INIT_INCRESE_NUM_SLOTS        = 1 << 2, // Increase the number of the slots available.
        };

    // Synchronization
    struct FrameSynchronizationInfo {
        VkFence frameCompleteFence;
        VkSemaphore frameCompleteSemaphore;
        VkSemaphore consumerCompleteSemaphore;
        uint64_t frameConsumerDoneTimelineValue;
        uint64_t decodeCompleteTimelineValue;
        uint64_t filterCompleteTimelineValue;
        VkQueryPool queryPool;
        uint32_t startQueryId;
        uint32_t numQueries;
        DecodeFrameBufferIf::ImageSpecsIndex imageSpecsIndex;
        uint32_t hasFrameCompleteSignalFence : 1;
        uint32_t hasFrameConsumerSignalSemaphore : 1;
        uint32_t hasFrameCompleteSignalSemaphore : 1;
        // post processing filter
        uint32_t hasFilterSignalSemaphore : 1;
        uint32_t syncOnFrameCompleteFence : 1;
    };

    struct ReferencedObjectsInfo {

        VkSharedBaseObj<VkVideoRefCountBase>  bitstreamData;
        VkSharedBaseObj<VkVideoRefCountBase>  stdPps;
        VkSharedBaseObj<VkVideoRefCountBase>  stdSps;
        VkSharedBaseObj<VkVideoRefCountBase>  stdVps;
        VkSharedBaseObj<VkVideoRefCountBase>  filterPoolNode;
        // The session parameters object the picture begins coding with.
        VkSharedBaseObj<VkVideoRefCountBase>  sessionParameters;

        ReferencedObjectsInfo(VkSharedBaseObj<VkVideoRefCountBase> bitstreamDataRef,
                              VkSharedBaseObj<VkVideoRefCountBase> stdPpsRef,
                              VkSharedBaseObj<VkVideoRefCountBase> stdSpsRef,
                              VkSharedBaseObj<VkVideoRefCountBase> stdVpsRef = nullptr,
                              VkSharedBaseObj<VkVideoRefCountBase> filterPoolNodeRef = nullptr,
                              VkSharedBaseObj<VkVideoRefCountBase> sessionParametersRef = nullptr)
        : bitstreamData(std::move(bitstreamDataRef))
        , stdPps(std::move(stdPpsRef))
        , stdSps(std::move(stdSpsRef))
        , stdVps(std::move(stdVpsRef))
        , filterPoolNode(std::move(filterPoolNodeRef))
        , sessionParameters(std::move(sessionParametersRef)) {}
    };

    struct PictureResourceInfo {
        VkImage       image;
        VkFormat      imageFormat;
        VkImageLayout currentImageLayout;
        uint32_t      baseArrayLayer;
        // The image level the picture is (VVS_DEBUG_PICTURE_MIP_LEVEL).
        uint32_t      baseMipLevel;
    };

    struct ImageSpec {

        ImageSpec()
        : imageTypeIdx(InvalidImageTypeIdx)
        , reserved(0)
        , imageTypeMask(0)
        , usesImageArray(false)
        , usesImageViewArray(false)
        , deferCreate(false)
        , createInfo()
        , memoryProperty()
        , imageArray()
        , imageViewArray() {}

        uint8_t               imageTypeIdx;  // InvalidImageTypeIdx is an invalid index and the entry is skipped
        uint8_t               reserved;
        uint16_t              imageTypeMask;
        uint32_t              usesImageArray     : 1;
        uint32_t              usesImageViewArray : 1;
        uint32_t              deferCreate        : 1;
        VkImageCreateInfo     createInfo;
        VkMemoryPropertyFlags memoryProperty;
        // External export (DMA-BUF): set exportHandleTypes != 0 to use CreateExportable()
        VkExternalMemoryHandleTypeFlags exportHandleTypes{0};
        uint64_t              exportDrmModifier{0};
        VkSamplerYcbcrConversion ycbcrConversion{VK_NULL_HANDLE};
        // must be valid if m_usesImageArray is true
        VkSharedBaseObj<VkImageResource>     imageArray;
        // must be valid if m_usesImageViewArray is true
        VkSharedBaseObj<VkImageResourceView> imageViewArray;
    };

    virtual int32_t InitImagePool(const VkVideoProfileInfoKHR* pDecodeProfile,
                                  uint32_t                 numImages,
                                  uint32_t                 maxNumImageTypeIdx,
                                  const std::array<VulkanVideoFrameBuffer::ImageSpec, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES>& imageSpecs,
                                  uint32_t                 queueFamilyIndex,
                                  int32_t                  numImagesToPreallocate) = 0;

    virtual int32_t QueuePictureForDecode(int8_t picId, VkParserDecodePictureInfo* pDecodePictureInfo,
                                          ReferencedObjectsInfo* pReferencedObjectsInfo,
                                          FrameSynchronizationInfo* pFrameSynchronizationInfo) = 0;
    // A free picture for the parser's next picture, with one reference; nullptr when none is free.
    virtual vkPicBuffBase* ReservePictureBuffer() = 0;
    // Queues a decoded picture for display, in display order. Returns picId, or -1.
    virtual int32_t QueueDecodedPictureForDisplay(int8_t picId, VulkanVideoDisplayPictureInfo* pDispInfo) = 0;
    virtual int32_t DequeueDecodedPicture(VulkanDecodedFrame* pDecodedFrame) = 0;
    virtual int32_t ReleaseDisplayedPicture(DecodedFrameRelease** pDecodedFramesRelease, uint32_t numFramesToRelease) = 0;
    virtual int32_t GetImageResourcesByIndex(uint32_t numResources, const int8_t* referenceSlotIndexes, uint8_t imageTypeIdx,
                                             VkVideoPictureResourceInfoKHR* pictureResources,
                                             PictureResourceInfo* pictureResourcesInfo,
                                             VkImageLayout newImageLayerLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) = 0;
    virtual int32_t GetCurrentImageResourceByIndex(int8_t referenceSlotIndex, uint8_t imageTypeIdx,
                                                   VkVideoPictureResourceInfoKHR* pPictureResource,
                                                   PictureResourceInfo* pPictureResourceInfo,
                                                   VkImageLayout newImageLayerLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) = 0;
    virtual int32_t GetCurrentImageResourceByIndex(int8_t referenceSlotIndex, uint8_t imageTypeIdx,
                                                   VkSharedBaseObj<VkImageResourceView>& imageView) = 0;
    virtual int32_t ReleaseImageResources(uint32_t numResources, const uint32_t* indexes) = 0;
    virtual uint64_t SetPicNumInDecodeOrder(int32_t picId, uint64_t picNumInDecodeOrder) = 0;
    virtual int32_t SetPicNumInDisplayOrder(int32_t picId, int32_t picNumInDisplayOrder) = 0;
    virtual uint32_t GetCurrentNumberQueueSlots() const = 0;

    // Register an external consumer's release semaphore for cross-process sync.
    // Returns consumer index (0..MAX_EXTERNAL_CONSUMERS-1), or -1 on failure.
    virtual int32_t AddExternalConsumer(VkSemaphore importedReleaseSemaphore,
                                        DecodeFrameBufferIf::SemSyncTypeIdx consumerType) { return -1; }

    // Export the frame-complete timeline semaphore as an opaque FD for IPC.
    // Returns FD >= 0 on success, -1 on failure. Caller owns the returned FD.
    virtual int ExportFrameCompleteSemaphoreFd() { return -1; }

    // Get the consumer-complete timeline semaphore (for external consumer registration)
    virtual VkSemaphore GetConsumerCompleteSemaphore() const { return VK_NULL_HANDLE; }

    virtual ~VulkanVideoFrameBuffer() { }

    static VkResult Create(const VulkanDeviceContext* vkDevCtx,
                           VkSharedBaseObj<VulkanVideoFrameBuffer>& vkVideoFrameBuffer);
};

#endif /* _VULKANVIDEOFRAMEBUFFER_H_ */
