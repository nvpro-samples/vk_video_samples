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

#ifndef _VKVIDEOENCODER_VKVIDEOENCODERPSNR_H_
#define _VKVIDEOENCODER_VKVIDEOENCODERPSNR_H_

#include <atomic>
#include <vector>
#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "VkCodecUtils/VulkanCommandBufferPool.h"
#include "VkCodecUtils/VulkanVideoImagePool.h"
#include "VkVideoEncoder/VkEncoderConfig.h"
#include "VkVideoEncoder/VkVideoEncoderPsnrPath.h"
#include "VkVideoEncoder/VkVideoEncoderPsnrSum.h"
#include "vulkan/vulkan.h"

class VulkanDeviceContext;
namespace vkvideoencoder { struct VkVideoEncodeFrameInfo; }

/**
 * PSNR computation for video encoder: owns staging image pool, captures input,
 * records DPB->staging copy, and computes per-frame PSNR.
 * Managed by VkVideoEncoder via VkSharedBaseObj; use Create(), Configure(), Deinit(), Enabled().
 */
class VkVideoEncoderPsnr : public VkVideoRefCountBase {
public:
    struct FrameData {
        std::vector<uint8_t>                               psnrInputY;
        std::vector<uint8_t>                               psnrInputU;
        std::vector<uint8_t>                               psnrInputV;
        VkSharedBaseObj<VulkanVideoImagePoolNode>          psnrStagingImage;
        // The compute-queue command buffer that copies the reconstruction into psnrStagingImage,
        // when the plan places the reconstruction capture on the compute queue.
        VkSharedBaseObj<VulkanCommandBufferPool::PoolNode> reconCaptureCmdBuffer;
        // MECHANISM-C: host-visible LINEAR copy of the ENCODER INPUT image,
        // recorded in the encode command buffer just before the coding scope.
        VkSharedBaseObj<VulkanVideoImagePoolNode>          capSrcImage;
        // MECHANISM-C part 2: host-visible LINEAR copy of the IMPORTED image
        // (the producer's dma-buf), recorded in the STAGING command buffer.
        VkSharedBaseObj<VulkanVideoImagePoolNode>          capImpImage;
        uint64_t                                          capSeq = 0;      // 1-based, monotonic
        uint64_t                                          capImpImageId = 0;  // VkImage of the import
        uint64_t                                          capImpMemId = 0;    // VkDeviceMemory of the import
    };

    static VkResult Create(VkSharedBaseObj<VkVideoEncoderPsnr>& psnr);
    bool Enabled() const { return (m_encoderConfig != nullptr) && m_encoderConfig->IsPsnrMetricsEnabled() && (m_psnrReconImagePool != nullptr); }

    VkResult Configure(const VulkanDeviceContext* vkDevCtx,
                       VkSharedBaseObj<EncoderConfig>& encoderConfig,
                       uint32_t maxEncodeQueueDepth,
                       VkFormat imageDpbFormat,
                       const VkExtent2D& imageExtent,
                       uint32_t encodeQueueFamilyIndex,
                       VkFormat imageInFormat,
                       const VkVideoEncoderPsnrCapturePlan& capturePlan,
                       uint32_t computeQueueFamilyIndex);

    void CaptureInput(void* encodeFrameInfo, const uint8_t* pInputFrameData);
    // MECHANISM-C. Records (encode-source image -> host-visible LINEAR image)
    // into the ENCODE command buffer, ahead of vkCmdBeginVideoCodingKHR, so the
    // capture observes the image through the same submission and the same
    // dependency chain the encode itself does. Returns false when disabled.
    // onEncodeQueue false: the command buffer is the input stage's, on a family without video
    // encode; the image is handed back in its layout without naming the encode stage.
    bool CaptureSource(VkCommandBuffer cmdBuf, void* encodeFrameInfo, bool onEncodeQueue = true);
    bool SrcCaptureEnabled() const { return m_capSrcEnabled; }
    // Records (imported linear image -> host-visible LINEAR image) into the
    // STAGING command buffer. linearImageViewVoid is a VkImageResourceView*.
    bool CaptureImported(VkCommandBuffer cmdBuf, void* encodeFrameInfo, void* linearImageViewVoid);
    bool CaptureOutput(VkCommandBuffer cmdBuf, void* encodeFrameInfo);
    // The capture plan Configure() was given.
    const VkVideoEncoderPsnrCapturePlan& GetCapturePlan() const { return m_capturePlan; }
    // ComputeQueue placement: records the reconstruction capture into a command buffer of the
    // compute-queue transfer filter and keeps it in the frame's reconCaptureCmdBuffer. The DPB
    // image is in VIDEO_ENCODE_DPB_KHR before and after. Returns false when the frame has no
    // capture (not a reference picture, no staging image or no command buffer free).
    bool RecordReconCaptureOnCompute(void* encodeFrameInfo);
    void ComputeFramePsnr(void* encodeFrameInfo);
    double GetAveragePsnrY() const;
    double GetAveragePsnrU() const;
    double GetAveragePsnrV() const;
    /** @deprecated Prefer GetAveragePsnrY(); identical return value. */
    double GetAveragePsnr() const;
    void Deinit();

public:
    ~VkVideoEncoderPsnr() override;

private:
    const VulkanDeviceContext* m_vkDevCtx = nullptr;
    VkSharedBaseObj<EncoderConfig> m_encoderConfig;
    VkResult m_initResult = VK_SUCCESS;
    uint32_t m_maxEncodeQueueDepth = 0;
    VkFormat m_imageDpbFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D m_imageExtent = {};
    uint32_t m_encodeQueueFamilyIndex = 0;
    VkVideoEncoderPsnrCapturePlan m_capturePlan;
#ifdef VK_VIDEO_SAMPLES_COMPUTE_FILTER_SUPPORTED
    // ComputeQueue placement: the transfer filter on the compute family, whose command buffers
    // carry the reconstruction capture.
    VkSharedBaseObj<VulkanFilter> m_reconCaptureFilter;
#endif  // VK_VIDEO_SAMPLES_COMPUTE_FILTER_SUPPORTED

    VkSharedBaseObj<VulkanVideoImagePool> m_psnrReconImagePool;
    // MECHANISM-C state.
    VkSharedBaseObj<VulkanVideoImagePool> m_capSrcImagePool;
    VkSharedBaseObj<VulkanVideoImagePool> m_capImpImagePool;
    bool m_capSrcEnabled = false;
    VkFormat m_capImpFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D m_capImpExtent = {};
    uint32_t m_capImpMissCount = 0;
    uint32_t m_capStride = 8;
    std::atomic<uint64_t> m_capSeq{0};
    std::vector<uint8_t> m_capScratch;
    void DumpCapturedNode(VkSharedBaseObj<VulkanVideoImagePoolNode>& node,
                          const char* tag, uint32_t frameIdx,
                          uint32_t w, uint32_t h, bool writeFile,
                          uint64_t seq, uint64_t imgId);
    VkFormat m_imageInFormat = VK_FORMAT_UNDEFINED;
    uint32_t m_capSrcMissCount = 0;
    uint32_t m_capSrcFilesWritten = 0;
    uint32_t m_capSrcMaxFiles = 0;
    void DumpCapturedSource(void* encodeFrameInfoVoid);
    VkVideoEncoderPsnrSum m_psnrSum;
    VkVideoEncoderPsnrSum m_psnrSumU;
    VkVideoEncoderPsnrSum m_psnrSumV;
    uint32_t m_psnrFrameCount = 0;
    std::vector<uint8_t> m_psnrReconY;
    std::vector<uint8_t> m_psnrReconU;
    std::vector<uint8_t> m_psnrReconV;
};

#endif /* _VKVIDEOENCODER_VKVIDEOENCODERPSNR_H_ */
