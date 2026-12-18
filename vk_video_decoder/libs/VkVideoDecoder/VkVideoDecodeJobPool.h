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

/*
 * VkVideoDecodeJobPool: the decode jobs of a decode context that owns no frame buffer.
 *
 * A job is one recorded and submitted decode: the fence the host waits on before it records the job
 * again, the query that reports its result status, the timeline value its submit signals, and the
 * objects the decode reads, which the job holds until its fence signals. Jobs are taken in turn, so
 * a job is reused once the decodes submitted after it fill the pool; the pictures a job writes are
 * the decode device's surfaces, which carry their own writer and outlive the job.
 */

#ifndef VK_VIDEO_DECODE_JOB_POOL_H_
#define VK_VIDEO_DECODE_JOB_POOL_H_

#include <cstdint>
#include <vector>

#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VulkanVideoFrameBuffer/VulkanVideoFrameBuffer.h"
#include "vkvideo_parser/VkVideoDecodeDevice.h"

namespace vk {
namespace video {
namespace dec {

// A timeline semaphore the decodes of a context, or another user of surfaces, signal. Its creator
// and every surface whose last access it signals hold it, so a surface outlives the context with a
// timeline a waiter can still wait on: the semaphore is destroyed with its last holder.
class DecodeTimeline : public SurfaceTimeline {
   public:
    static VkResult Create(const VulkanDeviceContext* vkDevCtx, VkSharedBaseObj<DecodeTimeline>& timeline);
    ~DecodeTimeline() override;

    DecodeTimeline(const DecodeTimeline&) = delete;
    DecodeTimeline& operator=(const DecodeTimeline&) = delete;

    VkSemaphore Semaphore() const override { return m_semaphore; }

   private:
    explicit DecodeTimeline(const VulkanDeviceContext* vkDevCtx) : m_vkDevCtx(vkDevCtx) {}

    const VulkanDeviceContext* m_vkDevCtx;
    VkSemaphore m_semaphore = VK_NULL_HANDLE;
};

class VkVideoDecodeJobPool {
   public:
    static constexpr uint32_t MaxJobs = VulkanVideoFrameBuffer::maxImages;

    explicit VkVideoDecodeJobPool(const VulkanDeviceContext* vkDevCtx) : m_vkDevCtx(vkDevCtx) {}
    ~VkVideoDecodeJobPool() { Deinitialize(); }

    VkVideoDecodeJobPool(const VkVideoDecodeJobPool&) = delete;
    VkVideoDecodeJobPool& operator=(const VkVideoDecodeJobPool&) = delete;

    // Sizes the pool to jobCount jobs, at most MaxJobs, and makes the result-status queries for
    // pDecodeProfile when the device reports them. The pool waits for its jobs first, so it can be
    // called for every new session.
    VkResult Configure(uint32_t jobCount, const VkVideoProfileInfoKHR* pDecodeProfile);

    // Takes the next job: waits for its previous decode, drops what that decode held, and returns
    // the job's index.
    VkResult Acquire(uint32_t* pJob);

    // Readies the job for its submit: resets its fence, keeps the objects the decode reads, and
    // fills the synchronization the decode records and submits with. The decode signals the pool's
    // timeline with decodeCompleteTimelineValue.
    void Begin(uint32_t job, const VulkanVideoFrameBuffer::ReferencedObjectsInfo& held,
               VulkanVideoFrameBuffer::FrameSynchronizationInfo* pSync);

    // Waits for every submitted job.
    VkResult WaitIdle();

    void Deinitialize();

    uint32_t JobCount() const { return static_cast<uint32_t>(m_jobs.size()); }
    VkSemaphore Timeline() const { return m_timeline ? m_timeline->Semaphore() : VK_NULL_HANDLE; }
    // The timeline's holder: whoever keeps it keeps the semaphore.
    const VkSharedBaseObj<DecodeTimeline>& TimelineHolder() const { return m_timeline; }

   private:
    struct Job {
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false;
        VkSharedBaseObj<VkVideoRefCountBase> bitstream;
        VkSharedBaseObj<VkVideoRefCountBase> stdVps;
        VkSharedBaseObj<VkVideoRefCountBase> stdSps;
        VkSharedBaseObj<VkVideoRefCountBase> stdPps;
        VkSharedBaseObj<VkVideoRefCountBase> sessionParameters;
        void Drop() {
            bitstream = nullptr;
            stdVps = nullptr;
            stdSps = nullptr;
            stdPps = nullptr;
            sessionParameters = nullptr;
        }
    };

    VkResult WaitJob(Job& job);

    const VulkanDeviceContext* m_vkDevCtx;
    std::vector<Job> m_jobs;
    uint32_t m_next = 0;
    VkSharedBaseObj<DecodeTimeline> m_timeline;
    uint64_t m_timelineValue = 0;
    VkQueryPool m_queryPool = VK_NULL_HANDLE;
};

}  // namespace dec
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_DECODE_JOB_POOL_H_
