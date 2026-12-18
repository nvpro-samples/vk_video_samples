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
 * The decode status a surface reports, without a device: the VkResult each result status maps to,
 * and the job status that reads its query once and keeps what it read.
 */

#include <atomic>
#include <climits>
#include <cstdio>
#include <thread>
#include <vector>

#include "VkVideoDecoder/VkVideoDecodeStatus.h"

using vk::video::dec::DecodeJobStatus;
using vk::video::dec::DecodeStatusResult;

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

// A reader that reports result and status and counts its calls.
DecodeJobStatus::QueryReader Reader(VkResult result, int32_t status, std::atomic<int>* pCalls) {
    return [result, status, pCalls](VkQueryResultStatusKHR* pStatus) {
        (*pCalls)++;
        if (result == VK_SUCCESS) {
            *pStatus = static_cast<VkQueryResultStatusKHR>(status);
        }
        return result;
    };
}

void TestMapping() {
    const VkResult error = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    Check(DecodeStatusResult(VK_QUERY_RESULT_STATUS_COMPLETE_KHR) == VK_SUCCESS, "COMPLETE is VK_SUCCESS");
    Check(DecodeStatusResult(VK_QUERY_RESULT_STATUS_ERROR_KHR) == error, "ERROR is a decode error");
    Check(DecodeStatusResult(VK_QUERY_RESULT_STATUS_NOT_READY_KHR) == error, "NOT_READY after completion is a decode error");
    Check(DecodeStatusResult(VK_QUERY_RESULT_STATUS_INSUFFICIENT_BITSTREAM_BUFFER_RANGE_KHR) == error,
          "INSUFFICIENT_BITSTREAM_BUFFER_RANGE is a decode error");
    // Positive statuses an implementation defines, a concealed picture among them.
    Check(DecodeStatusResult(static_cast<VkQueryResultStatusKHR>(1000331003)) == error, "status 1000331003 is a decode error");
    Check(DecodeStatusResult(static_cast<VkQueryResultStatusKHR>(2)) == error, "status 2 is a decode error");
    Check(DecodeStatusResult(static_cast<VkQueryResultStatusKHR>(INT_MIN)) == error, "status INT_MIN is a decode error");
    // An id that names no surface reports VK_ERROR_UNKNOWN: a decode error must differ from it.
    Check(error != VK_ERROR_UNKNOWN, "a decode error is not VK_ERROR_UNKNOWN");
    Check(error < 0, "a decode error is an error code");
}

void TestReadOnce() {
    const int32_t statuses[] = {VK_QUERY_RESULT_STATUS_COMPLETE_KHR, VK_QUERY_RESULT_STATUS_ERROR_KHR,
                                VK_QUERY_RESULT_STATUS_INSUFFICIENT_BITSTREAM_BUFFER_RANGE_KHR, 1000331003};
    for (const int32_t status : statuses) {
        std::atomic<int> calls(0);
        DecodeJobStatus job(Reader(VK_SUCCESS, status, &calls));
        Check(!job.IsRead(), "a job is not read before its first Read");
        for (int i = 0; i < 3; i++) {
            VkQueryResultStatusKHR read = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
            const VkResult result = job.Read(&read);
            Check(read == status, "Read reports the query's status");
            Check(result == DecodeStatusResult(static_cast<VkQueryResultStatusKHR>(status)), "Read maps the status");
        }
        Check(job.IsRead(), "a job is read after Read");
        Check(calls == 1, "the query is read once");
    }
}

void TestNoQuery() {
    DecodeJobStatus job(nullptr);
    VkQueryResultStatusKHR read = VK_QUERY_RESULT_STATUS_ERROR_KHR;
    Check(job.Read(&read) == VK_SUCCESS, "a job without a query is VK_SUCCESS");
    Check(read == VK_QUERY_RESULT_STATUS_COMPLETE_KHR, "a job without a query is COMPLETE");
}

void TestReadErrors() {
    std::atomic<int> calls(0);
    DecodeJobStatus notReady(Reader(VK_NOT_READY, VK_QUERY_RESULT_STATUS_COMPLETE_KHR, &calls));
    VkQueryResultStatusKHR read = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
    Check(notReady.Read(&read) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR, "a query with no result is a decode error");
    Check(read == VK_QUERY_RESULT_STATUS_NOT_READY_KHR, "a query with no result is NOT_READY");

    DecodeJobStatus lost(Reader(VK_ERROR_DEVICE_LOST, VK_QUERY_RESULT_STATUS_COMPLETE_KHR, &calls));
    Check(lost.Read(&read) == VK_ERROR_DEVICE_LOST, "a failed read reports its error");
    Check(read == VK_QUERY_RESULT_STATUS_ERROR_KHR, "a failed read is ERROR");
    Check(lost.Read(&read) == VK_ERROR_DEVICE_LOST, "a failed read is kept");
    Check(calls == 2, "each query is read once");

    const std::shared_ptr<DecodeJobStatus> failed = DecodeJobStatus::Failed(VK_ERROR_OUT_OF_DEVICE_MEMORY);
    Check(failed->IsRead(), "a failed submit has nothing to read");
    Check(failed->Read(&read) == VK_ERROR_OUT_OF_DEVICE_MEMORY, "a failed submit reports its error");
    Check(read == VK_QUERY_RESULT_STATUS_ERROR_KHR, "a failed submit is ERROR");
}

VkResult ReadFrame(int32_t first, int32_t second, VkQueryResultStatusKHR* pStatus, int* pCalls) {
    std::atomic<int> calls(0);
    auto firstField = std::make_shared<DecodeJobStatus>(Reader(VK_SUCCESS, first, &calls));
    DecodeJobStatus secondField(Reader(VK_SUCCESS, second, &calls), firstField);
    const VkResult result = secondField.Read(pStatus);
    // The first field's own slot is read when it is reused: that read returns what was read.
    firstField->Read();
    secondField.Read();
    *pCalls = calls;
    return result;
}

void TestFields() {
    VkQueryResultStatusKHR read = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
    int calls = 0;
    Check(ReadFrame(VK_QUERY_RESULT_STATUS_COMPLETE_KHR, VK_QUERY_RESULT_STATUS_COMPLETE_KHR, &read, &calls) == VK_SUCCESS,
          "two complete fields are VK_SUCCESS");
    Check(read == VK_QUERY_RESULT_STATUS_COMPLETE_KHR, "two complete fields are COMPLETE");
    Check(calls == 2, "each field's query is read once");
    Check(ReadFrame(VK_QUERY_RESULT_STATUS_ERROR_KHR, VK_QUERY_RESULT_STATUS_COMPLETE_KHR, &read, &calls) ==
              VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR,
          "a frame whose first field failed is a decode error");
    Check(read == VK_QUERY_RESULT_STATUS_ERROR_KHR, "the frame reports the first field's status");
    Check(ReadFrame(VK_QUERY_RESULT_STATUS_COMPLETE_KHR, 1000331003, &read, &calls) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR,
          "a frame whose second field was concealed is a decode error");
    Check(read == 1000331003, "the frame reports the second field's status");
    Check(ReadFrame(VK_QUERY_RESULT_STATUS_INSUFFICIENT_BITSTREAM_BUFFER_RANGE_KHR, VK_QUERY_RESULT_STATUS_ERROR_KHR, &read,
                    &calls) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR,
          "a frame with two failed fields is a decode error");
    Check(read == VK_QUERY_RESULT_STATUS_ERROR_KHR, "the frame reports the second field's own error first");
}

void TestThreads() {
    for (int round = 0; round < 200; round++) {
        std::atomic<int> calls(0);
        DecodeJobStatus job(Reader(VK_SUCCESS, VK_QUERY_RESULT_STATUS_ERROR_KHR, &calls));
        std::atomic<int> errors(0);
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; t++) {
            threads.emplace_back([&job, &errors]() {
                VkQueryResultStatusKHR read = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
                if ((job.Read(&read) != VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR) || (read != VK_QUERY_RESULT_STATUS_ERROR_KHR)) {
                    errors++;
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        Check(calls == 1, "threads that read at once read the query once");
        Check(errors == 0, "every thread sees the status that was read");
    }
}

}  // namespace

int main() {
    TestMapping();
    TestReadOnce();
    TestNoQuery();
    TestReadErrors();
    TestFields();
    TestThreads();
    if (g_failures != 0) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    printf("decode status: all checks passed\n");
    return 0;
}
