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
 * VkVaDmaBuf.cpp: the dma-bufs that surfaces are shared as (VkVaDmaBuf.h).
 */

#if VA_API_SUPPORT

#include "VkVaDmaBuf.h"

#include <sys/stat.h>
#include <va/va_drmcommon.h>

#include <algorithm>
#include <iterator>

namespace vk {
namespace video {
namespace vaapi {
namespace {

// DRM_FORMAT_MOD_INVALID of drm_fourcc.h, which libva does not ship: a modifier the client does not know.
constexpr uint64_t kUnknownModifier = 0x00ffffffffffffffull;

// Whether every object of a descriptor is the same dma-buf in the same layout. A client gives the buffer once, or once
// for each plane, as Chromium does.
bool OneBuffer(const VADRMPRIMESurfaceDescriptor& prime) {
    if ((prime.num_objects == 0) || (prime.num_objects > std::size(prime.objects)) || (prime.objects[0].fd < 0)) {
        return false;
    }
    if (prime.num_objects == 1) {
        return true;
    }
    const std::optional<VkVaDmaBufId> first = VkVaIdentifyDmaBuf(prime.objects[0].fd);
    for (uint32_t i = 1; i < prime.num_objects; i++) {
        if (!first || (VkVaIdentifyDmaBuf(prime.objects[i].fd) != first) ||
            (prime.objects[i].drm_format_modifier != prime.objects[0].drm_format_modifier)) {
            return false;
        }
    }
    return true;
}

// The image of a DRM_PRIME_2 descriptor, which there is one of for each surface of the call.
bool DescribePrime2(const VkVaSurfaceRequest& request, const VkVaDrmFormats& formats, VkVaDmaBufImage* image) {
    const auto& prime = static_cast<const VADRMPRIMESurfaceDescriptor*>(request.externalDescriptor)[request.externalIndex];
    if ((prime.fourcc != request.fourcc) || !OneBuffer(prime)) {
        return false;
    }
    // The two layer arrangements of an export, with either name of the chroma plane. A composed layer can have
    // additional memory planes required by its modifier.
    const bool composed =
        (prime.num_layers == 1) && (prime.layers[0].drm_format == formats.composed) && (prime.layers[0].num_planes >= 2);
    const bool separate = (prime.num_layers == 2) && (prime.layers[0].drm_format == formats.luma) &&
                          ((prime.layers[1].drm_format == formats.chroma) || (prime.layers[1].drm_format == formats.chromaEgl)) &&
                          (prime.layers[0].num_planes == 1) && (prime.layers[1].num_planes == 1);
    if (!composed && !separate) {
        return false;
    }
    image->fourcc = prime.fourcc;
    image->width = prime.width;
    image->height = prime.height;
    image->drmFormatModifier = prime.objects[0].drm_format_modifier;
    image->size = prime.objects[0].size;
    for (uint32_t i = 0; i < prime.num_layers; i++) {
        const auto& layer = prime.layers[i];
        if ((layer.num_planes > std::size(layer.object_index)) ||
            (layer.num_planes > VkVaDmaBufImage::kMaxPlanes - image->planeCount)) {
            return false;
        }
        for (uint32_t p = 0; p < layer.num_planes; p++) {
            if ((layer.object_index[p] >= prime.num_objects) || (layer.pitch[p] == 0) ||
                ((image->size != 0) && (layer.offset[p] >= image->size))) {
                return false;
            }
            image->offsets[image->planeCount] = layer.offset[p];
            image->pitches[image->planeCount] = layer.pitch[p];
            image->planeCount++;
        }
    }
    return true;
}

// The image of a DRM_PRIME descriptor, which there is one of for all surfaces of the call. It has no modifier.
bool DescribeExternalBuffer(const VkVaSurfaceRequest& request, VkVaDmaBufImage* image) {
    const auto& external = *static_cast<const VASurfaceAttribExternalBuffers*>(request.externalDescriptor);
    if ((external.pixel_format != request.fourcc) || (external.num_planes != 2)) {
        return false;
    }
    image->fourcc = external.pixel_format;
    image->width = request.width;
    image->height = request.height;
    image->drmFormatModifier = kUnknownModifier;
    image->planeCount = external.num_planes;
    for (uint32_t p = 0; p < image->planeCount; p++) {
        image->offsets[p] = external.offsets[p];
        image->pitches[p] = external.pitches[p];
    }
    return true;
}

// Whether a client's description fits the image the device exported. A client may not know the modifier, the modifier's
// further planes, and the rows and columns the image has beyond the surface.
bool Fits(const VkVaDmaBufImage& described, const VkVaDmaBufImage& exported) {
    if ((described.fourcc != exported.fourcc) || (described.width > exported.width) || (described.height > exported.height) ||
        (described.planeCount > exported.planeCount) ||
        ((described.drmFormatModifier != kUnknownModifier) && (described.drmFormatModifier != exported.drmFormatModifier))) {
        return false;
    }
    for (uint32_t p = 0; p < described.planeCount; p++) {
        if ((described.offsets[p] != exported.offsets[p]) || (described.pitches[p] != exported.pitches[p])) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::optional<VkVaDmaBufId> VkVaIdentifyDmaBuf(int fd) {
    struct stat status = {};
    if ((fstat(fd, &status) != 0) || (status.st_size <= 0)) {
        return std::nullopt;
    }
    return VkVaDmaBufId{static_cast<uint64_t>(status.st_dev), static_cast<uint64_t>(status.st_ino),
                        static_cast<uint64_t>(status.st_size)};
}

VkVaExports::Entry* VkVaExports::FindEntry(const VkVaDmaBufId& id) {
    const auto same = [&id](const Entry& entry) { return entry.id == id; };
    const auto held = std::find_if(m_held.begin(), m_held.end(), same);
    if (held != m_held.end()) {
        return &*held;
    }
    const auto unheld = std::find_if(m_unheld.begin(), m_unheld.end(), same);
    if (unheld == m_unheld.end()) {
        return nullptr;
    }
    m_held.splice(m_held.end(), m_unheld, unheld);
    return &*unheld;
}

VkVaExports::Hold VkVaExports::HoldEntry(Entry& entry) {
    Hold hold = entry.hold.lock();
    if (hold == nullptr) {
        hold = std::make_shared<char>();
        entry.hold = hold;
    }
    return hold;
}

VkVaExports::Hold VkVaExports::Add(int fd, const VkVaDmaBufImage& image) {
    const std::optional<VkVaDmaBufId> id = VkVaIdentifyDmaBuf(fd);
    if (!id) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto entry = m_held.begin(); entry != m_held.end();) {
        const auto next = std::next(entry);
        if (entry->hold.expired()) {
            m_unheld.splice(m_unheld.end(), m_held, entry);
        }
        entry = next;
    }
    while (m_unheld.size() > kUnheldCapacity) {
        m_unheld.pop_front();
    }
    // A surface exported again can be the same dma-buf.
    Entry* entry = FindEntry(*id);
    if (entry == nullptr) {
        entry = &m_held.emplace_back(Entry{*id, {}, {}});
    }
    entry->image = image;
    return HoldEntry(*entry);
}

std::optional<VkVaExports::Export> VkVaExports::Find(int fd) {
    const std::optional<VkVaDmaBufId> id = VkVaIdentifyDmaBuf(fd);
    if (!id) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    Entry* const entry = FindEntry(*id);
    if (entry == nullptr) {
        return std::nullopt;
    }
    return Export{entry->image, HoldEntry(*entry)};
}

int VkVaRequestedDmaBuf(const VkVaSurfaceRequest& request) {
    if (request.externalDescriptor == nullptr) {
        return -1;
    }
    if (request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        const auto& prime = static_cast<const VADRMPRIMESurfaceDescriptor*>(request.externalDescriptor)[request.externalIndex];
        return (prime.num_objects > 0) ? prime.objects[0].fd : -1;
    }
    if (request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) {
        const auto& external = *static_cast<const VASurfaceAttribExternalBuffers*>(request.externalDescriptor);
        if ((external.buffers != nullptr) && (request.externalIndex < external.num_buffers)) {
            return static_cast<int>(external.buffers[request.externalIndex]);
        }
    }
    return -1;
}

bool VkVaDescribeImport(const VkVaSurfaceRequest& request, const VkVaDrmFormats& formats, const VkVaDmaBufImage* exported,
                        VkVaDmaBufImage* image) {
    *image = {};
    if (request.externalDescriptor == nullptr) {
        return false;
    }
    if (request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        if (!DescribePrime2(request, formats, image)) {
            return false;
        }
    } else if ((exported == nullptr) || (request.memoryType != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) ||
               !DescribeExternalBuffer(request, image)) {
        return false;
    }
    if ((image->width < request.width) || (image->height < request.height)) {
        return false;
    }
    if (exported != nullptr) {
        if (!Fits(*image, *exported)) {
            return false;
        }
        *image = *exported;
    }
    // All supported imports are 4:2:0 Vulkan images with even pixel dimensions.
    return ((image->width | image->height) & 1) == 0;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
