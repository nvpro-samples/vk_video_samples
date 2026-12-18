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

// VulkanVideoDisplayQueue under stress: a producer (the encoder showing its input), a consumer (the window)
// and a closer (the window going away from another thread) run at random speeds, and the window closes at
// random points: before the first frame, mid-stream, while the producer waits for room, after the end.
//
// Every run must end: a watchdog fails the test when one does not end in time. In every run:
//   - the consumer sees new frames in the order they were added, each at most once, and repeats only the last;
//   - nothing comes out after the end of the stream;
//   - a frame added after the queue closed is refused;
//   - every frame added is either taken by the consumer or counted as dropped;
//   - the consumer reaches the end of the stream when the producer stops and the window stays open.
//
// Usage: vk_display_queue_test [runs] [seed]. Exit codes: 0 pass, 1 fail.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>

#include "VkCodecUtils/VulkanVideoDisplayQueue.h"

namespace {

struct TestFrame {
    uint64_t id = 0;
};

using Queue = VulkanVideoDisplayQueue<TestFrame>;

std::atomic<int> g_failures(0);

void Fail(uint32_t run, const char* what, uint64_t a, uint64_t b) {
    std::fprintf(stderr, "run %u: %s (%llu, %llu)\n", run, what, (unsigned long long)a, (unsigned long long)b);
    g_failures++;
}

// How a run ends.
enum class Ending {
    PRODUCER_STOPS,      // the encode ends; the window drains the queue and sees the end
    WINDOW_CLOSES,       // the consumer stops taking frames and the window closes at a random point
    CLOSER_THREAD,       // another thread closes the queue at a random time
    CLOSE_BEFORE_START,  // the window is gone before the first frame
    CONSUMER_STALLS,     // the consumer stops taking frames but nothing closes until the producer is done
};

bool RunOnce(uint32_t run, uint64_t seed) {
    std::mt19937_64 rng(seed);
    auto pick = [&rng](uint32_t lo, uint32_t hi) { return (uint32_t)(lo + rng() % (hi - lo + 1)); };

    VkSharedBaseObj<Queue> queue;
    if ((Queue::Create(nullptr, 64, 64, 8, VK_FORMAT_UNDEFINED, queue) != VK_SUCCESS) || !queue) {
        Fail(run, "Create failed", 0, 0);
        return false;
    }
    queue->SetWaitLimits(std::chrono::milliseconds(pick(0, 3)), std::chrono::milliseconds(pick(0, 3)));

    const Ending ending = (Ending)pick(0, 4);
    const uint64_t frameCount = pick(1, 120);
    const uint64_t closeAfter = pick(0, (uint32_t)frameCount + 5);
    const uint32_t producerPause = pick(0, 200);  // microseconds
    const uint32_t consumerPause = pick(0, 200);
    const uint32_t closerDelay = pick(0, 3000);
    const uint64_t producerSeed = rng(), consumerSeed = rng();

    if (ending == Ending::CLOSE_BEFORE_START) {
        queue->CloseQueue();
    }

    std::atomic<uint64_t> accepted(0), refused(0), takenNew(0);
    std::atomic<bool> producerDone(false), sawEnd(false);

    std::thread producer([&]() {
        std::mt19937_64 prng(producerSeed);
        for (uint64_t id = 1; id <= frameCount; id++) {
            const bool closedBefore = (queue->GetState() == Queue::State::CLOSED);
            TestFrame frame;
            frame.id = id;
            const int32_t result = queue->EnqueueFrame(&frame);
            if (result > 0) {
                accepted++;
            } else {
                refused++;
            }
            if (closedBefore && (result > 0)) {
                Fail(run, "frame accepted after the queue closed", id, (uint64_t)result);
            }
            if (producerPause > 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(prng() % (producerPause + 1)));
            }
        }
        producerDone = true;
        queue->StopQueue();
    });

    std::thread consumer([&]() {
        std::mt19937_64 crng(consumerSeed);
        uint64_t lastId = 0;
        uint64_t taken = 0;
        for (;;) {
            if ((ending == Ending::WINDOW_CLOSES) && (taken >= closeAfter)) {
                queue->CloseQueue();
                return;
            }
            if ((ending == Ending::CONSUMER_STALLS) && (taken >= closeAfter)) {
                // The window stops presenting until the encode is done, then closes.
                while (!producerDone) {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
                queue->CloseQueue();
                return;
            }
            TestFrame frame;
            bool endOfStream = false;
            const int32_t result = queue->GetNextFrame(&frame, &endOfStream);
            if (endOfStream) {
                if (result >= 0) {
                    Fail(run, "end of stream with a frame", (uint64_t)result, frame.id);
                }
                sawEnd = true;
                // Nothing may come out after the end.
                TestFrame after;
                bool endAgain = false;
                if ((queue->GetNextFrame(&after, &endAgain) >= 0) || !endAgain) {
                    Fail(run, "a frame after the end of the stream", after.id, 0);
                }
                return;
            }
            if (result == 1) {
                if (frame.id < lastId) {
                    Fail(run, "frames out of order", lastId, frame.id);
                } else if (frame.id > lastId) {
                    lastId = frame.id;
                    taken++;
                    takenNew++;
                }
            } else if (result != 0) {
                Fail(run, "unexpected GetNextFrame result", (uint64_t)result, 0);
            }
            if (consumerPause > 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(crng() % (consumerPause + 1)));
            }
        }
    });

    std::thread closer;
    if (ending == Ending::CLOSER_THREAD) {
        closer = std::thread([&]() {
            std::this_thread::sleep_for(std::chrono::microseconds(closerDelay));
            queue->CloseQueue();
            queue->StopQueue();  // a second, late stop changes nothing
        });
    }

    producer.join();
    consumer.join();
    if (closer.joinable()) {
        closer.join();
    }

    // Whatever is still pending is dropped now, so every frame is accounted for.
    queue->CloseQueue();
    if (accepted + refused != frameCount) {
        Fail(run, "producer calls lost", accepted + refused, frameCount);
    }
    if (takenNew + queue->GetDroppedFrames() != frameCount) {
        Fail(run, "frames neither taken nor dropped", takenNew + queue->GetDroppedFrames(), frameCount);
    }
    if ((ending == Ending::PRODUCER_STOPS) && !sawEnd) {
        Fail(run, "the window never saw the end of the stream", takenNew, frameCount);
    }
    if ((ending == Ending::PRODUCER_STOPS) && (takenNew + queue->GetDroppedFrames() != frameCount)) {
        Fail(run, "frames missing with the window open", takenNew, frameCount);
    }
    return g_failures == 0;
}

}  // namespace

int main(int argc, char** argv) {
    const uint32_t runs = (argc > 1) ? (uint32_t)std::strtoul(argv[1], nullptr, 0) : 3000;
    const uint64_t seed = (argc > 2) ? std::strtoull(argv[2], nullptr, 0) : 20261211;

    // A run that does not end is a hang: the watchdog fails the test instead of letting it wait forever.
    std::mutex watchLock;
    std::condition_variable watchWake;
    std::atomic<uint32_t> current(0);
    bool finished = false;
    std::thread watchdog([&]() {
        std::unique_lock<std::mutex> lock(watchLock);
        uint32_t seen = (uint32_t)-1;
        while (!finished) {
            if (watchWake.wait_for(lock, std::chrono::seconds(20), [&]() { return finished; })) {
                break;
            }
            const uint32_t now = current.load();
            if (now == seen) {
                std::fprintf(stderr, "run %u has not ended after 20 seconds: a waiter was not woken\n", now);
                std::fflush(stderr);
                std::_Exit(1);
            }
            seen = now;
        }
    });

    for (uint32_t run = 0; run < runs; run++) {
        current = run;
        if (!RunOnce(run, seed + run)) {
            break;
        }
    }
    {
        std::lock_guard<std::mutex> lock(watchLock);
        finished = true;
    }
    watchWake.notify_all();
    watchdog.join();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAIL: %d failures\n", g_failures.load());
        return 1;
    }
    std::printf("PASS: %u runs\n", runs);
    return 0;
}
