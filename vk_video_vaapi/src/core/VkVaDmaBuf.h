/*
 * Copyright 2027 NVIDIA Corporation.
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
 * VkVaDmaBuf.h: the dma-bufs that surfaces are shared as, device-free.
 *
 * A client describes the dma-buf it imports in one of two ways. VADRMPRIMESurfaceDescriptor (DRM_PRIME_2) names the
 * DRM format modifier, which says how the pixels lie in the buffer. VASurfaceAttribExternalBuffers (DRM_PRIME) has no
 * field for it, so its buffer counts as linear.
 *
 * A buffer that comes back to the device that exported it holds the exported image, whichever descriptor brings it.
 * Chromium brings buffers back: it exports each surface of a decoder once, keeps the buffers when the stream changes
 * its profile, and imports each as a surface of the new configuration, with DRM_PRIME for a driver it does not know.
 * VkVaExports remembers what the device exported, and VkVaDescribeImport takes such a buffer for that image.
 */

#ifndef VK_VA_DMA_BUF_H_
#define VK_VA_DMA_BUF_H_

#if VA_API_SUPPORT

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>

#include "VkVaBackend.h"

namespace vk {
namespace video {
namespace vaapi {

// The names drm_fourcc.h has for a surface's two planes.
struct VkVaDrmFormats {
    uint32_t composed = 0;   // both planes in one layer; 0 for a surface that is never shared
    uint32_t luma = 0;       // each plane in a layer of its own
    uint32_t chroma = 0;     // Cb in the low bits of a texel and Cr in the high ones: GR88 or GR1616
    uint32_t chromaEgl = 0;  // the same texel in an EGL that lists it as RG88 or RG1616 (VkVaEglFormats.h)
};

// An image in a dma-buf.
struct VkVaDmaBufImage {
    static constexpr uint32_t kMaxPlanes = 3;  // as many as a surface of the decode device has
    uint32_t fourcc = 0;                       // the VA layout of the surface
    uint32_t width = 0;                        // of the image, which can be larger than the surface
    uint32_t height = 0;
    uint64_t drmFormatModifier = 0;
    uint64_t size = 0;        // of the memory, in bytes; 0 when the client does not say
    uint32_t planeCount = 0;  // the modifier's memory planes, two or more
    uint64_t offsets[kMaxPlanes] = {};
    uint64_t pitches[kMaxPlanes] = {};
};

// Which dma-buf a descriptor is of. Every descriptor of a buffer has the buffer's inode and size. Linux 5.18 and newer give
// no two dma-bufs the same inode number. Older kernels number them with a 32-bit counter that wraps, so the size counts too.
struct VkVaDmaBufId {
    uint64_t device = 0;  // st_dev, st_ino and st_size
    uint64_t inode = 0;
    uint64_t size = 0;
    bool operator==(const VkVaDmaBufId&) const = default;
};
// Empty for a descriptor that is not open, and before Linux 5.3, where all dma-bufs share one inode without a size.
std::optional<VkVaDmaBufId> VkVaIdentifyDmaBuf(int fd);

// The images a device exported, by dma-buf. Any thread.
//
// Nothing tells the driver when a client closes its last descriptor of a buffer, and a client can get a new dma-buf for
// each frame it exports. So an export is remembered while a surface holds it. Of those that no surface holds, the
// kUnheldCapacity are remembered whose last surface went most recently: Chromium destroys the surfaces of a stream before
// it imports their buffers.
class VkVaExports {
   public:
    static constexpr size_t kUnheldCapacity = 1024;
    // What a surface keeps to hold an export: the exported surface its latest one, an imported surface the one it is over.
    using Hold = std::shared_ptr<const void>;
    struct Export {
        VkVaDmaBufImage image;
        Hold hold;
    };

    // fd is a descriptor of the dma-buf image was exported as. The caller keeps it. Null when the buffer cannot be
    // identified, and is not remembered.
    Hold Add(int fd, const VkVaDmaBufImage& image);
    // What the device exported fd's dma-buf as; empty for another buffer, a forgotten one and a descriptor that is not
    // open.
    std::optional<Export> Find(int fd);

   private:
    struct Entry {
        VkVaDmaBufId id;
        VkVaDmaBufImage image;
        std::weak_ptr<const void> hold;
    };
    // The entry of a dma-buf, moved to the held ones; null without one. The caller holds it next.
    Entry* FindEntry(const VkVaDmaBufId& id);
    static Hold HoldEntry(Entry& entry);

    std::mutex m_mutex;
    // Add() moves the entries that no surface holds any more from the first list to the end of the second.
    std::list<Entry> m_held;
    std::list<Entry> m_unheld;
};

// The client's descriptor of the dma-buf that a request wants a surface over; -1 when it names none.
int VkVaRequestedDmaBuf(const VkVaSurfaceRequest& request);

// Reads the image that a request imports from its dma-buf: of a DRM_PRIME_2 descriptor, or of either descriptor when the
// device exported the buffer. exported is what it exported, or null. False when the descriptor does not describe an image
// of the request's layout and size in one buffer, or is at odds with what the device exported.
bool VkVaDescribeImport(const VkVaSurfaceRequest& request, const VkVaDrmFormats& formats, const VkVaDmaBufImage* exported,
                        VkVaDmaBufImage* image);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_DMA_BUF_H_
