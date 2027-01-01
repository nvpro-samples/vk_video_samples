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
 * VkVaObjects.h: the VA objects of one display (configs, contexts, surfaces, buffers, images) and
 * the tables that issue their ids.
 *
 * The objects hold what VA tells the driver. A backend (the Vulkan driver, or the device-free capture
 * driver) keeps its own state for an object in the object's backend member.
 */

#ifndef VK_VA_OBJECTS_H_
#define VK_VA_OBJECTS_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include "va_vulkan.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

struct VkVaProfileCaps;

// The snapshot the core takes of an AV1 segment map buffer (VAEncSegMapBufferAV1, whose map is a pointer):
// segmentMapDataSize in the first four bytes, zeros up to kSegmentMapSnapshotHeaderBytes, then the map. The
// header has the size of the 64-bit structure on every architecture, so a capture reads the same in 32- and
// 64-bit builds.
constexpr size_t kSegmentMapSnapshotHeaderBytes = 16;

// What a backend keeps for one VA object. The object owns it and destroys it with itself.
class VkVaBackendState {
   public:
    virtual ~VkVaBackendState() = default;

    // What the members of the state need while they exist, set by the backend: it goes after them. A call on another
    // thread can keep an object, and its state with it, past vaTerminate.
    std::shared_ptr<const void> needs;
};

// The kind of object an id names: the id's top four bits.
enum class VkVaObjectKind : uint32_t { Config = 1, Context = 2, Surface = 3, Buffer = 4, Image = 5 };

// One table per kind of object. An id is kind (4 bits) | generation (8 bits) | slot + 1 (20 bits):
// a destroyed id, or the id of another kind of object, is refused instead of naming a live object.
// No id is 0 or VA_INVALID_ID: FFmpeg keeps a surface id in a frame's data pointer, where 0 means
// no frame. The table is thread-safe; a lookup returns a reference that keeps the object alive.
template <typename T>
class VkVaObjectTable {
   public:
    static constexpr uint32_t kSlotBits = 20;
    static constexpr uint32_t kMaxSlots = (1u << kSlotBits) - 1;

    explicit VkVaObjectTable(VkVaObjectKind kind) : m_kind(kind) {}

    // The new object's id, or VA_INVALID_ID when the table is full.
    uint32_t Insert(std::shared_ptr<T> object) {
        std::lock_guard<std::mutex> lock(m_mutex);
        uint32_t slot;
        if (!m_free.empty()) {
            slot = m_free.back();
            m_free.pop_back();
        } else {
            if (m_slots.size() >= kMaxSlots) {
                return VA_INVALID_ID;
            }
            slot = static_cast<uint32_t>(m_slots.size());
            m_slots.emplace_back();
        }
        m_slots[slot].object = std::move(object);
        return MakeId(slot, m_slots[slot].generation);
    }

    std::shared_ptr<T> Find(uint32_t id) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Slot* slot = Lookup(id);
        return slot ? slot->object : nullptr;
    }

    // Removes the object and returns it; the caller's reference may outlive the id.
    std::shared_ptr<T> Remove(uint32_t id) {
        std::lock_guard<std::mutex> lock(m_mutex);
        Slot* slot = const_cast<Slot*>(Lookup(id));
        if (!slot) {
            return nullptr;
        }
        std::shared_ptr<T> object = std::move(slot->object);
        slot->generation++;
        m_free.push_back(SlotIndex(id));
        return object;
    }

    // The ids and objects alive now, in slot order.
    std::vector<std::pair<uint32_t, std::shared_ptr<T>>> Snapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<std::pair<uint32_t, std::shared_ptr<T>>> objects;
        for (uint32_t slot = 0; slot < m_slots.size(); slot++) {
            if (m_slots[slot].object) {
                objects.emplace_back(MakeId(slot, m_slots[slot].generation), m_slots[slot].object);
            }
        }
        return objects;
    }

   private:
    struct Slot {
        std::shared_ptr<T> object;
        uint8_t generation = 0;
    };

    uint32_t MakeId(uint32_t slot, uint8_t generation) const {
        return (static_cast<uint32_t>(m_kind) << 28) | (static_cast<uint32_t>(generation) << kSlotBits) | (slot + 1);
    }

    static uint32_t SlotIndex(uint32_t id) { return (id & kMaxSlots) - 1; }

    const Slot* Lookup(uint32_t id) const {
        if ((id >> 28) != static_cast<uint32_t>(m_kind) || (id & kMaxSlots) == 0) {
            return nullptr;
        }
        const uint32_t slot = SlotIndex(id);
        if (slot >= m_slots.size() || !m_slots[slot].object || m_slots[slot].generation != static_cast<uint8_t>(id >> kSlotBits)) {
            return nullptr;
        }
        return &m_slots[slot];
    }

    const VkVaObjectKind m_kind;
    mutable std::mutex m_mutex;
    std::vector<Slot> m_slots;
    std::vector<uint32_t> m_free;
};

// vaCreateConfig: a supported (profile, entry point) with the attributes the application chose.
struct VkVaConfig {
    VAProfile profile = VAProfileNone;
    VAEntrypoint entrypoint = VAEntrypointVLD;
    uint32_t rtFormat = 0;  // one VA_RT_FORMAT_* bit
    // Every attribute the driver reports, as (type, chosen value) pairs; the types as in VkVaProfileCaps.
    std::vector<std::pair<uint32_t, uint32_t>> attributes;
    const VkVaProfileCaps* caps = nullptr;  // the capability entry; owned by the backend
    // How a decode into a shared surface completes: one VKVA_SHARED_SURFACE_SYNC_* bit (va_vulkan.h).
    uint32_t sharedSurfaceSync = VKVA_SHARED_SURFACE_SYNC_END_PICTURE;
};

// vaCreateSurfaces: the picture the application decodes into, encodes from or exports.
struct VkVaSurface {
    uint32_t rtFormat = 0;  // VA_RT_FORMAT_*
    uint32_t fourcc = 0;    // VA_FOURCC_* of the memory layout
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t usageHint = 0;  // VA_SURFACE_ATTRIB_USAGE_HINT_*
    std::unique_ptr<VkVaBackendState> backend;
};

// vaCreateBuffer: parameters or data the application hands to a context.
struct VkVaBuffer {
    VABufferType type = VAPictureParameterBufferType;
    uint32_t elementSize = 0;
    uint32_t numElements = 0;  // vaBufferSetNumElements may lower it
    VAContextID context = VA_INVALID_ID;
    std::vector<uint8_t> data;  // elementSize * the element count given at creation
    bool mapped = false;
    std::unique_ptr<VkVaBackendState> backend;
    // A derived image's buffer (vaDeriveImage): its bytes are the backend's host copy of the surface,
    // which vaMapBuffer and vaUnmapBuffer keep in step with the surface (VkVaBackend::MapDerived,
    // UnmapDerived), and data stays empty. derivedSurface names the surface by object, not by id, which
    // a later surface may reuse: once it is gone, map and unmap reach no surface. derivedHolder keeps
    // the copy after the surface is gone.
    VASurfaceID derivedFrom = VA_INVALID_SURFACE;
    std::weak_ptr<VkVaSurface> derivedSurface;
    uint8_t* derivedBytes = nullptr;
    std::shared_ptr<void> derivedHolder;

    size_t Size() const { return static_cast<size_t>(elementSize) * numElements; }
};

// The picture between vaBeginPicture and vaEndPicture: its target and its buffers in call order.
// The record holds the buffers, so an application that destroys one before vaEndPicture does not
// free memory the driver still reads.
struct VkVaPicture {
    VASurfaceID target = VA_INVALID_SURFACE;
    std::vector<VABufferID> bufferIds;
    std::vector<std::shared_ptr<VkVaBuffer>> buffers;
};

// vaCreateContext: a decode, encode or processing stream of one configuration.
struct VkVaContext {
    std::shared_ptr<VkVaConfig> config;
    int width = 0;
    int height = 0;
    int flags = 0;                           // VA_PROGRESSIVE
    std::vector<VASurfaceID> renderTargets;  // as given; Chromium gives none

    std::mutex mutex;  // one picture at a time
    bool pictureOpen = false;
    VkVaPicture picture;
    uint64_t pictureCount = 0;  // pictures ended in this context

    std::unique_ptr<VkVaBackendState> backend;
};

// vaCreateImage or vaDeriveImage: a host-visible picture in a buffer of type VAImageBufferType.
struct VkVaImage {
    VAImage image = {};
    std::shared_ptr<VkVaBuffer> buffer;
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_OBJECTS_H_
