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
 * The access record of a surface, without a device: what a read and a write wait for. A read waits
 * for the last write only, so a decode that references a picture an encode reads runs beside that
 * encode; a write waits for the last write and every read since, so no access overwrites or moves a
 * surface another timeline still reads; one entry per timeline at its highest value; a read that
 * names another layout is refused; a decode's failed submit keeps the reads. The timelines stand for
 * a decode context, two encode contexts (one surface given to two encoders) and a copy.
 */

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "VkVideoDecoder/VkVideoSurfaceAccess.h"

using vk::video::dec::DecodeJobStatus;
using vk::video::dec::SurfaceAccessKind;
using vk::video::dec::SurfaceAccessRecord;
using vk::video::dec::SurfaceTimeline;
using vk::video::dec::SurfaceWait;
using vk::video::dec::SurfaceWriter;

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

// A non-dispatchable handle is a pointer in a 64-bit build and a uint64_t in a 32-bit one.
VkSemaphore ToSemaphore(uintptr_t handle) {
#if defined(VK_USE_64_BIT_PTR_DEFINES) && (VK_USE_64_BIT_PTR_DEFINES == 1)
    return reinterpret_cast<VkSemaphore>(handle);
#else
    return static_cast<VkSemaphore>(handle);
#endif
}

// A timeline with a made-up handle: the record compares handles, it never calls Vulkan.
class FakeTimeline : public SurfaceTimeline {
   public:
    explicit FakeTimeline(uintptr_t handle) : m_semaphore(ToSemaphore(handle)) {}
    VkSemaphore Semaphore() const override { return m_semaphore; }

   private:
    VkSemaphore m_semaphore;
};

VkSharedBaseObj<SurfaceTimeline> Timeline(uintptr_t handle) { return std::make_shared<FakeTimeline>(handle); }

// The value the waits hold for the timeline; 0 when they hold none.
uint64_t ValueFor(const std::vector<SurfaceWait>& waits, const VkSharedBaseObj<SurfaceTimeline>& timeline) {
    uint64_t value = 0;
    int entries = 0;
    for (const SurfaceWait& wait : waits) {
        if (wait.timeline->Semaphore() == timeline->Semaphore()) {
            value = wait.value;
            entries++;
        }
    }
    Check(entries <= 1, "one entry per timeline");
    return value;
}

const VkSharedBaseObj<SurfaceTimeline> g_decode = Timeline(0x100);
const VkSharedBaseObj<SurfaceTimeline> g_encodeH264 = Timeline(0x200);
const VkSharedBaseObj<SurfaceTimeline> g_encodeHevc = Timeline(0x300);
const VkSharedBaseObj<SurfaceTimeline> g_copy = Timeline(0x400);

// A surface the decode context wrote at the value, in the DPB layout.
void Decoded(SurfaceAccessRecord& record, uint64_t value) {
    record.SetLayout(VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
    record.SetWriter(SurfaceWriter{g_decode, value, nullptr});
}

void TestEmpty() {
    SurfaceAccessRecord record;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    Check(record.Waits(SurfaceAccessKind::Write, &layout).empty(), "a surface no one accessed has nothing to wait for");
    Check(layout == VK_IMAGE_LAYOUT_UNDEFINED, "a new surface is in the undefined layout");
}

// The transcode case: an encode reads the decoded picture in its layout, and the next decode
// references it. The decode waits for the picture's decode only, not for the encode.
void TestReadDoesNotWaitForRead() {
    SurfaceAccessRecord record;
    Decoded(record, 5);
    Check(record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeH264, 7),
          "an encode reads the picture in its layout");
    const std::vector<SurfaceWait> referenceWaits = record.Waits(SurfaceAccessKind::Read, nullptr);
    Check(referenceWaits.size() == 1, "a read waits for one access");
    Check(ValueFor(referenceWaits, g_decode) == 5, "a read waits for the last write");
    Check(ValueFor(referenceWaits, g_encodeH264) == 0, "a read does not wait for another read");
}

// The overwrite: a decode into the surface, or an upload, waits for the last write and for every
// encode still reading it.
void TestWriteWaitsForEveryRead() {
    SurfaceAccessRecord record;
    Decoded(record, 5);
    record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeH264, 7);
    record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeHevc, 3);
    record.AddRead(g_decode, 9);
    const std::vector<SurfaceWait> waits = record.Waits(SurfaceAccessKind::Write, nullptr);
    Check(waits.size() == 3, "a write waits for every timeline that accessed the surface");
    Check(ValueFor(waits, g_decode) == 9, "a write waits for the highest value of a timeline, write or read");
    Check(ValueFor(waits, g_encodeH264) == 7, "a write waits for the first encode's read");
    Check(ValueFor(waits, g_encodeHevc) == 3, "a write waits for the second encode's read");
}

// Reads on one timeline keep one entry at the highest value.
void TestReadsMerge() {
    SurfaceAccessRecord record;
    Decoded(record, 5);
    record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeH264, 7);
    record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeH264, 11);
    record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeH264, 8);
    const std::vector<SurfaceWait> waits = record.Waits(SurfaceAccessKind::Write, nullptr);
    Check(waits.size() == 2, "the reads of one timeline are one entry");
    Check(ValueFor(waits, g_encodeH264) == 11, "the entry keeps the highest value");
}

// A write replaces the last write and clears the reads it waited for; a decode's status stays
// across another user's write.
void TestWriteClearsReads() {
    SurfaceAccessRecord record;
    const std::shared_ptr<DecodeJobStatus> status = std::make_shared<DecodeJobStatus>(DecodeJobStatus::QueryReader(), nullptr);
    record.SetLayout(VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
    record.SetWriter(SurfaceWriter{g_decode, 5, status});
    record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeH264, 7);
    Check(record.SetAccess(SurfaceAccessKind::Write, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, g_copy, 2), "a copy writes the surface");
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    SurfaceWriter writer;
    const std::vector<SurfaceWait> waits = record.Waits(SurfaceAccessKind::Write, &layout, &writer);
    Check(waits.size() == 1, "a write clears the reads before it");
    Check(ValueFor(waits, g_copy) == 2, "the copy is the last write");
    Check(layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, "a write records its layout");
    Check(writer.status == status, "another user's write keeps the decode status");

    record.SetWriter(SurfaceWriter{g_decode, 12, nullptr});
    Check(record.Waits(SurfaceAccessKind::Write, nullptr).size() == 1, "a decode's write clears the reads");
    Check(record.Writer().status == nullptr, "a decode's write replaces the decode status");
}

// A read leaves the layout as it is: one that names another layout is a write, and is refused.
void TestReadKeepsLayout() {
    SurfaceAccessRecord record;
    Decoded(record, 5);
    Check(!record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR, g_encodeH264, 7),
          "a read in another layout is refused");
    Check(record.Waits(SurfaceAccessKind::Write, nullptr).size() == 1, "a refused read is not recorded");
    Check(record.Layout() == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, "a refused read keeps the layout");
}

// A decode whose submit failed waited for nothing: its status is recorded, the reads stay.
void TestFailedSubmitKeepsReads() {
    SurfaceAccessRecord record;
    Decoded(record, 5);
    record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, g_encodeH264, 7);
    const std::shared_ptr<DecodeJobStatus> failed = DecodeJobStatus::Failed(VK_ERROR_DEVICE_LOST);
    record.SetStatus(failed);
    Check(ValueFor(record.Waits(SurfaceAccessKind::Write, nullptr), g_encodeH264) == 7, "a failed decode keeps the reads");
    Check(record.Writer().status == failed, "a failed decode records its status");
}

// Entries without a timeline, a semaphore or a value are no waits.
void TestNullEntries() {
    SurfaceAccessRecord record;
    Decoded(record, 5);
    record.AddRead(nullptr, 7);
    record.AddRead(Timeline(0), 7);
    record.AddRead(g_encodeH264, 0);
    Check(record.Waits(SurfaceAccessKind::Write, nullptr).size() == 1, "empty reads are not recorded");
}

// Readers on several threads, and a writer: every read recorded before the write is waited for, and
// none is lost.
void TestConcurrentReaders() {
    SurfaceAccessRecord record;
    Decoded(record, 1);
    const int threads = 4;
    const uint64_t readsPerThread = 1000;
    std::vector<VkSharedBaseObj<SurfaceTimeline>> timelines;
    for (int t = 0; t < threads; t++) {
        timelines.push_back(Timeline(0x1000 + t));
    }
    std::vector<std::thread> readers;
    for (int t = 0; t < threads; t++) {
        readers.emplace_back([&, t]() {
            for (uint64_t v = 1; v <= readsPerThread; v++) {
                record.SetAccess(SurfaceAccessKind::Read, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, timelines[t], v);
            }
        });
    }
    for (std::thread& reader : readers) {
        reader.join();
    }
    const std::vector<SurfaceWait> waits = record.Waits(SurfaceAccessKind::Write, nullptr);
    Check(waits.size() == static_cast<size_t>(threads) + 1, "every reader thread has an entry");
    for (int t = 0; t < threads; t++) {
        Check(ValueFor(waits, timelines[t]) == readsPerThread, "a reader thread's entry holds its last read");
    }
}

}  // namespace

int main() {
    TestEmpty();
    TestReadDoesNotWaitForRead();
    TestWriteWaitsForEveryRead();
    TestReadsMerge();
    TestWriteClearsReads();
    TestReadKeepsLayout();
    TestFailedSubmitKeepsReads();
    TestNullEntries();
    TestConcurrentReaders();
    if (g_failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("surface access: all checks passed\n");
    return 0;
}
