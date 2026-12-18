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

#include "VkVideoDecoder/VkVideoDecodeJobPool.h"

#include <algorithm>

#include "VkCodecUtils/Helpers.h"
#include "Logger.h"

namespace vk {
namespace video {
namespace dec {

namespace {
// A decode that has not finished within this time is reported as a device error.
constexpr uint64_t JobTimeoutNs = 5ULL * 1000 * 1000 * 1000;
}  // namespace

VkResult DecodeTimeline::Create(const VulkanDeviceContext* vkDevCtx, VkSharedBaseObj<DecodeTimeline>& timeline) {
    VkSharedBaseObj<DecodeTimeline> made(new DecodeTimeline(vkDevCtx));
    VkSemaphoreTypeCreateInfo timelineInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timelineInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    timelineInfo.initialValue = 0;
    const VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timelineInfo, 0};
    const VkResult result = vkDevCtx->CreateSemaphore(*vkDevCtx, &semaphoreInfo, nullptr, &made->m_semaphore);
    if (result != VK_SUCCESS) {
        return result;
    }
    timeline = made;
    return VK_SUCCESS;
}

DecodeTimeline::~DecodeTimeline() {
    if (m_semaphore != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySemaphore(*m_vkDevCtx, m_semaphore, nullptr);
    }
}

VkResult VkVideoDecodeJobPool::WaitJob(Job& job) {
    if (!job.submitted) {
        return VK_SUCCESS;
    }
    const VkResult result = m_vkDevCtx->WaitForFences(*m_vkDevCtx, 1, &job.fence, VK_TRUE, JobTimeoutNs);
    if (result != VK_SUCCESS) {
        LOG_ERROR("A decode job did not finish (%d)\n", (int)result);
        return (result == VK_TIMEOUT) ? VK_ERROR_DEVICE_LOST : result;
    }
    job.submitted = false;
    job.Drop();
    return VK_SUCCESS;
}

VkResult VkVideoDecodeJobPool::WaitIdle() {
    VkResult status = VK_SUCCESS;
    for (Job& job : m_jobs) {
        const VkResult result = WaitJob(job);
        if (status == VK_SUCCESS) {
            status = result;
        }
    }
    return status;
}

VkResult VkVideoDecodeJobPool::Configure(uint32_t jobCount, const VkVideoProfileInfoKHR* pDecodeProfile) {
    VkResult result = WaitIdle();
    if (result != VK_SUCCESS) {
        return result;
    }
    jobCount = std::min(std::max(jobCount, 1u), MaxJobs);

    if (!m_timeline) {
        result = DecodeTimeline::Create(m_vkDevCtx, m_timeline);
        if (result != VK_SUCCESS) {
            return result;
        }
    }
    while (m_jobs.size() < jobCount) {
        Job job;
        const VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        result = m_vkDevCtx->CreateFence(*m_vkDevCtx, &fenceInfo, nullptr, &job.fence);
        if (result != VK_SUCCESS) {
            return result;
        }
        m_jobs.push_back(job);
    }

    // The queries are made for the session's profile: a new profile takes a new pool.
    if (m_queryPool != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroyQueryPool(*m_vkDevCtx, m_queryPool, nullptr);
        m_queryPool = VK_NULL_HANDLE;
    }
    if ((pDecodeProfile != nullptr) && m_vkDevCtx->GetVideoDecodeQueryResultStatusSupport()) {
        VkQueryPoolCreateInfo queryPoolInfo = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        queryPoolInfo.pNext = pDecodeProfile;
        queryPoolInfo.queryType = VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR;
        queryPoolInfo.queryCount = MaxJobs;
        result = m_vkDevCtx->CreateQueryPool(*m_vkDevCtx, &queryPoolInfo, nullptr, &m_queryPool);
        if (result != VK_SUCCESS) {
            return result;
        }
    }
    return VK_SUCCESS;
}

VkResult VkVideoDecodeJobPool::Acquire(uint32_t* pJob) {
    if (m_jobs.empty()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint32_t index = m_next;
    m_next = (m_next + 1) % static_cast<uint32_t>(m_jobs.size());
    const VkResult result = WaitJob(m_jobs[index]);
    if (result != VK_SUCCESS) {
        return result;
    }
    *pJob = index;
    return VK_SUCCESS;
}

void VkVideoDecodeJobPool::Begin(uint32_t index, const VulkanVideoFrameBuffer::ReferencedObjectsInfo& held,
                                 VulkanVideoFrameBuffer::FrameSynchronizationInfo* pSync) {
    Job& job = m_jobs[index];
    m_vkDevCtx->ResetFences(*m_vkDevCtx, 1, &job.fence);
    job.submitted = true;
    job.bitstream = held.bitstreamData;
    job.stdVps = held.stdVps;
    job.stdSps = held.stdSps;
    job.stdPps = held.stdPps;
    job.sessionParameters = held.sessionParameters;

    pSync->frameCompleteFence = job.fence;
    pSync->frameCompleteSemaphore = m_timeline->Semaphore();
    pSync->decodeCompleteTimelineValue = ++m_timelineValue;
    pSync->consumerCompleteSemaphore = VK_NULL_HANDLE;
    pSync->frameConsumerDoneTimelineValue = 0;
    pSync->hasFrameConsumerSignalSemaphore = false;
    pSync->queryPool = m_queryPool;
    pSync->startQueryId = index;
    pSync->numQueries = (m_queryPool != VK_NULL_HANDLE) ? 1 : 0;
}

void VkVideoDecodeJobPool::Deinitialize() {
    if (m_vkDevCtx == nullptr) {
        return;
    }
    WaitIdle();
    for (Job& job : m_jobs) {
        if (job.fence != VK_NULL_HANDLE) {
            m_vkDevCtx->DestroyFence(*m_vkDevCtx, job.fence, nullptr);
        }
    }
    m_jobs.clear();
    m_next = 0;
    if (m_queryPool != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroyQueryPool(*m_vkDevCtx, m_queryPool, nullptr);
        m_queryPool = VK_NULL_HANDLE;
    }
    // The surfaces the jobs wrote may still hold the timeline: the last holder destroys it.
    m_timeline = nullptr;
    m_timelineValue = 0;
}

}  // namespace dec
}  // namespace video
}  // namespace vk
