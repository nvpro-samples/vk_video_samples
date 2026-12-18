/*
* Copyright 2024 NVIDIA Corporation.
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

#ifndef _VULKANVIDEODISPLAYQUEUE_H_
#define _VULKANVIDEODISPLAYQUEUE_H_

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include "VkCodecUtils/VkVideoQueue.h"

class VulkanDeviceContext;

// The queue between a producer of frames, such as the encoder showing its input, and the window
// that presents them. Neither side can block the other for long, and either can go away:
//
//   OPEN      the producer adds frames; the consumer takes them in order.
//   DRAINING  StopQueue(): the producer is done. The consumer takes what is left, then gets the
//             end of the stream. Later frames are dropped.
//   CLOSED    CloseQueue(): the consumer is gone (the window closed). Pending frames are dropped,
//             and so is every later frame; the consumer gets the end of the stream.
//
// Every state change wakes every waiter. A producer waits at most the enqueue limit for room;
// then the oldest pending frame is dropped, so the window shows the newest frames. A consumer
// waits at most the frame limit for a frame; then it gets the last frame again, so the window
// keeps presenting and handling its events while the producer is slow.
template<class FrameDataType>
class VulkanVideoDisplayQueue : public VkVideoQueue<FrameDataType> {
public:
    enum class State { OPEN, DRAINING, CLOSED };

    virtual int32_t GetWidth()    const { return m_defaultWidth; }
    virtual int32_t GetHeight()   const { return m_defaultHeight; }
    virtual int32_t GetBitDepth() const { return m_defaultBitDepth; }
    virtual VkFormat GetFrameImageFormat()  const;
    virtual VkVideoProfileInfoKHR GetVkProfile() const
    {
        VkVideoProfileInfoKHR videoProfile{};
        return videoProfile;
    }

    virtual uint32_t GetProfileIdc() const { return 0; }
    virtual VkExtent3D GetVideoExtent() const;

    // Returns 1 with a frame (a new one, or the last one again when none arrived in time), 0 when no
    // frame has arrived yet, or -1 with endOfStream set once the queue is drained or closed.
    virtual int32_t GetNextFrame(FrameDataType* pFrame, bool* endOfStream);
    virtual int32_t ReleaseFrame(FrameDataType* pDisplayedFrame);

    static VkSharedBaseObj<VulkanVideoDisplayQueue>& invalidVulkanVideoDisplayQueue;

    static VkResult Create(const VulkanDeviceContext* vkDevCtx,
                           int32_t defaultWidth, int32_t defaultHeight,
                           int32_t defaultBitDepth, VkFormat defaultImageFormat,
                           VkSharedBaseObj<VulkanVideoDisplayQueue>& VulkanVideoDisplayQueue = invalidVulkanVideoDisplayQueue);

    void Deinit();

    // The producer is done: the consumer drains the queue, then gets the end of the stream.
    // Returns false when the queue was already closed.
    bool StopQueue() {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state == State::OPEN) {
            m_state = State::DRAINING;
        }
        m_condition.notify_all();
        return m_state != State::CLOSED;
    }

    // The consumer is gone: pending and later frames are dropped and every waiter wakes.
    void CloseQueue() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = State::CLOSED;
        m_droppedFrames += m_queue.size();
        m_queue.clear();
        m_condition.notify_all();
    }

    bool QueueIsEnabled() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_state == State::OPEN;
    }

    State GetState() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_state;
    }

    // Frames the producer added that no consumer took.
    uint64_t GetDroppedFrames() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_droppedFrames;
    }

    // How long a producer waits for room, and a consumer for a frame.
    void SetWaitLimits(std::chrono::milliseconds enqueueLimit, std::chrono::milliseconds frameLimit) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_enqueueLimit = enqueueLimit;
        m_frameLimit = frameLimit;
    }

    // Adds a frame. Returns the number of pending frames, or -1 when the frame was dropped because
    // the queue is draining or closed.
    virtual int32_t EnqueueFrame(FrameDataType* pFrame);

private:
    VulkanVideoDisplayQueue(const VulkanDeviceContext* vkDevCtx,
                            int32_t defaultWidth = 1920, int32_t defaultHeight = 1080,
                            int32_t defaultBitDepth = 8,
                            VkFormat defaultImageFormat = VK_FORMAT_UNDEFINED,
                            uint32_t maxPendingQueueNodes = 4)
        : m_vkDevCtx(vkDevCtx)
        , m_defaultWidth(defaultWidth)
        , m_defaultHeight(defaultHeight)
        , m_defaultBitDepth(defaultBitDepth)
        , m_defaultImageFormat((defaultImageFormat != VK_FORMAT_UNDEFINED) ? defaultImageFormat : GetFrameImageFormat())
        , m_maxPendingFrames((maxPendingQueueNodes > 0) ? maxPendingQueueNodes : 1)
        , m_enqueueLimit(100)
        , m_frameLimit(50)
        , m_state(State::OPEN)
        , m_droppedFrames(0)
        , m_lastFrame()
        , m_hasLastFrame(false)
    {
    }

public:
    virtual ~VulkanVideoDisplayQueue() { Deinit(); }

private:
    const VulkanDeviceContext* m_vkDevCtx;
    int32_t                    m_defaultWidth;
    int32_t                    m_defaultHeight;
    int32_t                    m_defaultBitDepth;
    VkFormat                   m_defaultImageFormat;
    const size_t               m_maxPendingFrames;
    std::mutex                 m_mutex;
    std::condition_variable    m_condition;
    std::chrono::milliseconds  m_enqueueLimit;
    std::chrono::milliseconds  m_frameLimit;
    State                      m_state;
    uint64_t                   m_droppedFrames;
    std::deque<FrameDataType>  m_queue;
    FrameDataType              m_lastFrame;
    bool                       m_hasLastFrame;
};

template<class FrameDataType>
VkResult VulkanVideoDisplayQueue<FrameDataType>::Create(const VulkanDeviceContext* vkDevCtx,
                                                        int32_t defaultWidth, int32_t defaultHeight,
                                                        int32_t defaultBitDepth, VkFormat defaultImageFormat,
                                                        VkSharedBaseObj<VulkanVideoDisplayQueue>& vulkanVideoDisplayQueue)
{
    VkSharedBaseObj<VulkanVideoDisplayQueue> videoQueue(new VulkanVideoDisplayQueue(vkDevCtx,
                                                                                    defaultWidth,
                                                                                    defaultHeight,
                                                                                    defaultBitDepth,
                                                                                    defaultImageFormat));

    if (videoQueue) {
        vulkanVideoDisplayQueue = videoQueue;
        return VK_SUCCESS;
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

template<class FrameDataType>
VkFormat VulkanVideoDisplayQueue<FrameDataType>::GetFrameImageFormat()  const
{
    VkFormat frameImageFormat = VK_FORMAT_UNDEFINED;
    if (GetBitDepth() == 8) {
        frameImageFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    } else if (GetBitDepth() == 10) {
        frameImageFormat = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    } else if (GetBitDepth() == 12) {
        frameImageFormat = VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16;
    } else {
        assert(0);
    }

    return frameImageFormat;
}

template<class FrameDataType>
VkExtent3D VulkanVideoDisplayQueue<FrameDataType>::GetVideoExtent() const
{
    VkExtent3D extent ({ (uint32_t)m_defaultWidth,
                         (uint32_t)m_defaultHeight,
                         (uint32_t)1
                       });
    return extent;
}

template<class FrameDataType>
void VulkanVideoDisplayQueue<FrameDataType>::Deinit()
{
    CloseQueue();
}

template<class FrameDataType>
int32_t VulkanVideoDisplayQueue<FrameDataType>::EnqueueFrame(FrameDataType* pFrame)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_state != State::OPEN) {
        m_droppedFrames++;
        return -1;
    }

    m_condition.wait_for(lock, m_enqueueLimit,
                         [this] { return (m_state != State::OPEN) || (m_queue.size() < m_maxPendingFrames); });
    if (m_state != State::OPEN) {
        m_droppedFrames++;
        return -1;
    }
    if (m_queue.size() >= m_maxPendingFrames) {
        // The consumer is too slow or stopped taking frames: keep the newest.
        m_queue.pop_front();
        m_droppedFrames++;
    }

    m_queue.push_back(*pFrame);
    m_condition.notify_all();
    return (int32_t)m_queue.size();
}

template<class FrameDataType>
int32_t VulkanVideoDisplayQueue<FrameDataType>::GetNextFrame(FrameDataType* pFrame, bool* endOfStream)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    *endOfStream = false;

    m_condition.wait_for(lock, m_frameLimit, [this] { return !m_queue.empty() || (m_state != State::OPEN); });

    if (!m_queue.empty()) {
        *pFrame = m_queue.front();
        m_queue.pop_front();
        m_lastFrame = *pFrame;
        m_hasLastFrame = true;
        m_condition.notify_all();
        return 1;
    }

    if (m_state != State::OPEN) {
        *endOfStream = true;
        return -1;
    }

    if (m_hasLastFrame) {
        *pFrame = m_lastFrame;
        return 1;
    }
    return 0;
}

template<class FrameDataType>
int32_t VulkanVideoDisplayQueue<FrameDataType>::ReleaseFrame(FrameDataType* pDisplayedFrame)
{
    return 1;
}

#endif /* _VULKANVIDEODISPLAYQUEUE_H_ */
