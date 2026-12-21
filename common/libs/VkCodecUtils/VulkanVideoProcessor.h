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

#ifndef _VULKANVIDEOPROCESSOR_H_
#define _VULKANVIDEOPROCESSOR_H_

#include "DecoderConfig.h"
#include "VkDecoderUtils/VideoStreamDemuxer.h"
#include <array>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include "VkVideoDecoder/VkVideoDecoder.h"
#include "VkVideoDecoder/VkVideoDecodeDevice.h"
#include "vkvideo_parser/VkVideoPacketParser.h"
#include "VkCodecUtils/VkVideoQueue.h"
#include "VkVideoFrameOutput.h"
#include "VkCodecUtils/VkVideoDumpPool.h"

// Forward declarations
class VulkanDeviceContext;
struct VkMpFormatInfo;

// The player: it feeds the stream to the packet parser and takes the parser's items, configuring the
// decoder for each sequence, submitting each picture and queueing the pictures to show.
class VulkanVideoProcessor : public VkVideoQueue<VulkanDecodedFrame>,
                             private vk::video::dec::IParserItemHandler {
public:

    virtual int32_t GetWidth()    const;
    virtual int32_t GetHeight()   const;
    virtual int32_t GetBitDepth() const;
    virtual VkVideoProfileInfoKHR GetVkProfile() const;
    virtual uint32_t GetProfileIdc() const;
    virtual VkFormat GetFrameImageFormat()  const;
    virtual VkExtent3D GetVideoExtent() const;
    virtual int32_t GetNextFrame(VulkanDecodedFrame* pFrame, bool* endOfStream);
    virtual int32_t ReleaseFrame(VulkanDecodedFrame* pDisplayedFrame);

    static VkSharedBaseObj<VulkanVideoProcessor>& invalidVulkanVideoProcessor;

    static VkResult Create(const DecoderConfig& settings, const VulkanDeviceContext* vkDevCtx,
                           VkSharedBaseObj<VulkanVideoProcessor>& vulkanVideoProcessor = invalidVulkanVideoProcessor);

    // Returns VK_SUCCESS, or the VkResult that made initialization impossible.
    // A profile the device cannot decode reports the driver's own rejection
    // (typically VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR) so the caller
    // can tell "this hardware does not do that" apart from "something broke".
    VkResult Initialize(const VulkanDeviceContext* vkDevCtx,
                        VkSharedBaseObj<VideoStreamDemuxer>& videoStreamDemuxer,
                        VkSharedBaseObj<VkVideoFrameOutput>& frameToFile,
                        DecoderConfig& programConfig);

    void Deinit();

    /** Wait until async dump-pool writers finish (no-op if sync path). Call before GetCrcValues on frame output. */
    void FlushAsyncFrameWrites();
    // Output frames that were not written because their GPU wait failed.
    uint64_t GetDumpFramesNotWritten() const { return m_dumpPool.getFramesNotWritten(); }
    // Output frame releases that would have signaled a value not above the previous one.
    uint64_t GetDumpReleaseOrderErrors() const { return m_dumpPool.getReleaseOrderErrors(); }
    // Why the stream stopped before its end: the result the decoder refused the stream's sequence
    // with, or else the parser's status. VK_SUCCESS while the stream decodes and after its end.
    VkResult GetStreamResult() const { return m_streamResult; }
    // Pictures the parser dropped because they use a coding tool the decoder cannot decode.
    uint64_t GetUnsupportedPictureCount() const {
        return m_vkParser ? m_vkParser->GetUnsupportedPictureCount() : 0;
    }
    // The result the decoder refused the stream's last sequence with, or VK_SUCCESS. A parser that
    // drops a refused sequence and goes on (AV1) does not stop the stream for it.
    VkResult GetVideoSequenceResult() const {
        return m_vkVideoDecoder ? m_vkVideoDecoder->GetVideoSequenceResult() : VK_SUCCESS;
    }
    // The frames GetNextFrame() returned since the stream, or its last loop, started.
    uint32_t GetVideoFrameCount() const { return m_videoFrameNum; }

    static void DumpVideoFormat(const VkParserDetectedVideoFormat* videoFormat, bool dumpData);

    int32_t ParserProcessNextDataChunk();

    size_t OutputFrameToFile(VulkanDecodedFrame* pFrame);
    uint32_t Restart(int64_t& bitstreamOffset);

    // External consumer management (forwarded to frame buffer)
    int32_t AddExternalConsumer(VkSemaphore importedReleaseSemaphore,
                                uint64_t consumerType) override {
        if (m_vkVideoFrameBuffer) {
            return m_vkVideoFrameBuffer->AddExternalConsumer(
                importedReleaseSemaphore,
                static_cast<DecodeFrameBufferIf::SemSyncTypeIdx>(consumerType));
        }
        return -1;
    }

    int ExportFrameCompleteSemaphoreFd() {
        if (m_vkVideoFrameBuffer) {
            return m_vkVideoFrameBuffer->ExportFrameCompleteSemaphoreFd();
        }
        return -1;
    }

private:

    VulkanVideoProcessor(const DecoderConfig& settings, const VulkanDeviceContext* vkDevCtx)
        : m_vkDevCtx(vkDevCtx),
          m_videoStreamDemuxer()
        , m_vkVideoFrameBuffer()
        , m_vkVideoDecoder()
        , m_vkParser()
        , m_frameToFile()
        , m_currentBitstreamOffset(0)
        , m_videoFrameNum(0)
        , m_streamResult(VK_SUCCESS)
        , m_videoStreamsCompleted(false)
        , m_usesStreamDemuxer(false)
        , m_usesFramePreparser(false)
        , m_loopCount(1)
        , m_startFrame(0)
        , m_maxFrameCount(-1)
        , m_settings(settings)
    {
    }

public:
    virtual ~VulkanVideoProcessor() { Deinit(); }

    VkResult CreateParser(const char* filename,
                          VkVideoCodecOperationFlagBitsKHR vkCodecType,
                          uint32_t defaultMinBufferSize,
                          uint32_t bufferOffsetAlignment,
                          uint32_t bufferSizeAlignment);

    VkResult ParseVideoStreamData(const uint8_t* pData, size_t size,
                                  size_t* pnVideoBytes = nullptr,
                                  bool doPartialParsing = false,
                                  uint32_t flags = 0, int64_t timestamp = 0);

    bool StreamCompleted();

private:
    // IParserItemHandler
    VkResult HandleItem(const vk::video::dec::ParserItem& item, vk::video::dec::ParserItemResult* pResult) override;
    vkPicBuffBase* AcquirePicture() override;
    VkDeviceSize AcquireBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                        VkDeviceSize minBitstreamBufferSizeAlignment, const uint8_t* pInitializeBufferMemory,
                                        VkDeviceSize initializeBufferMemorySize,
                                        VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer) override;

    // --decodeSurfaces context: the player keeps its own picture pool and display queue, and the
    // decode context writes each picture into its implicit surface, which the display queue shows
    // with no copy. Writing a frame to a file reads its surface back.
    struct ContextDecoded {
        // The picture shown for the decoded one: itself, or its film-grain output picture, which
        // the player holds until the picture is shown or decoded again.
        uint32_t shownPicture = vk::video::dec::NoSurface;
        vk::video::dec::SurfaceId shownSurface = vk::video::dec::NoSurface;
        int32_t displayWidth = 0;
        int32_t displayHeight = 0;
        uint64_t decodeOrder = 0;
    };
    struct ContextDisplay {
        uint32_t picture = vk::video::dec::NoSurface;
        ContextDecoded decoded;
        uint64_t displayOrder = 0;
        VkVideotimestamp timestamp = 0;
    };
    VkResult InitializeContextMode(int32_t videoQueueIndx);
    VkResult SubmitContextPicture(const vk::video::dec::DecodePacket& packet, vk::video::dec::SubmitResult* pResult);
    VkResult QueueContextOutput(uint32_t picture, VkVideotimestamp timestamp);
    int32_t DequeueContextFrame(VulkanDecodedFrame* pFrame);
    int32_t ReleaseContextFrame(VulkanDecodedFrame* pFrame);
    void ReleaseContextPicture(uint32_t picture);
    // Copies the shown surface into a host-visible image for the frame output.
    VkResult ReadBackContextFrame(const ContextDisplay& display, VulkanDecodedFrame* pFrame);
    void DeinitializeContextMode();
    // --decodeSurfaces context-explicit: the surface of a picture, made at the size the decoder gives
    // the sequence's surfaces, and made again when a sequence needs a larger one.
    VkResult ExplicitSurface(uint32_t picture, vk::video::dec::SurfaceId* pId);
    // The packet with the player's picture indices replaced by its surfaces, and back for the result.
    VkResult ExplicitPacket(const vk::video::dec::DecodePacket& packet, vk::video::dec::DecodePacket& explicitPacket);
    uint32_t ExplicitPicture(vk::video::dec::SurfaceId id) const;
    // --surfaceSharing: the queue families the surfaces are shared by. --surfaceMemoryReport.
    std::vector<uint32_t> SharingQueueFamilies() const;
    void SurfaceMemoryReport();
    // --surfaceAccessReader: a thread that reads, and writes back, each decoded surface on a compute
    // queue through the device's surface access state.
    struct SurfaceReader;
    VkResult StartSurfaceReader();
    void StopSurfaceReader();
    void ReadSurface(vk::video::dec::SurfaceId id);
    std::shared_ptr<SurfaceReader> m_surfaceReader;
    // --contextDestroyCheck and --contextStressTest.
    VkResult ContextDestroyCheck();
    VkResult ContextStressTest(uint32_t iterations);
    // --decodeSurfaceStatus: waits for the surfaces a decode wrote and prints their status.
    void ReportSurfaceStatus(const vk::video::dec::SubmitResult& submit);
    void ReportSurfaceStatusSummary();

    const VulkanDeviceContext* m_vkDevCtx;
    VkSharedBaseObj<VideoStreamDemuxer> m_videoStreamDemuxer;
    VkSharedBaseObj<VulkanVideoFrameBuffer> m_vkVideoFrameBuffer;
    VkSharedBaseObj<VkVideoDecoder> m_vkVideoDecoder;
    // The decode context the items go to: the decoder, or the packet recorder's wrapper of it.
    VkSharedBaseObj<vk::video::dec::IDecodeContext> m_decodeContext;
    VkSharedBaseObj<vk::video::dec::IPacketParser> m_vkParser;
    // The packet recorder between the parser and this handler, when the packets are recorded.
    VkSharedBaseObj<VkVideoRefCountBase> m_packetRecorder;
    VkSharedBaseObj<VkVideoFrameOutput> m_frameToFile;
    VkVideoDumpPool m_dumpPool;
    int64_t  m_currentBitstreamOffset;
    uint32_t m_videoFrameNum;
    VkResult m_streamResult;
    uint32_t m_videoStreamsCompleted : 1;
    uint32_t m_usesStreamDemuxer : 1;
    uint32_t m_usesFramePreparser : 1;
    int32_t   m_loopCount;
    uint32_t  m_startFrame;
    int32_t   m_maxFrameCount;
    const DecoderConfig& m_settings;

    // --decodeSurfaces context.
    bool m_contextMode = false;
    // --decodeSurfaces context-explicit: the surface of each picture index.
    bool m_contextExplicit = false;
    std::array<vk::video::dec::SurfaceId, VulkanVideoFrameBuffer::maxImages> m_explicitSurfaces;
    // --contextConfigureAsVa: the format the context was last configured with.
    vk::video::dec::DecodeFormat m_vaFormat;
    // The format the context was last configured with and what it reported, the pictures submitted
    // and the pictures the context refused (--contextForceRecreateAt).
    vk::video::dec::DecodeFormat m_contextFormat;
    vk::video::dec::ConfigureResult m_contextConfigured;
    uint64_t m_contextSubmitted = 0;
    uint64_t m_contextRefused = 0;
    // Configures the context as a VA-API client does, and answers the parser's picture count.
    VkResult ConfigureContext(const vk::video::dec::DecodeFormat& format, vk::video::dec::ConfigureResult* pResult);
    int32_t m_contextQueueIndx = 0;
    // The decode device of every surface mode.
    VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice> m_decodeDevice;
    // --decodeSurfaceStatus: the decodes reported, the surfaces per query status, and the surfaces
    // whose WaitSurface result differs from the decode result QuerySurface reports.
    uint64_t m_statusDecodes = 0;
    std::map<int32_t, uint64_t> m_statusCounts;
    uint64_t m_statusMismatches = 0;
    std::array<vkPicBuffBase, VulkanVideoFrameBuffer::maxImages> m_contextPictures;
    uint32_t m_contextPictureCount = 0;
    uint64_t m_contextDecodeOrder = 0;
    uint64_t m_contextDisplayOrder = 0;
    std::unordered_map<uint32_t, ContextDecoded> m_contextDecoded;
    std::deque<ContextDisplay> m_contextDisplayQueue;
    std::unordered_map<uint32_t, ContextDisplay> m_contextShown;
    VkCommandPool m_readbackCommandPool = VK_NULL_HANDLE;
    VkCommandBuffer m_readbackCommandBuffer = VK_NULL_HANDLE;
    VkSemaphore m_readbackTimeline = VK_NULL_HANDLE;
    VkSharedBaseObj<vk::video::dec::SurfaceTimeline> m_readbackTimelineHolder;
    uint64_t m_readbackValue = 0;
    VkSharedBaseObj<VkImageResource> m_readbackImage;
    VkSharedBaseObj<VkImageResourceView> m_readbackView;
};

#endif /* _VULKANVIDEOPROCESSOR_H_ */
