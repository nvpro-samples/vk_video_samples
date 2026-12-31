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
 * VkVaLruCache.h: what the backend keeps of destroyed linear-import surfaces, device-free.
 *
 * A client such as Chromium's VA encoder imports its input frame's linear dma-buf as a new VA surface every
 * frame and destroys the surface after the encode, while its producer cycles through a set of buffers. Such
 * a surface costs two things, which the backend keeps apart:
 *
 * - The import: a Vulkan buffer over the client's dma-buf and its imported memory. It names one buffer, so
 *   the import cache keys it on the dma-buf's identity, its inode (st_dev, st_ino), never on descriptor
 *   fields alone: the producer's buffers have identical descriptors, and a key without the identity would
 *   hand every frame the first buffer's import. A file descriptor number is no identity either: the client
 *   sends a new one for each frame. The inode is unique while the dma-buf exists, and an entry keeps its
 *   dma-buf alive. A native VA driver gets the same from libdrm, whose table of GEM handles returns the
 *   existing buffer object for a dma-buf it already imported.
 * - The surface's own optimal image, which the backend copies the buffer into because NVIDIA's linear images
 *   take no video usage. It does not depend on the buffer: the image pool keys it on its shape (format,
 *   extent, usage, sharing), and any new linear import takes a free image of its shape, whichever buffer it
 *   imports.
 *
 * Both are an LRU of at most their capacity entries (VkVaLruCache). The cache frees nothing itself: what it
 * does not keep it returns, for the caller to free outside its lock.
 */

#ifndef VK_VA_LRU_CACHE_H_
#define VK_VA_LRU_CACHE_H_

#if VA_API_SUPPORT

#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <utility>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

// An imported linear dma-buf (VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME): which buffer, and the layout the
// client describes it in. Two imports with equal keys import the same buffer and read it the same way.
struct VkVaLinearImportKey {
    uint64_t device = 0;  // the dma-buf's st_dev and st_ino
    uint64_t inode = 0;
    uint64_t dataSize = 0;  // VASurfaceAttribExternalBuffers::data_size
    uint32_t offsets[2] = {};
    uint32_t pitches[2] = {};
    uint32_t fourcc = 0;
    uint32_t width = 0;  // the VA surface's size
    uint32_t height = 0;

    bool operator==(const VkVaLinearImportKey&) const = default;
};

// The shape of a surface's own image: two images with equal keys are interchangeable.
struct VkVaSurfaceImageKey {
    uint32_t format = 0;  // VkFormat
    uint32_t extentWidth = 0;
    uint32_t extentHeight = 0;
    uint32_t usage = 0;              // VkImageUsageFlags
    uint32_t exportHandleTypes = 0;  // private and DRM_FORMAT_MOD_LINEAR both have modifier zero
    uint64_t drmFormatModifier = 0;
    uint32_t familyCount = 0;
    uint32_t families[2] = {};  // the queue families the image is shared by

    bool operator==(const VkVaSurfaceImageKey&) const = default;
};

// An LRU of entries under keys, on any thread. Entry is movable; a moved-from Entry holds nothing.
template <typename Key, typename Entry>
class VkVaLruCache {
   public:
    explicit VkVaLruCache(size_t capacity) : m_capacity(capacity) {}

    size_t Capacity() const { return m_capacity; }

    // A hit: the most recently parked entry under key, taken out of the cache. A miss leaves *entry as it is.
    bool Take(const Key& key, Entry* entry) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
            if (it->first == key) {
                *entry = std::move(it->second);
                m_entries.erase(it);
                m_hits++;
                return true;
            }
        }
        m_misses++;
        return false;
    }

    // Parks entry under key as the most recent. Returns what the cache does not keep: the least recently
    // parked entries beyond its capacity, or entry itself while the cache is closed. A key may be parked
    // more than once: each entry is an import or an image of its own.
    std::vector<Entry> Park(const Key& key, Entry entry) {
        std::vector<Entry> released;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_open || (m_capacity == 0)) {
            released.push_back(std::move(entry));
            return released;
        }
        m_entries.emplace_front(key, std::move(entry));
        while (m_entries.size() > m_capacity) {
            released.push_back(std::move(m_entries.back().second));
            m_entries.pop_back();
            m_evictions++;
        }
        return released;
    }

    // Opens or closes the cache. A closed cache keeps nothing: closing it returns every entry, and Park
    // returns what it is given. A cache is open when it is made.
    std::vector<Entry> SetOpen(bool open) {
        std::vector<Entry> released;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_open = open;
        if (!open) {
            for (auto& parked : m_entries) {
                released.push_back(std::move(parked.second));
            }
            m_entries.clear();
        }
        return released;
    }

    // Takes every entry out, open or not.
    std::vector<Entry> Clear() {
        std::vector<Entry> released;
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& parked : m_entries) {
            released.push_back(std::move(parked.second));
        }
        m_entries.clear();
        return released;
    }

    size_t Size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_entries.size();
    }
    struct Counts {
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t evictions = 0;
    };
    Counts Statistics() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return {m_hits, m_misses, m_evictions};
    }

   private:
    const size_t m_capacity;
    mutable std::mutex m_mutex;
    bool m_open = true;
    // Most recently parked first.
    std::list<std::pair<Key, Entry>> m_entries;
    uint64_t m_hits = 0;
    uint64_t m_misses = 0;
    uint64_t m_evictions = 0;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_LRU_CACHE_H_
