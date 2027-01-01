#include "Logger.h"
#include "VkCodecUtils/VulkanVideoDriverQuirks.h"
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

#pragma once

#include <array>
#include <assert.h>
#include <atomic>
#include <iostream>
#include <map>
#include <memory>
#include <queue>
#include <sstream>
#include <stdint.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "vulkan_interfaces.h"
#include "VkCodecUtils/VulkanVideoReferenceCountedPool.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkCodecUtils/Helpers.h"
#include "VkCodecUtils/VulkanFilterYuvCompute.h"
#include "VkCodecUtils/VulkanBistreamBufferImpl.h"
#include "VkVideoCore/VkVideoCoreProfile.h"
#include "VkCodecUtils/VulkanVideoSession.h"
#include "vkvideo_parser/VkVideoDecodeDevice.h"
#include "VkVideoDecoder/VkVideoDecodeDevice.h"
#include "VkVideoDecoder/VkVideoDecodeJobPool.h"
#include "VulkanVideoFrameBuffer/VulkanVideoFrameBuffer.h"
#include "vkvideo_parser/VulkanVideoParserIf.h"
#include "VkParserVideoPictureParameters.h"
#include "vkvideo_parser/StdVideoPictureParametersSet.h"

struct Rect {
    int32_t l;
    int32_t t;
    int32_t r;
    int32_t b;
};

struct Dim {
    int w, h;
};

struct NvVkDecodeFrameDataSlot {
    uint32_t                                            slot;
    VkCommandBuffer                                     commandBuffer;
};

class NvVkDecodeFrameData {

    using VulkanBitstreamBufferPool = VulkanVideoRefCountedPool<VulkanBitstreamBufferImpl, 64>;

public:
    NvVkDecodeFrameData(const VulkanDeviceContext* vkDevCtx)
       : m_vkDevCtx(vkDevCtx),
         m_videoCommandPool(),
         m_bitstreamBuffersQueue() {}

    void deinit() {

        if (m_videoCommandPool) {
            assert(m_vkDevCtx);
            m_vkDevCtx->FreeCommandBuffers(*m_vkDevCtx, m_videoCommandPool, (uint32_t)m_commandBuffers.size(), &m_commandBuffers[0]);
            m_vkDevCtx->DestroyCommandPool(*m_vkDevCtx, m_videoCommandPool, NULL);
            m_videoCommandPool = VkCommandPool();
        }
    }

    ~NvVkDecodeFrameData() {
        deinit();
    }

    size_t resize(size_t maxDecodeFramesCount) {

        assert(m_vkDevCtx);

        size_t allocatedCommandBuffers = 0;
        if (!m_videoCommandPool) {
            VkCommandPoolCreateInfo cmdPoolInfo = {};
            cmdPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            cmdPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            cmdPoolInfo.queueFamilyIndex = m_vkDevCtx->GetVideoDecodeQueueFamilyIdx();
            VkResult result = m_vkDevCtx->CreateCommandPool(*m_vkDevCtx, &cmdPoolInfo, nullptr, &m_videoCommandPool);
            assert(result == VK_SUCCESS);
            if (result != VK_SUCCESS) {
                LOG_ERROR("CreateCommandPool() result: 0x%x\n", result);
            }

            VkCommandBufferAllocateInfo cmdInfo = {};
            cmdInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cmdInfo.commandBufferCount = (uint32_t)maxDecodeFramesCount;
            cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cmdInfo.commandPool = m_videoCommandPool;

            m_commandBuffers.resize(maxDecodeFramesCount);
            result = m_vkDevCtx->AllocateCommandBuffers(*m_vkDevCtx, &cmdInfo, &m_commandBuffers[0]);
            assert(result == VK_SUCCESS);
            if (result != VK_SUCCESS) {
                LOG_ERROR("AllocateCommandBuffers() result: 0x%x\n", result);
            } else {
                allocatedCommandBuffers = maxDecodeFramesCount;
            }
        } else {
            allocatedCommandBuffers = m_commandBuffers.size();
            assert(maxDecodeFramesCount <= allocatedCommandBuffers);
        }

        return allocatedCommandBuffers;
    }

    VkCommandBuffer GetCommandBuffer(uint32_t slot) {
        assert(slot < m_commandBuffers.size());
        return m_commandBuffers[slot];
    }

    size_t size() {
        return m_commandBuffers.size();
    }

    VulkanBitstreamBufferPool& GetBitstreamBuffersQueue() { return m_bitstreamBuffersQueue; }

private:
    const VulkanDeviceContext*                                m_vkDevCtx;
    VkCommandPool                                             m_videoCommandPool;
    std::vector<VkCommandBuffer>                              m_commandBuffers;
    VulkanBitstreamBufferPool                                 m_bitstreamBuffersQueue;
};

/**
 * @brief Base class for decoder interface.
 */
class VkVideoDecoder : public vk::video::dec::IDecodeContext {
public:
    VkPhysicalDevice GetPhysDevice() { return m_vkDevCtx ? m_vkDevCtx->getPhysicalDevice() : VK_NULL_HANDLE; }
    enum { MAX_RENDER_TARGETS = 32 }; // Must be 32 or less (used as uint32_t bitmask of active render targets)

    static VkSharedBaseObj<VkVideoDecoder> invalidVkDecoder;

    enum DecoderFeatures { ENABLE_LINEAR_OUTPUT              = (1 << 0),
                           ENABLE_HW_LOAD_BALANCING          = (1 << 1),
                           ENABLE_POST_PROCESS_FILTER        = (1 << 2),
                           ENABLE_GRAPHICS_TEXTURE_SAMPLING  = (1 << 3),
                           ENABLE_EXTERNAL_CONSUMER_EXPORT   = (1 << 4),
                           ENABLE_SYNC_TEST_BITSTREAM_COPY   = (1 << 5),
                           ENABLE_SYNC_TEST_GPU_ONLY_BITSTREAM = (1 << 6),
                           ENABLE_PREFER_DISTINCT_OUTPUT     = (1 << 7),
                         };

    static VkResult Create(const VulkanDeviceContext* vkDevCtx,
                           VkSharedBaseObj<VulkanVideoFrameBuffer>& videoFrameBuffer,
                           int32_t videoQueueIndx = 0,
                           uint32_t enableDecoderFeatures = 0, // a list of DecoderFeatures
                           VulkanFilterYuvCompute::FilterType filterType = VulkanFilterYuvCompute::YCBCRCOPY,
                           int32_t numDecodeImagesInFlight = 8,
                           int32_t numDecodeImagesToPreallocate = -1, // preallocate the maximum required
                           int32_t numBitstreamBuffersToPreallocate = 8,
                           VkSharedBaseObj<VkVideoDecoder>& vkVideoDecoder = invalidVkDecoder);

    static const char* GetVideoCodecString(VkVideoCodecOperationFlagBitsKHR codec);

    // Where the decoded pictures live.
    enum class SurfaceMode : uint8_t {
        // The frame buffer's images, named by frame buffer index.
        FrameBuffer,
        // Surfaces of a decode device that the decoder creates for the producer's picture ids, each
        // sized to its picture (implicit surfaces).
        Implicit,
        // Surfaces the decoder creates on a decode device with CreateSurfaces, at the sequence's
        // largest size and profile-independent where the device allows, as a VA-API client does,
        // mapped to the producer's picture ids.
        Explicit,
        // As Explicit, with each surface made exportable as a dma-buf with a DRM format modifier,
        // exported, imported as a new surface with ImportSurface, and destroyed: the picture is
        // decoded into the imported memory.
        Imported,
        // A decode context made by IDecodeDevice::CreateContext: no frame buffer. The packets name
        // device surfaces, or with implicit surfaces the producer's picture ids, and each decode
        // writes its surface with no copy. The context's own job pool holds each decode's command
        // buffer, fence and query.
        Context,
    };
    /**
     *   @brief  A decode context on decodeDevice with no frame buffer (SurfaceMode::Context).
     */
    static VkResult CreateContext(const VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice>& decodeDevice,
                                  const vk::video::dec::DecodeContextCreateInfo& info,
                                  VkSharedBaseObj<vk::video::dec::IDecodeContext>& context);

    /**
     *   @brief  Decodes into surfaces of decodeDevice, before the first sequence. Each picture is then
     *           copied into the frame buffer's image of its index, which the display path and the
     *           frame output read. contextDpb keeps the DPB in one array image of the decoder's, a
     *           layer per DPB slot, and copies each picture out of it into its surface, the layout a
     *           device without separate reference images (VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR)
     *           takes; such a device takes it in any case.
     */
    VkResult SetSurfaceMode(SurfaceMode mode, bool contextDpb, const VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice>& decodeDevice);
    // The queue families the surfaces the decoder creates are shared by, besides decode
    // (SurfaceCreateInfo::pQueueFamilyIndices); none for surfaces exclusive to the decode family. The
    // context DPB stays exclusive.
    void SetSurfaceQueueFamilies(const std::vector<uint32_t>& families) { m_surfaceQueueFamilies = families; }
    // SurfaceMode::Imported: dma-bufs with a DRM format modifier even where the device lists no video
    // format with modifier tiling for the profile.
    void SetSurfaceImportDmaBuf(bool force) { m_surfaceImportDmaBuf = force; }

    void SetExportPreferences(bool preferCompressed, bool smallestBlockHeight, int32_t explicitIndex = -1) {
        m_enableExportPreferCompressed = preferCompressed ? VK_TRUE : VK_FALSE;
        m_enableExportSmallestBlockHeight = smallestBlockHeight ? VK_TRUE : VK_FALSE;
        m_exportDrmModifierIndex = explicitIndex;
    }
    static const char* GetVideoChromaFormatString(VkVideoChromaSubsamplingFlagBitsKHR chromaFormat);

    // In a surface mode, after a sequence started: the format and the extent the surfaces of the
    // sequence take, the size a producer that creates its own surfaces makes them at.
    void GetSurfaceRequirements(VkFormat* pFormat, VkExtent2D* pExtent) const {
        *pFormat = m_surfaceFormat;
        *pExtent = SurfaceExtent(m_surfaceMaxExtent);
    }

    /**
     *   @brief  This function is used to get information about the video stream (codec, display parameters etc)
     */
    const VkParserDetectedVideoFormat* GetVideoFormatInfo()
    {
        assert(m_videoFormat.coded_width);
        return &m_videoFormat;
    }

    /**
     *   @brief  The result the last StartVideoSequence() refused the stream's sequence with, or VK_SUCCESS
     */
    VkResult GetVideoSequenceResult() const { return m_videoSequenceResult; }

    /**
    *   @brief  Starts or changes the sequence (Configure takes its format). Returns the number of
    *   pictures the decoder keeps, or -1 when it refuses the sequence.
    */
    int32_t StartVideoSequence(VkParserDetectedVideoFormat* pVideoFormat);

    /**
     *   @brief  Takes a new or updated parameter set: client is the session parameters object that
     *   holds it, which the parser stores with the set.
     */
    bool UpdatePictureParameters(VkSharedBaseObj<StdVideoPictureParametersSet>& pictureParametersObject,
                                         VkSharedBaseObj<VkVideoRefCountBase>& client);

    /**
     *   @brief  Records and submits the decode of one picture.
     */
    VkResult SubmitPicture(const vk::video::dec::DecodePacket& packet, vk::video::dec::SubmitResult* pResult) override;

    /**
     *   @brief  Starts or changes the sequence: the format as StartVideoSequence() takes it.
     */
    VkResult Configure(const vk::video::dec::DecodeFormat& format, vk::video::dec::ConfigureResult* pResult) override;

    VkResult ReleaseSurface(vk::video::dec::SurfaceId id) override;

    VkResult Flush() override;

    virtual VkDeviceSize GetBitstreamBuffer(VkDeviceSize size,
                                      VkDeviceSize minBitstreamBufferOffsetAlignment,
                                      VkDeviceSize minBitstreamBufferSizeAlignment,
                                      const uint8_t* pInitializeBufferMemory,
                                      VkDeviceSize initializeBufferMemorySize,
                                      VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer);
private:

    // The size and DPB slots a session of the codec is created with for pictures of pictureExtent and
    // a stream that needs streamDpbSlots DPB slots (zero when the producer does not say).
    struct SessionSize {
        VkExtent2D maxCodedExtent;
        uint32_t maxDpbSlots;
    };
    // The least extent of a VP9 or AV1 session in each dimension: a frame-size change within it
    // keeps the session.
    static constexpr VkExtent2D MinFrameSizedSessionExtent = {4096, 2304};
    static SessionSize GetSessionSize(VkVideoCodecOperationFlagBitsKHR codec, const VkExtent3D& pictureExtent,
                                      uint32_t streamDpbSlots, const VkVideoCapabilitiesKHR& capabilities);

    // The surfaces of one picture in a surface mode: its target, its film-grain output, and its
    // references, held until the frame buffer index's next decode. Its status reads the query slot
    // of the index or job, which is read before the slot is reused or its pool destroyed; the
    // timeline value the decode signals says when it can be read.
    struct SurfaceJob {
        std::shared_ptr<vk::video::dec::DecodeSurface> target;
        std::shared_ptr<vk::video::dec::DecodeSurface> output;
        std::vector<std::shared_ptr<vk::video::dec::DecodeSurface>> references;
        // The references the decode moves to the DPB layout: it writes them, where it only reads the
        // others.
        std::vector<std::shared_ptr<vk::video::dec::DecodeSurface>> transitioned;
        std::shared_ptr<vk::video::dec::DecodeJobStatus> status;
        VkSemaphore completeSemaphore = VK_NULL_HANDLE;
        uint64_t completeValue = 0;
        // The timelines of other users' accesses the decode waits for, held until it is done.
        std::vector<VkSharedBaseObj<vk::video::dec::SurfaceTimeline>> waited;
    };
    // Waits for the decodes this context submitted, and nothing else on the device.
    VkResult WaitOwnWork();
    // The timeline this context's decodes signal, as the surfaces they write hold it: the job pool's,
    // or the frame buffer's semaphore with the frame buffer as its owner.
    VkSharedBaseObj<vk::video::dec::SurfaceTimeline> OwnTimeline();
    VkSharedBaseObj<vk::video::dec::SurfaceTimeline> m_frameBufferTimeline;
    // Reads the status of a job of the frame buffer index or job pool before its query slot is
    // reused: waits for that job alone, never for the device.
    void ReadJobStatus(SurfaceJob& job);
    // Reads the status of every job, before the query pool goes.
    void ReadJobStatuses();
    // The extent a surface of a picture of codedExtent takes: aligned to the device's picture access
    // granularity and to whole chroma samples.
    VkExtent2D SurfaceExtent(VkExtent2D codedExtent) const;
    // The device surface of a producer's picture id as the target or output of a picture of
    // codedExtent: the mapped one when it is large enough, otherwise a new one.
    VkResult AcquireSurface(std::unordered_map<uint32_t, vk::video::dec::SurfaceId>& producerSurfaces, uint32_t producerId,
                            VkExtent2D codedExtent, bool keepMapped, vk::video::dec::SurfaceId* pId);
    // Writes into surfacePacket the packet with its producer ids replaced by device surface ids.
    VkResult TranslatePacketSurfaces(const vk::video::dec::DecodePacket& packet, vk::video::dec::DecodePacket& surfacePacket,
                                     SurfaceJob& job);
    // The array image a context DPB keeps its slots in, one layer per slot.
    VkResult CreateContextDpb(const VkVideoCoreProfile& profile, VkFormat format, VkExtent3D extent, uint32_t layers);
    // Records a copy of a picture from one image layer to another. The source goes back to srcLayout;
    // the destination is left in dstFinalLayout.
    // onCopyFamily: recorded on the copy family after the decode, which semaphores order: the barriers
    // name no decode stage.
    void RecordPictureCopy(VkCommandBuffer commandBuffer, VkImage srcImage, uint32_t srcLayer, VkImageLayout srcLayout,
                           VkImage dstImage, uint32_t dstLayer, VkImageLayout dstOldLayout, VkImageLayout dstFinalLayout,
                           VkFormat format, VkExtent2D extent, bool onCopyFamily = false);

    // Adds a parameters object the decoder made to m_pictureParametersObjects.
    void TrackPictureParameters(const VkSharedBaseObj<VkParserVideoPictureParameters>& pictureParameters);
    // The registered picture parameters set at |set|, or nothing.
    VkSharedBaseObj<VkVideoRefCountBase> FindPictureParametersSet(const StdVideoPictureParametersSet* set) const;

    VkVideoDecoder(const VulkanDeviceContext* vkDevCtx,
                   VkSharedBaseObj<VulkanVideoFrameBuffer>& videoFrameBuffer,
                   int32_t  videoQueueIndx = 0,
                   uint32_t enableDecoderFeatures = 0, // a list of DecoderFeatures
                   VulkanFilterYuvCompute::FilterType filterType = VulkanFilterYuvCompute::YCBCRCOPY,
                   int32_t  numDecodeImagesInFlight = 8,
                   int32_t  numDecodeImagesToPreallocate = -1, // preallocate the maximum required
                   int32_t  numBitstreamBuffersToPreallocate = 8)
        : m_vkDevCtx(vkDevCtx)
        , m_currentVideoQueueIndx(videoQueueIndx)
        , m_codedExtent {}
        , m_videoFormat {}
        , m_numDecodeImagesInFlight(numDecodeImagesInFlight)
        , m_numDecodeImagesToPreallocate(numDecodeImagesToPreallocate)
        , m_capabilityFlags()
        , m_videoSequenceResult(VK_SUCCESS)
        , m_videoSession(nullptr)
        , m_videoFrameBuffer(videoFrameBuffer)
        , m_decodeFramesData(vkDevCtx)
        , m_decodePicCount(0)
        , m_hwLoadBalancingTimelineSemaphore()
        , m_hwLoadBalancingValue(0)
        , m_dpbAndOutputCoincide(VK_TRUE)
        , m_videoMaintenance1FeaturesSupported(VK_FALSE)
        , m_enableDecodeComputeFilter((enableDecoderFeatures & ENABLE_POST_PROCESS_FILTER) != 0)
        , m_enableGraphicsSampleFromDecodeOutput((enableDecoderFeatures & ENABLE_GRAPHICS_TEXTURE_SAMPLING) != 0)
        , m_enableExternalConsumerExport((enableDecoderFeatures & ENABLE_EXTERNAL_CONSUMER_EXPORT) != 0)
        , m_enableExportPreferCompressed(VK_TRUE)
        , m_enableExportSmallestBlockHeight(VK_TRUE)
        , m_exportDrmModifierIndex(-1)
        , m_useImageArray(VK_FALSE)
        , m_useImageViewArray(VK_FALSE)
        , m_useSeparateOutputImages(VK_FALSE)
        , m_useLinearOutput((enableDecoderFeatures & ENABLE_LINEAR_OUTPUT) != 0)
        , m_useSeparateLinearImages(VK_FALSE)
        , m_useTransferOperation(VK_FALSE)
        , m_syncTestBitstreamCopy((enableDecoderFeatures & ENABLE_SYNC_TEST_BITSTREAM_COPY) != 0)
        , m_syncTestGpuOnlyBitstream((enableDecoderFeatures & ENABLE_SYNC_TEST_GPU_ONLY_BITSTREAM) != 0)
        , m_preferDistinctOutput((enableDecoderFeatures & ENABLE_PREFER_DISTINCT_OUTPUT) != 0)
        , m_resetDecoder(VK_TRUE)
        , m_dumpDecodeData(VK_FALSE)
        , m_numImageTypes(1) // At least the decoder requires images for DPB
        , m_numImageTypesEnabled(DecodeFrameBufferIf::IMAGE_TYPE_MASK_DECODE_DPB)
        , m_imageSpecsIndex()
        , m_numBitstreamBuffersToPreallocate(numBitstreamBuffersToPreallocate)
        , m_maxStreamBufferSize(2097152) // 2MB max bitstream by default
        , m_filterType(filterType)
    {

        assert(m_vkDevCtx->GetVideoDecodeQueueFamilyIdx() != -1);
        assert(m_vkDevCtx->GetVideoDecodeNumQueues() > 0);
        assert(m_vkDevCtx->GetVideoDecodeDefaultQueueIndex() < m_vkDevCtx->GetVideoDecodeNumQueues());

        if (m_currentVideoQueueIndx < 0) {
            m_currentVideoQueueIndx = m_vkDevCtx->GetVideoDecodeDefaultQueueIndex();
        } else if (m_vkDevCtx->GetVideoDecodeNumQueues() > 1) {
            m_currentVideoQueueIndx %= m_vkDevCtx->GetVideoDecodeNumQueues();
            assert(m_currentVideoQueueIndx < m_vkDevCtx->GetVideoDecodeNumQueues());
            assert(m_currentVideoQueueIndx >= 0);
        } else {
            m_currentVideoQueueIndx = 0;
        }

        if (enableDecoderFeatures & ENABLE_HW_LOAD_BALANCING) {

            if (m_vkDevCtx->GetVideoDecodeNumQueues() < 2) {
                LOG_S_WARN << "\t Enabling HW Load Balancing for device with only " <<
                        m_vkDevCtx->GetVideoDecodeNumQueues() << " queue!!!" << std::endl;
            }

            // Create the timeline semaphore object for the HW LoadBalancing Timeline Semaphore
            VkSemaphoreTypeCreateInfo timelineCreateInfo;
            timelineCreateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            timelineCreateInfo.pNext = NULL;
            timelineCreateInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            timelineCreateInfo.initialValue = 0LLU; // m_hwLoadBalancingValue starts at 0

            VkSemaphoreCreateInfo createInfo;
            createInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            createInfo.pNext = &timelineCreateInfo;
            createInfo.flags = 0;

            VkResult result = m_vkDevCtx->CreateSemaphore(*m_vkDevCtx, &createInfo, NULL, &m_hwLoadBalancingTimelineSemaphore);
            if (result == VK_SUCCESS) {
                m_currentVideoQueueIndx = 0; // start with index zero
            }
            LOG_S_INFO << "\t Enabling HW Load Balancing for device with "
                      << m_vkDevCtx->GetVideoDecodeNumQueues() << " queues" << std::endl;
        }

    }

public:
    virtual ~VkVideoDecoder();
    void Deinitialize();

    int CopyOptimalToLinearImage(VkCommandBuffer& commandBuffer,
                                 const VkVideoPictureResourceInfoKHR& srcPictureResource,
                                 const VulkanVideoFrameBuffer::PictureResourceInfo& srcPictureResourceInfo,
                                 VkImageLayout srcDecodeLayout,
                                 const VkVideoPictureResourceInfoKHR& dstPictureResource,
                                 const VulkanVideoFrameBuffer::PictureResourceInfo& dstPictureResourceInfo,
                                 const VulkanVideoFrameBuffer::FrameSynchronizationInfo *pFrameSynchronizationInfo);

    // The copy to the linear image on the copy family, when the decode family has no transfers
    // (VulkanDeviceContext::HasSeparateVideoDecodeCopyQueueFamily()): the command pool and the timeline
    // the decode signals for the copy, made at the first sequence that copies.
    VkResult InitSeparateCopy();
    void DeinitSeparateCopy();

    // Synchronization test (--syncTestBitstreamCopy): copies the picture's bitstream into the
    // slot's copy buffer on the host (not with --syncTestGpuOnlyBitstream), then records, in the
    // decode command buffer before the video coding scope, a poison fill of that buffer and a
    // transfer copy of the bitstream back into it, and makes the decode read that copy.
    bool RecordSyncTestBitstreamCopy(VkCommandBuffer commandBuffer, uint32_t slotId,
                                     const VkSharedBaseObj<VulkanBitstreamBuffer>& source,
                                     VkVideoDecodeInfoKHR& decodeInfo);

    int32_t GetCurrentFrameData(uint32_t slotId, NvVkDecodeFrameDataSlot& frameDataSlot)
    {
        if (slotId < m_decodeFramesData.size()) {
            frameDataSlot.commandBuffer   = m_decodeFramesData.GetCommandBuffer(slotId);
            frameDataSlot.slot = slotId;
            return slotId;
        }
        return -1;
    }

private:
    const VulkanDeviceContext*  m_vkDevCtx;
    int32_t                     m_currentVideoQueueIndx;
    // The current decoder coded extent
    VkExtent2D                  m_codedExtent;
    // dimension of the output
    VkParserDetectedVideoFormat m_videoFormat;
    int32_t                     m_numDecodeImagesInFlight; // driven by how deep is the decoder queue
    int32_t                     m_numDecodeImagesToPreallocate; // -1 means pre-allocate all required images on setup

    VkVideoDecodeCapabilityFlagsKHR         m_capabilityFlags;
    VkResult                                m_videoSequenceResult;
    VkSharedBaseObj<VulkanVideoSession>     m_videoSession;
    VkSharedBaseObj<VulkanVideoFrameBuffer> m_videoFrameBuffer;
    NvVkDecodeFrameData                     m_decodeFramesData;

    uint64_t                                         m_decodePicCount; // Also used for the HW load balancing timeline semaphore
    VkSharedBaseObj<VkParserVideoPictureParameters>  m_currentPictureParameters;
    // The DPB slot mapper: the slots of the reference pictures each packet lists.
    VvsDpbMap                                        m_slotMap = nullptr;
    VkVideoCodecOperationFlagBitsKHR                 m_slotMapCodec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    // The pictures the DPB slots held when the session was last recreated: the new session has none
    // of them in an active slot, so a picture that references one is refused until it is decoded
    // again. The slots start over, and the pictures they held are reported released with the next
    // picture the mapper maps.
    std::unordered_set<uint32_t>                     m_staleReferences;
    std::vector<uint32_t>                            m_pendingReleases;
    // Whether the packet references a picture decoded before the session was recreated.
    bool ReferencesStalePicture(const vk::video::dec::DecodePacket& packet, uint32_t* pStale) const;
    // The latest picture parameters set of each key the session parameters store them under (type,
    // VPS, SPS and PPS id): a new session's parameters object is made from them.
    std::map<std::array<int32_t, 4>, VkSharedBaseObj<StdVideoPictureParametersSet>> m_pictureParametersSets;
    // Every parameters object the decoder made that is still alive: an object lives while a parameter
    // set or a picture holds it, and Deinitialize() resets those left, destroying their session
    // parameters before the device.
    std::vector<std::weak_ptr<VkParserVideoPictureParameters>> m_pictureParametersObjects;
    VkSemaphore m_hwLoadBalancingTimelineSemaphore;
    // The value m_hwLoadBalancingTimelineSemaphore reaches when the last submitted decode completes.
    uint64_t    m_hwLoadBalancingValue;
    uint32_t m_dpbAndOutputCoincide : 1;
    uint32_t m_videoMaintenance1FeaturesSupported : 1;
    uint32_t m_enableDecodeComputeFilter : 1;
    uint32_t m_enableGraphicsSampleFromDecodeOutput : 1;
    uint32_t m_enableExternalConsumerExport : 1;
    uint32_t m_enableExportPreferCompressed : 1;
    uint32_t m_enableExportSmallestBlockHeight : 1;
    int32_t  m_exportDrmModifierIndex;  // -1 = auto, >= 0 = force specific index
    uint32_t m_useImageArray : 1;
    uint32_t m_useImageViewArray : 1;
    uint32_t m_useSeparateOutputImages : 1;
    uint32_t m_useLinearOutput : 1;
    uint32_t m_useSeparateLinearImages : 1;
    uint32_t m_useTransferOperation : 1;
    uint32_t m_syncTestBitstreamCopy : 1;
    uint32_t m_syncTestGpuOnlyBitstream : 1;
    // --preferDistinctOutput: DPB_AND_OUTPUT_DISTINCT when the device also reports COINCIDE.
    uint32_t m_preferDistinctOutput : 1;
    uint32_t m_resetDecoder : 1;
    uint32_t m_dumpDecodeData : 1;
    uint32_t m_numImageTypes;
    uint32_t m_numImageTypesEnabled;
    DecodeFrameBufferIf::ImageSpecsIndex m_imageSpecsIndex;
    int32_t  m_numBitstreamBuffersToPreallocate;
    VkDeviceSize   m_maxStreamBufferSize;
    VulkanFilterYuvCompute::FilterType m_filterType;
    // The timeline the last submitted picture signals when it is complete, and its value: Flush()
    // waits for it.
    VkSemaphore                 m_lastCompleteSemaphore{VK_NULL_HANDLE};
    uint64_t                    m_lastCompleteTimelineValue{0};
    // SetSurfaceMode(): the surface mode, the decode device, and the context DPB.
    SurfaceMode                 m_surfaceMode{SurfaceMode::FrameBuffer};
    // SurfaceMode::Context: the decode jobs, whether the packets name the producer's picture ids,
    // and the usage those implicit surfaces take beyond decode.
    std::unique_ptr<vk::video::dec::VkVideoDecodeJobPool> m_jobPool;
    bool                        m_contextImplicitSurfaces{false};
    VkImageUsageFlags           m_implicitSurfaceUsage{0};
    bool                        m_forceContextDpb{false};
    bool                        m_contextDpb{false};
    VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice> m_decodeDevice;
    // The sequence's surface format, profile, largest picture extent and access granularity.
    VkFormat                    m_surfaceFormat{VK_FORMAT_UNDEFINED};
    // SurfaceMode::Imported: the DRM format modifier the surfaces are exported with.
    uint64_t                    m_surfaceDrmModifier{0};
    // SurfaceMode::Imported: the device lists no video format with modifier tiling for the profile,
    // so the surfaces are exported and imported as OPAQUE_FD in optimal tiling.
    bool                        m_surfaceImportOpaque{false};
    bool                        m_surfaceImportDmaBuf{false};
    // SetSurfaceQueueFamilies().
    std::vector<uint32_t>       m_surfaceQueueFamilies;
    VkVideoCoreProfile          m_surfaceProfile;
    VkExtent2D                  m_surfaceMaxExtent{};
    VkExtent2D                  m_pictureAccessGranularity{1, 1};
    // The device surface of each producer picture id, as a target and as a film-grain output, and
    // the producer id of each device surface in a DPB slot.
    std::unordered_map<uint32_t, vk::video::dec::SurfaceId> m_producerSurfaces;
    std::unordered_map<uint32_t, vk::video::dec::SurfaceId> m_producerOutputSurfaces;
    std::unordered_map<vk::video::dec::SurfaceId, uint32_t> m_surfaceProducers;
    // The surfaces the slot mapper holds in DPB slots.
    std::unordered_map<vk::video::dec::SurfaceId, std::shared_ptr<vk::video::dec::DecodeSurface>> m_slotSurfaces;
    // The surfaces of the last decode of each frame buffer index, or of each job of the job pool.
    std::vector<SurfaceJob>     m_jobSurfaces;
    // The context DPB: an array image, a view and the layout of each layer (DPB slot).
    VkSharedBaseObj<VkImageResource> m_contextDpbImage;
    std::vector<VkSharedBaseObj<VkImageResourceView>> m_contextDpbViews;
    std::vector<VkImageLayout>  m_contextDpbLayouts;
    // The copies to the linear images on the copy family (InitSeparateCopy()): one command buffer per
    // decode slot, reused once the slot's frame-complete fence, which the copy signals, has signaled.
    // The decode signals m_decodeToCopySemaphore at m_decodeToCopyValue for its copy, and the next
    // decode waits for the frame-complete timeline at m_lastCopyCompleteTimelineValue: the copy moves
    // the decoded picture, which later decodes reference, through the transfer layout.
    // VulkanVideoDriverQuirks of the device, read at each sequence start.
    VulkanVideoDriverQuirks      m_driverQuirks;
    bool                         m_copyOnSeparateQueue{false};
    VkCommandPool                m_copyCommandPool{VK_NULL_HANDLE};
    std::vector<VkCommandBuffer> m_copyCommandBuffers;
    VkSemaphore                  m_decodeToCopySemaphore{VK_NULL_HANDLE};
    uint64_t                     m_decodeToCopyValue{0};
    uint64_t                     m_lastCopyCompleteTimelineValue{0};
    std::array<uint32_t, 2>      m_copySharingFamilies{};
    VkSharedBaseObj<VulkanFilter> m_yuvFilter;
    // --syncTestBitstreamCopy: the bitstream copy each decode slot reads, written by transfer
    // commands in that slot's command buffer.
    std::vector<VkSharedBaseObj<VulkanBitstreamBufferImpl>> m_syncTestBitstreamBuffers;
    VkSamplerYcbcrConversion m_dpbYcbcrConversion{VK_NULL_HANDLE};
    VkSamplerYcbcrConversion m_filterOutYcbcrConversion{VK_NULL_HANDLE};
};
