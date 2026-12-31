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
 * VkVaVulkanBackend.cpp: vulkan_drv_video.so, the VA driver core over Vulkan Video.
 *
 * A VA surface is a surface of the device's decode device (VkVideoDecodeDevice): a
 * profile-independent image with decode output and any required DPB usage. It is exportable
 * with a DRM modifier where supported, otherwise private and optimally tiled. A VA decode context is a
 * decode context of the decode device (IDecodeContext, explicit surfaces) with a translator
 * (VkVaDecode.h): vaEndPicture translates the picture, configures the session when the sequence
 * changes, and submits the packet.
 *
 * Completion. A surface imported from a dma-buf, or exported to the client as one (vaExportSurfaceHandle),
 * is shared: another process or API may read it with no VA call in between. Chromium exports each surface
 * once and reads it after every vaEndPicture, relying on the dma-buf's implicit fences, which NVIDIA's
 * readers do not wait for. By default a decode writing any shared surface, including a separate AV1
 * display image, completes before vaEndPicture returns. va_vulkan.h describes the other modes. A
 * decode into a surface only the driver holds returns after its submit: the client reads it through the
 * driver (vaSyncSurface, vaGetImage, an encode, an export after vaSyncSurface), which waits for it, and the
 * decode engine works on while the client parses the next picture. VULKAN_VA_ASYNC=0 makes every decode
 * complete before vaEndPicture returns, VULKAN_VA_ASYNC=1 none.
 *
 * Video processing (VkVaVideoProc.h) runs VulkanFilterYuvCompute on the compute queue. The filter reads
 * and writes storage images: a Y'CbCr surface is copied into an intermediate image before the filter and
 * from one after it, on the queue of the surface copies; an RGB surface is an image of the backend's own,
 * which the filter uses directly. A processing picture is complete when vaEndPicture returns.
 *
 * Linear imports. A client such as Chromium's VA encoder imports its input frame's linear dma-buf
 * (VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) as a new surface every frame and destroys it after the encode,
 * while its producer cycles through a set of buffers. A destroyed linear import leaves two things to the
 * backend (VkVaLruCache.h): its buffer and imported memory to the import cache, under the dma-buf's identity
 * and layout, which the next import of the same buffer takes back with no memory import; and its surface's
 * own image to the image pool, under the image's shape, which the next linear import of that shape takes,
 * whatever buffer it imports, with no image allocation. The content is still copied from the buffer before
 * every GPU read, as every linear import's is. Both are open while the display has a context, so that an
 * idle display keeps no client buffer or image alive.
 *
 * Environment: VULKAN_VA_ASYNC, VULKAN_VA_IMPORT_CACHE (the import cache's entries, 8 by default; 0 turns
 * it off), VULKAN_VA_IMAGE_POOL (the image pool's, 4 by default; 0 turns it off), and those of VkVaDevice.h
 * and VkVaDriver.h.
 */

#if VA_API_SUPPORT

#include <va/va_drmcommon.h>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "VkCodecUtils/VkBufferResource.h"
#include "VkCodecUtils/VkImageResource.h"
#include "VkCodecUtils/VulkanFilterYuvCompute.h"
#include "VkVaDecode.h"
#include "VkVaDevice.h"
#include "VkVaDriver.h"
#include "VkVaEncodeSession.h"
#include "VkVaLruCache.h"
#include "VkVaVideoProc.h"
#include "VkVaVulkanBackend.h"
#include "VkVideoDecoder/VkVideoDecoder.h"

namespace vk {
namespace video {
namespace vaapi {
namespace {

using vk::video::dec::NoSurface;
using vk::video::dec::SurfaceId;

constexpr uint32_t DrmFourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) | (static_cast<uint32_t>(c) << 16) |
           (static_cast<uint32_t>(d) << 24);
}
// drm_fourcc.h, which libva does not ship.
constexpr uint32_t kDrmFormatR8 = DrmFourcc('R', '8', ' ', ' ');
constexpr uint32_t kDrmFormatR16 = DrmFourcc('R', '1', '6', ' ');
constexpr uint32_t kDrmFormatGR88 = DrmFourcc('G', 'R', '8', '8');
constexpr uint32_t kDrmFormatGR1616 = DrmFourcc('G', 'R', '3', '2');
constexpr uint32_t kDrmFormatNV12 = DrmFourcc('N', 'V', '1', '2');
constexpr uint32_t kDrmFormatP010 = DrmFourcc('P', '0', '1', '0');
constexpr uint32_t kDrmFormatP012 = DrmFourcc('P', '0', '1', '2');

// The layout of a VA surface format: two planes, the chroma plane half the size in both directions; or,
// for rgb, one plane of packed pixels, which only video processing and the image copies use.
struct SurfaceFormat {
    uint32_t fourcc;
    VkFormat format;
    VkVideoComponentBitDepthFlagBitsKHR bitDepth;
    uint32_t bytesPerSample;  // luma; a chroma texel holds two samples. RGB: a pixel's bytes
    uint32_t drmComposed;     // the DRM format of both planes in one layer
    uint32_t drmLuma;         // the DRM formats of each plane in a layer of its own
    uint32_t drmChroma;
    bool rgb;
};
constexpr SurfaceFormat kSurfaceFormats[] = {
    {VA_FOURCC_NV12, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, 1, kDrmFormatNV12, kDrmFormatR8,
     kDrmFormatGR88, false},
    {VA_FOURCC_P010, VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, 2,
     kDrmFormatP010, kDrmFormatR16, kDrmFormatGR1616, false},
    {VA_FOURCC_P012, VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16, VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR, 2,
     kDrmFormatP012, kDrmFormatR16, kDrmFormatGR1616, false},
    {VA_FOURCC_RGBA, VK_FORMAT_R8G8B8A8_UNORM, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, 4, 0, 0, 0, true},
    {VA_FOURCC_RGBX, VK_FORMAT_R8G8B8A8_UNORM, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, 4, 0, 0, 0, true},
    {VA_FOURCC_BGRA, VK_FORMAT_B8G8R8A8_UNORM, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, 4, 0, 0, 0, true},
    {VA_FOURCC_BGRX, VK_FORMAT_B8G8R8A8_UNORM, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, 4, 0, 0, 0, true},
};

const SurfaceFormat* FindSurfaceFormat(uint32_t fourcc) {
    for (const SurfaceFormat& format : kSurfaceFormats) {
        if (format.fourcc == fourcc) {
            return &format;
        }
    }
    return nullptr;
}

uint32_t AlignUp(uint32_t value, uint32_t alignment) {
    return (alignment > 1) ? (value + alignment - 1) / alignment * alignment : value;
}

// Which decodes complete before vaEndPicture returns (the file comment, VULKAN_VA_ASYNC).
enum class Completion {
    SharedSurfaces,  // a decode into a shared surface
    EveryDecode,     // VULKAN_VA_ASYNC=0
    NoDecode,        // VULKAN_VA_ASYNC=1
};

Completion CompletionMode() {
    const char* value = getenv("VULKAN_VA_ASYNC");
    if ((value != nullptr) && (strcmp(value, "1") == 0)) {
        return Completion::NoDecode;
    }
    if ((value != nullptr) && (strcmp(value, "0") == 0)) {
        return Completion::EveryDecode;
    }
    return Completion::SharedSurfaces;
}

// Whether decode contexts spread their pictures over every decode queue: yes unless VULKAN_VA_HW_LOAD_BALANCING
// is 0. The decode context uses one queue when the device has only one.
bool HwLoadBalancing() {
    const char* value = getenv("VULKAN_VA_HW_LOAD_BALANCING");
    return (value == nullptr) || (strcmp(value, "0") != 0);
}

// A cache's capacity from the environment variable name, fallback when it is unset or not a number; at most 256.
// The import cache (VULKAN_VA_IMPORT_CACHE) holds 8 by default: Chromium's WebCodecs producers cycle through 5
// buffers per stream. The image pool (VULKAN_VA_IMAGE_POOL) holds 4: an image is free between its surface's
// destroy and the next import, and Chromium keeps at most 4 encodes outstanding, so no more surfaces than
// that go between two imports.
size_t CacheCapacity(const char* name, size_t fallback) {
    const char* value = getenv(name);
    if ((value == nullptr) || (*value == '\0')) {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long capacity = strtoul(value, &end, 10);
    return ((end != nullptr) && (*end == '\0')) ? std::min<unsigned long>(capacity, 256) : fallback;
}

// A storage image of video processing: an RGB surface's own image, or the intermediate a Y'CbCr surface is
// copied into or out of. Shared by the queue family of the surface copies and the compute family.
struct ProcImage {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    VkSharedBaseObj<VkImageResource> image;
    VkSharedBaseObj<VkImageResourceView> view;
    // In VK_IMAGE_LAYOUT_GENERAL, where every user of an RGB image leaves it; false before its first use.
    bool general = false;
    // The last access of an RGB image, which the next one waits for on the GPU.
    std::vector<vk::video::dec::SurfaceWait> last;
};

// The host copy of a surface that derived images map (vaDeriveImage): a host-visible buffer of the
// surface's whole extent, in the derived image's layout, that the GPU copies the surface's image into
// (vaMapBuffer, when the surface's picture changed since) and out of (vaUnmapBuffer, when the client
// changed the copy). Made at a surface's first derive and kept with it; a derived image holds it too.
struct DerivedCopy {
    std::mutex mutex;  // one map or unmap at a time
    VkSharedBaseObj<VkBufferResource> buffer;
    uint8_t* bytes = nullptr;
    VkDeviceSize size = 0;
    uint32_t pitch = 0;  // bytes per row, in both planes
    VkDeviceSize chromaOffset = 0;
    // The surface's content version the bytes hold.
    uint64_t version = 0;
    // The copyTimeline value of a write-back that may still read the bytes; 0 for none.
    uint64_t pendingWrite = 0;
    // The bytes at map, so an unmap sees whether the client wrote.
    std::vector<uint8_t> snapshot;
};

struct PooledImage;

// What the backend keeps for a VA surface.
struct VulkanSurface final : VkVaBackendState {
    VkVaDevice* device = nullptr;
    const SurfaceFormat* format = nullptr;
    VkExtent2D extent = {};  // the image's extent: the VA size rounded up for whole coded blocks
    SurfaceId id = NoSurface;
    // An encode can read the surface: its image has encode usage and is shared with the encode queue
    // family.
    bool encodeInput = false;
    // The surface's memory is a dma-buf another process or API may read with no VA call: imported, or
    // exported to the client. A decode into it completes as its configuration says (va_vulkan.h).
    std::atomic<bool> shared{false};
    // The driver's own descriptor of a shared surface's dma-buf, for its write fences
    // (VKVA_SHARED_SURFACE_SYNC_DMABUF_FENCE); -1 when the surface is not shared.
    int dmabufFd = -1;
    std::mutex mutex;
    // vaQuerySurfaceError's answer: the picture's error entry and the end entry.
    VASurfaceDecodeMBErrors errors[2] = {};
    // A surface imported from a linear dma-buf (VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME): the buffer, which the
    // backend copies into the surface's own image before a GPU read. NVIDIA's linear images take no video
    // usage, so the surface cannot be the buffer itself.
    struct LinearSource {
        // Set once the buffer is bound: the buffer and its memory go with the last holder.
        VkVaDevice* device = nullptr;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize offsets[2] = {};
        uint32_t pitches[2] = {};
        // A descriptor of the dma-buf of the backend's own while the import may be cached: it keeps the
        // dma-buf, and so its inode, which names it in the cache's key, whatever the import holds. -1 for none.
        int dmabuf = -1;
        ~LinearSource() {
            if (device) {
                device->vkDevCtx.DestroyBuffer(device->vkDevCtx.getDevice(), buffer, nullptr);
                device->vkDevCtx.FreeMemory(device->vkDevCtx.getDevice(), memory, nullptr);
            }
            if (dmabuf >= 0) {
                close(dmabuf);
            }
        }
    };
    // Shared with the copies from it in flight, which keep it until they complete.
    std::shared_ptr<LinearSource> linear;
    // Imported from the client's dma-buf (DRM_PRIME or DRM_PRIME_2): its producer writes it unseen.
    bool imported = false;
    // Decode, processing output, upload and derived write-back advance the version so that a
    // derived host copy can detect new pixels. Version 1 means no picture has been written.
    std::atomic<uint64_t> contentVersion{1};
    // The host copy derived images map (vaDeriveImage).
    std::shared_ptr<DerivedCopy> derived;
    // An RGB surface's image (format->rgb); every use of it completes before the call that makes it returns.
    std::unique_ptr<ProcImage> rgb;
    // When a linear import goes, its buffer goes into the backend's import cache under the key it was imported
    // with, and its own image into the image pool under the image's shape; both null for every other surface.
    std::shared_ptr<VkVaLruCache<VkVaLinearImportKey, std::shared_ptr<LinearSource>>> importCache;
    VkVaLinearImportKey importKey;
    std::shared_ptr<VkVaLruCache<VkVaSurfaceImageKey, PooledImage>> imagePool;
    VkVaSurfaceImageKey imageKey;

    ~VulkanSurface() override;
};

// A destroyed linear import's own image in the backend's image pool: a decode device surface. The decode
// device keeps its access state, so the next surface that takes it waits on the GPU for the copies and
// encodes of the surface before, and moves it from the layout they left it in. Freed as a destroyed
// surface's image is.
struct PooledImage {
    VkVaDevice* device = nullptr;
    SurfaceId id = NoSurface;

    PooledImage() = default;
    PooledImage(VkVaDevice* owner, SurfaceId surface) : device(owner), id(surface) {}
    PooledImage(PooledImage&& other) noexcept : device(other.device), id(std::exchange(other.id, NoSurface)) {}
    PooledImage& operator=(PooledImage&& other) noexcept {
        if (this != &other) {
            Release();
            device = other.device;
            id = std::exchange(other.id, NoSurface);
        }
        return *this;
    }
    ~PooledImage() { Release(); }
    void Release() {
        if (id != NoSurface) {
            device->decodeDevice->DestroySurface(id);
            id = NoSurface;
        }
    }
};
using ImportCache = VkVaLruCache<VkVaLinearImportKey, std::shared_ptr<VulkanSurface::LinearSource>>;
using ImagePool = VkVaLruCache<VkVaSurfaceImageKey, PooledImage>;

// The surface goes when its last holder lets it go, after vaDestroySurfaces and after any call that still
// uses it on another thread. A linear import's buffer and image are parked then, unless the device is lost;
// a copy in flight holds the buffer itself. What a cache does not keep is freed here, outside its lock.
VulkanSurface::~VulkanSurface() {
    if (!device->lost) {
        if (importCache && linear) {
            importCache->Park(importKey, std::move(linear));
        }
        if (imagePool && (id != NoSurface)) {
            imagePool->Park(imageKey, PooledImage(device, std::exchange(id, NoSurface)));
        }
    }
    if (id != NoSurface) {
        device->decodeDevice->DestroySurface(id);
    }
    if (dmabufFd >= 0) {
        close(dmabufFd);
    }
}

// The filter of one kind of processing picture.
struct ProcFilterKey {
    VulkanFilterYuvCompute::FilterType type = VulkanFilterYuvCompute::YCBCRCOPY;
    VkFormat input = VK_FORMAT_UNDEFINED;
    VkFormat output = VK_FORMAT_UNDEFINED;
    VkSamplerYcbcrModelConversion model = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
    VkSamplerYcbcrRange range = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;

    bool operator==(const ProcFilterKey&) const = default;
};

// What a processing context keeps: its command buffer on the compute queue, the timeline its filter runs
// signal, its filters, and the intermediates of its Y'CbCr input and output.
struct ProcState {
    VkVaDevice* device = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSharedBaseObj<vk::video::dec::SurfaceTimeline> timeline;
    uint64_t timelineValue = 0;
    std::vector<std::pair<ProcFilterKey, VkSharedBaseObj<VulkanFilter>>> filters;
    ProcImage input;
    ProcImage output;

    // Every picture completes before vaEndPicture returns: no GPU work uses the state here.
    ~ProcState() {
        if (fence != VK_NULL_HANDLE) {
            device->vkDevCtx.DestroyFence(device->vkDevCtx, fence, nullptr);
        }
        if (pool != VK_NULL_HANDLE) {
            device->vkDevCtx.DestroyCommandPool(device->vkDevCtx, pool, nullptr);
        }
    }
};

// What the backend keeps for a VA decode, encode or processing context.
struct VulkanContext final : VkVaBackendState {
    VAProfile profile = VAProfileNone;
    std::unique_ptr<VkVaDecodeTranslator> translator;
    // Made, or adopted from a parked stream, at the context's first picture.
    VkSharedBaseObj<vk::video::dec::IDecodeContext> decodeContext;
    bool configured = false;
    vk::video::dec::DecodeFormat format;
    // The largest picture the session decodes (ConfigureResult::sessionMaxCodedExtent).
    VkExtent2D sessionExtent = {};
    // An encode context's session; null for a decode context, which has a translator.
    std::unique_ptr<VkVaEncodeSession> encode;
    // The timeline an encode context's encodes signal, recorded as their input surfaces' last access,
    // and the value of its last encode.
    VkSharedBaseObj<vk::video::dec::SurfaceTimeline> encodeTimeline;
    uint64_t encodeTimelineValue = 0;
    // A processing context's state; null for the others.
    std::unique_ptr<ProcState> proc;
};

// A VP9 or AV1 stream whose VA context the application destroyed. FFmpeg destroys and recreates its
// context at every VP9 size change, and the new context's first picture references pictures the old
// one decoded: the decode context, which holds their DPB slots, and the translator, which holds what
// the stream's headers carry from frame to frame, wait here for the next context of the profile.
struct ParkedStream {
    VAProfile profile = VAProfileNone;
    std::unique_ptr<VkVaDecodeTranslator> translator;
    VkSharedBaseObj<vk::video::dec::IDecodeContext> decodeContext;
    bool configured = false;
    vk::video::dec::DecodeFormat format;
    VkExtent2D sessionExtent = {};
};
constexpr size_t kMaxParkedStreams = 2;

bool ParksStreams(VAProfile profile) {
    return (profile == VAProfileVP9Profile0) || (profile == VAProfileVP9Profile2) || (profile == VAProfileAV1Profile0);
}

// A picture that starts a stream: it references no earlier picture, and every later one references
// only it and its successors. A VP9 key frame, and an AV1 key frame that is shown.
bool StartsStream(VAProfile profile, const std::vector<VkVaBufferView>& buffers) {
    if ((profile == VAProfileVP9Profile0) || (profile == VAProfileVP9Profile2)) {
        const VkVaBufferView* buffer =
            VkVaFindBuffer(buffers, VAPictureParameterBufferType, sizeof(VADecPictureParameterBufferVP9));
        VADecPictureParameterBufferVP9 picture = {};
        if (buffer != nullptr) {
            memcpy(&picture, buffer->data, sizeof(picture));
        }
        return (buffer == nullptr) || (picture.pic_fields.bits.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY);
    }
    const VkVaBufferView* buffer = VkVaFindBuffer(buffers, VAPictureParameterBufferType, sizeof(VADecPictureParameterBufferAV1));
    VADecPictureParameterBufferAV1 picture = {};
    if (buffer != nullptr) {
        memcpy(&picture, buffer->data, sizeof(picture));
    }
    return (buffer == nullptr) ||
           ((picture.pic_info_fields.bits.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY) && picture.pic_info_fields.bits.show_frame);
}

VulkanSurface* StateOf(VkVaSurface& surface) { return static_cast<VulkanSurface*>(surface.backend.get()); }

// Whether a picture continues the configured sequence. An H.264 or H.265 picture of another size
// activates a new sequence parameter set, which the context is configured for, and so does an H.264
// picture of another DPB slot count. An AV1 or VP9 frame changes size inside its stream and keeps
// referencing frames of the old size: a picture brings its own size, so a new size alone does not
// configure the context again, which would make a new session and drop every reference. A picture
// larger than the session does (Fits).
bool SameSequence(VAProfile profile, const vk::video::dec::DecodeFormat& a, const vk::video::dec::DecodeFormat& b) {
    const bool sameSize =
        ParksStreams(profile) || ((a.codedExtent.width == b.codedExtent.width) && (a.codedExtent.height == b.codedExtent.height));
    return (a.codec == b.codec) && (a.codecProfile == b.codecProfile) && (a.chromaSubsampling == b.chromaSubsampling) &&
           (a.lumaBitDepth == b.lumaBitDepth) && (a.chromaBitDepth == b.chromaBitDepth) && (a.interlaced == b.interlaced) &&
           (a.filmGrain == b.filmGrain) && (a.dpbSlotCount == b.dpbSlotCount) && sameSize;
}

// A picture the session can decode: no larger than the session's coded extent. A VP9 or AV1 session
// keeps its size across the stream's size changes as long as the pictures fit; a larger picture needs
// a session of its own.
bool Fits(VkExtent2D picture, VkExtent2D session) { return (picture.width <= session.width) && (picture.height <= session.height); }

// A barrier of one layer of an image, all its planes, on the queue that records it.
VkImageMemoryBarrier2KHR LayerBarrier(VkImage image, uint32_t layer, VkImageLayout oldLayout, VkImageLayout newLayout,
                                      VkPipelineStageFlags2KHR srcStage, VkAccessFlags2KHR srcAccess,
                                      VkPipelineStageFlags2KHR dstStage, VkAccessFlags2KHR dstAccess) {
    VkImageMemoryBarrier2KHR barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
    barrier.srcStageMask = srcStage;
    barrier.srcAccessMask = srcAccess;
    barrier.dstStageMask = dstStage;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
    return barrier;
}

// The filter's Y'CbCr matrix of a job side.
VkSamplerYcbcrModelConversion ModelOf(VkVaProcMatrix matrix) {
    switch (matrix) {
        case VkVaProcMatrix::BT709:
            return VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
        case VkVaProcMatrix::BT2020:
            return VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020;
        default:
            return VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
    }
}

// The image pool's key of a surface's own image: everything it is made from.
VkVaSurfaceImageKey ImageKeyOf(const vk::video::dec::SurfaceCreateInfo& info) {
    VkVaSurfaceImageKey key;
    key.format = static_cast<uint32_t>(info.format);
    key.extentWidth = info.extent.width;
    key.extentHeight = info.extent.height;
    key.usage = static_cast<uint32_t>(info.consumerUsage);
    key.exportHandleTypes = info.exportHandleTypes;
    key.drmFormatModifier = info.drmFormatModifier;
    key.familyCount = std::min<uint32_t>(info.queueFamilyIndexCount, 2);
    for (uint32_t i = 0; i < key.familyCount; i++) {
        key.families[i] = info.pQueueFamilyIndices[i];
    }
    return key;
}

class VkVaVulkanBackend final : public VkVaBackend {
   public:
    explicit VkVaVulkanBackend(VkVaDevice* device) : m_device(device) {
        for (const VkVaDecodeProbe& probe : device->probe.decode) {
            if (probe.result == VK_SUCCESS) {
                m_granularity.width = std::max(m_granularity.width, probe.pictureAccessGranularity.width);
                m_granularity.height = std::max(m_granularity.height, probe.pictureAccessGranularity.height);
                m_offsetAlignment = std::max<VkDeviceSize>(m_offsetAlignment, probe.minBitstreamBufferOffsetAlignment);
                m_sizeAlignment = std::max<VkDeviceSize>(m_sizeAlignment, probe.minBitstreamBufferSizeAlignment);
            }
        }
        // Closed until the first context (CreateContext).
        m_importCache->SetOpen(false);
        m_imagePool->SetOpen(false);
    }
    // vaTerminate: the surfaces are gone, and what they parked goes with the backend. A surface a call on
    // another thread still holds finds the caches closed and frees its import and image itself.
    ~VkVaVulkanBackend() override {
        m_importCache->SetOpen(false);
        m_imagePool->SetOpen(false);
    }

    const VkVaCapabilities& Capabilities() const override { return m_device->caps; }

    uint32_t SurfaceMemoryTypes(const VkVaProfileCaps& caps, uint32_t rtFormat) const override {
        const SurfaceFormat* format = FindSurfaceFormat(caps.FourccOf(rtFormat));
        if (!format || format->rgb) {
            return VA_SURFACE_ATTRIB_MEM_TYPE_VA;
        }
        return m_device->Surfaces(format->format).MemoryTypes(caps.entrypoint, m_device->LinearImport());
    }

    VAStatus CreateSurface(VkVaSurface& surface, const VkVaSurfaceRequest& request) override;
    VAStatus CreateContext(VkVaContext& context) override;
    VAStatus EndPicture(VkVaContext& context, const VkVaPicture& picture) override;
    VAStatus SyncSurface(VASurfaceID id, VkVaSurface& surface, uint64_t timeoutNs) override;
    VAStatus QuerySurfaceStatus(VASurfaceID id, VkVaSurface& surface, VASurfaceStatus* status) override;
    VAStatus QuerySurfaceError(VASurfaceID id, VkVaSurface& surface, VAStatus errorStatus, void** errorInfo) override;
    VAStatus ExportSurface(VASurfaceID id, VkVaSurface& surface, uint32_t memoryType, uint32_t flags, void* descriptor) override;
    VAStatus GetImage(VASurfaceID id, VkVaSurface& surface, int x, int y, uint32_t width, uint32_t height,
                      VkVaImage& image) override;
    VAStatus PutImage(VASurfaceID id, VkVaSurface& surface, VkVaImage& image, int srcX, int srcY, uint32_t width, uint32_t height,
                      int dstX, int dstY) override;
    VAStatus DeriveImage(VASurfaceID id, VkVaSurface& surface, VAImage* image, uint8_t** bytes,
                         std::shared_ptr<void>* holder) override;
    VAStatus MapDerived(VASurfaceID id, VkVaSurface& surface) override;
    VAStatus UnmapDerived(VASurfaceID id, VkVaSurface& surface) override;
    void DestroySurface(VASurfaceID id, VkVaSurface& surface) override;
    void DestroyContext(VAContextID id, VkVaContext& context) override;
    VAStatus CreateCodedBuffer(VkVaContext& context, VkVaBuffer& buffer) override {
        const VulkanContext* state = static_cast<const VulkanContext*>(context.backend.get());
        return ((state != nullptr) && state->encode) ? VkVaEncodeSession::CreateCodedBuffer(buffer)
                                                     : VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    VAStatus MapCodedBuffer(VkVaBuffer& buffer, void** segments) override {
        return VkVaEncodeSession::MapCodedBuffer(buffer, segments);
    }
    VAStatus SyncCodedBuffer(VkVaBuffer& buffer, uint64_t timeoutNs) override {
        return VkVaEncodeSession::SyncCodedBuffer(buffer, timeoutNs);
    }

   private:
    // vaEndPicture of an encode context: the session encodes from the target surface, and the encode
    // becomes the surface's last access.
    VAStatus EncodePicture(VulkanContext& state, const VkVaPicture& picture);
    // The decode context of a context's first picture: a parked stream the picture continues, or a
    // new one. A picture that starts a stream releases the parked streams of its profile.
    VAStatus StartDecode(VulkanContext& state, const std::vector<VkVaBufferView>& buffers);
    // The decode device surface of a VA surface, made at its first use.
    VAStatus AcquireSurface(VkVaSurface& surface, SurfaceId* id);
    // The decode device surface of a VA surface id, without making one; NoSurface for none.
    SurfaceId FindSurface(VASurfaceID id);
    // A legacy DRM_PRIME import (VASurfaceAttribExternalBuffers): the request's buffer, in the linear
    // layout its descriptor gives, imported as a Vulkan buffer the surface copies from; or the import of a
    // destroyed surface of the same dma-buf in the same layout, from the import cache.
    VAStatus ImportLinearSource(VulkanSurface& state, const VkVaSurface& surface, const VkVaSurfaceRequest& request);
    // Takes the image of an imported dma-buf from its exporter, with the picture the buffer holds.
    VAStatus AcquireImportedImage(SurfaceId id);
    // Copies a linear import's buffer into the surface's image, and fills the rows and columns the backend
    // adds beyond the surface's size from the picture's last row and column, as an upload does. The
    // client writes its buffer when it likes, so the copy runs before every GPU read of the surface.
    VAStatus LoadLinearSource(VkVaSurface& surface, SurfaceId id);
    // Copies a rectangle between a surface and the image's buffer (toImage: vaGetImage).
    VAStatus CopyImage(VkVaSurface& surface, VkVaImage& image, int surfaceX, int surfaceY, int imageX, int imageY, uint32_t width,
                       uint32_t height, bool toImage);
    // CopyImage for an RGB surface: an image whose pixels have the surface's byte order (RGBA or RGBX for an
    // R8G8B8A8 surface, BGRA or BGRX for a B8G8R8A8 one).
    VAStatus CopyRgbImage(VkVaSurface& surface, VkVaImage& image, int surfaceX, int surfaceY, int imageX, int imageY,
                          uint32_t width, uint32_t height, bool toImage);

    // Video processing (the file comment). A processing context's state, at vaCreateContext.
    VAStatus CreateProcContext(VulkanContext& state);
    // vaEndPicture of a processing context: the picture runs and completes.
    VAStatus ProcessPicture(VulkanContext& state, const VkVaPicture& picture);
    // An image of video processing of format and extent, in the undefined layout.
    VkResult CreateProcImage(VkFormat format, VkExtent2D extent, ProcImage* image);
    // The context's filter for key, made at its first use.
    VkResult ProcFilter(ProcState& proc, const ProcFilterKey& key, VulkanFilter** filter);
    // Copies a Y'CbCr surface's top-left extent into a processing image (toImage) or back. The copy waits on
    // the GPU for the surface's accesses and for waits, is recorded as the surface's last write, and *done
    // is its value on the copy timeline. The image is left in the general layout when it is written, and
    // read in it.
    VAStatus CopyProcSurface(VkVaSurface& surface, ProcImage& image, bool toImage, VkExtent2D extent,
                             const std::vector<vk::video::dec::SurfaceWait>& waits, vk::video::dec::SurfaceWait* done);
    // Records commands on the compute queue, submits them after waits and waits for them; *done is their value
    // on the context's timeline.
    VkResult RunCompute(ProcState& proc, const std::function<void(VkCommandBuffer)>& record,
                        const std::vector<vk::video::dec::SurfaceWait>& waits, vk::video::dec::SurfaceWait* done);
    // The device's VkDevice, created at the first surface or context (VkVaDevice::CreateDevice); a failure
    // is printed once.
    VAStatus CreateDevice() {
        std::string error;
        const VAStatus status = m_device->CreateDevice(&error);
        if ((status != VA_STATUS_SUCCESS) && !m_createFailurePrinted.exchange(true)) {
            fprintf(stderr, "vulkan_drv_video: %s\n", error.c_str());
        }
        return status;
    }
    // Copies the surface's whole extent into its derived host copy (toHost, waited for) or back
    // (submitted: the GPU work that uses the surface next waits for it).
    VAStatus CopyDerived(VkVaSurface& surface, SurfaceId id, DerivedCopy& copy, bool toHost);
    // The surface's derived host copy, read under its lock (DeriveImage makes it under the lock).
    static std::shared_ptr<DerivedCopy> DerivedOf(VulkanSurface& state) {
        std::lock_guard<std::mutex> lock(state.mutex);
        return state.derived;
    }
    VAStatus Lost(VkResult result) {
        if (result == VK_ERROR_DEVICE_LOST) {
            m_device->lost = true;
        }
        return VkVaStatusOf(result);
    }
    // A host-visible staging buffer of at least size bytes for an image copy: a kept one, or a new
    // one. Readbacks (toImage) prefer host-cached memory, which the host reads fast; uploads write
    // through any host-visible memory.
    VkResult AcquireStaging(VkDeviceSize size, bool readback, VkSharedBaseObj<VkBufferResource>& buffer);
    // The staging buffers kept between image copies: a copy that allocates, maps and faults in a new
    // buffer for every frame spends most of an encode's CPU time in the kernel. [0] uploads,
    // [1] readbacks; at most kMaxStagingBuffers each. Shared with the uploads in flight, which give their
    // buffer back when they complete, after the backend too.
    struct StagingPool {
        std::mutex mutex;
        std::vector<VkSharedBaseObj<VkBufferResource>> kept[2];
    };
    // Keeps a staging buffer whose copy completed for the next image copy.
    static void ReleaseStaging(StagingPool& pool, bool readback, VkSharedBaseObj<VkBufferResource>& buffer);

    VkVaDevice* const m_device;
    std::atomic<bool> m_createFailurePrinted{false};
    const Completion m_completion = CompletionMode();
    VkExtent2D m_granularity = {16, 16};
    VkDeviceSize m_offsetAlignment = 1;
    VkDeviceSize m_sizeAlignment = 1;
    std::mutex m_contextsMutex;
    std::vector<VulkanContext*> m_contexts;
    std::vector<ParkedStream> m_parked;  // oldest first
    // As many as the device's copies in flight.
    static constexpr size_t kMaxStagingBuffers = 8;
    const std::shared_ptr<StagingPool> m_stagingPool = std::make_shared<StagingPool>();
    // Video processing: one picture or RGB image copy at a time. The queue families its images are shared by,
    // each once; set at the first processing image.
    std::mutex m_procMutex;
    uint32_t m_procFamilies[2] = {};
    uint32_t m_procFamilyCount = 0;
    // What destroyed linear imports leave (the file comment). The surfaces they come from hold them too: a
    // surface may go after the backend. Their locks come after every other lock of the backend's, and neither
    // is taken under the other; nothing is freed under them.
    const std::shared_ptr<ImportCache> m_importCache = std::make_shared<ImportCache>(CacheCapacity("VULKAN_VA_IMPORT_CACHE", 8));
    const std::shared_ptr<ImagePool> m_imagePool = std::make_shared<ImagePool>(CacheCapacity("VULKAN_VA_IMAGE_POOL", 4));
    // The decode device surface a surface's own image is made as (AcquireSurface); families holds the
    // queue families info names.
    vk::video::dec::SurfaceCreateInfo OwnImageInfo(const VulkanSurface& state, uint32_t families[2]) const;
};

VkResult VkVaVulkanBackend::AcquireStaging(VkDeviceSize size, bool readback, VkSharedBaseObj<VkBufferResource>& buffer) {
    {
        std::lock_guard<std::mutex> lock(m_stagingPool->mutex);
        std::vector<VkSharedBaseObj<VkBufferResource>>& kept = m_stagingPool->kept[readback ? 1 : 0];
        auto best = kept.end();
        for (auto it = kept.begin(); it != kept.end(); ++it) {
            if (((*it)->GetMaxSize() >= size) && ((best == kept.end()) || ((*it)->GetMaxSize() < (*best)->GetMaxSize()))) {
                best = it;
            }
        }
        if (best != kept.end()) {
            buffer = *best;
            kept.erase(best);
            return VK_SUCCESS;
        }
    }
    const VkBufferUsageFlags usage = readback ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (readback && (VkBufferResource::Create(&m_device->vkDevCtx, usage, visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, size,
                                              buffer) == VK_SUCCESS)) {
        return VK_SUCCESS;
    }
    return VkBufferResource::Create(&m_device->vkDevCtx, usage, visible, size, buffer);
}

void VkVaVulkanBackend::ReleaseStaging(StagingPool& pool, bool readback, VkSharedBaseObj<VkBufferResource>& buffer) {
    std::lock_guard<std::mutex> lock(pool.mutex);
    std::vector<VkSharedBaseObj<VkBufferResource>>& kept = pool.kept[readback ? 1 : 0];
    if (kept.size() < kMaxStagingBuffers) {
        kept.push_back(buffer);
    }
    buffer = nullptr;
}

// DRM_PRIME_2 supplies a descriptor per surface (va_drmcommon.h). The image import and the
// duplicate for the surface's write fences must use the same object. The allocation may include padding.
bool Prime2ImportInfo(const VkVaSurfaceRequest& request, const SurfaceFormat& format, vk::video::dec::SurfaceImportInfo& info) {
    if (request.externalDescriptor == nullptr) {
        return false;
    }
    const auto& prime = static_cast<const VADRMPRIMESurfaceDescriptor*>(request.externalDescriptor)[request.externalIndex];
    // All supported imports are 4:2:0 Vulkan images with even pixel dimensions.
    if ((prime.fourcc != format.fourcc) || (prime.width < request.width) || (prime.height < request.height) ||
        (((prime.width | prime.height) & 1) != 0) || (prime.num_objects != 1) || (prime.objects[0].fd < 0)) {
        return false;
    }
    // The same two layer arrangements as ExportSurface. A composed layer can have additional
    // memory planes required by its modifier.
    const bool composed =
        (prime.num_layers == 1) && (prime.layers[0].drm_format == format.drmComposed) && (prime.layers[0].num_planes >= 2);
    const bool separate = (prime.num_layers == 2) && (prime.layers[0].drm_format == format.drmLuma) &&
                          (prime.layers[1].drm_format == format.drmChroma) && (prime.layers[0].num_planes == 1) &&
                          (prime.layers[1].num_planes == 1);
    if (!composed && !separate) {
        return false;
    }
    info.source = vk::video::dec::SurfaceImportInfo::Source::DmaBuf;
    info.format = format.format;
    info.extent = {prime.width, prime.height};
    info.fd = prime.objects[0].fd;
    info.drmFormatModifier = prime.objects[0].drm_format_modifier;
    info.allocationSize = prime.objects[0].size;
    info.planeCount = 0;
    for (uint32_t i = 0; i < prime.num_layers; i++) {
        const auto& layer = prime.layers[i];
        if ((layer.num_planes > std::size(layer.object_index)) ||
            (layer.num_planes > std::size(info.planeLayouts) - info.planeCount)) {
            return false;
        }
        for (uint32_t p = 0; p < layer.num_planes; p++) {
            if ((layer.object_index[p] != 0) || (layer.pitch[p] == 0) ||
                ((info.allocationSize != 0) && (layer.offset[p] >= info.allocationSize))) {
                return false;
            }
            info.planeLayouts[info.planeCount].offset = layer.offset[p];
            info.planeLayouts[info.planeCount].rowPitch = layer.pitch[p];
            info.planeCount++;
        }
    }
    return true;
}

VAStatus VkVaVulkanBackend::CreateSurface(VkVaSurface& surface, const VkVaSurfaceRequest& request) {
    const SurfaceFormat* format = FindSurfaceFormat(request.fourcc);
    if (format == nullptr) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    // A private image can serve an ordinary VA allocation, never a request for
    // external backing. Reject these before creating the logical device or taking an FD.
    const auto storage = m_device->Surfaces(format->format);
    const VAStatus supported = storage.CheckRequest(request, m_device->LinearImport() && !format->rgb);
    if (supported != VA_STATUS_SUCCESS) {
        return supported;
    }
    const VAStatus created = CreateDevice();
    if (created != VA_STATUS_SUCCESS) {
        return created;
    }
    auto state = std::make_unique<VulkanSurface>();
    state->device = m_device;
    state->format = format;
    // An RGB surface: the backend's own image, for video processing and the image copies.
    if (format->rgb) {
        if (request.memoryType != VA_SURFACE_ATTRIB_MEM_TYPE_VA) {
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
        state->extent = {request.width, request.height};
        state->rgb = std::make_unique<ProcImage>();
        std::lock_guard<std::mutex> lock(m_procMutex);
        const VkResult result = CreateProcImage(format->format, state->extent, state->rgb.get());
        if (result != VK_SUCCESS) {
            driver->Log(VkVaLogLevel::Error, "cannot allocate a %ux%u RGB surface (%d)\n", request.width, request.height, result);
            return Lost(result);
        }
        surface.backend = std::move(state);
        return VA_STATUS_SUCCESS;
    }
    // Whole macroblocks or coding blocks, and the device's picture access granularity: a client may
    // ask for the visible size of a stream whose coded size is larger (1080 rows for 1088).
    state->extent = {AlignUp(AlignUp(request.width, 16), m_granularity.width),
                     AlignUp(AlignUp(request.height, 16), m_granularity.height)};
    // Native and shared images can have different encode support at each bit depth.
    state->encodeInput = storage.encodeInput;
    if (request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        vk::video::dec::SurfaceImportInfo info;
        if (!Prime2ImportInfo(request, *format, info)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        info.consumerUsage = VkVaDevice::kConsumerUsage;
#if VKVA_SHARED_SURFACE_SYNC
        // A descriptor of the dma-buf of the driver's own: the client keeps and closes its descriptor.
        state->dmabufFd = dup(info.fd);
#endif
        // An encode input as a created surface is: encode usage, shared with the encode queue family. Every
        // imported surface is shared with the family of the copies when that is not the decode family.
        state->encodeInput =
            state->encodeInput &&
            m_device->ModifierSupports(info.format, info.drmFormatModifier,
                                       m_device->SurfaceUsage(info.format) | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR, true, true);
        if (state->encodeInput) {
            info.consumerUsage |= VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
        } else if (!m_device->ModifierSupports(info.format, info.drmFormatModifier, m_device->SurfaceUsage(info.format), false,
                                               true)) {
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
        uint32_t sharingFamilies[2];
        info.queueFamilyIndexCount = m_device->SurfaceSharingFamilies(state->encodeInput, sharingFamilies);
        info.pQueueFamilyIndices = (info.queueFamilyIndexCount > 0) ? sharingFamilies : nullptr;
        state->imported = true;
        const VkResult result = m_device->decodeDevice->ImportSurface(info, &state->id);
        if (result != VK_SUCCESS) {
            return Lost(result);
        }
        state->extent = info.extent;
        state->shared = true;
        const VAStatus acquired = AcquireImportedImage(state->id);
        if (acquired != VA_STATUS_SUCCESS) {
            return acquired;
        }
    } else if (request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) {
        state->imported = true;
        const VAStatus status = ImportLinearSource(*state, surface, request);
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
        // The surface's own image: a free one of its shape from the image pool, whichever buffer it held, or
        // one AcquireSurface makes at the first GPU use. A pooled image keeps its access state (layout, the
        // copies and encodes to wait for); contentVersion and the rest are the new surface's.
        if (m_imagePool->Capacity() > 0) {
            uint32_t families[2];
            const VkVaSurfaceImageKey imageKey = ImageKeyOf(OwnImageInfo(*state, families));
            PooledImage pooled;
            if (!m_device->lost && m_imagePool->Take(imageKey, &pooled)) {
                state->id = std::exchange(pooled.id, NoSurface);
            }
            state->imagePool = m_imagePool;
            state->imageKey = imageKey;
        }
        state->shared = true;
    } else if (request.memoryType != VA_SURFACE_ATTRIB_MEM_TYPE_VA) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    surface.backend = std::move(state);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::ImportLinearSource(VulkanSurface& state, const VkVaSurface& surface,
                                               const VkVaSurfaceRequest& request) {
    const auto* external = static_cast<const VASurfaceAttribExternalBuffers*>(request.externalDescriptor);
    if ((external == nullptr) || (external->buffers == nullptr) || (request.externalIndex >= external->num_buffers) ||
        (external->num_planes != 2) || (external->pixel_format != state.format->fourcc)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // A tiled buffer's descriptor names no layout the driver can read.
    if ((external->flags & VA_SURFACE_EXTBUF_DESC_ENABLE_TILING) != 0) {
        driver->Log(VkVaLogLevel::Warning, "vaCreateSurfaces: a tiled DRM_PRIME buffer is not supported\n");
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    // Both planes at the surface's size inside the buffer, in rows of whole texels, and offsets a transfer
    // queue's buffer copy takes (multiples of 4).
    const uint32_t bytes = state.format->bytesPerSample;
    const VkDeviceSize width = AlignUp(surface.width, 2);
    const VkDeviceSize height = AlignUp(surface.height, 2);
    for (uint32_t plane = 0; plane < 2; plane++) {
        const VkDeviceSize rows = (plane == 0) ? height : height / 2;
        const uint32_t texel = (plane == 0) ? bytes : 2 * bytes;
        if ((external->pitches[plane] < width * bytes) || ((external->pitches[plane] % texel) != 0) ||
            ((external->offsets[plane] % 4) != 0) ||
            (external->offsets[plane] + static_cast<VkDeviceSize>(external->pitches[plane]) * rows > external->data_size)) {
            driver->Log(VkVaLogLevel::Warning, "vaCreateSurfaces: DRM_PRIME plane %u (offset %u, pitch %u) does not fit\n", plane,
                        external->offsets[plane], external->pitches[plane]);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }

    const int clientFd = static_cast<int>(external->buffers[request.externalIndex]);
    // The import cache's key (VkVaLruCache.h): the dma-buf's identity and the layout the client describes.
    VkVaLinearImportKey key;
    struct stat dmabufStatus = {};
    const bool keyed = (m_importCache->Capacity() > 0) && (fstat(clientFd, &dmabufStatus) == 0);
    if (keyed) {
        key.device = static_cast<uint64_t>(dmabufStatus.st_dev);
        key.inode = static_cast<uint64_t>(dmabufStatus.st_ino);
        key.dataSize = external->data_size;
        for (uint32_t plane = 0; plane < 2; plane++) {
            key.offsets[plane] = external->offsets[plane];
            key.pitches[plane] = external->pitches[plane];
        }
        key.fourcc = state.format->fourcc;
        key.width = surface.width;
        key.height = surface.height;
        std::shared_ptr<VulkanSurface::LinearSource> cached;
        if (!m_device->lost && m_importCache->Take(key, &cached)) {
            state.linear = std::move(cached);
            state.importCache = m_importCache;
            state.importKey = key;
            return VA_STATUS_SUCCESS;
        }
    }

    VulkanDeviceContext& vkDevCtx = m_device->vkDevCtx;
    const VkDevice device = vkDevCtx.getDevice();
    auto source = std::make_shared<VulkanSurface::LinearSource>();
    VkExternalMemoryBufferCreateInfo externalInfo = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    externalInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo createInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    createInfo.pNext = &externalInfo;
    createInfo.size = external->data_size;
    createInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    createInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = vkDevCtx.CreateBuffer(device, &createInfo, nullptr, &source->buffer);
    if (result != VK_SUCCESS) {
        return Lost(result);
    }
    // The dma-buf's own size: the import takes the whole buffer, which holds at least the planes.
    const off_t bufferSize = lseek(clientFd, 0, SEEK_END);
    if ((bufferSize < 0) || (static_cast<VkDeviceSize>(bufferSize) < external->data_size)) {
        driver->Log(VkVaLogLevel::Warning, "vaCreateSurfaces: the DRM_PRIME buffer is smaller than its descriptor says\n");
        vkDevCtx.DestroyBuffer(device, source->buffer, nullptr);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VkMemoryRequirements requirements = {};
    vkDevCtx.GetBufferMemoryRequirements(device, source->buffer, &requirements);
    VkMemoryFdPropertiesKHR fdProperties = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    result = vkDevCtx.GetMemoryFdPropertiesKHR(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, clientFd, &fdProperties);
    const uint32_t memoryTypes = requirements.memoryTypeBits & fdProperties.memoryTypeBits;
    uint32_t memoryTypeIndex = UINT32_MAX;
    for (uint32_t i = 0; (result == VK_SUCCESS) && (requirements.size <= static_cast<VkDeviceSize>(bufferSize)) && (i < 32); i++) {
        if ((memoryTypes & (1u << i)) != 0) {
            memoryTypeIndex = i;
            break;
        }
    }
    // The memory takes the duplicate when the allocation succeeds; the client keeps its own fd.
    const int fd = (memoryTypeIndex != UINT32_MAX) ? dup(clientFd) : -1;
    if (fd < 0) {
        driver->Log(VkVaLogLevel::Warning, "vaCreateSurfaces: no memory type takes the DRM_PRIME buffer (%d)\n", result);
        vkDevCtx.DestroyBuffer(device, source->buffer, nullptr);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VkImportMemoryFdInfoKHR importInfo = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    importInfo.fd = fd;
    VkMemoryAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocateInfo.pNext = &importInfo;
    allocateInfo.allocationSize = static_cast<VkDeviceSize>(bufferSize);
    allocateInfo.memoryTypeIndex = memoryTypeIndex;
    result = vkDevCtx.AllocateMemory(device, &allocateInfo, nullptr, &source->memory);
    if (result != VK_SUCCESS) {
        close(fd);
        vkDevCtx.DestroyBuffer(device, source->buffer, nullptr);
        driver->Log(VkVaLogLevel::Warning, "vaCreateSurfaces: the DRM_PRIME import was refused (%d)\n", result);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    result = vkDevCtx.BindBufferMemory(device, source->buffer, source->memory, 0);
    if (result != VK_SUCCESS) {
        vkDevCtx.FreeMemory(device, source->memory, nullptr);
        vkDevCtx.DestroyBuffer(device, source->buffer, nullptr);
        return Lost(result);
    }
    for (uint32_t plane = 0; plane < 2; plane++) {
        source->offsets[plane] = external->offsets[plane];
        source->pitches[plane] = external->pitches[plane];
    }
    source->device = m_device;
    if (keyed) {
        source->dmabuf = dup(clientFd);
        if (source->dmabuf >= 0) {
            state.importCache = m_importCache;
            state.importKey = key;
        }
    }
    state.linear = std::move(source);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::LoadLinearSource(VkVaSurface& surface, SurfaceId id) {
    VulkanSurface* state = StateOf(surface);
    // The copy changes the surface's layout, a write: it waits on the GPU for the surface's last write
    // and every read since, and is recorded as its last write.
    vk::video::dec::SurfaceAccess access;
    if (m_device->decodeDevice->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &access) != VK_SUCCESS) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    const VulkanSurface::LinearSource& source = *state->linear;
    const uint32_t bytes = state->format->bytesPerSample;
    const uint32_t width = AlignUp(surface.width, 2);
    const uint32_t height = AlignUp(surface.height, 2);
    const uint32_t paddedWidth = std::min(AlignUp(width, m_granularity.width), state->extent.width);
    const uint32_t paddedHeight = std::min(AlignUp(height, m_granularity.height), state->extent.height);
    const VkImageLayout layout = access.layout;
    const VkImage image = access.image;
    const uint32_t layer = access.arrayLayer;
    uint64_t copyValue = 0;
    const VkImageAspectFlagBits aspects[2] = {VK_IMAGE_ASPECT_PLANE_0_BIT, VK_IMAGE_ASPECT_PLANE_1_BIT};
    // The copy completes on the GPU: the GPU work that reads the surface next (the encode) waits for it,
    // the host does not. The client's buffer, the surface's image and the timelines the copy waits on stay
    // with the copy until it completes.
    const VkResult result = m_device->SubmitCommands(
        [&](VkCommandBuffer commandBuffer) {
            // The image in the general layout for all the copies: the padding copies read and write it.
            VkImageMemoryBarrier2KHR barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
            barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT_KHR | VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
            barrier.oldLayout = layout;
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
            VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);

            VkBufferImageCopy regions[2] = {};
            for (uint32_t plane = 0; plane < 2; plane++) {
                const uint32_t texel = (plane == 0) ? bytes : 2 * bytes;
                regions[plane].bufferOffset = source.offsets[plane];
                regions[plane].bufferRowLength = source.pitches[plane] / texel;
                regions[plane].imageSubresource = {static_cast<VkImageAspectFlags>(aspects[plane]), 0, layer, 1};
                regions[plane].imageExtent = {(plane == 0) ? width : width / 2, (plane == 0) ? height : height / 2, 1};
            }
            m_device->vkDevCtx.CmdCopyBufferToImage(commandBuffer, source.buffer, image, VK_IMAGE_LAYOUT_GENERAL, 2, regions);

            // The padding: the last column copied to the right, then the last row, now as wide as the padding
            // reaches, copied below.
            const auto between = [&]() {
                barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
                barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
                barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
            };
            std::vector<VkImageCopy> copies;
            for (uint32_t plane = 0; plane < 2; plane++) {
                const uint32_t divisor = (plane == 0) ? 1 : 2;
                for (uint32_t x = width / divisor; x < paddedWidth / divisor; x++) {
                    VkImageCopy copy = {};
                    copy.srcSubresource = {static_cast<VkImageAspectFlags>(aspects[plane]), 0, layer, 1};
                    copy.dstSubresource = copy.srcSubresource;
                    copy.srcOffset = {static_cast<int32_t>(width / divisor - 1), 0, 0};
                    copy.dstOffset = {static_cast<int32_t>(x), 0, 0};
                    copy.extent = {1, height / divisor, 1};
                    copies.push_back(copy);
                }
            }
            if (!copies.empty()) {
                between();
                m_device->vkDevCtx.CmdCopyImage(commandBuffer, image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL,
                                                static_cast<uint32_t>(copies.size()), copies.data());
            }
            copies.clear();
            for (uint32_t plane = 0; plane < 2; plane++) {
                const uint32_t divisor = (plane == 0) ? 1 : 2;
                for (uint32_t y = height / divisor; y < paddedHeight / divisor; y++) {
                    VkImageCopy copy = {};
                    copy.srcSubresource = {static_cast<VkImageAspectFlags>(aspects[plane]), 0, layer, 1};
                    copy.dstSubresource = copy.srcSubresource;
                    copy.srcOffset = {0, static_cast<int32_t>(height / divisor - 1), 0};
                    copy.dstOffset = {0, static_cast<int32_t>(y), 0};
                    copy.extent = {paddedWidth / divisor, 1, 1};
                    copies.push_back(copy);
                }
            }
            if (!copies.empty()) {
                between();
                m_device->vkDevCtx.CmdCopyImage(commandBuffer, image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL,
                                                static_cast<uint32_t>(copies.size()), copies.data());
            }

            // Back to the layout the decode contexts know the surface in; a surface no GPU work used yet stays
            // in the general layout, which they take as any other.
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
            barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
            barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.newLayout = (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : VK_IMAGE_LAYOUT_GENERAL;
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
        },
        access, [linear = state->linear, held = m_device->decodeDevice->FindSurface(id), waits = access.waits]() {}, &copyValue);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the copy of an imported linear surface failed (%d)\n", result);
        return Lost(result);
    }
    m_device->decodeDevice->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write,
                                             (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : VK_IMAGE_LAYOUT_GENERAL,
                                             m_device->copyTimeline, copyValue);
    return VA_STATUS_SUCCESS;
}

// The image of an imported dma-buf is new, so its layout is VK_IMAGE_LAYOUT_UNDEFINED, and a transition
// from that layout may discard what the memory holds: the exporter's picture, which the exporter still
// reads. The image is taken from the exporter instead, with an ownership transfer from the foreign queue
// family (the external one without VK_EXT_queue_family_foreign) that names VK_IMAGE_LAYOUT_GENERAL as its
// old and new layout: the layout an image is in while another API uses its memory
// (VK_KHR_external_memory). The surface's record starts with this transfer as its last write, in GENERAL,
// so every later transition keeps the picture and waits for the transfer on the GPU.
VAStatus VkVaVulkanBackend::AcquireImportedImage(SurfaceId id) {
    vk::video::dec::SurfaceAccess access;
    VkResult result = m_device->decodeDevice->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &access);
    if (result != VK_SUCCESS) {
        return Lost(result);
    }
    const bool foreign = m_device->vkDevCtx.FindDeviceExtension(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) != nullptr;
    const auto record = [&](VkCommandBuffer commandBuffer) {
        VkImageMemoryBarrier2KHR barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE_KHR;
        barrier.srcAccessMask = VK_ACCESS_2_NONE_KHR;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
        // An image shared by several queue families has no owning family to name.
        barrier.dstQueueFamilyIndex =
            (access.sharingMode == VK_SHARING_MODE_CONCURRENT) ? VK_QUEUE_FAMILY_IGNORED : m_device->CommandFamily();
        barrier.image = access.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, access.arrayLayer, 1};
        VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
    };
    // The image stays with the transfer until it completes.
    uint64_t value = 0;
    result = m_device->SubmitCommands(
        record, access, [image = m_device->decodeDevice->FindSurface(id)]() {}, &value);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the imported surface could not be taken from its exporter (%d)\n", result);
        return Lost(result);
    }
    m_device->decodeDevice->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, VK_IMAGE_LAYOUT_GENERAL,
                                             m_device->copyTimeline, value);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::AcquireSurface(VkVaSurface& surface, SurfaceId* id) {
    VulkanSurface* state = StateOf(surface);
    // An RGB surface is no surface of the decode device: no decode, encode or export uses it.
    if (state->rgb) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->id == NoSurface) {
        if (m_device->lost) {
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        uint32_t sharingFamilies[2];
        const vk::video::dec::SurfaceCreateInfo info = OwnImageInfo(*state, sharingFamilies);
        const VkResult result = m_device->decodeDevice->CreateSurfaces(info, 1, &state->id);
        if (result != VK_SUCCESS) {
            state->id = NoSurface;
            driver->Log(VkVaLogLevel::Error, "cannot allocate a %ux%u surface (%d)\n", info.extent.width, info.extent.height,
                        result);
            return Lost(result);
        }
    }
    *id = state->id;
    return VA_STATUS_SUCCESS;
}

vk::video::dec::SurfaceCreateInfo VkVaVulkanBackend::OwnImageInfo(const VulkanSurface& state, uint32_t families[2]) const {
    vk::video::dec::SurfaceCreateInfo info;
    info.format = state.format->format;
    info.extent = state.extent;
    info.consumerUsage = VkVaDevice::kConsumerUsage;
    // A surface an encode can read is shared with the encode queue family, and every surface with the
    // family of the copies when that is not the decode family: they use it with no queue family
    // ownership transfer.
    if (state.encodeInput) {
        info.consumerUsage |= VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
    }
    info.queueFamilyIndexCount = m_device->SurfaceSharingFamilies(state.encodeInput, families);
    info.pQueueFamilyIndices = (info.queueFamilyIndexCount > 0) ? families : nullptr;
    if (const auto modifier = m_device->Surfaces(info.format).modifier) {
        info.drmFormatModifier = *modifier;
        info.exportHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    }
    return info;
}

SurfaceId VkVaVulkanBackend::FindSurface(VASurfaceID id) {
    const std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(id);
    if (!surface) {
        return NoSurface;
    }
    VulkanSurface* state = StateOf(*surface);
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->id;
}

VAStatus VkVaVulkanBackend::CreateContext(VkVaContext& context) {
    const VAStatus created = CreateDevice();
    if (created != VA_STATUS_SUCCESS) {
        return created;
    }
    const VAEntrypoint entrypoint = context.config->entrypoint;
    auto state = std::make_unique<VulkanContext>();
    state->profile = context.config->profile;
    if ((entrypoint == VAEntrypointEncSlice) || (entrypoint == VAEntrypointEncSliceLP)) {
        const VAStatus status = VkVaEncodeSession::Create(&m_device->vkDevCtx, context, &state->encode);
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
        if (m_device->decodeDevice->CreateTimeline(state->encodeTimeline) != VK_SUCCESS) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
    } else if (entrypoint == VAEntrypointVideoProc) {
        const VAStatus status = CreateProcContext(*state);
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
    } else if (entrypoint != VAEntrypointVLD) {
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    } else {
        state->translator = VkVaDecodeTranslator::Create(context.config->profile);
        if (!state->translator) {
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_contextsMutex);
        m_contexts.push_back(state.get());
        m_importCache->SetOpen(true);
        m_imagePool->SetOpen(true);
    }
    context.backend = std::move(state);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::StartDecode(VulkanContext& state, const std::vector<VkVaBufferView>& buffers) {
    if (ParksStreams(state.profile)) {
        std::vector<ParkedStream> released;
        {
            std::lock_guard<std::mutex> lock(m_contextsMutex);
            const bool starts = StartsStream(state.profile, buffers);
            for (auto parked = m_parked.rbegin(); parked != m_parked.rend(); ++parked) {
                if ((parked->profile == state.profile) && !starts && !state.decodeContext) {
                    state.translator = std::move(parked->translator);
                    state.decodeContext = parked->decodeContext;
                    state.configured = parked->configured;
                    state.format = parked->format;
                    state.sessionExtent = parked->sessionExtent;
                    m_parked.erase(std::next(parked).base());
                    break;
                }
            }
            // The other streams of the profile are not continued: a picture adopts the newest.
            for (auto parked = m_parked.begin(); parked != m_parked.end();) {
                if (parked->profile == state.profile) {
                    released.push_back(std::move(*parked));
                    parked = m_parked.erase(parked);
                } else {
                    ++parked;
                }
            }
        }
        if (state.decodeContext) {
            driver->Log(VkVaLogLevel::Info, "the context continues the decode of a destroyed context of its profile\n");
            return VA_STATUS_SUCCESS;
        }
    }
    vk::video::dec::DecodeContextCreateInfo info;
    info.queueIndex = m_device->vkDevCtx.GetVideoDecodeDefaultQueueIndex();
    // The pictures go round robin over every decode queue, so concurrent contexts, in this process and
    // in others, share every decode engine instead of all running on the first.
    info.hwLoadBalancing = HwLoadBalancing();
    const VkResult result = m_device->decodeDevice->CreateContext(info, state.decodeContext);
    return (result == VK_SUCCESS) ? VA_STATUS_SUCCESS : Lost(result);
}

VAStatus VkVaVulkanBackend::EncodePicture(VulkanContext& state, const VkVaPicture& picture) {
    const std::shared_ptr<VkVaSurface> target = driver->surfaces.Find(picture.target);
    // An imported dma-buf whose modifier the device does not import for encode is no encode input.
    if (!target || !StateOf(*target)->encodeInput) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    SurfaceId id = NoSurface;
    VAStatus status = AcquireSurface(*target, &id);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    // An imported linear surface: the client's buffer, copied into the surface's image for this encode.
    if (StateOf(*target)->linear && ((status = LoadLinearSource(*target, id)) != VA_STATUS_SUCCESS)) {
        return status;
    }
    // The surface as the encode reads it: its image in the layout of its last access. The encode moves
    // it to the encode source layout, a write: it waits on the GPU for the surface's last write and
    // every read since. The surface is shared with the encode queue family (AcquireSurface,
    // CreateSurface), so the encode reads it with no ownership transfer.
    vk::video::dec::SurfaceAccess access;
    if (m_device->decodeDevice->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &access) != VK_SUCCESS) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    vk::video::enc::EncodeInputPicture input;
    input.image = access.image;
    input.view = access.view;
    input.baseArrayLayer = access.arrayLayer;
    input.layout = access.layout;
    for (const vk::video::dec::SurfaceWait& wait : access.waits) {
        input.waits.push_back({wait.timeline->Semaphore(), wait.value});
    }
    // A refused picture does not signal its value; the timeline skips it.
    input.signalSemaphore = state.encodeTimeline->Semaphore();
    input.signalValue = ++state.encodeTimelineValue;
    // The encode context holds the surface and the timelines it waits on until the encode completes, so
    // a surface the client destroys while the encode reads it keeps its image until then, and no
    // semaphore the encode waits on is destroyed before it.
    struct InputHold {
        std::shared_ptr<vk::video::dec::DecodeSurface> surface;
        std::vector<vk::video::dec::SurfaceWait> waits;
    };
    input.holder = std::make_shared<InputHold>(InputHold{m_device->decodeDevice->FindSurface(id), access.waits});
    vk::video::enc::EncodeSubmission submission;
    VkResult result = VK_SUCCESS;
    status = state.encode->EndPicture(*driver, picture, input, &submission, &result);
    if (status != VA_STATUS_SUCCESS) {
        return (result == VK_ERROR_DEVICE_LOST) ? Lost(result) : status;
    }
    // The encode is the surface's last write (its layout transition): a decode that reads or writes it,
    // an upload and vaSyncSurface wait for the encode. The surface holds the context's timeline, which
    // outlives the context.
    m_device->decodeDevice->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR,
                                             state.encodeTimeline, input.signalValue);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::EndPicture(VkVaContext& context, const VkVaPicture& picture) {
    VulkanContext* state = static_cast<VulkanContext*>(context.backend.get());
    if (m_device->lost) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (state->encode) {
        return EncodePicture(*state, picture);
    }
    if (state->proc) {
        return ProcessPicture(*state, picture);
    }
    std::vector<VkVaBufferView> buffers;
    buffers.reserve(picture.buffers.size());
    for (const std::shared_ptr<VkVaBuffer>& buffer : picture.buffers) {
        buffers.push_back({buffer->type, buffer->elementSize, buffer->numElements, buffer->data.data(), buffer->Size()});
    }
    if (!state->decodeContext) {
        const VAStatus status = StartDecode(*state, buffers);
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
    }
    std::shared_ptr<VkVaSurface> target = driver->surfaces.Find(picture.target);
    if (!target) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    auto job = std::make_unique<VkVaDecodeJob>();
    VAStatus status = state->translator->Translate(picture.target, {target->width, target->height}, buffers, job.get());
    if (status != VA_STATUS_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "picture %llu of the context cannot be translated (0x%x)\n",
                    static_cast<unsigned long long>(context.pictureCount), status);
        return status;
    }
    vk::video::dec::DecodePacket& packet = job->packet;

    // AV1 film grain writes the reconstruction (current_frame) and a separate display image.
    // Accept a begin target on either VA surface. Keep both VA objects alive
    // through submission and completion publication, including their dma-buf descriptors.
    const VASurfaceID outputSurface = packet.picture.output;
    const VASurfaceID targetSurface = (outputSurface == NoSurface) ? picture.target : packet.picture.target;
    std::shared_ptr<VkVaSurface> output;
    if (outputSurface != NoSurface) {
        if (picture.target == outputSurface) {
            output = std::move(target);
            target = driver->surfaces.Find(targetSurface);
        } else if (picture.target == targetSurface) {
            output = driver->surfaces.Find(outputSurface);
        }
        if (!target || !output || (output == target)) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }

    // The VA surfaces of the packet as surfaces of the decode device.
    SurfaceId targetId = NoSurface;
    if ((status = AcquireSurface(*target, &targetId)) != VA_STATUS_SUCCESS) {
        return status;
    }
    // A picture the device does not decode at its size is refused: an AV1 or VP9 frame changes size
    // without a new configuration, which would check it.
    const VkExtent2D pictureExtent = job->format.codedExtent;
    const VkVaDecodeProbe* sizes = VkVaFindProbe(m_device->probe, context.config->profile, job->format.lumaBitDepth);
    if ((sizes != nullptr) &&
        ((pictureExtent.width < sizes->minCodedExtent.width) || (pictureExtent.height < sizes->minCodedExtent.height) ||
         (pictureExtent.width > sizes->maxCodedExtent.width) || (pictureExtent.height > sizes->maxCodedExtent.height))) {
        driver->Log(VkVaLogLevel::Error, "picture %llu is %ux%u, the device decodes %ux%u to %ux%u\n",
                    static_cast<unsigned long long>(context.pictureCount), pictureExtent.width, pictureExtent.height,
                    sizes->minCodedExtent.width, sizes->minCodedExtent.height, sizes->maxCodedExtent.width,
                    sizes->maxCodedExtent.height);
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    // A surface the picture writes or reads has the picture's bit depth and holds its size; another is
    // refused with an invalid parameter, as Mesa refuses an AV1 frame larger than its surface: the
    // decode would write past the image. FFmpeg keeps its surfaces when an AV1
    // sequence header raises the frame size, and Chromium configures H.265 Main 10 with 8-bit
    // surfaces.
    const auto usable = [&](VkVaSurface& surface, VASurfaceID id, bool written) -> VAStatus {
        const VulkanSurface* state = StateOf(surface);
        // A decode writes the surface's image, which the client of an imported linear surface never reads.
        if (state->linear) {
            driver->Log(VkVaLogLevel::Error, "picture %llu: surface %#x is an imported linear buffer, which decodes do not use\n",
                        static_cast<unsigned long long>(context.pictureCount), id);
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        if (state->format->bitDepth != job->format.lumaBitDepth) {
            driver->Log(VkVaLogLevel::Error, "picture %llu has bit depth flag 0x%x, its surface %#x 0x%x\n",
                        static_cast<unsigned long long>(context.pictureCount), job->format.lumaBitDepth, id,
                        state->format->bitDepth);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (written && ((pictureExtent.width > state->extent.width) || (pictureExtent.height > state->extent.height))) {
            driver->Log(VkVaLogLevel::Error, "picture %llu is %ux%u, its surface %#x is %ux%u\n",
                        static_cast<unsigned long long>(context.pictureCount), pictureExtent.width, pictureExtent.height, id,
                        surface.width, surface.height);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        return VA_STATUS_SUCCESS;
    };
    if ((status = usable(*target, targetSurface, true)) != VA_STATUS_SUCCESS) {
        return status;
    }
    packet.picture.target = targetId;
    StateOf(*target)->contentVersion++;
    if (output) {
        SurfaceId outputId = NoSurface;
        if ((status = AcquireSurface(*output, &outputId)) != VA_STATUS_SUCCESS) {
            return status;
        }
        if ((status = usable(*output, outputSurface, true)) != VA_STATUS_SUCCESS) {
            return status;
        }
        packet.picture.output = outputId;
        StateOf(*output)->contentVersion++;
    }
    for (uint32_t i = 0; i < packet.referenceCount; i++) {
        VvsDpbMapEntry& entry = packet.references[i];
        if (entry.surface == VVS_DPB_MAP_NO_SURFACE) {
            continue;
        }
        const std::shared_ptr<VkVaSurface> reference = driver->surfaces.Find(entry.surface);
        if (reference && ((status = usable(*reference, entry.surface, false)) != VA_STATUS_SUCCESS)) {
            return status;
        }
        // A reference the application destroyed, or never had written, has no picture.
        entry.surface = FindSurface(entry.surface);
        if (entry.surface == NoSurface) {
            entry.surface = VVS_DPB_MAP_NO_SURFACE;
            entry.flags |= VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT;
        }
    }

    // An AV1 or VP9 picture decodes from the references it names: one that names a reference frame
    // with no picture (a surface the application destroyed, or never had decoded) is refused, not
    // decoded from whatever the slot holds.
    if (ParksStreams(state->profile)) {
        for (uint32_t name = 0; name < VVS_DPB_MAP_MAX_REFERENCE_NAMES; name++) {
            const int8_t entry = packet.names.referenceNameEntries[name];
            if ((entry >= 0) && ((static_cast<uint32_t>(entry) >= packet.referenceCount) ||
                                 (packet.references[entry].surface == VVS_DPB_MAP_NO_SURFACE))) {
                driver->Log(VkVaLogLevel::Error, "picture %llu names reference frame %d, which holds no picture\n",
                            static_cast<unsigned long long>(context.pictureCount), entry);
                return VA_STATUS_ERROR_INVALID_SURFACE;
            }
        }
    }

    if (!state->configured || !SameSequence(state->profile, state->format, job->format) ||
        !Fits(job->format.codedExtent, state->sessionExtent)) {
        job->format.sequenceUpdate = state->configured;
        // The session's DPB slots: the stream's count where VA gives it (H.264's num_ref_frames + 1), at
        // most the device's; every slot the device has where it does not (H.265, whose VA picture
        // parameters carry no sps_max_dec_pic_buffering; VP9 and AV1). The context's format keeps the
        // translator's count, which SameSequence compares.
        vk::video::dec::DecodeFormat session = job->format;
        const VkVaDecodeProbe* probe = VkVaFindProbe(m_device->probe, context.config->profile, job->format.lumaBitDepth);
        const uint32_t deviceSlots = (probe != nullptr) ? probe->maxDpbSlots : 16;
        session.dpbSlotCount = (session.dpbSlotCount == 0) ? deviceSlots : std::min(session.dpbSlotCount, deviceSlots);
        vk::video::dec::ConfigureResult configured;
        const VkResult result = state->decodeContext->Configure(session, &configured);
        if (result != VK_SUCCESS) {
            driver->Log(VkVaLogLevel::Error, "the decode session for %ux%u was refused (%d)\n", job->format.codedExtent.width,
                        job->format.codedExtent.height, result);
            return (result == VK_ERROR_DEVICE_LOST) ? Lost(result) : VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        }
        state->format = job->format;
        state->sessionExtent = configured.sessionMaxCodedExtent;
        state->configured = true;
    }

    // The bytes, padded with zeros to the device's size alignment: zeros never form a start code.
    VkVideoDecoder* decoder = static_cast<VkVideoDecoder*>(state->decodeContext.get());
    const VkDeviceSize size =
        std::max<VkDeviceSize>((job->bytes.size() + m_sizeAlignment - 1) / m_sizeAlignment * m_sizeAlignment, 1);
    VkSharedBaseObj<VulkanBitstreamBuffer> bitstream;
    if ((decoder->GetBitstreamBuffer(size, m_offsetAlignment, m_sizeAlignment, job->bytes.data(), job->bytes.size(), bitstream) <
         size) ||
        !bitstream) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (size > job->bytes.size()) {
        bitstream->MemsetData(0, job->bytes.size(), size - job->bytes.size());
    }
    packet.bitstream.buffer = bitstream;

    vk::video::dec::SubmitResult submitted;
    const VkResult result = state->decodeContext->SubmitPicture(packet, &submitted);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the decode of picture %llu was refused (%d)\n",
                    static_cast<unsigned long long>(context.pictureCount), result);
        return (result == VK_ERROR_DEVICE_LOST) ? Lost(result) : VA_STATUS_ERROR_DECODING_ERROR;
    }
    // SubmitPicture records the same writer (timeline, value and status) on both images.
    // One wait covers the picture. A sync file for that writer must reach every shared dma-buf.
    const bool targetShared = StateOf(*target)->shared;
    const bool outputShared = output && StateOf(*output)->shared;
    const uint32_t mode = context.config->sharedSurfaceSync;
    bool wait = (targetShared || outputShared) && (mode == VKVA_SHARED_SURFACE_SYNC_END_PICTURE);
#if VKVA_SHARED_SURFACE_SYNC
    if ((targetShared || outputShared) && (mode == VKVA_SHARED_SURFACE_SYNC_DMABUF_FENCE)) {
        int fds[2];
        uint32_t count = 0;
        const auto collect = [&](VkVaSurface& surface) {
            VulkanSurface* state = StateOf(surface);
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->dmabufFd < 0) {
                wait = true;
            } else {
                fds[count++] = state->dmabufFd;
            }
        };
        if (targetShared) {
            collect(*target);
        }
        if (outputShared) {
            collect(*output);
        }
        if (count != 0) {
            vk::video::dec::SurfaceAccess access;
            VkResult fenced = m_device->decodeDevice->GetSurfaceAccess(targetId, vk::video::dec::SurfaceAccessKind::Read, &access);
            if (fenced == VK_SUCCESS) {
                fenced = m_device->AddDmaBufFence(access, fds, count);
            }
            if (fenced == VK_ERROR_DEVICE_LOST) {
                return Lost(fenced);
            }
            wait = wait || (fenced != VK_SUCCESS);
        }
        if (wait) {
            driver->Log(VkVaLogLevel::Warning, "picture %llu: could not fence every shared decode surface\n",
                        static_cast<unsigned long long>(context.pictureCount));
            // VULKAN_VA_ASYNC=1 forbids the fallback wait. The client cannot use the dma-buf safely.
            if (m_completion == Completion::NoDecode) {
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
        }
    }
#endif
    if ((m_completion == Completion::EveryDecode) || ((m_completion == Completion::SharedSurfaces) && wait)) {
        return SyncSurface(targetSurface, *target, 10ull * 1000 * 1000 * 1000);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::SyncSurface(VASurfaceID, VkVaSurface& surface, uint64_t timeoutNs) {
    const SurfaceId id = StateOf(surface)->id;
    if (id == NoSurface) {
        return VA_STATUS_SUCCESS;
    }
    const VkResult result = m_device->decodeDevice->WaitSurface(id, timeoutNs);
    if (result == VK_TIMEOUT) {
        return VA_STATUS_ERROR_TIMEDOUT;
    }
    if (result == VK_ERROR_DEVICE_LOST) {
        return Lost(result);
    }
    return (result == VK_SUCCESS) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR;
}

VAStatus VkVaVulkanBackend::QuerySurfaceStatus(VASurfaceID, VkVaSurface& surface, VASurfaceStatus* status) {
    *status = VASurfaceReady;
    const SurfaceId id = StateOf(surface)->id;
    if (id == NoSurface) {
        return VA_STATUS_SUCCESS;
    }
    vk::video::dec::SurfaceStatus surfaceStatus;
    const VkResult result = m_device->decodeDevice->QuerySurface(id, &surfaceStatus);
    if (result != VK_SUCCESS) {
        return Lost(result);
    }
    *status = surfaceStatus.busy ? VASurfaceRendering : VASurfaceReady;
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::QuerySurfaceError(VASurfaceID, VkVaSurface& surface, VAStatus errorStatus, void** errorInfo) {
    if (errorStatus != VA_STATUS_ERROR_DECODING_ERROR) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VulkanSurface* state = StateOf(surface);
    vk::video::dec::SurfaceStatus surfaceStatus;
    if ((state->id != NoSurface) && (m_device->decodeDevice->QuerySurface(state->id, &surfaceStatus) != VK_SUCCESS)) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    uint32_t entry = 0;
    if ((state->id != NoSurface) && (surfaceStatus.decodeResult != VK_SUCCESS)) {
        // Vulkan reports a picture's status, not its macroblocks: one entry covers the picture.
        const uint32_t macroblocks = (state->extent.width / 16) * (state->extent.height / 16);
        state->errors[entry].status = 1;
        state->errors[entry].start_mb = 0;
        state->errors[entry].end_mb = (macroblocks > 0) ? macroblocks - 1 : 0;
        state->errors[entry].decode_error_type = VADecodeMBError;
        state->errors[entry].num_mb = macroblocks;
        entry++;
    }
    state->errors[entry] = {};
    state->errors[entry].status = -1;
    *errorInfo = state->errors;
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::ExportSurface(VASurfaceID, VkVaSurface& surface, uint32_t memoryType, uint32_t flags,
                                          void* descriptor) {
    if (memoryType != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    // An imported linear surface is the client's own buffer: there is no other one to hand out.
    if (StateOf(surface)->linear) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    // A private surface has no external allocation, even before its first GPU use.
    if (!m_device->Surfaces(StateOf(surface)->format->format).modifier) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    const bool separate = (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) != 0;
    const bool composed = (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) != 0;
    if (separate == composed) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    SurfaceId id = NoSurface;
    VAStatus status = AcquireSurface(surface, &id);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    vk::video::dec::SurfaceExportInfo exported;
    const VkResult result = m_device->decodeDevice->ExportSurface(id, &exported);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the surface cannot be exported (%d)\n", result);
        return (result == VK_ERROR_FEATURE_NOT_PRESENT) ? VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE : Lost(result);
    }
    // From now on the client may read the surface's dma-buf with no VA call: later decodes into it complete
    // as the configuration chooses (va_vulkan.h). A decode the client submitted before the export it
    // synchronizes itself (vaSyncSurface before vaExportSurfaceHandle, as libva asks and as Chromium and
    // FFmpeg do).
    VulkanSurface* exportedState = StateOf(surface);
    std::lock_guard<std::mutex> lock(exportedState->mutex);
#if VKVA_SHARED_SURFACE_SYNC
    if (exportedState->dmabufFd < 0) {
        // The client owns and closes the descriptor it gets; the driver keeps one of its own.
        exportedState->dmabufFd = dup(exported.fd);
    }
#endif
    exportedState->shared = true;
    if (exported.planeCount < 2) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    const SurfaceFormat& format = *StateOf(surface)->format;
    auto* prime = static_cast<VADRMPRIMESurfaceDescriptor*>(descriptor);
    *prime = {};
    prime->fourcc = format.fourcc;
    prime->width = surface.width;
    prime->height = surface.height;
    prime->num_objects = 1;
    prime->objects[0].fd = exported.fd;
    prime->objects[0].size = static_cast<uint32_t>(exported.allocationSize);
    prime->objects[0].drm_format_modifier = exported.drmFormatModifier;
    if (separate) {
        prime->num_layers = 2;
        prime->layers[0].drm_format = format.drmLuma;
        prime->layers[1].drm_format = format.drmChroma;
        for (uint32_t plane = 0; plane < 2; plane++) {
            prime->layers[plane].num_planes = 1;
            prime->layers[plane].object_index[0] = 0;
            prime->layers[plane].offset[0] = static_cast<uint32_t>(exported.planeLayouts[plane].offset);
            prime->layers[plane].pitch[0] = static_cast<uint32_t>(exported.planeLayouts[plane].rowPitch);
        }
    } else {
        prime->num_layers = 1;
        prime->layers[0].drm_format = format.drmComposed;
        prime->layers[0].num_planes = 2;
        for (uint32_t plane = 0; plane < 2; plane++) {
            prime->layers[0].object_index[plane] = 0;
            prime->layers[0].offset[plane] = static_cast<uint32_t>(exported.planeLayouts[plane].offset);
            prime->layers[0].pitch[plane] = static_cast<uint32_t>(exported.planeLayouts[plane].rowPitch);
        }
    }
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::CopyImage(VkVaSurface& surface, VkVaImage& image, int surfaceX, int surfaceY, int imageX, int imageY,
                                      uint32_t width, uint32_t height, bool toImage) {
    VulkanSurface* state = StateOf(surface);
    if (state->rgb) {
        return CopyRgbImage(surface, image, surfaceX, surfaceY, imageX, imageY, width, height, toImage);
    }
    // The surface's own format, or for an NV12 surface the planar I420 and YV12, whose chroma planes
    // the host splits from and merges into the surface's interleaved rows.
    const uint32_t imageFourcc = image.image.format.fourcc;
    const bool planar =
        (state->format->fourcc == VA_FOURCC_NV12) && ((imageFourcc == VA_FOURCC_I420) || (imageFourcc == VA_FOURCC_YV12));
    if ((imageFourcc != state->format->fourcc) && !planar) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }
    // 4:2:0: a rectangle of whole chroma samples.
    if (((surfaceX | surfaceY | imageX | imageY) & 1) != 0) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    width = AlignUp(width, 2);
    height = AlignUp(height, 2);
    if ((static_cast<uint64_t>(surfaceX) + width > state->extent.width) ||
        (static_cast<uint64_t>(surfaceY) + height > state->extent.height)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // An imported linear surface: vaGetImage reads the client's buffer through the surface's image; an
    // upload would write the image, which the client never reads.
    if (state->linear && !toImage) {
        driver->Log(VkVaLogLevel::Error, "vaPutImage into an imported linear surface: the client writes its buffer\n");
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    SurfaceId id = NoSurface;
    VAStatus status = AcquireSurface(surface, &id);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    if (state->linear && ((status = LoadLinearSource(surface, id)) != VA_STATUS_SUCCESS)) {
        return status;
    }
    // The copy changes the surface's layout, a write: it waits on the GPU for the surface's last write
    // and every read since, and is recorded as its last write.
    vk::video::dec::SurfaceAccess access;
    if (m_device->decodeDevice->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &access) != VK_SUCCESS) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    // An upload that reaches the surface's right or bottom edge also fills, with its last column and
    // row, the columns and rows the backend adds beyond the surface's size (its extent is a multiple of
    // 16 and of the decode granularity), up to the end of their block. An encoder reads whole blocks:
    // below a 1080-row picture, the 8 added rows would hold whatever the memory held, and NVENC reads
    // them for the last row of macroblocks. The application cannot address those rows, so the fill
    // overwrites nothing it uploads.
    uint32_t padWidth = 0;
    uint32_t padHeight = 0;
    if (!toImage) {
        const uint32_t right = static_cast<uint32_t>(surfaceX) + width;
        const uint32_t bottom = static_cast<uint32_t>(surfaceY) + height;
        if (right >= surface.width) {
            padWidth = std::min(AlignUp(right, m_granularity.width), state->extent.width) - right;
        }
        if (bottom >= surface.height) {
            padHeight = std::min(AlignUp(bottom, m_granularity.height), state->extent.height) - bottom;
        }
    }
    const uint32_t stagedWidth = width + padWidth;
    const uint32_t stagedHeight = height + padHeight;

    // A staging buffer with each plane's rows packed.
    const uint32_t bytes = state->format->bytesPerSample;
    const VkDeviceSize lumaSize = static_cast<VkDeviceSize>(stagedWidth) * bytes * stagedHeight;
    const VkDeviceSize chromaSize = static_cast<VkDeviceSize>(stagedWidth) * bytes * (stagedHeight / 2);
    VkSharedBaseObj<VkBufferResource> staging;
    VkResult result = AcquireStaging(lumaSize + chromaSize, toImage, staging);
    if (result != VK_SUCCESS) {
        return Lost(result);
    }
    VkDeviceSize available = 0;
    uint8_t* mapped = staging->GetDataPtr(0, available);
    if ((mapped == nullptr) || (available < lumaSize + chromaSize)) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    uint8_t* imageData = image.buffer->data.data();
    const VAImage& va = image.image;
    // Each image row of the rectangle, luma or interleaved chroma, is width samples wide; each staging
    // row is stagedWidth samples wide.
    const size_t rowBytes = static_cast<size_t>(width) * bytes;
    const size_t stagedRowBytes = static_cast<size_t>(stagedWidth) * bytes;
    const uint32_t planeRows[2] = {height, height / 2};
    const uint32_t stagedRows[2] = {stagedHeight, stagedHeight / 2};
    const VkDeviceSize planeOffsets[2] = {0, lumaSize};
    const uint32_t uPlane = (imageFourcc == VA_FOURCC_YV12) ? 2 : 1;
    const uint32_t vPlane = (imageFourcc == VA_FOURCC_YV12) ? 1 : 2;
    const auto imageRow = [&](uint32_t plane, uint32_t row, size_t columnBytes) {
        return va.offsets[plane] + static_cast<size_t>(row) * va.pitches[plane] + columnBytes;
    };
    // The rectangle's last row of each image plane lies inside the image.
    const uint32_t lastChromaRow = static_cast<uint32_t>(imageY) / 2 + planeRows[1] - 1;
    bool inside = imageRow(0, static_cast<uint32_t>(imageY) + height - 1, static_cast<size_t>(imageX) * bytes) + rowBytes <=
                  image.buffer->data.size();
    if (planar) {
        for (const uint32_t plane : {uPlane, vPlane}) {
            inside = inside &&
                     (imageRow(plane, lastChromaRow, static_cast<size_t>(imageX) / 2) + width / 2 <= image.buffer->data.size());
        }
    } else {
        inside =
            inside && (imageRow(1, lastChromaRow, static_cast<size_t>(imageX) * bytes) + rowBytes <= image.buffer->data.size());
    }
    if (!inside) {
        ReleaseStaging(*m_stagingPool, toImage, staging);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // Copies the rows between the staging buffer and the image, in either direction.
    const auto copyRows = [&](bool intoImage) {
        for (uint32_t row = 0; row < planeRows[0]; row++) {
            uint8_t* staged = mapped + row * stagedRowBytes;
            uint8_t* pixels = imageData + imageRow(0, static_cast<uint32_t>(imageY) + row, static_cast<size_t>(imageX) * bytes);
            memcpy(intoImage ? pixels : staged, intoImage ? staged : pixels, rowBytes);
        }
        for (uint32_t row = 0; row < planeRows[1]; row++) {
            uint8_t* staged = mapped + lumaSize + row * stagedRowBytes;
            const uint32_t imageChromaRow = static_cast<uint32_t>(imageY) / 2 + row;
            if (!planar) {
                uint8_t* pixels = imageData + imageRow(1, imageChromaRow, static_cast<size_t>(imageX) * bytes);
                memcpy(intoImage ? pixels : staged, intoImage ? staged : pixels, rowBytes);
                continue;
            }
            uint8_t* u = imageData + imageRow(uPlane, imageChromaRow, static_cast<size_t>(imageX) / 2);
            uint8_t* v = imageData + imageRow(vPlane, imageChromaRow, static_cast<size_t>(imageX) / 2);
            for (uint32_t i = 0; i < width / 2; i++) {
                if (intoImage) {
                    u[i] = staged[2 * i];
                    v[i] = staged[2 * i + 1];
                } else {
                    staged[2 * i] = u[i];
                    staged[2 * i + 1] = v[i];
                }
            }
        }
    };
    if (!toImage) {
        copyRows(false);
        // The padding: each staged row's last sample (an interleaved chroma row's last pair) repeated
        // to the right, then each plane's last staged row repeated below.
        for (uint32_t plane = 0; plane < 2; plane++) {
            uint8_t* base = mapped + planeOffsets[plane];
            const size_t sample = (plane == 0) ? bytes : 2 * static_cast<size_t>(bytes);
            for (uint32_t row = 0; (padWidth != 0) && (row < planeRows[plane]); row++) {
                uint8_t* staged = base + row * stagedRowBytes;
                for (size_t column = rowBytes; column < stagedRowBytes; column += sample) {
                    memcpy(staged + column, staged + rowBytes - sample, sample);
                }
            }
            for (uint32_t row = planeRows[plane]; row < stagedRows[plane]; row++) {
                memcpy(base + row * stagedRowBytes, base + (planeRows[plane] - 1) * stagedRowBytes, stagedRowBytes);
            }
        }
    }

    const VkImageLayout layout = access.layout;
    const VkImageLayout copyLayout = toImage ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImage vkImage = access.image;
    const uint32_t layer = access.arrayLayer;
    uint64_t copyValue = 0;
    const auto record = [&](VkCommandBuffer commandBuffer) {
        VkImageMemoryBarrier2KHR barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
        barrier.dstAccessMask = toImage ? VK_ACCESS_2_TRANSFER_READ_BIT_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
        barrier.oldLayout = layout;
        barrier.newLayout = copyLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = vkImage;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);

        VkBufferImageCopy regions[2] = {};
        for (uint32_t plane = 0; plane < 2; plane++) {
            regions[plane].bufferOffset = planeOffsets[plane];
            regions[plane].imageSubresource = {(plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer,
                                               1};
            regions[plane].imageOffset = {(plane == 0) ? surfaceX : surfaceX / 2, (plane == 0) ? surfaceY : surfaceY / 2, 0};
            regions[plane].imageExtent = {(plane == 0) ? stagedWidth : stagedWidth / 2, stagedRows[plane], 1};
        }
        if (toImage) {
            m_device->vkDevCtx.CmdCopyImageToBuffer(commandBuffer, vkImage, copyLayout, staging->GetBuffer(), 2, regions);
        } else {
            m_device->vkDevCtx.CmdCopyBufferToImage(commandBuffer, staging->GetBuffer(), vkImage, copyLayout, 2, regions);
        }

        // Back to the layout of the surface's last access; a surface no GPU work used yet stays in the
        // copy's layout, which the decode contexts take as any other.
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
        barrier.srcAccessMask = toImage ? VK_ACCESS_2_NONE_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
        barrier.oldLayout = copyLayout;
        barrier.newLayout = (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : copyLayout;
        VkBufferMemoryBarrier2KHR host = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR};
        host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
        host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
        host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT_KHR;
        host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT_KHR;
        host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = staging->GetBuffer();
        host.size = VK_WHOLE_SIZE;
        dependency.bufferMemoryBarrierCount = toImage ? 1 : 0;
        dependency.pBufferMemoryBarriers = &host;
        m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
    };
    // A readback: the host reads the staging buffer once the copy completes. An upload into a shared
    // surface: its other users do not see the surface's record, so the copy completes before vaPutImage
    // returns.
    const bool hostWait = toImage || state->shared;
    if (hostWait) {
        result = m_device->RunCommands(record, access, &copyValue);
    } else {
        // An upload into a surface of the driver's own completes on the GPU: the GPU work that uses the surface next waits for it
        // (its last write). The staging buffer, the surface's image and the timelines the copy waits on stay with the copy until it
        // completes.
        result = m_device->SubmitCommands(
            record, access,
            [pool = m_stagingPool, staging, image = m_device->decodeDevice->FindSurface(id), waits = access.waits]() mutable {
                ReleaseStaging(*pool, false, staging);
            },
            &copyValue);
    }
    if (result != VK_SUCCESS) {
        // A readback that did not complete may still use the staging buffer: it is not kept.
        driver->Log(VkVaLogLevel::Error, "the surface copy failed (%d)\n", result);
        return Lost(result);
    }
    m_device->decodeDevice->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write,
                                             (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : copyLayout, m_device->copyTimeline,
                                             copyValue);
    if (toImage) {
        copyRows(true);
    } else {
        state->contentVersion++;
    }
    if (hostWait) {
        ReleaseStaging(*m_stagingPool, toImage, staging);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::CopyRgbImage(VkVaSurface& surface, VkVaImage& image, int surfaceX, int surfaceY, int imageX, int imageY,
                                         uint32_t width, uint32_t height, bool toImage) {
    VulkanSurface* state = StateOf(surface);
    const uint32_t imageFourcc = image.image.format.fourcc;
    const bool bgr = (state->format->format == VK_FORMAT_B8G8R8A8_UNORM);
    const bool sameOrder = bgr ? ((imageFourcc == VA_FOURCC_BGRA) || (imageFourcc == VA_FOURCC_BGRX))
                               : ((imageFourcc == VA_FOURCC_RGBA) || (imageFourcc == VA_FOURCC_RGBX));
    if (!sameOrder) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }
    const VAImage& va = image.image;
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    if (va.offsets[0] + static_cast<size_t>(imageY + height - 1) * va.pitches[0] + static_cast<size_t>(imageX) * 4 + rowBytes >
        image.buffer->data.size()) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    std::lock_guard<std::mutex> lock(m_procMutex);
    ProcImage& rgb = *state->rgb;
    VkSharedBaseObj<VkBufferResource> staging;
    VkResult result = AcquireStaging(rowBytes * height, toImage, staging);
    if (result != VK_SUCCESS) {
        return Lost(result);
    }
    VkDeviceSize available = 0;
    uint8_t* mapped = staging->GetDataPtr(0, available);
    if ((mapped == nullptr) || (available < rowBytes * height)) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    uint8_t* imageData = image.buffer->data.data();
    const auto imageRow = [&](uint32_t row) {
        return imageData + va.offsets[0] + static_cast<size_t>(imageY + row) * va.pitches[0] + static_cast<size_t>(imageX) * 4;
    };
    if (!toImage) {
        for (uint32_t row = 0; row < height; row++) {
            memcpy(mapped + row * rowBytes, imageRow(row), rowBytes);
        }
    }
    vk::video::dec::SurfaceAccess after;
    after.waits = rgb.last;
    const VkImageLayout copyLayout = toImage ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImage vkImage = rgb.image->GetImage();
    const VkImageLayout oldLayout = rgb.general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t copyValue = 0;
    result = m_device->RunCommands(
        [&](VkCommandBuffer commandBuffer) {
            VkImageMemoryBarrier2KHR barrier = LayerBarrier(
                vkImage, 0, oldLayout, copyLayout, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR, VK_ACCESS_2_MEMORY_WRITE_BIT_KHR,
                VK_PIPELINE_STAGE_2_COPY_BIT_KHR, toImage ? VK_ACCESS_2_TRANSFER_READ_BIT_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR);
            VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
            VkBufferImageCopy region = {};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageOffset = {surfaceX, surfaceY, 0};
            region.imageExtent = {width, height, 1};
            if (toImage) {
                m_device->vkDevCtx.CmdCopyImageToBuffer(commandBuffer, vkImage, copyLayout, staging->GetBuffer(), 1, &region);
            } else {
                m_device->vkDevCtx.CmdCopyBufferToImage(commandBuffer, staging->GetBuffer(), vkImage, copyLayout, 1, &region);
            }
            barrier = LayerBarrier(vkImage, 0, copyLayout, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COPY_BIT_KHR,
                                   toImage ? VK_ACCESS_2_NONE_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,
                                   VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR);
            VkBufferMemoryBarrier2KHR host = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR};
            host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
            host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
            host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT_KHR;
            host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT_KHR;
            host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            host.buffer = staging->GetBuffer();
            host.size = VK_WHOLE_SIZE;
            dependency.bufferMemoryBarrierCount = toImage ? 1 : 0;
            dependency.pBufferMemoryBarriers = &host;
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
        },
        after, &copyValue);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the RGB surface copy failed (%d)\n", result);
        return Lost(result);
    }
    rgb.general = true;
    rgb.last = {{m_device->copyTimeline, copyValue}};
    if (toImage) {
        for (uint32_t row = 0; row < height; row++) {
            memcpy(imageRow(row), mapped + row * rowBytes, rowBytes);
        }
    }
    ReleaseStaging(*m_stagingPool, toImage, staging);
    return VA_STATUS_SUCCESS;
}

VkResult VkVaVulkanBackend::CreateProcImage(VkFormat format, VkExtent2D extent, ProcImage* image) {
    if (m_procFamilyCount == 0) {
        m_procFamilies[m_procFamilyCount++] = m_device->CommandFamily();
        const uint32_t compute = static_cast<uint32_t>(m_device->vkDevCtx.GetComputeQueueFamilyIdx());
        if (compute != m_procFamilies[0]) {
            m_procFamilies[m_procFamilyCount++] = compute;
        }
    }
    const bool rgb = (format == VK_FORMAT_R8G8B8A8_UNORM) || (format == VK_FORMAT_B8G8R8A8_UNORM);
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    // The filter writes and reads a Y'CbCr image through views of its planes (R8, RG8, R16, RG16).
    info.flags = rgb ? 0 : (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT);
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {extent.width, extent.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = (m_procFamilyCount > 1) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    info.queueFamilyIndexCount = (m_procFamilyCount > 1) ? m_procFamilyCount : 0;
    info.pQueueFamilyIndices = (m_procFamilyCount > 1) ? m_procFamilies : nullptr;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    *image = ProcImage();
    image->format = format;
    image->extent = extent;
    VkResult result = VkImageResource::Create(&m_device->vkDevCtx, &info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, image->image);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return VkImageResourceView::Create(&m_device->vkDevCtx, image->image, range, VK_IMAGE_USAGE_STORAGE_BIT, image->view);
}

VAStatus VkVaVulkanBackend::CreateProcContext(VulkanContext& state) {
    auto proc = std::make_unique<ProcState>();
    proc->device = m_device;
    VulkanDeviceContext& vkDevCtx = m_device->vkDevCtx;
    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = static_cast<uint32_t>(vkDevCtx.GetComputeQueueFamilyIdx());
    VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;
    const VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if ((vkDevCtx.GetComputeQueueFamilyIdx() < 0) ||
        (vkDevCtx.CreateCommandPool(vkDevCtx, &poolInfo, nullptr, &proc->pool) != VK_SUCCESS) ||
        ((allocateInfo.commandPool = proc->pool),
         vkDevCtx.AllocateCommandBuffers(vkDevCtx, &allocateInfo, &proc->commandBuffer) != VK_SUCCESS) ||
        (vkDevCtx.CreateFence(vkDevCtx, &fenceInfo, nullptr, &proc->fence) != VK_SUCCESS) ||
        (m_device->decodeDevice->CreateTimeline(proc->timeline) != VK_SUCCESS)) {
        driver->Log(VkVaLogLevel::Error, "no command buffer or timeline on the compute queue for video processing\n");
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    state.proc = std::move(proc);
    return VA_STATUS_SUCCESS;
}

VkResult VkVaVulkanBackend::ProcFilter(ProcState& proc, const ProcFilterKey& key, VulkanFilter** filter) {
    for (auto& [cached, made] : proc.filters) {
        if (cached == key) {
            *filter = made.get();
            return VK_SUCCESS;
        }
    }
    VkSamplerYcbcrConversionCreateInfo conversion = {VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO};
    conversion.format = (key.type == VulkanFilterYuvCompute::RGBA2YCBCR) ? key.output : key.input;
    conversion.ycbcrModel = key.model;
    conversion.ycbcrRange = key.range;
    conversion.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                             VK_COMPONENT_SWIZZLE_IDENTITY};
    conversion.xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
    conversion.yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
    conversion.chromaFilter = VK_FILTER_LINEAR;
    VkSharedBaseObj<VulkanFilter> made;
    const VkResult result = VulkanFilterYuvCompute::Create(
        &m_device->vkDevCtx, static_cast<uint32_t>(m_device->vkDevCtx.GetComputeQueueFamilyIdx()), 0, key.type, 1, key.input,
        key.output, VulkanFilterYuvCompute::FLAG_INPUT_SCALE, &conversion, nullptr, nullptr, made);
    if (result != VK_SUCCESS) {
        return result;
    }
    proc.filters.emplace_back(key, made);
    *filter = made.get();
    return VK_SUCCESS;
}

VAStatus VkVaVulkanBackend::CopyProcSurface(VkVaSurface& surface, ProcImage& image, bool toImage, VkExtent2D extent,
                                            const std::vector<vk::video::dec::SurfaceWait>& waits,
                                            vk::video::dec::SurfaceWait* done) {
    VulkanSurface* state = StateOf(surface);
    // An imported linear surface: the filter reads the client's buffer through the surface's image; it
    // never writes it, which the client does not read.
    if (state->linear && !toImage) {
        driver->Log(VkVaLogLevel::Error, "video processing into an imported linear surface: the client writes its buffer\n");
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    SurfaceId id = NoSurface;
    VAStatus status = AcquireSurface(surface, &id);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    if (state->linear && ((status = LoadLinearSource(surface, id)) != VA_STATUS_SUCCESS)) {
        return status;
    }
    // The copy changes the surface's layout, a write (CopyImage).
    vk::video::dec::SurfaceAccess access;
    if (m_device->decodeDevice->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &access) != VK_SUCCESS) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    access.waits.insert(access.waits.end(), waits.begin(), waits.end());
    const VkImageLayout layout = access.layout;
    const VkImageLayout surfaceLayout = toImage ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageLayout imageLayout = toImage ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkImage surfaceImage = access.image;
    const VkImage procImage = image.image->GetImage();
    const uint32_t layer = access.arrayLayer;
    uint64_t copyValue = 0;
    const VkResult result = m_device->RunCommands(
        [&](VkCommandBuffer commandBuffer) {
            // An intermediate the copy writes is discarded (undefined layout); one it reads is in the general layout,
            // where the filter left it.
            VkImageMemoryBarrier2KHR barriers[2] = {
                LayerBarrier(surfaceImage, layer, layout, surfaceLayout, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,
                             VK_ACCESS_2_MEMORY_WRITE_BIT_KHR, VK_PIPELINE_STAGE_2_COPY_BIT_KHR,
                             toImage ? VK_ACCESS_2_TRANSFER_READ_BIT_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR),
                LayerBarrier(procImage, 0, toImage ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, imageLayout,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR, VK_ACCESS_2_MEMORY_WRITE_BIT_KHR,
                             VK_PIPELINE_STAGE_2_COPY_BIT_KHR,
                             toImage ? VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR : VK_ACCESS_2_TRANSFER_READ_BIT_KHR),
            };
            VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
            dependency.imageMemoryBarrierCount = 2;
            dependency.pImageMemoryBarriers = barriers;
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);

            VkImageCopy regions[2] = {};
            for (uint32_t plane = 0; plane < 2; plane++) {
                const VkImageAspectFlags aspect = (plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT;
                const VkImageSubresourceLayers surfaceLayers = {aspect, 0, layer, 1};
                const VkImageSubresourceLayers imageLayers = {aspect, 0, 0, 1};
                regions[plane].srcSubresource = toImage ? surfaceLayers : imageLayers;
                regions[plane].dstSubresource = toImage ? imageLayers : surfaceLayers;
                regions[plane].extent = {(plane == 0) ? extent.width : extent.width / 2,
                                         (plane == 0) ? extent.height : extent.height / 2, 1};
            }
            if (toImage) {
                m_device->vkDevCtx.CmdCopyImage(commandBuffer, surfaceImage, surfaceLayout, procImage, imageLayout, 2, regions);
            } else {
                m_device->vkDevCtx.CmdCopyImage(commandBuffer, procImage, imageLayout, surfaceImage, surfaceLayout, 2, regions);
            }

            // The surface back to the layout of its last access (a surface no GPU work used yet stays in the
            // copy's layout); an intermediate the copy wrote to the general layout, for the filter.
            barriers[0] = LayerBarrier(
                surfaceImage, layer, surfaceLayout, (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : surfaceLayout,
                VK_PIPELINE_STAGE_2_COPY_BIT_KHR, toImage ? VK_ACCESS_2_NONE_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR, VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR);
            barriers[1] = LayerBarrier(
                procImage, 0, imageLayout, toImage ? VK_IMAGE_LAYOUT_GENERAL : imageLayout, VK_PIPELINE_STAGE_2_COPY_BIT_KHR,
                toImage ? VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR : VK_ACCESS_2_NONE_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,
                VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR);
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
        },
        access, &copyValue);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the video processing copy failed (%d)\n", result);
        return Lost(result);
    }
    m_device->decodeDevice->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write,
                                             (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : surfaceLayout, m_device->copyTimeline,
                                             copyValue);
    // Both directions change the surface layout. Only a copy from the processing image
    // into the VA surface changes its pixels, including on the first processed frame.
    if (!toImage) {
        state->contentVersion++;
    }
    *done = {m_device->copyTimeline, copyValue};
    return VA_STATUS_SUCCESS;
}

VkResult VkVaVulkanBackend::RunCompute(ProcState& proc, const std::function<void(VkCommandBuffer)>& record,
                                       const std::vector<vk::video::dec::SurfaceWait>& waits, vk::video::dec::SurfaceWait* done) {
    VulkanDeviceContext& vkDevCtx = m_device->vkDevCtx;
    VkResult result = vkDevCtx.ResetCommandBuffer(proc.commandBuffer, 0);
    const VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if ((result != VK_SUCCESS) || ((result = vkDevCtx.BeginCommandBuffer(proc.commandBuffer, &beginInfo)) != VK_SUCCESS)) {
        return result;
    }
    record(proc.commandBuffer);
    if ((result = vkDevCtx.EndCommandBuffer(proc.commandBuffer)) != VK_SUCCESS) {
        return result;
    }
    VkCommandBufferSubmitInfoKHR commandBufferInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR, nullptr, proc.commandBuffer,
                                                      0};
    std::vector<VkSemaphoreSubmitInfoKHR> waitInfos;
    for (const vk::video::dec::SurfaceWait& wait : waits) {
        VkSemaphoreSubmitInfoKHR info = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        info.semaphore = wait.timeline->Semaphore();
        info.value = wait.value;
        info.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        waitInfos.push_back(info);
    }
    VkSemaphoreSubmitInfoKHR signal = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
    signal.semaphore = proc.timeline->Semaphore();
    signal.value = proc.timelineValue + 1;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
    VkSubmitInfo2KHR submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
    submitInfo.waitSemaphoreInfoCount = static_cast<uint32_t>(waitInfos.size());
    submitInfo.pWaitSemaphoreInfos = waitInfos.data();
    submitInfo.commandBufferInfoCount = 1;
    submitInfo.pCommandBufferInfos = &commandBufferInfo;
    submitInfo.signalSemaphoreInfoCount = 1;
    submitInfo.pSignalSemaphoreInfos = &signal;
    if ((result = vkDevCtx.ResetFences(vkDevCtx, 1, &proc.fence)) != VK_SUCCESS) {
        return result;
    }
    if ((result = vkDevCtx.MultiThreadedQueueSubmit(VulkanDeviceContext::COMPUTE, 0, 1, &submitInfo, proc.fence)) != VK_SUCCESS) {
        return result;
    }
    proc.timelineValue = signal.value;
    *done = {proc.timeline, signal.value};
    return vkDevCtx.WaitForFences(vkDevCtx, 1, &proc.fence, VK_TRUE, 10ull * 1000 * 1000 * 1000);
}

VAStatus VkVaVulkanBackend::ProcessPicture(VulkanContext& state, const VkVaPicture& picture) {
    VkVaProcJob job;
    std::string why;
    VAStatus status = VkVaTranslateProcPicture(
        picture,
        [this](VASurfaceID id, VkVaProcSurfaceInfo* info) {
            const std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(id);
            if (!surface) {
                return false;
            }
            info->fourcc = StateOf(*surface)->format->fourcc;
            info->width = surface->width;
            info->height = surface->height;
            return true;
        },
        &job, &why);
    if (status != VA_STATUS_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the processing picture is refused: %s (0x%x)\n", why.c_str(), status);
        return status;
    }
    const std::shared_ptr<VkVaSurface> input = driver->surfaces.Find(job.input.surface);
    const std::shared_ptr<VkVaSurface> output = driver->surfaces.Find(job.output.surface);
    if (!input || !output) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    VulkanSurface* in = StateOf(*input);
    VulkanSurface* out = StateOf(*output);
    ProcFilterKey key;
    key.type = in->rgb ? VulkanFilterYuvCompute::RGBA2YCBCR
                       : (out->rgb ? VulkanFilterYuvCompute::YCBCR2RGBA : VulkanFilterYuvCompute::YCBCRCOPY);
    key.input = in->format->format;
    key.output = out->format->format;
    const VkVaProcSide& yuv = in->rgb ? job.output : job.input;
    key.model = ModelOf(yuv.matrix);
    key.range = yuv.fullRange ? VK_SAMPLER_YCBCR_RANGE_ITU_FULL : VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;

    std::lock_guard<std::mutex> lock(m_procMutex);
    ProcState& proc = *state.proc;
    VulkanFilter* filter = nullptr;
    VkResult result = ProcFilter(proc, key, &filter);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "no video processing filter from 0x%x to 0x%x (%d)\n", in->format->fourcc,
                    out->format->fourcc, result);
        return (result == VK_ERROR_DEVICE_LOST) ? Lost(result) : VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    // The filter's input: an RGB surface's image, or the Y'CbCr surface copied into the context's input
    // intermediate. The intermediate has the surface's whole extent, so the filter's edge clamp reads the
    // surface's own pixels around the source rectangle.
    std::vector<vk::video::dec::SurfaceWait> waits;
    ProcImage* inImage = in->rgb.get();
    if (inImage != nullptr) {
        waits = inImage->last;
    } else {
        if ((proc.input.format != in->format->format) || (proc.input.extent.width != in->extent.width) ||
            (proc.input.extent.height != in->extent.height)) {
            if ((result = CreateProcImage(in->format->format, in->extent, &proc.input)) != VK_SUCCESS) {
                driver->Log(VkVaLogLevel::Error, "no %ux%u video processing input image (%d)\n", in->extent.width,
                            in->extent.height, result);
                return Lost(result);
            }
        }
        vk::video::dec::SurfaceWait copied;
        if ((status = CopyProcSurface(*input, proc.input, true, in->extent, {}, &copied)) != VA_STATUS_SUCCESS) {
            return status;
        }
        waits.push_back(copied);
        inImage = &proc.input;
    }
    // The filter's output: an RGB surface's image, or the context's output intermediate, copied into the
    // Y'CbCr surface afterwards.
    ProcImage* outImage = out->rgb.get();
    if (outImage != nullptr) {
        waits.insert(waits.end(), outImage->last.begin(), outImage->last.end());
    } else if ((proc.output.format != out->format->format) || (proc.output.extent.width != out->extent.width) ||
               (proc.output.extent.height != out->extent.height)) {
        if ((result = CreateProcImage(out->format->format, out->extent, &proc.output)) != VK_SUCCESS) {
            driver->Log(VkVaLogLevel::Error, "no %ux%u video processing output image (%d)\n", out->extent.width, out->extent.height,
                        result);
            return Lost(result);
        }
    }
    if (outImage == nullptr) {
        outImage = &proc.output;
    }

    VkVideoPictureResourceInfoKHR inInfo = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    inInfo.codedOffset = {job.input.region.x, job.input.region.y};
    inInfo.codedExtent = {job.input.region.width, job.input.region.height};
    VkVideoPictureResourceInfoKHR outInfo = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    outInfo.codedExtent = {job.output.region.width, job.output.region.height};
    // An RGB image the filter reads is in the general layout once anything wrote it; one never written reads
    // as undefined. An output the filter writes is discarded unless it is an RGB image, whose pixels outside
    // the output rectangle stay.
    const VkImageLayout inLayout = (in->rgb && !in->rgb->general) ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
    const VkImageLayout outLayout = (out->rgb && out->rgb->general) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    vk::video::dec::SurfaceWait filtered;
    result = RunCompute(
        proc,
        [&](VkCommandBuffer commandBuffer) {
            const VkImageMemoryBarrier2KHR barriers[2] = {
                LayerBarrier(inImage->image->GetImage(), 0, inLayout, VK_IMAGE_LAYOUT_GENERAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR, VK_ACCESS_2_MEMORY_WRITE_BIT_KHR,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_STORAGE_READ_BIT_KHR),
                LayerBarrier(outImage->image->GetImage(), 0, outLayout, VK_IMAGE_LAYOUT_GENERAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,
                             VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT_KHR),
            };
            VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
            dependency.imageMemoryBarrierCount = 2;
            dependency.pImageMemoryBarriers = barriers;
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
            filter->RecordCommandBuffer(commandBuffer, 0, inImage->view.get(), &inInfo, outImage->view.get(), &outInfo);
        },
        waits, &filtered);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the video processing filter failed (%d)\n", result);
        return Lost(result);
    }
    if (in->rgb) {
        in->rgb->general = true;
        in->rgb->last = {filtered};
    }
    if (out->rgb) {
        out->rgb->general = true;
        out->rgb->last = {filtered};
        return VA_STATUS_SUCCESS;
    }
    // The output rectangle's whole chroma samples, inside the surface's image.
    const VkExtent2D copied = {std::min(AlignUp(job.output.region.width, 2), out->extent.width),
                               std::min(AlignUp(job.output.region.height, 2), out->extent.height)};
    vk::video::dec::SurfaceWait written;
    return CopyProcSurface(*output, proc.output, false, copied, {filtered}, &written);
}

VAStatus VkVaVulkanBackend::GetImage(VASurfaceID, VkVaSurface& surface, int x, int y, uint32_t width, uint32_t height,
                                     VkVaImage& image) {
    return CopyImage(surface, image, x, y, 0, 0, width, height, true);
}

VAStatus VkVaVulkanBackend::PutImage(VASurfaceID, VkVaSurface& surface, VkVaImage& image, int srcX, int srcY, uint32_t width,
                                     uint32_t height, int dstX, int dstY) {
    return CopyImage(surface, image, dstX, dstY, srcX, srcY, width, height, false);
}

VAStatus VkVaVulkanBackend::DeriveImage(VASurfaceID, VkVaSurface& surface, VAImage* image, uint8_t** bytes,
                                        std::shared_ptr<void>* holder) {
    VulkanSurface* state = StateOf(surface);
    // An imported surface is the client's buffer, which its producer writes unseen: no derived image,
    // and the client falls back to vaGetImage and vaPutImage.
    if (state->imported) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    // The host copy is two-plane, semi-planar 4:2:0: a luma plane and an interleaved chroma plane.
    switch (state->format->fourcc) {
        case VA_FOURCC_NV12:
        case VA_FOURCC_P010:
        case VA_FOURCC_P012:
        case VA_FOURCC_P016:
            break;
        default:
            return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    const VAImageFormat* format = nullptr;
    for (const VAImageFormat& candidate : m_device->caps.imageFormats) {
        if (candidate.fourcc == state->format->fourcc) {
            format = &candidate;
            break;
        }
    }
    if (format == nullptr) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    SurfaceId id = NoSurface;
    const VAStatus status = AcquireSurface(surface, &id);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    // One copy per surface, made under its lock: two threads deriving it share one.
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->derived) {
        // Rows of the surface's whole extent, 256-byte aligned: luma, then the interleaved chroma.
        auto copy = std::make_shared<DerivedCopy>();
        copy->pitch = AlignUp(state->extent.width * state->format->bytesPerSample, 256u);
        copy->chromaOffset = static_cast<VkDeviceSize>(copy->pitch) * state->extent.height;
        copy->size = copy->chromaOffset + static_cast<VkDeviceSize>(copy->pitch) * (state->extent.height / 2);
        const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        // Host-cached memory, which the host reads fast, where the device offers it coherent; coherent
        // memory either way, so the host neither flushes nor invalidates the copy.
        if ((VkBufferResource::Create(&m_device->vkDevCtx, usage, visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, copy->size,
                                      copy->buffer) != VK_SUCCESS) &&
            (VkBufferResource::Create(&m_device->vkDevCtx, usage, visible, copy->size, copy->buffer) != VK_SUCCESS)) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        VkDeviceSize available = 0;
        copy->bytes = copy->buffer->GetDataPtr(0, available);
        if ((copy->bytes == nullptr) || (available < copy->size)) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        copy->version = 1;
        state->derived = std::move(copy);
    }
    const DerivedCopy& copy = *state->derived;
    VAImage& va = *image;
    va.format = *format;
    va.width = static_cast<uint16_t>(surface.width);
    va.height = static_cast<uint16_t>(surface.height);
    va.num_planes = 2;
    va.pitches[0] = copy.pitch;
    va.pitches[1] = copy.pitch;
    va.offsets[0] = 0;
    va.offsets[1] = static_cast<uint32_t>(copy.chromaOffset);
    va.data_size = static_cast<uint32_t>(copy.size);
    *bytes = copy.bytes;
    *holder = state->derived;
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::MapDerived(VASurfaceID, VkVaSurface& surface) {
    VulkanSurface* state = StateOf(surface);
    const std::shared_ptr<DerivedCopy> copy = DerivedOf(*state);
    if (!copy || (state->id == NoSurface)) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    std::lock_guard<std::mutex> lock(copy->mutex);
    // A write-back may still read the copy: it completes before the client writes the copy again.
    if (copy->pendingWrite != 0) {
        const VkSemaphore semaphore = m_device->copyTimeline->Semaphore();
        VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wait.semaphoreCount = 1;
        wait.pSemaphores = &semaphore;
        wait.pValues = &copy->pendingWrite;
        const VkResult result =
            m_device->vkDevCtx.WaitSemaphores(m_device->vkDevCtx.getDevice(), &wait, 10ull * 1000 * 1000 * 1000);
        if (result != VK_SUCCESS) {
            return Lost(result);
        }
        copy->pendingWrite = 0;
    }
    // The copy reads the surface again only when something wrote its picture since: an upload loop
    // (derive, write, unmap, encode) reads nothing back, since an encode only reads the surface.
    const uint64_t version = state->contentVersion;
    if (copy->version != version) {
        const VAStatus status = CopyDerived(surface, state->id, *copy, true);
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
        copy->version = version;
    }
    copy->snapshot.assign(copy->bytes, copy->bytes + copy->size);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::UnmapDerived(VASurfaceID, VkVaSurface& surface) {
    VulkanSurface* state = StateOf(surface);
    const std::shared_ptr<DerivedCopy> copy = DerivedOf(*state);
    if (!copy || (state->id == NoSurface)) {
        return VA_STATUS_SUCCESS;
    }
    std::lock_guard<std::mutex> lock(copy->mutex);
    // A map the client only read writes nothing back, so a readback is no write of the surface and a
    // decode that references it waits for nothing.
    if ((copy->snapshot.size() == copy->size) && (memcmp(copy->snapshot.data(), copy->bytes, copy->size) == 0)) {
        return VA_STATUS_SUCCESS;
    }
    // The rows and columns beyond the picture repeat its last row and column, as an upload's do: an
    // encoder reads whole blocks.
    const uint32_t bytes = state->format->bytesPerSample;
    const size_t rowBytes = static_cast<size_t>(AlignUp(surface.width, 2)) * bytes;
    const size_t extentBytes = static_cast<size_t>(state->extent.width) * bytes;
    const uint32_t rows[2] = {AlignUp(surface.height, 2), AlignUp(surface.height, 2) / 2};
    const uint32_t extentRows[2] = {state->extent.height, state->extent.height / 2};
    for (uint32_t plane = 0; plane < 2; plane++) {
        uint8_t* base = copy->bytes + ((plane == 0) ? 0 : copy->chromaOffset);
        const size_t sample = (plane == 0) ? bytes : 2 * static_cast<size_t>(bytes);
        for (uint32_t row = 0; (rowBytes < extentBytes) && (row < rows[plane]); row++) {
            uint8_t* line = base + static_cast<size_t>(row) * copy->pitch;
            for (size_t column = rowBytes; column < extentBytes; column += sample) {
                memcpy(line + column, line + rowBytes - sample, sample);
            }
        }
        for (uint32_t row = rows[plane]; row < extentRows[plane]; row++) {
            memcpy(base + static_cast<size_t>(row) * copy->pitch, base + static_cast<size_t>(rows[plane] - 1) * copy->pitch,
                   extentBytes);
        }
    }
    const VAStatus status = CopyDerived(surface, state->id, *copy, false);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    copy->version = ++state->contentVersion;
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::CopyDerived(VkVaSurface& surface, SurfaceId id, DerivedCopy& copy, bool toHost) {
    VulkanSurface* state = StateOf(surface);
    // The copy changes the surface's layout, a write: it waits on the GPU for the surface's last write
    // and every read since, and is recorded as its last write.
    vk::video::dec::SurfaceAccess access;
    if (m_device->decodeDevice->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &access) != VK_SUCCESS) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    const VkImageLayout layout = access.layout;
    const VkImageLayout copyLayout = toHost ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const uint32_t bytes = state->format->bytesPerSample;
    const VkBuffer buffer = copy.buffer->GetBuffer();
    const VkImage image = access.image;
    const uint32_t layer = access.arrayLayer;
    const VkExtent2D extent = state->extent;
    const auto record = [&](VkCommandBuffer commandBuffer) {
        VkImageMemoryBarrier2KHR barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
        barrier.dstAccessMask = toHost ? VK_ACCESS_2_TRANSFER_READ_BIT_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
        barrier.oldLayout = layout;
        barrier.newLayout = copyLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);

        VkBufferImageCopy regions[2] = {};
        for (uint32_t plane = 0; plane < 2; plane++) {
            regions[plane].bufferOffset = (plane == 0) ? 0 : copy.chromaOffset;
            regions[plane].bufferRowLength = copy.pitch / ((plane == 0) ? bytes : 2 * bytes);
            regions[plane].imageSubresource = {(plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer,
                                               1};
            regions[plane].imageExtent = {(plane == 0) ? extent.width : extent.width / 2,
                                          (plane == 0) ? extent.height : extent.height / 2, 1};
        }
        if (toHost) {
            m_device->vkDevCtx.CmdCopyImageToBuffer(commandBuffer, image, copyLayout, buffer, 2, regions);
        } else {
            m_device->vkDevCtx.CmdCopyBufferToImage(commandBuffer, buffer, image, copyLayout, 2, regions);
        }

        // Back to the layout of the surface's last access; a surface no GPU work used yet stays in the
        // copy's layout, which the decode contexts take as any other.
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
        barrier.srcAccessMask = toHost ? VK_ACCESS_2_NONE_KHR : VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
        barrier.oldLayout = copyLayout;
        barrier.newLayout = (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : copyLayout;
        VkBufferMemoryBarrier2KHR host = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR};
        host.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT_KHR;
        host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
        host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT_KHR;
        host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT_KHR;
        host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = buffer;
        host.size = VK_WHOLE_SIZE;
        dependency.bufferMemoryBarrierCount = toHost ? 1 : 0;
        dependency.pBufferMemoryBarriers = &host;
        m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
    };
    uint64_t copyValue = 0;
    VkResult result = VK_SUCCESS;
    // The copy to the host copy, which the host reads next; or the write-back into a shared surface, whose
    // other users do not see the surface's record.
    if (toHost || state->shared) {
        result = m_device->RunCommands(record, access, &copyValue);
    } else {
        // The host copy, the surface's image and the timelines the copy waits on stay with the copy
        // until it completes.
        result = m_device->SubmitCommands(
            record, access, [held = DerivedOf(*state), image = m_device->decodeDevice->FindSurface(id), waits = access.waits]() {},
            &copyValue);
    }
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the derived image copy failed (%d)\n", result);
        return Lost(result);
    }
    m_device->decodeDevice->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write,
                                             (layout != VK_IMAGE_LAYOUT_UNDEFINED) ? layout : copyLayout, m_device->copyTimeline,
                                             copyValue);
    if (!toHost) {
        copy.pendingWrite = copyValue;
    }
    return VA_STATUS_SUCCESS;
}

void VkVaVulkanBackend::DestroySurface(VASurfaceID id, VkVaSurface&) {
    // The surface's decode device surface goes with its state; the decode contexts hold its image
    // while a job or a DPB slot uses it. The translators forget its decodes.
    std::lock_guard<std::mutex> lock(m_contextsMutex);
    for (VulkanContext* context : m_contexts) {
        if (context->encode) {
            context->encode->Forget(id);
        } else if (context->translator) {
            context->translator->Forget(id);
        }
    }
    for (ParkedStream& parked : m_parked) {
        parked.translator->Forget(id);
    }
    // Copies that have completed give back what they hold (the images of destroyed surfaces among it)
    // now, not at the next copy.
    m_device->RetireCompleted();
}

void VkVaVulkanBackend::DestroyContext(VAContextID, VkVaContext& context) {
    VulkanContext* state = static_cast<VulkanContext*>(context.backend.get());
    if (state == nullptr) {
        return;
    }
    // Only this context's decodes: no device-wide wait, which would stall the other contexts.
    if (state->decodeContext) {
        state->decodeContext->Flush();
    }
    std::vector<ParkedStream> released;
    // Freed after the lock is let go.
    std::vector<std::shared_ptr<VulkanSurface::LinearSource>> imports;
    std::vector<PooledImage> images;
    std::lock_guard<std::mutex> lock(m_contextsMutex);
    m_contexts.erase(std::remove(m_contexts.begin(), m_contexts.end(), state), m_contexts.end());
    // A display with no context keeps no client buffer or image alive: the caches close until the next context.
    if (m_contexts.empty()) {
        imports = m_importCache->SetOpen(false);
        images = m_imagePool->SetOpen(false);
        const ImportCache::Counts importCounts = m_importCache->Statistics();
        const ImagePool::Counts imageCounts = m_imagePool->Statistics();
        driver->Log(VkVaLogLevel::Info,
                    "linear import cache: %llu hits, %llu misses, %llu evictions; image pool: %llu hits, %llu misses, %llu "
                    "evictions\n",
                    static_cast<unsigned long long>(importCounts.hits), static_cast<unsigned long long>(importCounts.misses),
                    static_cast<unsigned long long>(importCounts.evictions), static_cast<unsigned long long>(imageCounts.hits),
                    static_cast<unsigned long long>(imageCounts.misses), static_cast<unsigned long long>(imageCounts.evictions));
    }
    if (ParksStreams(state->profile) && state->decodeContext && state->configured) {
        ParkedStream parked;
        parked.profile = state->profile;
        parked.translator = std::move(state->translator);
        parked.decodeContext = state->decodeContext;
        parked.configured = state->configured;
        parked.format = state->format;
        parked.sessionExtent = state->sessionExtent;
        m_parked.push_back(std::move(parked));
        while (m_parked.size() > kMaxParkedStreams) {
            released.push_back(std::move(m_parked.front()));
            m_parked.erase(m_parked.begin());
        }
    }
}

}  // namespace

VAStatus VkVaInitVulkanDriver(VADriverContextP ctx) {
    int fd = -1;
    if (ctx->drm_state != nullptr) {
        fd = static_cast<const drm_state*>(ctx->drm_state)->fd;
    }
    VkVaDevice* device = nullptr;
    std::string error;
    const VAStatus status = VkVaDevice::Get(fd, &device, &error);
    if (status != VA_STATUS_SUCCESS) {
        const std::string message = "vulkan_drv_video: " + error + "\n";
        if (ctx->error_callback != nullptr) {
            ctx->error_callback(ctx, message.c_str());
        } else {
            fputs(message.c_str(), stderr);
        }
        return status;
    }
    if (!device->nodeMismatch.empty()) {
        const std::string message = "vulkan_drv_video: " + device->nodeMismatch + "\n";
        if (ctx->info_callback != nullptr) {
            ctx->info_callback(ctx, message.c_str());
        } else {
            fputs(message.c_str(), stderr);
        }
    }
    return VkVaDriver::Initialize(ctx, std::make_unique<VkVaVulkanBackend>(device));
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
