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
 * VkVideoDecodeDevice: the decode device's surface table.
 *
 * Each surface is an image, or a layer of one, with the state the decode contexts and other users
 * keep for it: its layout, the coded extent of its last decode, the timeline value its last access
 * signals and the status of its last decode. A
 * context resolves a packet's ids to DecodeSurface objects and holds them while a job or a DPB slot
 * uses them, so destroying a surface frees its id at once and its image after its last use.
 */

#ifndef VK_VIDEO_DECODE_DEVICE_IMPL_H_
#define VK_VIDEO_DECODE_DEVICE_IMPL_H_

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "VkCodecUtils/VkImageResource.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVideoDecoder/VkVideoDecodeStatus.h"
#include "VkVideoDecoder/VkVideoSurfaceAccess.h"
#include "vkvideo_parser/VkVideoDecodeDevice.h"

namespace vk {
namespace video {
namespace dec {

// A timeline semaphore another object owns: the record holds the owner (the frame buffer whose
// semaphore a decode signals), which keeps the semaphore.
class BorrowedTimeline : public SurfaceTimeline {
   public:
    BorrowedTimeline(VkSharedBaseObj<VkVideoRefCountBase> owner, VkSemaphore semaphore)
        : m_owner(std::move(owner)), m_semaphore(semaphore) {}
    VkSemaphore Semaphore() const override { return m_semaphore; }

   private:
    VkSharedBaseObj<VkVideoRefCountBase> m_owner;
    VkSemaphore m_semaphore;
};

// One surface. Its access record (SurfaceAccessRecord) is read and written under its lock: by the
// decode contexts as they record, by the device for WaitSurface and QuerySurface, and by other users
// through GetSurfaceAccess and SetSurfaceAccess, on any thread.
struct DecodeSurface : SurfaceAccessRecord {
    VkSharedBaseObj<VkImageResource> image;
    VkSharedBaseObj<VkImageResourceView> view;  // one layer, one level
    uint32_t arrayLayer = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    VkImageUsageFlags usage = 0;
    // The handle types the surface was created exportable as.
    VkExternalMemoryHandleTypeFlags exportHandleTypes = 0;
    // The coded extent the surface was last decoded at.
    VkExtent2D codedExtent = {};
};

// The device hands its contexts a reference to itself, so it is always owned by a VkSharedBaseObj.
class VkVideoDecodeDevice : public IDecodeDevice, public std::enable_shared_from_this<VkVideoDecodeDevice> {
   public:
    // Needs vkDevCtx's physical device: the capability, format and surface usage queries use only that.
    // Surfaces, timelines, contexts and the access calls need its VkDevice, which the caller creates
    // before them (the VA driver creates it after Chromium's GPU sandbox starts).
    static VkResult Create(const VulkanDeviceContext* vkDevCtx, VkSharedBaseObj<VkVideoDecodeDevice>& device);

    const VulkanDeviceContext* GetDeviceContext() const override { return m_vkDevCtx; }

    VkResult GetCapabilities(const VkVideoProfileInfoKHR& profile, DecodeCapabilities* pCapabilities) override;
    VkImageUsageFlags GetSurfaceUsage(VkFormat format, const VkVideoProfileListInfoKHR* pProfiles) override;
    VkResult CreateSurfaces(const SurfaceCreateInfo& info, uint32_t count, SurfaceId* pIds) override;
    VkResult ImportSurface(const SurfaceImportInfo& info, SurfaceId* pId) override;
    VkResult DestroySurface(SurfaceId id) override;
    VkResult ExportSurface(SurfaceId id, SurfaceExportInfo* pExport) override;
    VkResult WaitSurface(SurfaceId id, uint64_t timeoutNs) override;
    VkResult QuerySurface(SurfaceId id, SurfaceStatus* pStatus) override;
    VkResult CreateContext(const DecodeContextCreateInfo& info, VkSharedBaseObj<IDecodeContext>& context) override;
    VkResult CreateTimeline(VkSharedBaseObj<SurfaceTimeline>& timeline) override;
    VkResult GetSurfaceAccess(SurfaceId id, SurfaceAccessKind kind, SurfaceAccess* pAccess) override;
    VkResult SetSurfaceAccess(SurfaceId id, SurfaceAccessKind kind, VkImageLayout layout,
                              const VkSharedBaseObj<SurfaceTimeline>& timeline, uint64_t value) override;

    // The surface of an id, or nothing for an id that names none.
    std::shared_ptr<DecodeSurface> FindSurface(SurfaceId id) const;
    // Adds a surface made by a context (an implicit surface) and returns its id.
    SurfaceId AddSurface(std::shared_ptr<DecodeSurface> surface);
    // An image for a surface: decode output and DPB usage, the profiles or profile-independent.
    VkResult CreateSurfaceImage(const SurfaceCreateInfo& info, std::shared_ptr<DecodeSurface>& surface) const;

   private:
    explicit VkVideoDecodeDevice(const VulkanDeviceContext* vkDevCtx);
    VkResult MakeView(DecodeSurface& surface) const;
    // Whether the profile keeps its references in separate images and decodes its output into its DPB
    // picture; with pFormat, the profile's picture format too. False for a profile the device does
    // not decode.
    bool SurfaceDpbProfile(const VkVideoProfileInfoKHR& profile, VkFormat* pFormat) const;
    VkImageUsageFlags SurfaceUsage(VkFormat format, const VkVideoProfileListInfoKHR* pProfiles) const;
    // GetSurfaceUsage() of profile-independent surfaces, per format.
    mutable std::unordered_map<VkFormat, VkImageUsageFlags> m_profileIndependentUsage;
    // SurfaceDpbProfile() per profile: whether the device decodes it, takes surfaces as its DPB, and
    // its picture format. The decode codecs of the device's decode queue family.
    struct ProfileProbe {
        bool decoded = false;
        bool dpb = false;
        VkFormat format = VK_FORMAT_UNDEFINED;
    };
    mutable std::map<std::array<uint32_t, 6>, ProfileProbe> m_profileProbes;
    VkVideoCodecOperationFlagsKHR m_decodeCodecs = 0;
    // The queue families a surface's image is shared by: the decode family and the given ones, each
    // once. One family: the image is exclusive to it; more: concurrent over them.
    VkResult SharingFamilies(const uint32_t* pQueueFamilyIndices, uint32_t queueFamilyIndexCount,
                             std::vector<uint32_t>& families) const;

    const VulkanDeviceContext* m_vkDevCtx;
    mutable std::mutex m_mutex;
    std::unordered_map<SurfaceId, std::shared_ptr<DecodeSurface>> m_surfaces;
    SurfaceId m_nextId = 1;
};

}  // namespace dec
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_DECODE_DEVICE_IMPL_H_
