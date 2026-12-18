/*
 * Copyright 2025 NVIDIA Corporation.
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

#include "vulkan_video_decoder.h"

#include <memory>
#include "VkCodecUtils/DecoderConfig.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVideoDecoder/VkVideoDecoder.h"
#include "VkCodecUtils/VulkanVideoProcessor.h"
#include "Logger.h"

class VulkanVideoDecoderImpl : public VulkanVideoDecoder {
public:

    virtual int32_t  GetWidth() const
    {
        return m_vulkanVideoProcessor->GetWidth();
    }

    virtual int32_t  GetHeight() const
    {
        return m_vulkanVideoProcessor->GetHeight();
    }

    virtual int32_t  GetBitDepth() const
    {
        return m_vulkanVideoProcessor->GetBitDepth();
    }

    virtual VkFormat GetFrameImageFormat() const
    {
        return m_vulkanVideoProcessor->GetFrameImageFormat();
    }

    virtual int32_t  GetNextFrame(VulkanDecodedFrame* pNewDecodedFrame, bool* endOfStream)
    {
        return m_vulkanVideoProcessor->GetNextFrame(pNewDecodedFrame, endOfStream);
    }

    virtual int32_t  ReleaseFrame(VulkanDecodedFrame* pDoneDecodedFrame)
    {
        return m_vulkanVideoProcessor->ReleaseFrame(pDoneDecodedFrame);
    }

    virtual VkVideoProfileInfoKHR GetVkProfile() const
    {
        return m_vulkanVideoProcessor->GetVkProfile();
    }

    virtual uint32_t GetProfileIdc() const
    {
        return m_vulkanVideoProcessor->GetProfileIdc();
    }

    virtual VkExtent3D GetVideoExtent() const
    {
        VkExtent3D extent {
            (uint32_t)m_vulkanVideoProcessor->GetWidth(),
            (uint32_t)m_vulkanVideoProcessor->GetHeight(),
            1
        };
        return extent;
    }

    virtual VkDevice GetDevice() const override {
        return *m_pVkDevCtxt;  // VulkanDeviceContext has operator VkDevice()
    }

    virtual VkPhysicalDevice GetPhysicalDevice() const override {
        return m_pVkDevCtxt->getPhysicalDevice();
    }

    virtual VkInstance GetInstance() const override {
        return m_pVkDevCtxt->getInstance();
    }

    virtual int32_t AddExternalConsumer(VkSemaphore importedReleaseSemaphore,
                                        uint64_t consumerType) override {
        if (m_vulkanVideoProcessor) {
            return m_vulkanVideoProcessor->AddExternalConsumer(
                importedReleaseSemaphore,
                static_cast<DecodeFrameBufferIf::SemSyncTypeIdx>(consumerType));
        }
        return -1;
    }

    virtual int ExportFrameCompleteSemaphoreFd() override {
        if (m_vulkanVideoProcessor) {
            return m_vulkanVideoProcessor->ExportFrameCompleteSemaphoreFd();
        }
        return -1;
    }

    virtual VkResult GetStreamResult() const override {
        return m_vulkanVideoProcessor ? m_vulkanVideoProcessor->GetStreamResult() : VK_SUCCESS;
    }

    virtual VkResult GetVideoSequenceResult() const override {
        return m_vulkanVideoProcessor ? m_vulkanVideoProcessor->GetVideoSequenceResult() : VK_SUCCESS;
    }

    virtual uint32_t GetVideoFrameCount() const override {
        return m_vulkanVideoProcessor ? m_vulkanVideoProcessor->GetVideoFrameCount() : 0;
    }

    virtual uint64_t GetUnsupportedPictureCount() const override {
        return m_vulkanVideoProcessor ? m_vulkanVideoProcessor->GetUnsupportedPictureCount() : 0;
    }

    VulkanVideoDecoderImpl(const char* programName,
                           VulkanDeviceContext* pVkDevCtxt = nullptr)
    : m_pVkDevCtxt(pVkDevCtxt)
    , m_ownDevCtxt()
    , m_decoderConfig(programName)
    , m_decoder()
    , m_vulkanVideoProcessor()
    {
        if (m_pVkDevCtxt == nullptr) {
            m_ownDevCtxt.reset(new VulkanDeviceContext());
            m_pVkDevCtxt = m_ownDevCtxt.get();
        }
    }

    VkResult Initialize(VkInstance vkInstance, VkPhysicalDevice vkPhysicalDevice, VkDevice vkDevice,
                        VkSharedBaseObj<VideoStreamDemuxer>& videoStreamDemuxer,
                        VkSharedBaseObj<VkVideoFrameOutput>& frameToFile,
                        const PresentSupport* pPresentSupport,
                        int argc, const char** argv);

    virtual ~VulkanVideoDecoderImpl() { }

    void Deinitialize()
    {

        if (m_decoderConfig.verbose) {
            LOG_S_INFO << "Done processing " << 0UL << " input frames!" << std::endl
                      << std::endl;
        }

        m_decoder       = nullptr;
    }

private:
    VulkanDeviceContext*                   m_pVkDevCtxt;
    std::unique_ptr<VulkanDeviceContext>   m_ownDevCtxt;
    DecoderConfig                         m_decoderConfig;
    VkSharedBaseObj<VkVideoDecoder>       m_decoder;
    VkSharedBaseObj<VulkanVideoProcessor> m_vulkanVideoProcessor;
};

VkResult VulkanVideoDecoderImpl::Initialize(VkInstance vkInstance,
                                            VkPhysicalDevice vkPhysicalDevice,
                                            VkDevice vkDevice,
                                            VkSharedBaseObj<VideoStreamDemuxer>& videoStreamDemuxer,
                                            VkSharedBaseObj<VkVideoFrameOutput>& frameToFile,
                                            const PresentSupport* pPresentSupport,
                                            int argc, const char** argv)
{
    bool configResult = m_decoderConfig.ParseArgs(argc, argv);
    if (!configResult && (m_decoderConfig.help == true)) {
        return VK_SUCCESS;
    } else if (!configResult) {
        return VK_NOT_READY;
    }

    const VkVideoCodecOperationFlagsKHR videoCodecOperation =
            (m_decoderConfig.forceParserType != VK_VIDEO_CODEC_OPERATION_NONE_KHR) ?
                  m_decoderConfig.forceParserType :
                ((videoStreamDemuxer != nullptr) ? videoStreamDemuxer->GetVideoCodec() : VK_VIDEO_CODEC_OPERATION_NONE_KHR);

    VkResult result = VK_SUCCESS;

    // If the caller provided an already-initialized device context, skip
    // device creation entirely — the context already has the loader dispatch
    // table, device, queues, and all state we need.
    const bool deviceAlreadyCreated = (m_pVkDevCtxt->getDevice() != VK_NULL_HANDLE);

    if (!deviceAlreadyCreated) {

        result = m_pVkDevCtxt->InitVulkanDecoderDevice(m_decoderConfig.appName.c_str(),
                                                       vkInstance,
                                                       videoCodecOperation,
                                                       !m_decoderConfig.noPresent,
                                                       false,  // no direct-to-display
                                                       m_decoderConfig.validate,
                                                       m_decoderConfig.validateVerbose,
                                                       m_decoderConfig.verbose,
                                                       m_decoderConfig.inlineSessionParameters != 0);

        if (result != VK_SUCCESS) {
            LOG_ERROR("Could not initialize the Vulkan decoder device!\n");
            return result;
        }

        const int32_t numDecodeQueues = ((m_decoderConfig.queueId != 0) ||
                                         (m_decoderConfig.enableHwLoadBalancing != 0)) ?
                                         -1 : // all available HW decoders
                                          1;  // only one HW decoder instance

        VkQueueFlags requestVideoDecodeQueueMask = VK_QUEUE_VIDEO_DECODE_BIT_KHR;

        if (m_decoderConfig.selectVideoWithComputeQueue) {
            requestVideoDecodeQueueMask |= VK_QUEUE_COMPUTE_BIT;
        }

        VkQueueFlags requestVideoComputeQueueMask = 0;
        if (m_decoderConfig.enablePostProcessFilter != -1) {
            requestVideoComputeQueueMask = VK_QUEUE_COMPUTE_BIT;
        }
        // Writing the pictures to a file needs them linear. Where the decode family has no transfer the
        // compute filter writes them (VkVideoDecoderChooseLinearOutputPath): the compute family is looked
        // up for an output file, and its queue created when the decode family turns out to lack transfer.
        const bool linearOutputToFile = (frameToFile != nullptr);
        const VkQueueFlags findComputeQueueMask = requestVideoComputeQueueMask | (linearOutputToFile ? VK_QUEUE_COMPUTE_BIT : 0);

        const bool supportsShellPresent = ((m_decoderConfig.noPresent == false) && (pPresentSupport != nullptr));
        const bool createGraphicsQueue = supportsShellPresent ? true  : false;
        const bool createDisplayQueue  = supportsShellPresent ? true  : false;

        VkQueueFlags requestGraphicsQueueMask = 0;
        if (createGraphicsQueue) {
            requestGraphicsQueueMask = VK_QUEUE_GRAPHICS_BIT;
        }

        result = m_pVkDevCtxt->InitPhysicalDevice(m_decoderConfig.deviceId, m_decoderConfig.deviceUUID,
                                                ( VK_QUEUE_TRANSFER_BIT |
                                                  requestGraphicsQueueMask |
                                                  findComputeQueueMask |
                                                  requestVideoDecodeQueueMask),
                                                pPresentSupport,
                                                requestVideoDecodeQueueMask,
                                                videoCodecOperation,
                                                  0,
                                                VK_VIDEO_CODEC_OPERATION_NONE_KHR,
                                                vkPhysicalDevice);

        if (result != VK_SUCCESS) {

            assert(!"Can't initialize the Vulkan physical device!");
            return result;
        }

        result = m_pVkDevCtxt->CreateVulkanDevice(numDecodeQueues,
                                       0, // num encode queues
                                       videoCodecOperation,
                                       // If no graphics or compute queue is requested, only video queues
                                       // will be created. Not all implementations support transfer on video queues,
                                       // so request a separate transfer queue for such implementations.
                                       ((m_pVkDevCtxt->GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0), //  createTransferQueue
                                       createGraphicsQueue,
                                       createDisplayQueue,
                                       (requestVideoComputeQueueMask != 0) ||  // createComputeQueue
                                           (linearOutputToFile &&
                                            ((m_pVkDevCtxt->GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0)),
                                       vkDevice
                                       );

        if (result != VK_SUCCESS) {

            assert(!"Failed to create Vulkan device!");
            return result;
        }
    }

    result = VulkanVideoProcessor::Create(m_decoderConfig, m_pVkDevCtxt, m_vulkanVideoProcessor);
    if (result != VK_SUCCESS) {
        return result;
    }

    result = m_vulkanVideoProcessor->Initialize(m_pVkDevCtxt,
                                                videoStreamDemuxer,
                                                frameToFile,
                                                m_decoderConfig);
    if (result != VK_SUCCESS) {
        // Propagate the driver's own verdict -- callers distinguish "this profile
        // is not supported here" from a genuine initialization failure.
        return result;
    }

    return result;
}

VK_VIDEO_DECODER_EXPORT
VkResult CreateVulkanVideoDecoder(VulkanDeviceContext* pVkDevCtxt,
                                  VkInstance vkInstance, VkPhysicalDevice vkPhysicalDevice, VkDevice vkDevice,
                                  VkSharedBaseObj<VideoStreamDemuxer>& videoStreamDemuxer,
                                  VkSharedBaseObj<VkVideoFrameOutput>& frameToFile,
                                  const PresentSupport* pPresentSupport,
                                  int argc, const char** argv,
                                  VkSharedBaseObj<VulkanVideoDecoder>& vulkanVideoDecoder)
{
    switch((uint32_t)videoStreamDemuxer->GetVideoCodec())
    {
        case VK_VIDEO_CODEC_OPERATION_NONE_KHR: // auto
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
        {

        }
        break;

    default:
        assert(!"Unsupported codec type!!!\n");
        return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }

    VkSharedBaseObj<VulkanVideoDecoderImpl> vulkanVideoDecoderObj(
        new VulkanVideoDecoderImpl(argv[0], pVkDevCtxt));
    if (!vulkanVideoDecoderObj) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    VkResult result = vulkanVideoDecoderObj->Initialize(vkInstance, vkPhysicalDevice, vkDevice,
                                                        videoStreamDemuxer, frameToFile, pPresentSupport,
                                                        argc, argv);
    if (result != VK_SUCCESS) {
        vulkanVideoDecoderObj = nullptr;
    } else {
        vulkanVideoDecoder = vulkanVideoDecoderObj;
    }

    return result;
}
