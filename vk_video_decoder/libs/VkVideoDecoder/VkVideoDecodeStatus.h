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
 * VkVideoDecodeStatus: the result status of one decode job, taken once.
 *
 * A decode job records a result-status query in a slot of its context's query pool. The slot is
 * reused by a later job, and the pool is destroyed with the session, so the status is taken from the
 * query once the job is complete, and kept: by WaitSurface or QuerySurface when a surface's writer is
 * seen complete, or by the context when it takes the job's slot back, whichever comes first. The
 * surfaces the job wrote keep the status after the slot is reused.
 *
 * On some devices the host sees the status some microseconds after the semaphore the job signals: until
 * then the query has no result, and it is read again for up to kMaxStatusDelay. VK_QUERY_RESULT_WAIT_BIT is
 * not used: a job that wrote no status, after a fault for example, could hold the caller without a limit.
 */

#ifndef VK_VIDEO_DECODE_STATUS_H_
#define VK_VIDEO_DECODE_STATUS_H_

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "vkvideo_parser/VkVideoDecodeDevice.h"

namespace vk {
namespace video {
namespace dec {

class DecodeJobStatus {
   public:
    // Reads the job's query once the job is complete, without waiting: the VkResult of
    // vkGetQueryPoolResults and the status it wrote.
    using QueryReader = std::function<VkResult(VkQueryResultStatusKHR* pStatus)>;

    // A job that records its status for reader to read. A job without a reader records no query (the
    // device has no result-status queries): its status is VK_QUERY_RESULT_STATUS_COMPLETE_KHR.
    // earlierField is the status of the first field of the frame this job writes the second field of:
    // the frame's status is the first field's when that one did not complete.
    explicit DecodeJobStatus(QueryReader reader, std::shared_ptr<DecodeJobStatus> earlierField = nullptr)
        : m_reader(std::move(reader)), m_earlierField(std::move(earlierField)) {}

    // A job whose submit failed: its result is the submit's.
    static std::shared_ptr<DecodeJobStatus> Failed(VkResult submitResult) {
        std::shared_ptr<DecodeJobStatus> status = std::make_shared<DecodeJobStatus>(nullptr);
        status->m_read = true;
        status->m_result = submitResult;
        status->m_status = VK_QUERY_RESULT_STATUS_ERROR_KHR;
        return status;
    }

    DecodeJobStatus(const DecodeJobStatus&) = delete;
    DecodeJobStatus& operator=(const DecodeJobStatus&) = delete;

    // How long after the job's completion its query is read for a result.
    static constexpr std::chrono::milliseconds kMaxStatusDelay{10};

    // The job's result and status. Call only once the job is complete: the first call reads the
    // query, the later ones, and those that come meanwhile, return what it read.
    VkResult Read(VkQueryResultStatusKHR* pStatus = nullptr) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_read) {
            ReadQuery();
        }
        // The first field was submitted before this job and is complete with it. Under the lock, so no caller
        // returns before its status counts; a job locks an earlier one only, never a later one.
        if (m_earlierField) {
            VkQueryResultStatusKHR earlierStatus = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
            const VkResult earlierResult = m_earlierField->Read(&earlierStatus);
            m_earlierField = nullptr;
            if ((m_result == VK_SUCCESS) && (earlierResult != VK_SUCCESS)) {
                m_result = earlierResult;
                m_status = earlierStatus;
            }
        }
        if (pStatus != nullptr) {
            *pStatus = m_status;
        }
        return m_result;
    }

    // The query has been read: the job's query slot can be reused.
    bool IsRead() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_read;
    }

   private:
    void ReadQuery() {
        m_read = true;
        if (!m_reader) {
            return;
        }
        VkQueryResultStatusKHR status = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
        VkResult result = m_reader(&status);
        const auto missing = [&result, &status] {
            return (result == VK_NOT_READY) || ((result == VK_SUCCESS) && (status == VK_QUERY_RESULT_STATUS_NOT_READY_KHR));
        };
        // The last read follows the deadline, also when the system suspends the thread for longer than the whole delay.
        const auto deadline = std::chrono::steady_clock::now() + kMaxStatusDelay;
        for (bool last = false; missing() && !last;) {
            last = (std::chrono::steady_clock::now() >= deadline);
            std::this_thread::sleep_for(std::chrono::microseconds(10));
            result = m_reader(&status);
        }
        m_reader = nullptr;
        if ((result == VK_SUCCESS) || (result == VK_NOT_READY)) {
            // A query that still has no result reports VK_NOT_READY and leaves the status NOT_READY,
            // which is not COMPLETE: a decode error.
            m_status = (result == VK_NOT_READY) ? VK_QUERY_RESULT_STATUS_NOT_READY_KHR : status;
            m_result = DecodeStatusResult(m_status);
        } else {
            m_status = VK_QUERY_RESULT_STATUS_ERROR_KHR;
            m_result = result;
        }
    }

    mutable std::mutex m_mutex;
    QueryReader m_reader;
    std::shared_ptr<DecodeJobStatus> m_earlierField;
    bool m_read = false;
    VkResult m_result = VK_SUCCESS;
    VkQueryResultStatusKHR m_status = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
};

}  // namespace dec
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_DECODE_STATUS_H_
