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
 * VkVaDevice.h: the Vulkan device of a DRM node, shared by every VA display of the process.
 *
 * libva hands the driver an open DRM file descriptor. The device is the Vulkan physical device whose
 * VkPhysicalDeviceDrmPropertiesEXT names that node (VULKAN_VA_DEVICE_UUID picks one by UUID
 * instead). Its Vulkan instance, physical device and probes are made at the first vaInitialize of
 * the node and kept until the process exits: Chromium initializes VA once before its GPU sandbox
 * engages and again inside it, where render nodes and Vulkan manifests can no longer be opened. The
 * module is linked with -z nodelete, so the cache survives libva's dlclose at vaTerminate.
 *
 * The VkDevice is created at the first surface or context (CreateDevice), not in vaInitialize:
 * vkCreateDevice starts the NVIDIA driver's threads, and Chromium's GPU process must be single-threaded
 * when its sandbox starts (its broker process is forked then). vaInitialize and the configuration
 * queries need only the physical device.
 *
 * exit() destroys a VkDevice that no display uses (DestroyUnused). A Vulkan driver can have threads that still
 * work for a device, for example on its shaders, and exit() destroys the static objects such a thread uses while
 * it runs. vkDestroyDevice ends that work, and uses such objects itself, so it has to come first. exit() takes its
 * handlers and the destructors of static objects newest first: DestroyUnused is registered after each call in which
 * a Vulkan driver makes static objects (DestroyUnusedAtExit), and when the last use of the device ends. Only its
 * first call acts, because the objects can be gone at a later one. The device of a display that is open at that call
 * stays as it is, also when a static object or a handler of the program closes the display later. One order remains
 * in which the device goes after an object it needs: a handler of the program closes the display, and the Vulkan
 * driver made the object after the program had registered the handler, in a call that DestroyUnusedAtExit does not
 * follow.
 *
 * The device has every decode queue of the GPU's decode family (VkVaVulkanBackend spreads each decode
 * context's pictures over them), an encode queue when the GPU has one, and a compute queue. It
 * owns the decode device (VkVideoDecodeDevice) whose surfaces back the VA surfaces, and the probe
 * of what it decodes (VkVaCapabilityModel.h).
 *
 * Environment:
 *   VULKAN_VA_DEVICE_UUID  the Vulkan device to use, as a dashed UUID, whatever node libva opened
 *   VULKAN_VA_VALIDATION   1: enable the Khronos validation layer
 */

#ifndef VK_VA_DEVICE_H_
#define VK_VA_DEVICE_H_

#if VA_API_SUPPORT

#include <sys/types.h>
#include <va/va.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>

#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVaCapabilityModel.h"
#include "VkVaDmaBuf.h"
#include "VkVaEncodeCaps.h"
#include "VkVideoDecoder/VkVideoDecodeDevice.h"

namespace vk {
namespace video {
namespace vaapi {

class VkVaDevice {
   public:
    // The device of the DRM node fd is open on: the cached one, or a new one. *error says why there
    // is none, or why this process cannot use the cached one: a VkDevice belongs to the process that made it, not to
    // the children it forks. The display uses the device until Release().
    static VAStatus Get(int drmFd, VkVaDevice** device, std::string* error);
    // A display that Get() gave the device to has ended, with everything it made on the device. The device stays for
    // the next display of the process.
    void Release();
    // exit() calls DestroyUnused before it destroys the static objects that exist now. For the calls in which a Vulkan
    // driver makes such objects: vkCreateDevice, and the creation of pipelines, which starts its shader compiler. Takes
    // a few bytes each time.
    static void DestroyUnusedAtExit();

    // Creates the VkDevice, the copy timeline and the copy command buffer at the first call; later calls
    // give the first call's status and *error. Every surface and context needs it first.
    VAStatus CreateDevice(std::string* error);

    VkVaSurfaceCaps Surfaces(VkFormat format) const {
        const auto it = m_surfaces.find(format);
        return it == m_surfaces.end() ? VkVaSurfaceCaps{} : it->second;
    }
    bool LinearImport() const { return m_linearImport; }
    // The EGL of the device's driver lists a texel of two samples as RG88 or RG1616, not GR88 or GR1616
    // (VkVaEglFormats.h): NVIDIA's driver.
    bool EglNamesRg() const { return m_eglNamesRg; }

    // The usage the backend gives every surface beyond the decode device's: sampling by the application's
    // consumers. An encode input adds VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR.
    static constexpr VkImageUsageFlags kConsumerUsage = VK_IMAGE_USAGE_SAMPLED_BIT;

    // The usage of every surface of format: the decode device's for profile-independent surfaces
    // (IDecodeDevice::GetSurfaceUsage: decode output, transfers both ways, and DPB usage only where a
    // profile keeps its references in the surfaces) and kConsumerUsage. The surfaces the device makes or
    // imports have this usage, so the modifier choice and the import checks ask with it.
    VkImageUsageFlags SurfaceUsage(VkFormat format) const;

    // Whether the device makes a profile-independent image of format with the DRM format modifier and
    // usage that exports as a dma-buf, or with importing imports one. The image is exclusive to the
    // decode queue family, or concurrent over it and the families of SurfaceSharingFamilies(), as the
    // surfaces are.
    bool ModifierSupports(VkFormat format, uint64_t modifier, VkImageUsageFlags usage, bool shareWithEncode, bool importing) const;

    // The device runs the processing pipeline (VkVaVideoProc.h): it has a compute queue, push descriptors
    // and the storage formats the filter uses. Asks only the physical device.
    bool SupportsVideoProc() const;
    // The images of video processing are optimally tiled storage images that copies read and write. The filter
    // takes one of a Y'CbCr format through views of its planes (R8, RG8, R16 and RG16).
    static constexpr VkImageUsageFlags kProcImageUsage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    static constexpr VkImageCreateFlags kProcPlaneViews = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    // The device makes the processing images of a Y'CbCr surface format.
    bool SupportsVideoProcImage(VkFormat format) const;
    // The filter reads and writes B8G8R8A8 images too (BGRA and BGRX surfaces): storage, read and written
    // without a format.
    bool SupportsVideoProcBgra() const;

    // The queue families a surface is shared with besides the decode family, into families: the encode
    // family for a surface an encode reads (shareWithEncode), and the family of the copies when it is
    // not the decode family (VulkanDeviceContext::HasSeparateVideoDecodeCopyQueueFamily()). Returns how
    // many; a family may repeat the decode family, which the decode device drops.
    uint32_t SurfaceSharingFamilies(bool shareWithEncode, uint32_t families[2]) const;

    // Records commands on the family of the copies of decoded images (the decode family when it has
    // transfers: VulkanDeviceContext::GetVideoDecodeCopyQueueFamilyIdx()) and submits them: the copies of
    // vaGetImage, vaPutImage and imported linear surfaces, each an access of a surface. The submission waits
    // on the GPU for the surface's accesses (after.waits, taken for a write) and signals copyTimeline at
    // *pCopyValue, which the caller records as the surface's last write (IDecodeDevice::SetSurfaceAccess),
    // so the GPU work that uses the surface next waits for the copy. The host does not wait: the commands
    // take one of kCopySlots command buffers, and only a submission that finds every one still in flight
    // waits for the oldest. completed runs once the commands have completed (on a later submission, or a
    // host wait), and holds what they use (a staging buffer, an imported buffer, the surface's image) until
    // then; it also runs, at once, when the submission fails. Serialized.
    VkResult SubmitCommands(const std::function<void(VkCommandBuffer)>& record, const vk::video::dec::SurfaceAccess& after,
                            std::function<void()> completed, uint64_t* pCopyValue);
    // Retires the copies that have completed, without waiting: what they hold goes now.
    void RetireCompleted();
    // SubmitCommands, then a host wait for the commands: the copies whose result the host reads
    // (vaGetImage).
    VkResult RunCommands(const std::function<void(VkCommandBuffer)>& record, const vk::video::dec::SurfaceAccess& after,
                         uint64_t* pCopyValue);

#if VKVA_EXPERIMENTAL_OPAQUE_FD
    // Synchronous test path. The external timeline participates in the same queue submit as the ownership barrier.
    VkResult RunOpaqueTransfer(const std::function<void(VkCommandBuffer)>& record, const vk::video::dec::SurfaceAccess& after,
                               VkSemaphore timeline, bool release, uint64_t* copyValue);
#endif

    // Publish one decode completion as a write fence on each shared output dma-buf. The decode
    // queue waits for after's entries, signals one binary semaphore and exports one sync file
    // for all DMA_BUF_IOCTL_IMPORT_SYNC_FILE calls. Serialized, with no host wait.
#if VKVA_SHARED_SURFACE_SYNC
    VkResult AddDmaBufFence(const vk::video::dec::SurfaceAccess& after, const int* dmabufFds, uint32_t count);
#endif

    // The queue family RunCommands records and submits on.
    uint32_t CommandFamily() const { return m_commandFamily; }

    VulkanDeviceContext vkDevCtx;
    VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice> decodeDevice;
    // The timeline the copies of RunCommands signal.
    VkSharedBaseObj<vk::video::dec::SurfaceTimeline> copyTimeline;
    VkVaDeviceProbe probe;
    // What the device encodes (VkVaEncodeSession.h): empty without an encode queue.
    std::vector<VkVaEncodeProbe> encodeProbes;
    VkVaCapabilities caps;
    // A device-lost error: later GPU work of every display fails.
    std::atomic<bool> lost{false};
    // What vaExportSurfaceHandle gave the clients of the process, for the imports of those dma-bufs.
    VkVaExports exports;
    // Set when VULKAN_VA_DEVICE_UUID selects a GPU other than the one behind the DRM node libva opened:
    // names both. Buffers the client allocates on that node then belong to another GPU, and imports of them
    // fail.
    std::string nodeMismatch;
    // The device exports sync files from binary semaphores, and the kernel adds them to dma-bufs:
    // AddDmaBufFence works.
    bool dmabufFence = false;

   private:
    VkVaDevice() = default;
    // No display uses the device.
    ~VkVaDevice();
    // What exit() calls: destroys every VkDevice of the process that no display uses. Only its first call does.
    static void DestroyUnused();
    VAStatus Init(dev_t node, std::string* error);
    VkPhysicalDevice SelectPhysicalDevice(dev_t node, std::string* error);
    void Probe();
    void ProbeSurfaces();

    std::unordered_map<VkFormat, VkVaSurfaceCaps> m_surfaces;
    bool m_linearImport = false;
    bool m_eglNamesRg = false;
    VAStatus CreateDeviceOnce(std::string* error);

    // The displays that use the device; the lock of the process's devices protects it. A display uses it until the last
    // object it made on the device is gone, which can be after vaTerminate (VkVaBackendState::needs).
    uint32_t m_displays = 0;
    // The process that created the VkDevice, 0 before that. A child it forks inherits the handles but must not use them.
    std::atomic<pid_t> m_process{0};
    // The codec operations the device is created with, and whether it gets an encode queue.
    VkVideoCodecOperationFlagsKHR m_codecOperations = 0;
    bool m_encodeQueue = false;
    std::mutex m_createMutex;
    bool m_createTried = false;
    VAStatus m_createStatus = VA_STATUS_SUCCESS;
    std::string m_createError;
    // A command buffer of the copies, with its fence: in flight from its submission until it is retired.
    struct CopySlot {
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool inFlight = false;
        std::function<void()> completed;
    };
    // The copies' command buffers, used in turn: a copy of every frame of a pipeline keeps several in flight.
    static constexpr uint32_t kCopySlots = 8;
    // Submits the commands on the next slot, retiring the slots whose commands completed first; *slot is
    // the slot they took. Locked.
    VkResult SubmitLocked(const std::function<void(VkCommandBuffer)>& record, const vk::video::dec::SurfaceAccess& after,
                          std::function<void()> completed, uint64_t* pCopyValue, CopySlot** slot);
    // A slot's commands complete (wait), or have completed (VK_NOT_READY when not yet): the slot is free and
    // its completed has run. Locked.
    VkResult Retire(CopySlot& slot, bool wait);

#if VKVA_EXPERIMENTAL_OPAQUE_FD
    // Protected by m_commandMutex and set only during RunOpaqueTransfer.
    VkSemaphore m_externalWait = VK_NULL_HANDLE;
    VkSemaphore m_externalSignal = VK_NULL_HANDLE;
#endif
    std::mutex m_commandMutex;
    uint32_t m_commandFamily = 0;
    VkCommandPool m_commandPool = VK_NULL_HANDLE;
    CopySlot m_copySlots[kCopySlots];
    // The slot the next copy takes: the oldest submission when every slot is in flight.
    uint32_t m_nextSlot = 0;
    // The last value a copy signals on copyTimeline.
    uint64_t m_copyValue = 0;
    std::mutex m_fenceMutex;
    // AddDmaBufFence's binary semaphore, exportable as a sync file; made at the first use.
    VkSemaphore m_fenceSemaphore = VK_NULL_HANDLE;
    bool m_fenceExportPending = false;  // the last signal still needs to be exported before reuse
};

// The VA status of a Vulkan result.
VAStatus VkVaStatusOf(VkResult result);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_DEVICE_H_
