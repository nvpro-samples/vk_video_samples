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
#include <iostream>
#include <limits>
#include <mutex>
#include <vector>
#include <array>
#include <queue>
#include <sstream>
#include <string.h>
#include <string>

#include "vulkan_interfaces.h"
#include "vkvideo_parser/PictureBufferBase.h"
#include "VkCodecUtils/HelpersDispatchTable.h"
#include "VkCodecUtils/Helpers.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVideoCore/VkVideoCoreProfile.h"
#include "VulkanVideoFrameBuffer.h"
#include "VkCodecUtils/VkImageResource.h"
#include "Logger.h"

static VkSharedBaseObj<VkImageResourceView> emptyImageView;

class NvPerFrameDecodeResources : public vkPicBuffBase {

    struct ImageViewState {
        VkImageLayout                         currentLayerLayout;
        // The image itself, tracked separately from the view. A view is not
        // creatable over every image this pool allocates: a transfer-only
        // linear output image carries just VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        // which is not view-compatible (VUID-VkImageViewCreateInfo-image-04441),
        // so VkImageResourceView::Create legitimately produces no view for it.
        // Such an image is still perfectly usable -- vkCmdCopyImage and image
        // barriers take the raw VkImage -- so existence must be keyed on the
        // IMAGE, not on the view, or the resource can never be handed out.
        VkSharedBaseObj<VkImageResource>      imageResource;
        VkSharedBaseObj<VkImageResourceView>  view;
        VkSharedBaseObj<VkImageResourceView>  singleLevelView;
        uint32_t                              recreateImage : 1;
        uint32_t                              layerNum : 8;
    };

public:
    NvPerFrameDecodeResources()
        : m_picDispInfo()
        , m_frameCompleteFence()
        , m_frameConsumerDoneFence()
        , m_frameCompleteTimelineValue()
        , m_frameConsumerDoneTimelineValue()
        , m_imageSpecsIndex()
        , m_hasFrameCompleteSignalFence(false)
        , m_hasFrameCompleteSignalSemaphore(false)
        , m_hasConsummerSignalFence(false)
        , m_useConsummerSignalSemaphore(false)
        , m_inDecodeQueue(false)
        , m_inDisplayQueue(false)
        , m_ownedByConsummer(false)
        , m_imageViewState()
    {
    }

    VkResult CreateImage( const VulkanDeviceContext* vkDevCtx,
                          const VulkanVideoFrameBuffer::ImageSpec* pImageSpec,
                          uint32_t imageIndex,
                          VkSharedBaseObj<VkImageResource>&  imageArrayParent,
                          VkSharedBaseObj<VkImageResourceView>& imageViewArrayParent);

    VkResult init( const VulkanDeviceContext* vkDevCtx);

    void Deinit(const VulkanDeviceContext* vkDevCtx);

    NvPerFrameDecodeResources (const NvPerFrameDecodeResources &srcObj) = delete;
    NvPerFrameDecodeResources (NvPerFrameDecodeResources &&srcObj) = delete;

    ~NvPerFrameDecodeResources()
    {
        Deinit(nullptr);
    }

    VkSharedBaseObj<VkImageResourceView>& GetImageView(uint8_t imageTypeIdx) {
        if (ImageExist(imageTypeIdx)) {
            return m_imageViewState[imageTypeIdx].view;
        } else {
            return emptyImageView;
        }
    }

    VkSharedBaseObj<VkImageResourceView>& GetSingleLevelImageView(uint8_t imageTypeIdx) {
        if (ImageExist(imageTypeIdx)) {
            return m_imageViewState[imageTypeIdx].singleLevelView;
        } else {
            return emptyImageView;
        }
    }

    bool ImageExist(uint8_t imageTypeIdx) const {

        if ((imageTypeIdx == InvalidImageTypeIdx) || !(imageTypeIdx < DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES)) {
            return false;
        }

        return (!!m_imageViewState[imageTypeIdx].imageResource &&
                (m_imageViewState[imageTypeIdx].imageResource->GetImage() != VK_NULL_HANDLE));
    }

    void InvalidateImageLayout(uint8_t imageTypeIdx) {

        m_imageViewState[imageTypeIdx].currentLayerLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }

    void SetRecreateImage(uint8_t imageTypeIdx) {

        m_imageViewState[imageTypeIdx].recreateImage = true;
    }

    // An image marked for recreation, for a larger size or another format, is recreated when the
    // picture is next written. Until then a reader, a reference of a later picture, gets the image the
    // picture was decoded into (keepImageToRecreate).
    bool GetImageSetNewLayout(uint8_t imageTypeIdx, VkImageLayout newImageLayout,
                              VkVideoPictureResourceInfoKHR* pPictureResource,
                              VulkanVideoFrameBuffer::PictureResourceInfo* pPictureResourceInfo,
                              bool keepImageToRecreate = false) {


        if (!ImageExist(imageTypeIdx) || (m_imageViewState[imageTypeIdx].recreateImage && !keepImageToRecreate)) {
            return false;
        }

        if (pPictureResourceInfo) {
            pPictureResourceInfo->image = m_imageViewState[imageTypeIdx].imageResource->GetImage();
            pPictureResourceInfo->imageFormat = m_imageViewState[imageTypeIdx].imageResource->GetImageCreateInfo().format;
            pPictureResourceInfo->currentImageLayout = m_imageViewState[imageTypeIdx].currentLayerLayout;
            // A viewless image is single-layer by construction; layer 0 is the only one.
            pPictureResourceInfo->baseArrayLayer = m_imageViewState[imageTypeIdx].view ?
                    m_imageViewState[imageTypeIdx].view->GetImageSubresourceRange().baseArrayLayer : 0;
            pPictureResourceInfo->baseMipLevel = m_imageViewState[imageTypeIdx].view ?
                    m_imageViewState[imageTypeIdx].view->GetImageSubresourceRange().baseMipLevel : 0;
        }

        if (VK_IMAGE_LAYOUT_MAX_ENUM != newImageLayout) {
            m_imageViewState[imageTypeIdx].currentLayerLayout = newImageLayout;
        }

        if (pPictureResource) {
            // No view for a transfer-only image; the binding stays null and the
            // resource is consumed through its raw VkImage.
            pPictureResource->imageViewBinding = m_imageViewState[imageTypeIdx].view ?
                    m_imageViewState[imageTypeIdx].view->GetImageView() : VK_NULL_HANDLE;
        }

        return true;
    }

    static constexpr uint32_t MAX_EXTERNAL_CONSUMERS = 4;

    VkParserDecodePictureInfo m_picDispInfo;
    VkFence m_frameCompleteFence;
    VkFence m_frameConsumerDoneFence;
    uint64_t m_frameCompleteTimelineValue;
    uint64_t m_frameConsumerDoneTimelineValue;
    uint64_t m_externalConsumerDoneValues[MAX_EXTERNAL_CONSUMERS]{};
    DecodeFrameBufferIf::ImageSpecsIndex m_imageSpecsIndex;
    uint32_t m_hasFrameCompleteSignalFence : 1;
    uint32_t m_hasFrameCompleteSignalSemaphore : 1;
    uint32_t m_hasConsummerSignalFence : 1;
    uint32_t m_useConsummerSignalSemaphore : 1;
    uint32_t m_inDecodeQueue : 1;
    uint32_t m_inDisplayQueue : 1;
    uint32_t m_ownedByConsummer : 1;
    // The picture's displays queued and not yet taken, and taken by the consumer and not yet released: a
    // picture shown again (AV1 show_existing_frame) is queued while the consumer holds its earlier display.
    uint8_t m_displaysQueued{};
    uint8_t m_displaysHeld{};
    // VPS
    VkSharedBaseObj<VkVideoRefCountBase>  stdVps;
    // SPS
    VkSharedBaseObj<VkVideoRefCountBase>  stdSps;
    // PPS
    VkSharedBaseObj<VkVideoRefCountBase>  stdPps;
    // The session parameters object the picture is decoded with, held until the slot is reused.
    VkSharedBaseObj<VkVideoRefCountBase>  sessionParameters;
    // The bitstream Buffer
    VkSharedBaseObj<VkVideoRefCountBase>  bitstreamData;

    // The filter's pool node
    VkSharedBaseObj<VkVideoRefCountBase>  filterPoolNode;

private:
    std::array<ImageViewState, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES> m_imageViewState;
};

class NvPerFrameDecodeImageSet {
public:

    NvPerFrameDecodeImageSet()
        : m_vkDevCtx()
        , m_queueFamilyIndex((uint32_t)-1)
        , m_frameCompleteSemaphore()
        , m_consumerCompleteSemaphore()
        , m_numImages(0)
        , m_maxNumImageTypeIdx(0)
        , m_perFrameDecodeResources(VulkanVideoFrameBuffer::maxImages)
        , m_imageSpecs()
    {
    }

    int32_t init(const VulkanDeviceContext* vkDevCtx,
        const VkVideoProfileInfoKHR* pDecodeProfile,
        uint32_t                 numImages,
        uint32_t                 maxNumImageTypeIdx,
        const std::array<VulkanVideoFrameBuffer::ImageSpec, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES>& imageSpecs,
        uint32_t                 queueFamilyIndex);

    void Deinit(const VulkanDeviceContext* vkDevCtx);

    ~NvPerFrameDecodeImageSet()
    {
        Deinit(m_vkDevCtx);
        m_vkDevCtx = nullptr;
    }

    NvPerFrameDecodeResources& operator[](unsigned int index)
    {
        assert(index < m_perFrameDecodeResources.size());
        return m_perFrameDecodeResources[index];
    }

    uint32_t size() const
    {
        return m_numImages;
    }

    // reference: the picture is read as a reference, and keeps the image it was decoded into.
    VkResult GetImageSetNewLayout(const VulkanDeviceContext* vkDevCtx,
                                  uint32_t imageIndex, uint8_t imageTypeIdx,
                                  VkImageLayout newImageLayout,
                                  VkVideoPictureResourceInfoKHR* pPictureResource = nullptr,
                                  VulkanVideoFrameBuffer::PictureResourceInfo* pPictureResourceInfo = nullptr,
                                  bool reference = false) {

        VkResult result = VK_SUCCESS;
        if (pPictureResource) {
            if (m_imageSpecs[imageTypeIdx].imageViewArray) {
                // We have an image view that has the same number of layers as the image.
                // In that scenario, while specifying the resource, the API must specifically choose the image layer.
                pPictureResource->baseArrayLayer = imageIndex;
            } else {
                // Let the image view sub-resource specify the image layer.
                pPictureResource->baseArrayLayer = 0;
            }
        }

        bool validImage = m_perFrameDecodeResources[imageIndex].GetImageSetNewLayout(imageTypeIdx,
                                                                                     newImageLayout,
                                                                                     pPictureResource,
                                                                                     pPictureResourceInfo,
                                                                                     reference);

        if (!validImage) {
            result = m_perFrameDecodeResources[imageIndex].CreateImage(
                               vkDevCtx,
                               &m_imageSpecs[imageTypeIdx],
                               imageIndex,
                               m_imageSpecs[imageTypeIdx].imageArray,
                               m_imageSpecs[imageTypeIdx].imageViewArray);

            if (result == VK_SUCCESS) {
                validImage = m_perFrameDecodeResources[imageIndex].GetImageSetNewLayout(imageTypeIdx,
                                                                                        newImageLayout,
                                                                                        pPictureResource,
                                                                                        pPictureResourceInfo);

                assert(validImage);
            }
        }

        return result;
    }

private:
    const VulkanDeviceContext*             m_vkDevCtx;
    uint32_t                               m_queueFamilyIndex;
    VkVideoCoreProfile                     m_videoProfile;
public:
    VkSemaphore                            m_frameCompleteSemaphore;
    VkSemaphore                            m_consumerCompleteSemaphore;
    // External consumer semaphores (imported release semaphores from external processes)
    VkSemaphore                            m_externalConsumerSemaphores[NvPerFrameDecodeResources::MAX_EXTERNAL_CONSUMERS]{};
    DecodeFrameBufferIf::SemSyncTypeIdx    m_externalConsumerTypes[NvPerFrameDecodeResources::MAX_EXTERNAL_CONSUMERS]{};
    // A consumer that did not release a picture within the bound of QueuePictureForDecode's wait;
    // it is not waited for again.
    bool                                   m_externalConsumerStopped[NvPerFrameDecodeResources::MAX_EXTERNAL_CONSUMERS]{};
    uint32_t                               m_numExternalConsumers{0};
private:
    uint32_t                               m_numImages;
    uint32_t                               m_maxNumImageTypeIdx;
    std::vector<NvPerFrameDecodeResources> m_perFrameDecodeResources;
    std::array<VulkanVideoFrameBuffer::ImageSpec, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES>    m_imageSpecs;
    // The queue families of each concurrent image type, which its createInfo points to.
    std::array<std::vector<uint32_t>, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES>               m_concurrentFamilies;
};

class VkVideoFrameBuffer : public VulkanVideoFrameBuffer {
public:

    // How long QueuePictureForDecode waits for an external consumer to release a picture. The
    // dump pool, the slowest in-tree consumer, releases a picture within its own 10 s GPU wait
    // plus the write.
    static constexpr uint64_t externalConsumerWaitTimeoutNs = 20ULL * 1000ULL * 1000ULL * 1000ULL;

    VkVideoFrameBuffer(const VulkanDeviceContext* vkDevCtx)
        : m_vkDevCtx(vkDevCtx)
        , m_displayQueueMutex()
        , m_perFrameDecodeImageSet()
        , m_displayFrames()
        , m_queryPool()
        , m_ownedByDisplayMask(0)
        , m_frameNumInDisplayOrder(0)
        , m_numberParameterUpdates(0)
        , m_maxNumImageTypeIdx(0)
        , m_debug()
    {
    }

    VkResult CreateVideoQueries(uint32_t numSlots, const VulkanDeviceContext* vkDevCtx, const VkVideoProfileInfoKHR* pDecodeProfile)
    {
        assert (numSlots <= maxImages);

        if ((m_queryPool == VK_NULL_HANDLE) && m_vkDevCtx->GetVideoDecodeQueryResultStatusSupport()) {
            // It would be difficult to resize a query pool, so allocate the maximum possible slot.
            numSlots = maxImages;
            VkQueryPoolCreateInfo queryPoolCreateInfo = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            queryPoolCreateInfo.pNext = pDecodeProfile;
            queryPoolCreateInfo.queryType = VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR;
            queryPoolCreateInfo.queryCount = numSlots; // m_numDecodeSurfaces frames worth

            return m_vkDevCtx->CreateQueryPool(*vkDevCtx, &queryPoolCreateInfo, NULL, &m_queryPool);
        }

        return VK_SUCCESS;
    }

    void DestroyVideoQueries() {
        if (m_queryPool != VkQueryPool()) {
            m_vkDevCtx->DestroyQueryPool(*m_vkDevCtx, m_queryPool, NULL);
            m_queryPool = VkQueryPool();
        }
    }

    uint32_t  FlushDisplayQueue()
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);

        uint32_t flushedImages = 0;
        while (!m_displayFrames.empty()) {
            int8_t pictureIndex = (int8_t)m_displayFrames.front().pictureIndex;
            assert((pictureIndex >= 0) && ((uint32_t)pictureIndex < m_perFrameDecodeImageSet.size()));
            m_displayFrames.pop();
            assert(m_perFrameDecodeImageSet[(uint32_t)pictureIndex].m_displaysQueued > 0);
            m_perFrameDecodeImageSet[(uint32_t)pictureIndex].m_displaysQueued--;
            m_perFrameDecodeImageSet[(uint32_t)pictureIndex].m_inDisplayQueue =
                (m_perFrameDecodeImageSet[(uint32_t)pictureIndex].m_displaysQueued > 0);
            if (m_perFrameDecodeImageSet[(uint32_t)pictureIndex].IsAvailable()) {
                // The frame is not released yet - force release it.
                m_perFrameDecodeImageSet[(uint32_t)pictureIndex].Release();
            }
            flushedImages++;
        }

        return flushedImages;
    }

    virtual int32_t InitImagePool(const VkVideoProfileInfoKHR* pDecodeProfile,
                                  uint32_t                 numImages,
                                  uint32_t                 maxNumImageTypeIdx,
                                  const std::array<VulkanVideoFrameBuffer::ImageSpec, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES>& imageSpecs,
                                  uint32_t                 queueFamilyIndex,
                                  int32_t                  numImagesToPreallocate)
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);

        assert(numImages && (numImages <= maxImages) && pDecodeProfile);

        VkResult result = CreateVideoQueries(numImages, m_vkDevCtx, pDecodeProfile);
        if (result != VK_SUCCESS) {
            return 0;
        }

        int32_t imageSetCreateResult =
                m_perFrameDecodeImageSet.init(m_vkDevCtx,
                                              pDecodeProfile,
                                              numImages,
                                              maxNumImageTypeIdx,
                                              imageSpecs,
                                              queueFamilyIndex);

        if (imageSetCreateResult >= 0) {
            m_maxNumImageTypeIdx = maxNumImageTypeIdx;
        }
        m_numberParameterUpdates++;

        return imageSetCreateResult;
    }

    void Deinitialize() {

        FlushDisplayQueue();

        DestroyVideoQueries();

        m_ownedByDisplayMask = 0;
        m_frameNumInDisplayOrder = 0;

        m_perFrameDecodeImageSet.Deinit(m_vkDevCtx);

        if (m_queryPool != VkQueryPool()) {
            m_vkDevCtx->DestroyQueryPool(*m_vkDevCtx, m_queryPool, NULL);
            m_queryPool = VkQueryPool();
        }
    };

    virtual int32_t QueueDecodedPictureForDisplay(int8_t picId, VulkanVideoDisplayPictureInfo* pDispInfo)
    {
        assert((uint32_t)picId < m_perFrameDecodeImageSet.size());

        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        m_perFrameDecodeImageSet[picId].m_displayOrder = m_frameNumInDisplayOrder++;
        m_perFrameDecodeImageSet[picId].m_timestamp = pDispInfo->timestamp;
        m_perFrameDecodeImageSet[picId].m_inDisplayQueue = true;
        m_perFrameDecodeImageSet[picId].m_displaysQueued++;
        m_perFrameDecodeImageSet[picId].AddRef();

        m_displayFrames.push({(uint8_t)picId, m_perFrameDecodeImageSet[picId].m_displayOrder,
                              m_perFrameDecodeImageSet[picId].m_timestamp});

        if (m_debug) {
            LOG_S_INFO << "==> Queue Display Picture picIdx: " << (uint32_t)picId
                      << "\t\tdisplayOrder: " << m_perFrameDecodeImageSet[picId].m_displayOrder << "\tdecodeOrder: " << m_perFrameDecodeImageSet[picId].m_decodeOrder
                      << "\ttimestamp " << m_perFrameDecodeImageSet[picId].m_timestamp << std::endl;
        }
        return picId;
    }

    virtual int32_t QueuePictureForDecode(int8_t picId, VkParserDecodePictureInfo* pDecodePictureInfo,
                                          ReferencedObjectsInfo* pReferencedObjectsInfo,
                                          FrameSynchronizationInfo* pFrameSynchronizationInfo)
    {
        assert((uint32_t)picId < m_perFrameDecodeImageSet.size());

        // 1. Producer fence: wait for decode/filter to finish with this slot
        if (pFrameSynchronizationInfo->syncOnFrameCompleteFence == 1) {
            assert(m_perFrameDecodeImageSet[picId].m_frameCompleteFence != VK_NULL_HANDLE);

            vk::WaitAndResetFence(m_vkDevCtx, *m_vkDevCtx, m_perFrameDecodeImageSet[picId].m_frameCompleteFence,
                                  true, "frameCompleteFence");
        }

        // 2. Consumer fence: wait for graphics presentation to finish reading
        if ((m_perFrameDecodeImageSet[picId].m_hasConsummerSignalFence == 1) &&
             (m_perFrameDecodeImageSet[picId].m_frameConsumerDoneFence != VK_NULL_HANDLE)) {

            vk::WaitAndResetFence(m_vkDevCtx, *m_vkDevCtx, m_perFrameDecodeImageSet[picId].m_frameConsumerDoneFence,
                                  true, "frameConsumerDoneFence");
            m_perFrameDecodeImageSet[picId].m_hasConsummerSignalFence = false;
        }

        // 3. External consumer TL semaphores (dump pool, presenter). The wait is bounded: a
        //    consumer that has not released the picture by then is reported, and the frame
        //    buffer stops waiting for it, so that a consumer that died cannot stop the decode.
        for (uint32_t c = 0; c < m_perFrameDecodeImageSet.m_numExternalConsumers; c++) {
            if ((m_perFrameDecodeImageSet.m_externalConsumerSemaphores[c] != VK_NULL_HANDLE) &&
                !m_perFrameDecodeImageSet.m_externalConsumerStopped[c]) {
                uint64_t waitValue = m_perFrameDecodeImageSet[picId].m_externalConsumerDoneValues[c];
                if (waitValue > 0) {
                    VkSemaphoreWaitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                    waitInfo.semaphoreCount = 1;
                    waitInfo.pSemaphores = &m_perFrameDecodeImageSet.m_externalConsumerSemaphores[c];
                    waitInfo.pValues = &waitValue;
                    const VkResult waitResult = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo,
                                                                           externalConsumerWaitTimeoutNs);
                    if (waitResult != VK_SUCCESS) {
                        uint64_t currentValue = 0;
                        m_vkDevCtx->GetSemaphoreCounterValue(*m_vkDevCtx,
                                                             m_perFrameDecodeImageSet.m_externalConsumerSemaphores[c],
                                                             &currentValue);
                        LOG_ERROR("external consumer %u did not release picture %d within %llu ms "
                                "(waiting for %llu, at %llu, result %d); it is not waited for again\n",
                                c, (int)picId,
                                (unsigned long long)(externalConsumerWaitTimeoutNs / (1000ULL * 1000ULL)),
                                (unsigned long long)waitValue, (unsigned long long)currentValue, waitResult);
                        m_perFrameDecodeImageSet.m_externalConsumerStopped[c] = true;
                    }
                } else {
#if 0
                    LOG_INFO(" [External consumer %d: value=%llu of sem %llx SKIP]", c,
                            (unsigned long long)waitValue,
                            (unsigned long long)m_perFrameDecodeImageSet.m_externalConsumerSemaphores[c]);
#endif
                }
            }
        }

        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        m_perFrameDecodeImageSet[picId].m_picDispInfo = *pDecodePictureInfo;
        m_perFrameDecodeImageSet[picId].m_inDecodeQueue = true;
        m_perFrameDecodeImageSet[picId].m_imageSpecsIndex = pFrameSynchronizationInfo->imageSpecsIndex;
        m_perFrameDecodeImageSet[picId].stdPps = pReferencedObjectsInfo->stdPps;
        m_perFrameDecodeImageSet[picId].stdSps = pReferencedObjectsInfo->stdSps;
        m_perFrameDecodeImageSet[picId].stdVps = pReferencedObjectsInfo->stdVps;
        m_perFrameDecodeImageSet[picId].sessionParameters = pReferencedObjectsInfo->sessionParameters;
        m_perFrameDecodeImageSet[picId].bitstreamData = pReferencedObjectsInfo->bitstreamData;
        m_perFrameDecodeImageSet[picId].filterPoolNode = pReferencedObjectsInfo->filterPoolNode;

        if (m_debug) {
            LOG_S_INFO << "==> Queue Decode Picture picIdx: " << (uint32_t)picId
                      << "\t\tdisplayOrder: " << m_perFrameDecodeImageSet[picId].m_displayOrder << "\tdecodeOrder: " << m_perFrameDecodeImageSet[picId].m_decodeOrder
                      << std::endl;
        }

        if (pFrameSynchronizationInfo->hasFrameCompleteSignalFence) {
            pFrameSynchronizationInfo->frameCompleteFence = m_perFrameDecodeImageSet[picId].m_frameCompleteFence;
            if (pFrameSynchronizationInfo->frameCompleteFence) {
                m_perFrameDecodeImageSet[picId].m_hasFrameCompleteSignalFence = true;
            }
        }

        if (pFrameSynchronizationInfo->hasFrameCompleteSignalSemaphore) {
            pFrameSynchronizationInfo->frameCompleteSemaphore = m_perFrameDecodeImageSet.m_frameCompleteSemaphore;
            if (pFrameSynchronizationInfo->frameCompleteSemaphore != VK_NULL_HANDLE) {

                pFrameSynchronizationInfo->decodeCompleteTimelineValue = DecodeFrameBufferIf::GetSemaphoreValue(
                                                                            DecodeFrameBufferIf::SEM_SYNC_TYPE_IDX_DECODE,
                                                                            m_perFrameDecodeImageSet[picId].m_decodeOrder);

                if (pFrameSynchronizationInfo->hasFilterSignalSemaphore) {
                    pFrameSynchronizationInfo->filterCompleteTimelineValue = DecodeFrameBufferIf::GetSemaphoreValue(
                                                                              DecodeFrameBufferIf::SEM_SYNC_TYPE_IDX_FILTER,
                                                                              m_perFrameDecodeImageSet[picId].m_decodeOrder);

                    m_perFrameDecodeImageSet[picId].m_frameCompleteTimelineValue = pFrameSynchronizationInfo->filterCompleteTimelineValue;

                } else {

                    m_perFrameDecodeImageSet[picId].m_frameCompleteTimelineValue = pFrameSynchronizationInfo->decodeCompleteTimelineValue;

                }

                m_perFrameDecodeImageSet[picId].m_hasFrameCompleteSignalSemaphore = true;
            }
        }

        if (m_perFrameDecodeImageSet[picId].m_useConsummerSignalSemaphore) {
            pFrameSynchronizationInfo->hasFrameConsumerSignalSemaphore = true;
            pFrameSynchronizationInfo->consumerCompleteSemaphore = m_perFrameDecodeImageSet.m_consumerCompleteSemaphore;
            pFrameSynchronizationInfo->frameConsumerDoneTimelineValue = m_perFrameDecodeImageSet[picId].m_frameConsumerDoneTimelineValue;
            m_perFrameDecodeImageSet[picId].m_useConsummerSignalSemaphore = false;
        }

        pFrameSynchronizationInfo->queryPool = m_queryPool;
        pFrameSynchronizationInfo->startQueryId = picId;
        pFrameSynchronizationInfo->numQueries = 1;

        return picId;
    }

    // dequeue
    virtual int32_t DequeueDecodedPicture(VulkanDecodedFrame* pDecodedFrame)
    {
        int numberofPendingFrames = 0;
        int pictureIndex = -1;
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        if (!m_displayFrames.empty()) {
            numberofPendingFrames = (int)m_displayFrames.size();
            const DisplayQueueEntry display = m_displayFrames.front();
            pictureIndex = display.pictureIndex;
            assert((pictureIndex >= 0) && ((uint32_t)pictureIndex < m_perFrameDecodeImageSet.size()));
            // The consumer may still hold an earlier display of the picture: each display is released on its own.
            m_ownedByDisplayMask |= (1 << pictureIndex);
            m_displayFrames.pop();
            m_perFrameDecodeImageSet[pictureIndex].m_displayOrder = display.displayOrder;
            m_perFrameDecodeImageSet[pictureIndex].m_timestamp = display.timestamp;
            assert(m_perFrameDecodeImageSet[pictureIndex].m_displaysQueued > 0);
            m_perFrameDecodeImageSet[pictureIndex].m_displaysQueued--;
            m_perFrameDecodeImageSet[pictureIndex].m_displaysHeld++;
            m_perFrameDecodeImageSet[pictureIndex].m_inDisplayQueue = (m_perFrameDecodeImageSet[pictureIndex].m_displaysQueued > 0);
            m_perFrameDecodeImageSet[pictureIndex].m_ownedByConsummer = true;
        }

        if ((uint32_t)pictureIndex < m_perFrameDecodeImageSet.size()) {
            pDecodedFrame->pictureIndex = pictureIndex;

            pDecodedFrame->imageLayerIndex = m_perFrameDecodeImageSet[pictureIndex].m_picDispInfo.imageLayerIndex;

            {
                uint8_t displayOutImageType = m_perFrameDecodeImageSet[pictureIndex].m_imageSpecsIndex.displayOut;
                if (m_perFrameDecodeImageSet[pictureIndex].ImageExist(displayOutImageType)) {
                    pDecodedFrame->imageViews[VulkanDisplayFrame::IMAGE_VIEW_TYPE_OPTIMAL_DISPLAY].view = m_perFrameDecodeImageSet[pictureIndex].GetImageView(displayOutImageType);
                    pDecodedFrame->imageViews[VulkanDisplayFrame::IMAGE_VIEW_TYPE_OPTIMAL_DISPLAY].singleLevelView = m_perFrameDecodeImageSet[pictureIndex].GetSingleLevelImageView(displayOutImageType);
                    pDecodedFrame->imageViews[VulkanDisplayFrame::IMAGE_VIEW_TYPE_OPTIMAL_DISPLAY].inUse = true;

                    VulkanVideoFrameBuffer::PictureResourceInfo displayResInfo{};
                    m_perFrameDecodeImageSet[pictureIndex].GetImageSetNewLayout(
                        displayOutImageType, VK_IMAGE_LAYOUT_MAX_ENUM,
                        nullptr, &displayResInfo);
                    VkImageLayout trackedLayout = displayResInfo.currentImageLayout;
                    if (trackedLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR ||
                        trackedLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR) {
                        pDecodedFrame->outputImageLayout = trackedLayout;
                    }
                }
            }

            {
                uint8_t linearOutImageType = m_perFrameDecodeImageSet[pictureIndex].m_imageSpecsIndex.linearOut;
                if (linearOutImageType == InvalidImageTypeIdx) {
                    linearOutImageType = m_perFrameDecodeImageSet[pictureIndex].m_imageSpecsIndex.decodeOut;
                }

                if (m_perFrameDecodeImageSet[pictureIndex].ImageExist(linearOutImageType)) {
                    pDecodedFrame->imageViews[VulkanDisplayFrame::IMAGE_VIEW_TYPE_LINEAR].view = m_perFrameDecodeImageSet[pictureIndex].GetImageView(linearOutImageType);
                    pDecodedFrame->imageViews[VulkanDisplayFrame::IMAGE_VIEW_TYPE_LINEAR].singleLevelView = m_perFrameDecodeImageSet[pictureIndex].GetSingleLevelImageView(linearOutImageType);
                    pDecodedFrame->imageViews[VulkanDisplayFrame::IMAGE_VIEW_TYPE_LINEAR].inUse = true;
                }
            }

            pDecodedFrame->displayWidth  = m_perFrameDecodeImageSet[pictureIndex].m_picDispInfo.displayWidth;
            pDecodedFrame->displayHeight = m_perFrameDecodeImageSet[pictureIndex].m_picDispInfo.displayHeight;

            if (m_perFrameDecodeImageSet[pictureIndex].m_hasFrameCompleteSignalFence) {
                pDecodedFrame->frameCompleteFence = m_perFrameDecodeImageSet[pictureIndex].m_frameCompleteFence;
                m_perFrameDecodeImageSet[pictureIndex].m_hasFrameCompleteSignalFence = false;
            } else {
                pDecodedFrame->frameCompleteFence = VkFence();
            }

            if (m_perFrameDecodeImageSet[pictureIndex].m_hasFrameCompleteSignalSemaphore) {
                pDecodedFrame->frameCompleteSemaphore = m_perFrameDecodeImageSet.m_frameCompleteSemaphore;
                pDecodedFrame->frameCompleteDoneSemValue = m_perFrameDecodeImageSet[pictureIndex].m_frameCompleteTimelineValue;
                m_perFrameDecodeImageSet[pictureIndex].m_hasFrameCompleteSignalSemaphore = false;

                pDecodedFrame->consumerCompleteSemaphore = m_perFrameDecodeImageSet.m_consumerCompleteSemaphore;
                pDecodedFrame->frameConsumerDoneSemValue = DecodeFrameBufferIf::GetSemaphoreValue(
                                                               DecodeFrameBufferIf::SEM_SYNC_TYPE_IDX_DISPLAY,
                                                               m_perFrameDecodeImageSet[pictureIndex].m_displayOrder);

            } else {
                pDecodedFrame->frameCompleteSemaphore = VK_NULL_HANDLE;
            }

            pDecodedFrame->frameConsumerDoneFence = m_perFrameDecodeImageSet[pictureIndex].m_frameConsumerDoneFence;

            // Populate expected external consumer done values for this frame.
            // The decoder service uses these to know what values consumers will signal.
            pDecodedFrame->numExternalConsumers = m_perFrameDecodeImageSet.m_numExternalConsumers;
            for (uint32_t c = 0; c < m_perFrameDecodeImageSet.m_numExternalConsumers; c++) {
                uint64_t value = DecodeFrameBufferIf::GetSemaphoreValue(
                    m_perFrameDecodeImageSet.m_externalConsumerTypes[c],
                    m_perFrameDecodeImageSet[pictureIndex].m_displayOrder);
                m_perFrameDecodeImageSet[pictureIndex].m_externalConsumerDoneValues[c] = value;
                pDecodedFrame->externalConsumerDoneValues[c] = value;
            }

            pDecodedFrame->timestamp = m_perFrameDecodeImageSet[pictureIndex].m_timestamp;
            pDecodedFrame->decodeOrder = m_perFrameDecodeImageSet[pictureIndex].m_decodeOrder;
            pDecodedFrame->displayOrder = m_perFrameDecodeImageSet[pictureIndex].m_displayOrder;

            pDecodedFrame->queryPool = m_queryPool;
            pDecodedFrame->startQueryId = pictureIndex;
            pDecodedFrame->numQueries = 1;
        }

        if (m_debug) {
            LOG_S_INFO << "<<<<<<<<<<< Dequeue from Display: " << pictureIndex << " out of "
                      << numberofPendingFrames << " ===========" << std::endl;
        }
        return numberofPendingFrames;
    }

    virtual int32_t ReleaseDisplayedPicture(DecodedFrameRelease** pDecodedFramesRelease, uint32_t numFramesToRelease)
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        for (uint32_t i = 0; i < numFramesToRelease; i++) {
            const DecodedFrameRelease* pDecodedFrameRelease = pDecodedFramesRelease[i];
            int picId = pDecodedFrameRelease->pictureIndex;
            assert((picId >= 0) && ((uint32_t)picId < m_perFrameDecodeImageSet.size()));

            assert(m_perFrameDecodeImageSet[picId].m_decodeOrder == pDecodedFrameRelease->decodeOrder);
            // One of the picture's displays: the last one taken, or an earlier one of a picture shown again.
            assert(pDecodedFrameRelease->displayOrder <= m_perFrameDecodeImageSet[picId].m_displayOrder);

            assert(m_ownedByDisplayMask & (1 << picId));
            assert(m_perFrameDecodeImageSet[picId].m_displaysHeld > 0);
            m_perFrameDecodeImageSet[picId].m_displaysHeld--;
            if (m_perFrameDecodeImageSet[picId].m_displaysHeld == 0) {
                m_ownedByDisplayMask &= ~(1 << picId);
                m_perFrameDecodeImageSet[picId].m_ownedByConsummer = false;
                m_perFrameDecodeImageSet[picId].m_inDecodeQueue = false;
            }
            // Each display took its own reference (QueueDecodedPictureForDisplay).
            m_perFrameDecodeImageSet[picId].Release();

            m_perFrameDecodeImageSet[picId].m_hasConsummerSignalFence = pDecodedFrameRelease->hasConsummerSignalFence;
            m_perFrameDecodeImageSet[picId].m_useConsummerSignalSemaphore = pDecodedFrameRelease->hasConsummerSignalSemaphore;
            if (pDecodedFrameRelease->hasConsummerSignalSemaphore) {
                m_perFrameDecodeImageSet[picId].m_frameConsumerDoneTimelineValue =
                        DecodeFrameBufferIf::GetSemaphoreValue(
                            DecodeFrameBufferIf::SEM_SYNC_TYPE_IDX_DISPLAY,
                            pDecodedFrameRelease->displayOrder);
            }
        }
        return 0;
    }

    virtual int32_t AddExternalConsumer(VkSemaphore importedReleaseSemaphore,
                                        DecodeFrameBufferIf::SemSyncTypeIdx consumerType) override
    {
        uint32_t idx = m_perFrameDecodeImageSet.m_numExternalConsumers;
        if (idx >= NvPerFrameDecodeResources::MAX_EXTERNAL_CONSUMERS) {
            return -1;
        }
        m_perFrameDecodeImageSet.m_externalConsumerSemaphores[idx] = importedReleaseSemaphore;
        m_perFrameDecodeImageSet.m_externalConsumerTypes[idx] = consumerType;
        m_perFrameDecodeImageSet.m_externalConsumerStopped[idx] = false;
        m_perFrameDecodeImageSet.m_numExternalConsumers = idx + 1;
        return static_cast<int32_t>(idx);
    }

    virtual int ExportFrameCompleteSemaphoreFd() override
    {
        if (m_perFrameDecodeImageSet.m_frameCompleteSemaphore == VK_NULL_HANDLE) {
            return -1;
        }
        auto pfnGetSemaphoreFd = (PFN_vkGetSemaphoreFdKHR)
            m_vkDevCtx->GetDeviceProcAddr(*m_vkDevCtx, "vkGetSemaphoreFdKHR");
        if (!pfnGetSemaphoreFd) {
            return -1;
        }
        VkSemaphoreGetFdInfoKHR getFdInfo{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
        getFdInfo.semaphore = m_perFrameDecodeImageSet.m_frameCompleteSemaphore;
        getFdInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        VkResult result = pfnGetSemaphoreFd(*m_vkDevCtx, &getFdInfo, &fd);
        return (result == VK_SUCCESS) ? fd : -1;
    }

    virtual VkSemaphore GetConsumerCompleteSemaphore() const override {
        return m_perFrameDecodeImageSet.m_consumerCompleteSemaphore;
    }

    virtual int32_t GetImageResourcesByIndex(uint32_t numResources,
                                             const int8_t* referenceSlotIndexes,
                                             uint8_t imageTypeIdx,
                                             VkVideoPictureResourceInfoKHR* pPictureResources,
                                             PictureResourceInfo* pPictureResourcesInfo,
                                             VkImageLayout newImageLayerLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR)
    {
        assert(pPictureResources);
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        for (unsigned int resId = 0; resId < numResources; resId++) {
            if ((uint32_t)referenceSlotIndexes[resId] < m_perFrameDecodeImageSet.size()) {

                VkResult result = m_perFrameDecodeImageSet.GetImageSetNewLayout(m_vkDevCtx,
                                     referenceSlotIndexes[resId], imageTypeIdx,
                                     newImageLayerLayout,
                                     &pPictureResources[resId],
                                     &pPictureResourcesInfo[resId],
                                     true);

                assert(result == VK_SUCCESS);
                if (result != VK_SUCCESS) {
                    return -1;
                }

                assert(pPictureResources[resId].sType == VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR);
            }
        }
        return numResources;
    }

    virtual int32_t GetCurrentImageResourceByIndex(int8_t referenceSlotIndex, uint8_t imageTypeIdx,
                                                   VkVideoPictureResourceInfoKHR* pPictureResource,
                                                   PictureResourceInfo* pPictureResourceInfo,
                                                   VkImageLayout newImageLayerLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR)
    {
        assert(pPictureResource);
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        if ((uint32_t)referenceSlotIndex < m_perFrameDecodeImageSet.size()) {

            VkResult result = m_perFrameDecodeImageSet.GetImageSetNewLayout(m_vkDevCtx,
                                                                            referenceSlotIndex,
                                                                            imageTypeIdx,
                                                                            newImageLayerLayout,
                                                                            pPictureResource,
                                                                            pPictureResourceInfo);
            assert(result == VK_SUCCESS);
            if (result != VK_SUCCESS) {
                return -1;
            }

            assert(pPictureResource->sType == VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR);

        }
        return referenceSlotIndex;
    }

    virtual int32_t GetCurrentImageResourceByIndex(int8_t referenceSlotIndex, uint8_t imageTypeIdx,
                                                   VkSharedBaseObj<VkImageResourceView>& imageView)
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        if ((uint32_t)referenceSlotIndex < m_perFrameDecodeImageSet.size()) {
            imageView = m_perFrameDecodeImageSet[referenceSlotIndex].GetImageView(imageTypeIdx);
            return referenceSlotIndex;
        }
        return -1;
    }

    virtual int32_t ReleaseImageResources(uint32_t numResources, const uint32_t* indexes)
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        for (unsigned int resId = 0; resId < numResources; resId++) {
            if ((uint32_t)indexes[resId] < m_perFrameDecodeImageSet.size()) {
                m_perFrameDecodeImageSet[indexes[resId]].Deinit(m_vkDevCtx);
            }
        }
        return (int32_t)m_perFrameDecodeImageSet.size();
    }

    virtual uint64_t SetPicNumInDecodeOrder(int32_t picId, uint64_t picNumInDecodeOrder)
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        if ((uint32_t)picId < m_perFrameDecodeImageSet.size()) {
            uint64_t oldPicNumInDecodeOrder = m_perFrameDecodeImageSet[picId].m_decodeOrder;
            m_perFrameDecodeImageSet[picId].m_decodeOrder = picNumInDecodeOrder;
            return oldPicNumInDecodeOrder;
        }
        assert(false);
        return (uint64_t)-1;
    }

    virtual int32_t SetPicNumInDisplayOrder(int32_t picId, int32_t picNumInDisplayOrder)
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        if ((uint32_t)picId < m_perFrameDecodeImageSet.size()) {
            int32_t oldPicNumInDisplayOrder = m_perFrameDecodeImageSet[picId].m_displayOrder;
            m_perFrameDecodeImageSet[picId].m_displayOrder = picNumInDisplayOrder;
            return oldPicNumInDisplayOrder;
        }
        assert(false);
        return -1;
    }

    virtual vkPicBuffBase* ReservePictureBuffer()
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        // The free picture decoded longest ago, whatever the others hold.
        int32_t foundPicId = -1;
        int64_t minDecodeOrder = std::numeric_limits<int64_t>::max();
        uint32_t numAvailablePictures = 0;
        for (uint32_t picId = 0; picId < m_perFrameDecodeImageSet.size(); picId++) {
            if (m_perFrameDecodeImageSet[picId].IsAvailable()) {
                numAvailablePictures++;
                if ((int64_t)m_perFrameDecodeImageSet[picId].m_decodeOrder < minDecodeOrder) {
                    foundPicId = picId;
                    minDecodeOrder = (int64_t)m_perFrameDecodeImageSet[picId].m_decodeOrder;
                }
            }
        }

        if (foundPicId >= 0) {
            m_perFrameDecodeImageSet[foundPicId].Reset();
            m_perFrameDecodeImageSet[foundPicId].AddRef();
            m_perFrameDecodeImageSet[foundPicId].m_picIdx = foundPicId;

            if (m_debug) {
                LOG_S_INFO << "==> ReservePictureBuffer picIdx: " << (uint32_t)foundPicId << " of " << numAvailablePictures
                          << "\t\tdisplayOrder: " << m_perFrameDecodeImageSet[foundPicId].m_decodeOrder << "\tdecodeOrder: "
                          << m_perFrameDecodeImageSet[foundPicId].m_decodeOrder
                          << "\ttimestamp " << m_perFrameDecodeImageSet[foundPicId].m_timestamp << std::endl;
            }

            return &m_perFrameDecodeImageSet[foundPicId];
        }

        assert(foundPicId >= 0);
        return NULL;
    }

    virtual uint32_t GetCurrentNumberQueueSlots() const
    {
        std::lock_guard<std::mutex> lock(m_displayQueueMutex);
        return m_perFrameDecodeImageSet.size();
    }

    virtual ~VkVideoFrameBuffer()
    {
        Deinitialize();
    }

private:
    const VulkanDeviceContext* m_vkDevCtx;
    mutable std::mutex       m_displayQueueMutex;
    NvPerFrameDecodeImageSet m_perFrameDecodeImageSet;
    // One display of a picture: a picture shown again is queued again, with the order and time of that display.
    struct DisplayQueueEntry {
        uint8_t  pictureIndex;
        uint32_t displayOrder;
        uint64_t timestamp;
    };
    std::queue<DisplayQueueEntry> m_displayFrames;
    VkQueryPool              m_queryPool;
    uint32_t                 m_ownedByDisplayMask;
    int32_t                  m_frameNumInDisplayOrder;
    uint32_t                 m_numberParameterUpdates;
    uint32_t                 m_maxNumImageTypeIdx : 4;
    uint32_t                 m_debug : 1;
};

// Pre C++17 compatibility
constexpr size_t VulkanVideoFrameBuffer::maxImages;

VkResult VulkanVideoFrameBuffer::Create(const VulkanDeviceContext* vkDevCtx,
                                        VkSharedBaseObj<VulkanVideoFrameBuffer>& vkVideoFrameBuffer)
{
    VkSharedBaseObj<VkVideoFrameBuffer> videoFrameBuffer(new VkVideoFrameBuffer(vkDevCtx));
    if (videoFrameBuffer) {
        vkVideoFrameBuffer = videoFrameBuffer;
        return VK_SUCCESS;
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

VkResult NvPerFrameDecodeResources::CreateImage( const VulkanDeviceContext* vkDevCtx,
                                                 const VulkanVideoFrameBuffer::ImageSpec* pImageSpec,
                                                 uint32_t                                 imageIndex,
                                                 VkSharedBaseObj<VkImageResource>&        imageArrayParent,
                                                 VkSharedBaseObj<VkImageResourceView>&    imageViewArrayParent)
{
    VkResult result = VK_SUCCESS;

    if (false) {
        LOG_S_INFO << "Create FB Image: " << (int)pImageSpec->imageTypeIdx << " : " << imageIndex
                                                               << ", extent: " << pImageSpec->createInfo.extent.width << " x "
                                                               << pImageSpec->createInfo.extent.height << ", format "
                                                               << pImageSpec->createInfo.format
                                                               << std::endl;
    }
    if (!ImageExist(pImageSpec->imageTypeIdx) || m_imageViewState[pImageSpec->imageTypeIdx].recreateImage) {

        m_imageViewState[pImageSpec->imageTypeIdx].currentLayerLayout = pImageSpec->createInfo.initialLayout;

        VkSharedBaseObj<VkImageResource> imageResource;
        if (!imageArrayParent) {
            if (pImageSpec->exportHandleTypes != 0) {
                // External consumer export: create with DRM modifier + export setup
                result = VkImageResource::CreateExportable(vkDevCtx,
                                                 &pImageSpec->createInfo,
                                                 pImageSpec->memoryProperty,
                                                 pImageSpec->exportHandleTypes,
                                                 pImageSpec->exportDrmModifier,
                                                 imageResource);
            } else {
                result = VkImageResource::Create(vkDevCtx,
                                                 &pImageSpec->createInfo,
                                                 pImageSpec->memoryProperty,
                                                 imageResource);
            }
            if (result != VK_SUCCESS) {
                return result;
            }
        } else {
            // We are using a parent array image
            imageResource = imageArrayParent;
        }

        // Record the image before any view is attempted. The view is optional
        // (see ImageViewState::imageResource); the image is what makes the
        // resource exist.
        m_imageViewState[pImageSpec->imageTypeIdx].imageResource = imageResource;

        if (!imageViewArrayParent) {

            uint32_t baseArrayLayer = imageArrayParent ? imageIndex : 0;
            VkImageSubresourceRange subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, pImageSpec->createInfo.mipLevels - 1, 1, baseArrayLayer, 1 };
            if (pImageSpec->ycbcrConversion != VK_NULL_HANDLE) {
                // Pass storage usage as planeUsageOverride so per-plane storage
                // views are created alongside the combined sampled view.
                VkImageUsageFlags planeUsage =
                    (pImageSpec->createInfo.usage & VK_IMAGE_USAGE_STORAGE_BIT)
                        ? VK_IMAGE_USAGE_STORAGE_BIT : 0;
                result = VkImageResourceView::Create(vkDevCtx, imageResource,
                                                     subresourceRange, planeUsage,
                                                     pImageSpec->ycbcrConversion,
                                                     pImageSpec->createInfo.usage,
                                                     m_imageViewState[pImageSpec->imageTypeIdx].view);
            } else {
                result = VkImageResourceView::Create(vkDevCtx, imageResource,
                                                     subresourceRange,
                                                     m_imageViewState[pImageSpec->imageTypeIdx].view);
            }

            if (result != VK_SUCCESS) {
                return result;
            }

            m_imageViewState[pImageSpec->imageTypeIdx].singleLevelView = m_imageViewState[pImageSpec->imageTypeIdx].view;

        } else {

            m_imageViewState[pImageSpec->imageTypeIdx].view = imageViewArrayParent;

            VkImageSubresourceRange subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, pImageSpec->createInfo.mipLevels - 1, 1, imageIndex, 1 };
            result = VkImageResourceView::Create(vkDevCtx, imageResource,
                                                 subresourceRange,
                                                 m_imageViewState[pImageSpec->imageTypeIdx].singleLevelView);
            if (result != VK_SUCCESS) {
                return result;
            }
        }
    }

    m_imageViewState[pImageSpec->imageTypeIdx].currentLayerLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    m_imageViewState[pImageSpec->imageTypeIdx].recreateImage = false;
    return result;
}

VkResult NvPerFrameDecodeResources::init(const VulkanDeviceContext* vkDevCtx)
{

    // The fence waited on for the first frame should be signaled.
    const VkFenceCreateInfo fenceFrameCompleteInfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr,
                                                       VK_FENCE_CREATE_SIGNALED_BIT };
    VkResult result = vkDevCtx->CreateFence(*vkDevCtx, &fenceFrameCompleteInfo, nullptr, &m_frameCompleteFence);

    const VkFenceCreateInfo fenceInfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr };
    result = vkDevCtx->CreateFence(*vkDevCtx, &fenceInfo, nullptr, &m_frameConsumerDoneFence);
    assert(result == VK_SUCCESS);

    Reset();

    return result;
}

void NvPerFrameDecodeResources::Deinit(const VulkanDeviceContext* vkDevCtx)
{
    bitstreamData = nullptr;
    stdPps = nullptr;
    stdSps = nullptr;
    stdVps = nullptr;
    sessionParameters = nullptr;
    filterPoolNode = nullptr;

    if (vkDevCtx == nullptr) {
        assert ((m_frameCompleteFence == VK_NULL_HANDLE) &&
                (m_frameConsumerDoneFence == VK_NULL_HANDLE));
        return;
    }

    if (m_frameCompleteFence != VkFence()) {
        vkDevCtx->DestroyFence(*vkDevCtx, m_frameCompleteFence, nullptr);
        m_frameCompleteFence = VkFence();
    }

    if (m_frameConsumerDoneFence != VkFence()) {
        vkDevCtx->DestroyFence(*vkDevCtx, m_frameConsumerDoneFence, nullptr);
        m_frameConsumerDoneFence = VkFence();
    }

    for (uint32_t imageTypeIdx = 0; imageTypeIdx < DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES; imageTypeIdx++) {

        m_imageViewState[imageTypeIdx].view = nullptr;
        m_imageViewState[imageTypeIdx].imageResource = nullptr;
        m_imageViewState[imageTypeIdx].singleLevelView = nullptr;
    }

    Reset();
}

int32_t NvPerFrameDecodeImageSet::init(const VulkanDeviceContext* vkDevCtx,
                                       const VkVideoProfileInfoKHR* pDecodeProfile,
                                       uint32_t                 numImages,
                                       uint32_t                 maxNumImageTypeIdx,
                                       const std::array<VulkanVideoFrameBuffer::ImageSpec, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES>& imageSpecs,
                                       uint32_t                 queueFamilyIndex)
{
    if (numImages > m_perFrameDecodeResources.size()) {
        assert(!"Number of requested images exceeds the max size of the image array");
        return -1;
    }

    m_vkDevCtx = vkDevCtx;

    for (uint32_t imageIndex = m_numImages; imageIndex < numImages; imageIndex++) {
        VkResult result = m_perFrameDecodeResources[imageIndex].init(vkDevCtx);
        assert(result == VK_SUCCESS);
        if (result != VK_SUCCESS) {
            return -1;
        }
    }

    // Create timeline semaphores instead of binary semaphores.
    // Only create if not already created - on reconfigure, we MUST reuse the existing
    // semaphores to avoid corrupting in-flight synchronization.
    if (m_frameCompleteSemaphore == VK_NULL_HANDLE) {
        VkExportSemaphoreCreateInfo exportInfo = {};
        exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        exportInfo.pNext = nullptr;
#ifdef _WIN32
        exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#else
        exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
#endif

        VkSemaphoreTypeCreateInfo timelineCreateInfo = {};
        timelineCreateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        timelineCreateInfo.pNext = &exportInfo;
        timelineCreateInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        timelineCreateInfo.initialValue = 0ULL;

        VkSemaphoreCreateInfo semInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timelineCreateInfo };
        VkResult result = vkDevCtx->CreateSemaphore(*vkDevCtx, &semInfo, nullptr, &m_frameCompleteSemaphore);
        assert(result == VK_SUCCESS);
        if (result != VK_SUCCESS) {
            return -1;
        }

        result = vkDevCtx->CreateSemaphore(*vkDevCtx, &semInfo, nullptr, &m_consumerCompleteSemaphore);
        assert(result == VK_SUCCESS);
        if (result != VK_SUCCESS) {
            return -1;
        }
    }

    m_videoProfile.InitFromProfile(pDecodeProfile);

    m_queueFamilyIndex = queueFamilyIndex;

    for (uint32_t imageTypeIdx = 0; imageTypeIdx < maxNumImageTypeIdx; imageTypeIdx++) {

        if (!(imageSpecs[imageTypeIdx].imageTypeIdx < DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES)) {
            continue;
        }

        const bool reconfigureImages = ((m_numImages != 0) &&
                (m_imageSpecs[imageTypeIdx].createInfo.sType == VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO)) &&
                      ((m_imageSpecs[imageTypeIdx].createInfo.format != imageSpecs[imageTypeIdx].createInfo.format) ||
                       (m_imageSpecs[imageTypeIdx].createInfo.extent.width < imageSpecs[imageTypeIdx].createInfo.extent.width) ||
                       (m_imageSpecs[imageTypeIdx].createInfo.extent.height < imageSpecs[imageTypeIdx].createInfo.extent.height));


        const bool usesImageViewArray = imageSpecs[imageTypeIdx].usesImageViewArray;
        const bool usesImageArray     = usesImageViewArray ? true : imageSpecs[imageTypeIdx].usesImageArray;

        const bool updateFrameBufferGeometry = (m_numImages != 0) &&
                (m_imageSpecs[imageTypeIdx].createInfo.extent != imageSpecs[imageTypeIdx].createInfo.extent);

        VkExtent3D maxExtent(imageSpecs[imageTypeIdx].createInfo.extent);
        if (reconfigureImages || updateFrameBufferGeometry) {

            if (false) {
                LOG_S_INFO << "Reconfigure FB: " << (int)imageTypeIdx << ", extent: " << m_imageSpecs[imageTypeIdx].createInfo.extent.width << " x "
                                                                       << m_imageSpecs[imageTypeIdx].createInfo.extent.height << " to "
                                                                       << imageSpecs[imageTypeIdx].createInfo.extent.width << " x "
                                                                       << imageSpecs[imageTypeIdx].createInfo.extent.height
                                                                       << std::endl;
            }
            assert(m_imageSpecs[imageTypeIdx].usesImageArray == imageSpecs[imageTypeIdx].usesImageArray);
            assert(m_imageSpecs[imageTypeIdx].usesImageViewArray == imageSpecs[imageTypeIdx].usesImageViewArray);
            maxExtent.width  = std::max(m_imageSpecs[imageTypeIdx].createInfo.extent.width,  imageSpecs[imageTypeIdx].createInfo.extent.width);
            maxExtent.height = std::max(m_imageSpecs[imageTypeIdx].createInfo.extent.height, imageSpecs[imageTypeIdx].createInfo.extent.height);
            maxExtent.depth  = std::max(m_imageSpecs[imageTypeIdx].createInfo.extent.depth,  imageSpecs[imageTypeIdx].createInfo.extent.depth);
        }

        m_imageSpecs[imageTypeIdx] = imageSpecs[imageTypeIdx];
        if (reconfigureImages || updateFrameBufferGeometry) {
            m_imageSpecs[imageTypeIdx].createInfo.extent = maxExtent;
        }
        m_imageSpecs[imageTypeIdx].createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        m_imageSpecs[imageTypeIdx].createInfo.pNext = m_videoProfile.GetProfileListInfo();
        // An image type the caller made concurrent keeps its families; any other is exclusive to the
        // decode family.
        const VkImageCreateInfo& requestedInfo = imageSpecs[imageTypeIdx].createInfo;
        if ((requestedInfo.sharingMode == VK_SHARING_MODE_CONCURRENT) && (requestedInfo.queueFamilyIndexCount > 1) &&
            (requestedInfo.pQueueFamilyIndices != nullptr)) {
            m_concurrentFamilies[imageTypeIdx].assign(requestedInfo.pQueueFamilyIndices,
                                                      requestedInfo.pQueueFamilyIndices + requestedInfo.queueFamilyIndexCount);
            m_imageSpecs[imageTypeIdx].createInfo.pQueueFamilyIndices = m_concurrentFamilies[imageTypeIdx].data();
        } else {
            m_imageSpecs[imageTypeIdx].createInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            m_imageSpecs[imageTypeIdx].createInfo.queueFamilyIndexCount = 1;
            m_imageSpecs[imageTypeIdx].createInfo.pQueueFamilyIndices = &m_queueFamilyIndex;
        }
        m_imageSpecs[imageTypeIdx].usesImageViewArray = usesImageViewArray;
        m_imageSpecs[imageTypeIdx].usesImageArray = usesImageArray;

        if (usesImageArray) {
            // Create an image that has the same number of layers as the DPB images required.
            VkResult result = VkImageResource::Create(vkDevCtx,
                                                      &m_imageSpecs[imageTypeIdx].createInfo,
                                                      m_imageSpecs[imageTypeIdx].memoryProperty,
                                                      m_imageSpecs[imageTypeIdx].imageArray);
            if (result != VK_SUCCESS) {
                return -1;
            }
        } else {
            m_imageSpecs[imageTypeIdx].imageArray = nullptr;
        }

        if (usesImageViewArray) {
            assert(m_imageSpecs[imageTypeIdx].imageArray);
            // Create an image view that has the same number of layers as the image.
            // In that scenario, while specifying the resource, the API must specifically choose the image layer.
            VkImageSubresourceRange subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, m_imageSpecs[imageTypeIdx].createInfo.mipLevels - 1, 1, 0, numImages };
            VkResult result = VkImageResourceView::Create(vkDevCtx, m_imageSpecs[imageTypeIdx].imageArray,
                                                          subresourceRange,
                                                          m_imageSpecs[imageTypeIdx].imageViewArray);

            if (result != VK_SUCCESS) {
                return -1;
            }
        }

        uint32_t firstIndex = reconfigureImages ? 0 : m_numImages;
        uint32_t maxNumImages = std::max(m_numImages, numImages);
        for (uint32_t imageIndex = firstIndex; imageIndex < maxNumImages; imageIndex++) {

            bool imageExist = m_perFrameDecodeResources[imageIndex].ImageExist(imageTypeIdx);

            if (imageExist && reconfigureImages) {

                m_perFrameDecodeResources[imageIndex].SetRecreateImage(imageTypeIdx);

            } else if (!imageExist && !m_imageSpecs[imageTypeIdx].deferCreate) {

                VkResult result = m_perFrameDecodeResources[imageIndex].CreateImage(vkDevCtx,
                                                                                    &m_imageSpecs[imageTypeIdx],
                                                                                    imageIndex,
                                                                                    m_imageSpecs[imageTypeIdx].imageArray,
                                                                                    m_imageSpecs[imageTypeIdx].imageViewArray);

                assert(result == VK_SUCCESS);
                if (result != VK_SUCCESS) {
                    return -1;
                }

            }
        }

        if (!reconfigureImages) {
            // If we are not reconfiguring (resizing) images, invalidate the existing images
            // layout in order for them to be cleared next time before use by transitioning
            // their layout from undefined to any of the encoder/decode/DPB.
            for (uint32_t imageIndex = 0; imageIndex < m_numImages; imageIndex++) {
                m_perFrameDecodeResources[imageIndex].InvalidateImageLayout(imageTypeIdx);
            }
        }
    }

    m_numImages               = std::max(m_numImages, numImages); // Don't trim the size
    m_maxNumImageTypeIdx      = maxNumImageTypeIdx;

    return (int32_t)numImages;
}

void NvPerFrameDecodeImageSet::Deinit(const VulkanDeviceContext* vkDevCtx)
{

    if (m_frameCompleteSemaphore != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySemaphore(*vkDevCtx, m_frameCompleteSemaphore, nullptr);
        m_frameCompleteSemaphore = VK_NULL_HANDLE;
    }

    if (m_consumerCompleteSemaphore != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySemaphore(*vkDevCtx, m_consumerCompleteSemaphore, nullptr);
        m_consumerCompleteSemaphore = VK_NULL_HANDLE;
    }

    for (size_t ndx = 0; ndx < m_numImages; ndx++) {
        m_perFrameDecodeResources[ndx].Deinit(vkDevCtx);
    }

    for (uint32_t imageTypeIdx = 0; imageTypeIdx < DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES; imageTypeIdx++) {

        m_imageSpecs[imageTypeIdx].imageViewArray = nullptr;
        m_imageSpecs[imageTypeIdx].imageArray = nullptr;
    }

    m_numImages = 0;
}
