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

#ifndef _VKVIDEODECODER_VKVIDEOSURFACEACCESS_H_
#define _VKVIDEODECODER_VKVIDEOSURFACEACCESS_H_

#include <algorithm>
#include <memory>
#include <mutex>
#include <vector>

#include "VkVideoDecoder/VkVideoDecodeStatus.h"
#include "vkvideo_parser/VkVideoDecodeDevice.h"

namespace vk {
namespace video {
namespace dec {

// The last write of a surface: the timeline it signals, which the record holds so that a waiter can
// wait on it after the context or user that made it is gone, the value, and the status of the
// surface's last decode.
struct SurfaceWriter {
    VkSharedBaseObj<SurfaceTimeline> timeline;
    uint64_t value = 0;
    std::shared_ptr<DecodeJobStatus> status;
    VkSemaphore Semaphore() const { return timeline ? timeline->Semaphore() : VK_NULL_HANDLE; }
};

// The access record of a surface: its layout, its last write with the status of its last decode,
// and the reads since that write, one entry per timeline at its highest value. A read waits for the
// last write; a write waits for the last write and every read, which it then clears. Each member
// function takes the record's lock.
class SurfaceAccessRecord {
   public:
    VkImageLayout Layout() const {
        std::lock_guard<std::mutex> lock(writerMutex);
        return layout;
    }
    void SetLayout(VkImageLayout newLayout) {
        std::lock_guard<std::mutex> lock(writerMutex);
        layout = newLayout;
    }
    // Records a decode's write: it replaces the last write and the status of the decode before, and
    // clears the reads, which the decode waited for.
    void SetWriter(const SurfaceWriter& writer) {
        std::lock_guard<std::mutex> lock(writerMutex);
        writerTimeline = writer.timeline;
        writerValue = writer.value;
        writerStatus = writer.status;
        reads.clear();
    }
    // Records another user's write, which keeps the decode status, or a read, which adds its value to
    // its timeline's entry. A read must find the layout it names: it changes nothing.
    bool SetAccess(SurfaceAccessKind kind, VkImageLayout newLayout, const VkSharedBaseObj<SurfaceTimeline>& timeline,
                   uint64_t value) {
        std::lock_guard<std::mutex> lock(writerMutex);
        if (kind == SurfaceAccessKind::Write) {
            layout = newLayout;
            writerTimeline = timeline;
            writerValue = value;
            reads.clear();
            return true;
        }
        if (newLayout != layout) {
            return false;
        }
        AddWait(reads, timeline, value);
        return true;
    }
    // Replaces the status of the last decode only: a decode whose submit failed waited for nothing.
    void SetStatus(const std::shared_ptr<DecodeJobStatus>& status) {
        std::lock_guard<std::mutex> lock(writerMutex);
        writerStatus = status;
    }
    // A decode's read of a reference it leaves in its layout.
    void AddRead(const VkSharedBaseObj<SurfaceTimeline>& timeline, uint64_t value) {
        std::lock_guard<std::mutex> lock(writerMutex);
        AddWait(reads, timeline, value);
    }
    SurfaceWriter Writer() const {
        std::lock_guard<std::mutex> lock(writerMutex);
        return SurfaceWriter{writerTimeline, writerValue, writerStatus};
    }
    // What an access of the kind waits for, one entry per timeline at its highest value: the last
    // write, and for a write also every read since; with the layout and the last write, taken
    // together.
    std::vector<SurfaceWait> Waits(SurfaceAccessKind kind, VkImageLayout* pLayout, SurfaceWriter* pWriter = nullptr) const {
        std::lock_guard<std::mutex> lock(writerMutex);
        if (pLayout != nullptr) {
            *pLayout = layout;
        }
        if (pWriter != nullptr) {
            *pWriter = SurfaceWriter{writerTimeline, writerValue, writerStatus};
        }
        std::vector<SurfaceWait> waits;
        AddWait(waits, writerTimeline, writerValue);
        if (kind == SurfaceAccessKind::Write) {
            for (const SurfaceWait& read : reads) {
                AddWait(waits, read.timeline, read.value);
            }
        }
        return waits;
    }

   private:
    // Adds a wait to the list, or raises its timeline's entry to the value.
    static void AddWait(std::vector<SurfaceWait>& waits, const VkSharedBaseObj<SurfaceTimeline>& timeline, uint64_t value) {
        if (!timeline || (timeline->Semaphore() == VK_NULL_HANDLE) || (value == 0)) {
            return;
        }
        for (SurfaceWait& wait : waits) {
            if (wait.timeline->Semaphore() == timeline->Semaphore()) {
                wait.value = std::max(wait.value, value);
                return;
            }
        }
        waits.push_back(SurfaceWait{timeline, value});
    }

    mutable std::mutex writerMutex;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    // The timeline the last write signals and the value; null before any write.
    VkSharedBaseObj<SurfaceTimeline> writerTimeline;
    uint64_t writerValue = 0;
    // The status of the last decode; null before any decode.
    std::shared_ptr<DecodeJobStatus> writerStatus;
    // The reads since the last write, one entry per timeline at its highest value.
    std::vector<SurfaceWait> reads;
};

}  // namespace dec
}  // namespace video
}  // namespace vk

#endif  // _VKVIDEODECODER_VKVIDEOSURFACEACCESS_H_
