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
 * vaGetImage and vaPutImage run the filter too, for an image whose subsampling, bit depth or color model is not
 * the surface's.
 *
 * Padding. An encoder reads whole blocks of its input picture, so the image of a 4:2:2 or 4:4:4 surface holds the blocks
 * the device's encoders read its format in (SurfaceExtent). A picture written by a copy (vaPutImage, video processing, a
 * linear import) fills the columns and rows beyond the surface's size with its last column and row (WithPadding). A
 * decoded picture is as large as the stream codes it.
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
 * Exports that come back. A client can import a dma-buf it exported from a surface, also through the descriptor of
 * linear buffers. The import is then the exported image itself, in its own layout and size (VkVaDmaBuf.h), so that
 * decodes and video processing write the client's buffer.
 *
 * Environment: VULKAN_VA_ASYNC, VULKAN_VA_IMPORT_CACHE (the import cache's entries, 8 by default; 0 turns
 * it off), VULKAN_VA_IMAGE_POOL (the image pool's, 4 by default; 0 turns it off), and those of VkVaDevice.h
 * and VkVaDriver.h.
 */

#if VA_API_SUPPORT

#include <va/va_drmcommon.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "VkCodecUtils/VkBufferResource.h"
#include "VkCodecUtils/VkImageResource.h"
#include "VkCodecUtils/VulkanFilterYuvCompute.h"
#include "VkVaDecode.h"
#include "VkVaDevice.h"
#include "VkVaDmaBuf.h"
#include "VkVaDriver.h"
#include "VkVaEglFormats.h"
#include "VkVaEncodeSession.h"
#include "VkVaLruCache.h"
#include "VkVaPixelLayout.h"
#include "VkVaVideoProc.h"
#if VKVA_EXPERIMENTAL_OPAQUE_FD
#include "VkVaOpaqueFd.h"
#endif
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
constexpr uint32_t kDrmFormatRG88 = DrmFourcc('R', 'G', '8', '8');
constexpr uint32_t kDrmFormatRG1616 = DrmFourcc('R', 'G', '3', '2');
constexpr uint32_t kDrmFormatNV12 = DrmFourcc('N', 'V', '1', '2');
constexpr uint32_t kDrmFormatP010 = DrmFourcc('P', '0', '1', '0');
constexpr uint32_t kDrmFormatP012 = DrmFourcc('P', '0', '1', '2');

// A VA surface format: a two-plane image of its chroma subsampling and bit depth, whatever layout the fourcc names
// (VkVaPixelLayout.h); or, for rgb, one plane of packed pixels, which only video processing and the image copies use.
struct SurfaceFormat {
    const VkVaPixelLayout* layout;
    uint32_t fourcc;
    VkFormat format;
    VkVideoChromaSubsamplingFlagBitsKHR chroma;
    VkVideoComponentBitDepthFlagBitsKHR bitDepth;
    uint32_t bytesPerSample;  // luma; a chroma texel holds two samples. RGB: a pixel's bytes
    VkVaDrmFormats drm;
    bool rgb;

    // The size of a plane, of a picture in whole chroma samples.
    VkExtent2D PlaneExtent(uint32_t plane, VkExtent2D extent) const {
        return (plane == 0) ? extent : VkExtent2D{extent.width >> layout->chromaShiftX, extent.height >> layout->chromaShiftY};
    }
    // A size rounded up to whole chroma samples.
    VkExtent2D WholeChroma(uint32_t width, uint32_t height) const {
        const uint32_t x = (1u << layout->chromaShiftX) - 1;
        const uint32_t y = (1u << layout->chromaShiftY) - 1;
        return {(width + x) & ~x, (height + y) & ~y};
    }
    // Whether a rectangle at (x, y) starts on a chroma sample.
    bool OnChromaSample(uint32_t x, uint32_t y) const {
        const VkExtent2D whole = WholeChroma(x, y);
        return (whole.width == x) && (whole.height == y);
    }
    VkImageAspectFlags PlaneAspect(uint32_t plane) const {
        return rgb ? VK_IMAGE_ASPECT_COLOR_BIT : ((plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT);
    }
    // The bytes of one texel of a plane: a luma sample, or a pair of chroma samples.
    uint32_t TexelBytes(uint32_t plane) const { return (plane == 0) ? bytesPerSample : 2 * bytesPerSample; }
    // A linear dma-buf holds the two planes of a 4:2:0 image.
    bool LinearImport() const { return layout->TwoPlane420(); }
};

// Never destroyed: every surface points to its entry, and a thread can still use one while the process exits.
const std::vector<SurfaceFormat>& SurfaceFormats() {
    static const std::vector<SurfaceFormat>* const formats = new std::vector<SurfaceFormat>([] {
        std::vector<SurfaceFormat> list;
        for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
            for (const uint32_t fourcc : VkVaSurfaceFourccs(video.rtFormat)) {
                const VkVaPixelLayout* layout = VkVaFindPixelLayout(fourcc);
                const uint32_t composed = (fourcc == VA_FOURCC_NV12)   ? kDrmFormatNV12
                                          : (fourcc == VA_FOURCC_P010) ? kDrmFormatP010
                                          : (fourcc == VA_FOURCC_P012) ? kDrmFormatP012
                                                                       : 0;
                const bool wide = (layout->sampleBytes == 2);
                const VkVaDrmFormats drm = {composed, wide ? kDrmFormatR16 : kDrmFormatR8, wide ? kDrmFormatGR1616 : kDrmFormatGR88,
                                            wide ? kDrmFormatRG1616 : kDrmFormatRG88};
                list.push_back({layout, fourcc, video.format, video.chroma, video.bitDepth, layout->sampleBytes, drm, false});
            }
        }
        for (const uint32_t fourcc : VkVaSurfaceFourccs(VA_RT_FORMAT_RGB32)) {
            list.push_back({VkVaFindPixelLayout(fourcc),
                            fourcc,
                            VkVaIsBgr(fourcc) ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM,
                            VK_VIDEO_CHROMA_SUBSAMPLING_INVALID_KHR,
                            VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
                            4,
                            {},
                            true});
        }
        return list;
    }());
    return *formats;
}

const SurfaceFormat* FindSurfaceFormat(uint32_t fourcc) {
    for (const SurfaceFormat& format : SurfaceFormats()) {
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

// A storage image of video processing: an RGB surface's own image, or the intermediate a Y'CbCr surface or a client's
// image is copied into or out of. Shared by the queue family of the surface copies and the compute family.
struct ProcImage {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    VkSharedBaseObj<VkImageResource> image;
    VkSharedBaseObj<VkImageResourceView> view;
    // In VK_IMAGE_LAYOUT_GENERAL, where every user of an RGB image leaves it. False for an image that holds no picture:
    // before its first use, and an intermediate once it is copied into its surface.
    bool general = false;
    // The image's last access, which the next one waits for on the GPU.
    std::vector<vk::video::dec::SurfaceWait> last;
};

// The host copy of a surface that derived images map (vaDeriveImage): a host-visible buffer of the
// surface's whole extent, in the derived image's layout, that the GPU copies the surface's image into
// (vaMapBuffer, when the surface's picture changed since) and out of (vaUnmapBuffer, when the client
// changed the copy). Made at a surface's first derive and kept with it; a derived image holds it too.
struct DerivedCopy {
    std::shared_ptr<const void> needs;  // as the surface's (VkVaBackendState); the first member, which goes last
    std::mutex mutex;                   // one map or unmap at a time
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
    VkExtent2D extent = {};  // the image's extent: the VA size rounded up to whole blocks (SurfaceExtent)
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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    std::unique_ptr<VkVaOpaqueLease> opaque;
#endif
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
    // The export the surface is imported from, when the device made the buffer, and the surface's own latest one:
    // VkVaExports remembers both while the surface exists.
    VkVaExports::Hold importedExport;
    VkVaExports::Hold latestExport;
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

// What a processing context keeps, and the backend for the images it converts: a command buffer on the compute queue,
// the timeline the filter runs signal, the filters, and the intermediates of their input and output.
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
    // The images of the filter run in flight, which also uses the command buffer and the fence; empty when the last run
    // completed.
    std::vector<VkSharedBaseObj<VkImageResourceView>> inFlight;

    // Waits for the filter run in flight. VK_TIMEOUT leaves it in flight.
    VkResult Wait() {
        if (inFlight.empty()) {
            return VK_SUCCESS;
        }
        const VkResult result = device->vkDevCtx.WaitForFences(device->vkDevCtx, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000);
        if (result != VK_TIMEOUT) {
            inFlight.clear();
        }
        return result;
    }

    // A run in flight uses the state until it completes or the device is lost.
    ~ProcState() {
        while (Wait() == VK_TIMEOUT) {
        }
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

// The filter between two surface formats, at most one of them RGB. yuv is the Y'CbCr side of the job (the input of a
// Y'CbCr copy).
ProcFilterKey FilterKeyOf(const SurfaceFormat& input, const SurfaceFormat& output, const VkVaProcSide& yuv) {
    ProcFilterKey key;
    key.type = input.rgb ? VulkanFilterYuvCompute::RGBA2YCBCR
                         : (output.rgb ? VulkanFilterYuvCompute::YCBCR2RGBA : VulkanFilterYuvCompute::YCBCRCOPY);
    key.input = input.format;
    key.output = output.format;
    key.model = ModelOf(yuv.matrix);
    key.range = yuv.fullRange ? VK_SAMPLER_YCBCR_RANGE_ITU_FULL : VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
    return key;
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
    explicit VkVaVulkanBackend(VkVaDevice* device) : m_deviceUse(std::make_shared<const DeviceUse>(device)), m_device(device) {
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
        return m_device->Surfaces(format->format).MemoryTypes(caps.entrypoint, m_device->LinearImport() && format->LinearImport());
    }

    VAStatus CreateSurface(VkVaSurface& surface, const VkVaSurfaceRequest& request) override;
    VAStatus CreateContext(VkVaContext& context) override;
    VAStatus EndPicture(VkVaContext& context, const VkVaPicture& picture) override;
    VAStatus SyncSurface(VASurfaceID id, VkVaSurface& surface, uint64_t timeoutNs) override;
    VAStatus QuerySurfaceStatus(VASurfaceID id, VkVaSurface& surface, VASurfaceStatus* status) override;
    VAStatus QuerySurfaceError(VASurfaceID id, VkVaSurface& surface, VAStatus errorStatus, void** errorInfo) override;
    VAStatus ExportSurface(VASurfaceID id, VkVaSurface& surface, uint32_t memoryType, uint32_t flags, void* descriptor) override;
    void LayoutImage(const VkVaPixelLayout& layout, uint32_t width, uint32_t height, VAImage* image) const override;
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
        if ((state == nullptr) || !state->encode) {
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        }
        const VAStatus status = VkVaEncodeSession::CreateCodedBuffer(buffer);
        if (status == VA_STATUS_SUCCESS) {
            buffer.backend->needs = m_deviceUse;
        }
        return status;
    }
    VAStatus MapCodedBuffer(VkVaBuffer& buffer, void** segments) override {
        return VkVaEncodeSession::MapCodedBuffer(buffer, segments);
    }
    VAStatus SyncCodedBuffer(VkVaBuffer& buffer, uint64_t timeoutNs) override {
        return VkVaEncodeSession::SyncCodedBuffer(buffer, timeoutNs);
    }

   private:
    // The image's extent of a width x height Y'CbCr surface: whole macroblocks or coding blocks, and the decoders'
    // picture access granularity. A client may ask for the visible size of a stream whose coded size is larger (1080
    // rows for 1088). The image of a 4:2:2 or 4:4:4 surface also holds the blocks in which the device's encoders read
    // its format, because an encoder that reads past the image can fault. A 4:2:0 image is not rounded to them: exports,
    // derived images and imports share its layout with the client.
    VkExtent2D SurfaceExtent(const SurfaceFormat& format, uint32_t width, uint32_t height) const {
        VkExtent2D block = m_granularity;
        if (!format.layout->TwoPlane420()) {
            for (const VkVaEncodeProbe& encode : m_device->encodeProbes) {
                const std::vector<VkFormat>& inputs = encode.inputFormats;
                if (std::find(inputs.begin(), inputs.end(), format.format) != inputs.end()) {
                    const VkExtent2D& input = encode.encodeCapabilities.encodeInputPictureGranularity;
                    block = {std::max(block.width, input.width), std::max(block.height, input.height)};
                }
            }
        }
        return {AlignUp(AlignUp(width, 16), block.width), AlignUp(AlignUp(height, 16), block.height)};
    }
    // The size, from the surface's position at, that a picture of size written there fills with its padding: a picture
    // that reaches the surface's right or bottom edge goes on to the end of its last block, inside the image. The client
    // cannot address those columns and rows, so the padding overwrites nothing of the client's.
    VkExtent2D WithPadding(const VkVaSurface& surface, const VulkanSurface& state, VkOffset2D at, VkExtent2D size) const {
        const VkExtent2D end = {static_cast<uint32_t>(at.x) + size.width, static_cast<uint32_t>(at.y) + size.height};
        const VkExtent2D blocks = SurfaceExtent(*state.format, end.width, end.height);
        if (end.width >= surface.width) {
            size.width = std::min(blocks.width, state.extent.width) - static_cast<uint32_t>(at.x);
        }
        if (end.height >= surface.height) {
            size.height = std::min(blocks.height, state.extent.height) - static_cast<uint32_t>(at.y);
        }
        return size;
    }
    // Records the padding of a picture that earlier copies of the command buffer wrote into a Y'CbCr image in the
    // general layout: size at the position at, whose luma can end at an odd column or row. padded is WithPadding's.
    void RecordPadding(VkCommandBuffer commandBuffer, const SurfaceFormat& format, VkImage image, uint32_t layer, VkOffset2D at,
                       VkExtent2D size, VkExtent2D padded) const;
    // vaEndPicture of an encode context: the session encodes from the target surface, and the encode
    // becomes the surface's last access.
    // rtFormat: the configuration's, whose samples the encode session reads.
    VAStatus EncodePicture(VulkanContext& state, uint32_t rtFormat, const VkVaPicture& picture);
    // The decode context of a context's first picture: a parked stream the picture continues, or a
    // new one. A picture that starts a stream releases the parked streams of its profile.
    VAStatus StartDecode(VulkanContext& state, const std::vector<VkVaBufferView>& buffers);
    // The decode device surface of a VA surface, made at its first use.
    VAStatus AcquireSurface(VkVaSurface& surface, SurfaceId* id);
    // The decode device surface of a VA surface id, without making one; NoSurface for none.
    SurfaceId FindSurface(VASurfaceID id);
    // A DRM_PRIME import (VASurfaceAttribExternalBuffers) of a buffer the device did not export: the request's
    // buffer, in the linear layout its descriptor gives, imported as a Vulkan buffer the surface copies from; or the
    // import of a destroyed surface of the same dma-buf in the same layout, from the import cache.
    VAStatus ImportLinearSource(VulkanSurface& state, const VkVaSurface& surface, const VkVaSurfaceRequest& request);
    // Takes the image of an imported dma-buf from its exporter, with the picture the buffer holds.
    VAStatus AcquireImportedImage(SurfaceId id);
    // Copies a linear import's buffer into the surface's image, with its padding. The client writes its
    // buffer when it likes, so the copy runs before every GPU read of the surface.
    VAStatus LoadLinearSource(VkVaSurface& surface, SurfaceId id);
    // Copies a rectangle between a surface and the image's buffer (toImage: vaGetImage).
    VAStatus CopyImage(VkVaSurface& surface, VkVaImage& image, int surfaceX, int surfaceY, int imageX, int imageY, uint32_t width,
                       uint32_t height, bool toImage);
    // CopyImage for an image whose layout is of another RT format than the surface's: the filter converts between them.
    // VA_STATUS_ERROR_INVALID_IMAGE_FORMAT without video processing of both formats.
    VAStatus ConvertImage(VkVaSurface& surface, VkOffset2D surfaceAt, VkVaImage& image, const VkVaPixelLayout& layout,
                          const VkVaRect& rect, bool toImage);

    // Video processing (the file comment). What a processing context needs, at vaCreateContext, and the image
    // conversions.
    VAStatus CreateProcState(std::unique_ptr<ProcState>* proc);
    // vaEndPicture of a processing context, whose configuration caps describes: the picture runs and completes.
    VAStatus ProcessPicture(VulkanContext& state, const VkVaProfileCaps& caps, const VkVaPicture& picture);
    // An image of video processing of format and extent, in the undefined layout.
    VkResult CreateProcImage(VkFormat format, VkExtent2D extent, ProcImage* image);
    // Makes an intermediate of format and extent, unless *image is one.
    VAStatus Intermediate(VkFormat format, VkExtent2D extent, ProcImage* image);
    // The state's filter for key, made at its first use.
    VkResult ProcFilter(ProcState& proc, const ProcFilterKey& key, VulkanFilter** filter);
    // The image the filter reads a surface from: an RGB surface's own, or the state's input intermediate with the
    // Y'CbCr surface's pixels.
    VAStatus FilterInput(ProcState& proc, VkVaSurface& surface, ProcImage** image);
    // Runs the filter of key from the rectangle of input at offset into the top left extent of output, and waits for it.
    VAStatus RunFilter(ProcState& proc, const ProcFilterKey& key, ProcImage& input, VkOffset2D offset, VkExtent2D inputExtent,
                       ProcImage& output, VkExtent2D outputExtent);
    // RunFilter into the rectangle of a surface at surfaceAt, which is (0, 0) for an RGB surface.
    VAStatus FilterToSurface(ProcState& proc, const ProcFilterKey& key, ProcImage& input, VkOffset2D offset, VkExtent2D inputExtent,
                             VkVaSurface& surface, VkOffset2D surfaceAt, VkExtent2D outputExtent);
    // Copies a rectangle in whole chroma samples between a Y'CbCr surface, where it starts at surfaceAt, and the top left
    // of a processing image (toImage: into the image). A copy into the surface writes the picture's padding too. The copy
    // waits on the GPU for the accesses of both, and is recorded as the last write of the surface and as the last access of
    // the image.
    VAStatus CopyProcSurface(VkVaSurface& surface, VkOffset2D surfaceAt, ProcImage& image, bool toImage, VkExtent2D extent);
    // Copies a rectangle between a processing image, where it starts at procAt, and a client's image of the same RT format
    // (toImage: into the client's image). format is the processing image's.
    VAStatus CopyProcImage(const SurfaceFormat& format, ProcImage& proc, VkOffset2D procAt, VkVaImage& image, const VkVaRect& rect,
                           bool toImage);
    // Records commands that use images on the compute queue, submits them after waits and waits for them; *done is their
    // value on the state's timeline, set once they are submitted.
    VkResult RunCompute(ProcState& proc, const std::function<void(VkCommandBuffer)>& record,
                        const std::vector<vk::video::dec::SurfaceWait>& waits,
                        std::vector<VkSharedBaseObj<VkImageResourceView>> images, vk::video::dec::SurfaceWait* done);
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

    // The display's use of the device (VkVaDevice::Get). The states of its surfaces, contexts and coded buffers
    // (VkVaBackendState::needs) and the derived copies share it: the last of them can go after the backend. The first
    // member, so the backend's share ends after everything the other members made on the device.
    struct DeviceUse {
        explicit DeviceUse(VkVaDevice* used) : device(used) {}
        DeviceUse(const DeviceUse&) = delete;
        DeviceUse& operator=(const DeviceUse&) = delete;
        ~DeviceUse() { device->Release(); }
        VkVaDevice* const device;
    };
    const std::shared_ptr<const DeviceUse> m_deviceUse;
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
    // Video processing: one picture, RGB image copy or image conversion at a time. The queue families its images are
    // shared by, each once; set at the first processing image.
    std::mutex m_procMutex;
    uint32_t m_procFamilies[2] = {};
    uint32_t m_procFamilyCount = 0;
    // What the image conversions run the filter with (ConvertImage); made at the first one.
    std::unique_ptr<ProcState> m_convert;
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

VAStatus VkVaVulkanBackend::CreateSurface(VkVaSurface& surface, const VkVaSurfaceRequest& request) {
    const SurfaceFormat* format = FindSurfaceFormat(request.fourcc);
    if (format == nullptr) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    // A dma-buf this device exported is an image, also in a DRM_PRIME descriptor, which stands for a linear buffer of
    // any other exporter.
    const int dmabuf = VkVaRequestedDmaBuf(request);
    std::optional<VkVaExports::Export> exported = m_device->exports.Find(dmabuf);
    VkVaSurfaceRequest source = request;
    if (exported) {
        source.memoryType = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    }
    // A private image can serve an ordinary VA allocation, never a request for
    // external backing. Reject these before creating the logical device or taking an FD.
    const auto storage = m_device->Surfaces(format->format);
    const VAStatus supported = storage.CheckRequest(source, m_device->LinearImport() && format->LinearImport());
    if (supported != VA_STATUS_SUCCESS) {
        return supported;
    }
    const VAStatus created = CreateDevice();
    if (created != VA_STATUS_SUCCESS) {
        return created;
    }
    auto state = std::make_unique<VulkanSurface>();
    state->needs = m_deviceUse;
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
    state->extent = SurfaceExtent(*format, request.width, request.height);
    // Native and shared images can have different encode support at each bit depth.
    state->encodeInput = storage.encodeInput;
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    if (!storage.modifier && request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_VA &&
        (format->fourcc == VA_FOURCC_NV12 || format->fourcc == VA_FOURCC_P010)) {
        state->opaque = VkVaOpaqueLease::TryCreate(*m_device, format->format, state->extent, state->encodeInput);
    }
#endif
    if (source.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        VkVaDmaBufImage image;
        if (!VkVaDescribeImport(request, format->drm, exported ? &exported->image : nullptr, &image)) {
            driver->Log(VkVaLogLevel::Warning, "vaCreateSurfaces: descriptor %u is not of a %ux%u image the driver imports\n",
                        request.externalIndex, request.width, request.height);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        vk::video::dec::SurfaceImportInfo info;
        info.source = vk::video::dec::SurfaceImportInfo::Source::DmaBuf;
        info.format = format->format;
        info.extent = {image.width, image.height};
        info.fd = dmabuf;
        info.drmFormatModifier = image.drmFormatModifier;
        info.allocationSize = image.size;
        static_assert(VkVaDmaBufImage::kMaxPlanes == vk::video::dec::MaxSurfacePlanes);
        info.planeCount = image.planeCount;
        for (uint32_t p = 0; p < image.planeCount; p++) {
            info.planeLayouts[p].offset = image.offsets[p];
            info.planeLayouts[p].rowPitch = image.pitches[p];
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
        if (exported) {
            state->importedExport = std::move(exported->hold);
        }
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
    const VkExtent2D whole = state.format->WholeChroma(surface.width, surface.height);
    for (uint32_t plane = 0; plane < 2; plane++) {
        const VkExtent2D extent = state.format->PlaneExtent(plane, whole);
        const uint32_t texel = state.format->TexelBytes(plane);
        if ((external->pitches[plane] < extent.width * texel) || ((external->pitches[plane] % texel) != 0) ||
            ((external->offsets[plane] % 4) != 0) ||
            (external->offsets[plane] + static_cast<VkDeviceSize>(external->pitches[plane]) * extent.height >
             external->data_size)) {
            driver->Log(VkVaLogLevel::Warning, "vaCreateSurfaces: DRM_PRIME plane %u (offset %u, pitch %u) does not fit\n", plane,
                        external->offsets[plane], external->pitches[plane]);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }

    const int clientFd = static_cast<int>(external->buffers[request.externalIndex]);
    // The import cache's key (VkVaLruCache.h): the dma-buf's identity and the layout the client describes.
    VkVaLinearImportKey key;
    const std::optional<VkVaDmaBufId> keyed = (m_importCache->Capacity() > 0) ? VkVaIdentifyDmaBuf(clientFd) : std::nullopt;
    if (keyed) {
        key.device = keyed->device;
        key.inode = keyed->inode;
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

void VkVaVulkanBackend::RecordPadding(VkCommandBuffer commandBuffer, const SurfaceFormat& format, VkImage image, uint32_t layer,
                                      VkOffset2D at, VkExtent2D size, VkExtent2D padded) const {
    // The last column copied to the right, then the last row, now as wide as the padding reaches, copied below.
    for (const bool columns : {true, false}) {
        std::vector<VkImageCopy> copies;
        for (uint32_t plane = 0; plane < 2; plane++) {
            const VkExtent2D corner = format.PlaneExtent(plane, {static_cast<uint32_t>(at.x), static_cast<uint32_t>(at.y)});
            const VkExtent2D filled = (plane == 0) ? size : format.PlaneExtent(plane, format.WholeChroma(size.width, size.height));
            const VkExtent2D full = format.PlaneExtent(plane, padded);
            const uint32_t first = columns ? filled.width : filled.height;
            const auto offset = [&](uint32_t line) {
                return VkOffset3D{static_cast<int32_t>(corner.width + (columns ? line : 0)),
                                  static_cast<int32_t>(corner.height + (columns ? 0 : line)), 0};
            };
            VkImageCopy copy = {};
            copy.srcSubresource = {format.PlaneAspect(plane), 0, layer, 1};
            copy.srcOffset = offset(first - 1);
            copy.dstSubresource = copy.srcSubresource;
            copy.extent = columns ? VkExtent3D{1, filled.height, 1} : VkExtent3D{full.width, 1, 1};
            for (uint32_t line = first; line < (columns ? full.width : full.height); line++) {
                copy.dstOffset = offset(line);
                copies.push_back(copy);
            }
        }
        if (copies.empty()) {
            continue;
        }
        const VkImageMemoryBarrier2KHR barrier =
            LayerBarrier(image, layer, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COPY_BIT_KHR,
                         VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR, VK_PIPELINE_STAGE_2_COPY_BIT_KHR,
                         VK_ACCESS_2_TRANSFER_READ_BIT_KHR | VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR);
        VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
        m_device->vkDevCtx.CmdCopyImage(commandBuffer, image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL,
                                        static_cast<uint32_t>(copies.size()), copies.data());
    }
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
    const SurfaceFormat& format = *state->format;
    // The client's luma ends at the surface's size, which can be odd.
    const VkExtent2D size = {surface.width, surface.height};
    const VkExtent2D whole = format.WholeChroma(size.width, size.height);
    const VkImageLayout layout = access.layout;
    const VkImage image = access.image;
    const uint32_t layer = access.arrayLayer;
    uint64_t copyValue = 0;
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
                const VkExtent2D extent = (plane == 0) ? size : format.PlaneExtent(plane, whole);
                regions[plane].bufferOffset = source.offsets[plane];
                regions[plane].bufferRowLength = source.pitches[plane] / format.TexelBytes(plane);
                regions[plane].imageSubresource = {format.PlaneAspect(plane), 0, layer, 1};
                regions[plane].imageExtent = {extent.width, extent.height, 1};
            }
            m_device->vkDevCtx.CmdCopyBufferToImage(commandBuffer, source.buffer, image, VK_IMAGE_LAYOUT_GENERAL, 2, regions);
            RecordPadding(commandBuffer, format, image, layer, {0, 0}, size, WithPadding(surface, *state, {0, 0}, whole));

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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    if (state->opaque && state->opaque->Busy()) {
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
#endif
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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    if (state.opaque) {
        info.exportHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    }
#endif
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
    state->needs = m_deviceUse;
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
        const VAStatus status = CreateProcState(&state->proc);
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

VAStatus VkVaVulkanBackend::EncodePicture(VulkanContext& state, uint32_t rtFormat, const VkVaPicture& picture) {
    const std::shared_ptr<VkVaSurface> target = driver->surfaces.Find(picture.target);
    // An imported dma-buf whose modifier the device does not import for encode is no encode input, nor is a
    // surface of another chroma subsampling or bit depth than the session's pictures.
    if (!target || !StateOf(*target)->encodeInput || (StateOf(*target)->format->layout->rtFormat != rtFormat)) {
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
    input.extent = StateOf(*target)->extent;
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
        return EncodePicture(*state, context.config->rtFormat, picture);
    }
    if (state->proc) {
        return ProcessPicture(*state, *context.config->caps, picture);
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
    const VkVideoChromaSubsamplingFlagsKHR surfaceChroma = VkVaSurfaceChroma(job->format.chromaSubsampling);
    const VkVaDecodeProbe* probe = VkVaFindProbe(m_device->probe, context.config->profile, surfaceChroma, job->format.lumaBitDepth);
    if ((probe != nullptr) &&
        ((pictureExtent.width < probe->minCodedExtent.width) || (pictureExtent.height < probe->minCodedExtent.height) ||
         (pictureExtent.width > probe->maxCodedExtent.width) || (pictureExtent.height > probe->maxCodedExtent.height))) {
        driver->Log(VkVaLogLevel::Error, "picture %llu is %ux%u, the device decodes %ux%u to %ux%u\n",
                    static_cast<unsigned long long>(context.pictureCount), pictureExtent.width, pictureExtent.height,
                    probe->minCodedExtent.width, probe->minCodedExtent.height, probe->maxCodedExtent.width,
                    probe->maxCodedExtent.height);
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    // VA-API has no attribute for it: a device may decode an H.264 profile in progressive sequences only.
    if (job->format.interlaced && (probe != nullptr) && !probe->interlaced) {
        driver->Log(VkVaLogLevel::Error, "picture %llu is of an interlaced sequence, which the device does not decode in %s\n",
                    static_cast<unsigned long long>(context.pictureCount), VkVaProfileName(context.config->profile).c_str());
        return VA_STATUS_ERROR_UNIMPLEMENTED;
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
        // No surface has luma and chroma samples of different depths. A monochrome picture has no chroma samples.
        const bool monochrome = job->format.chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
        if ((state->format->chroma != surfaceChroma) || (state->format->bitDepth != job->format.lumaBitDepth) ||
            (!monochrome && (state->format->bitDepth != job->format.chromaBitDepth))) {
            driver->Log(VkVaLogLevel::Error,
                        "picture %llu has chroma flag 0x%x and bit depth flags 0x%x and 0x%x, its surface %#x 0x%x and 0x%x\n",
                        static_cast<unsigned long long>(context.pictureCount), job->format.chromaSubsampling,
                        job->format.lumaBitDepth, job->format.chromaBitDepth, id, state->format->chroma, state->format->bitDepth);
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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
        if (reference && StateOf(*reference)->opaque && StateOf(*reference)->opaque->Busy()) {
            return VA_STATUS_ERROR_SURFACE_BUSY;
        }
#endif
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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    VulkanSurface* state = StateOf(surface);
    if (state->opaque && state->opaque->Busy()) {
        std::lock_guard<std::mutex> lock(state->mutex);
        return state->opaque->Reclaim(id, timeoutNs);
    }
#endif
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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    if (StateOf(surface)->opaque && StateOf(surface)->opaque->Busy()) {
        *status = VASurfaceRendering;
        return VA_STATUS_SUCCESS;
    }
#endif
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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    if (memoryType == VKVA_MEM_TYPE_OPAQUE_FD_V1) {
        VulkanSurface* state = StateOf(surface);
        if (!state->opaque) {
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
        if (flags != VA_EXPORT_SURFACE_READ_ONLY) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        return state->opaque->Export(state->id, surface.width, surface.height, *static_cast<VkvaOpaqueFrame*>(descriptor));
    }
#endif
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
    const SurfaceFormat& format = *StateOf(surface)->format;
    // This calls into the client's EGL: never with a lock of the surface held.
    const uint32_t chromaName =
        separate ? VkVaExportedPlaneName(format.drm.chroma, format.drm.chromaEgl, m_device->EglNamesRg()) : 0;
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
    VkVaDmaBufImage image;
    image.fourcc = format.fourcc;
    image.width = exportedState->extent.width;
    image.height = exportedState->extent.height;
    image.drmFormatModifier = exported.drmFormatModifier;
    image.size = exported.allocationSize;
    image.planeCount = exported.planeCount;
    for (uint32_t p = 0; p < exported.planeCount; p++) {
        image.offsets[p] = exported.planeLayouts[p].offset;
        image.pitches[p] = exported.planeLayouts[p].rowPitch;
    }
    exportedState->latestExport = m_device->exports.Add(exported.fd, image);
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
        prime->layers[0].drm_format = format.drm.luma;
        prime->layers[1].drm_format = chromaName;
        for (uint32_t plane = 0; plane < 2; plane++) {
            prime->layers[plane].num_planes = 1;
            prime->layers[plane].object_index[0] = 0;
            prime->layers[plane].offset[0] = static_cast<uint32_t>(exported.planeLayouts[plane].offset);
            prime->layers[plane].pitch[0] = static_cast<uint32_t>(exported.planeLayouts[plane].rowPitch);
        }
    } else {
        prime->num_layers = 1;
        prime->layers[0].drm_format = format.drm.composed;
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
    const SurfaceFormat& format = *state->format;
    const VkVaPixelLayout* imageLayout = VkVaFindPixelLayout(image.image.format.fourcc);
    if (imageLayout == nullptr) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }
    const VkVaRect imageRect = {static_cast<uint32_t>(imageX), static_cast<uint32_t>(imageY), width, height};
    if (imageLayout->rtFormat != format.layout->rtFormat) {
        return ConvertImage(surface, {surfaceX, surfaceY}, image, *imageLayout, imageRect, toImage);
    }
    if (state->rgb) {
        std::lock_guard<std::mutex> lock(m_procMutex);
        return CopyProcImage(format, *state->rgb, {surfaceX, surfaceY}, image, imageRect, toImage);
    }
    // An image of the surface's pixels in any layout: the host converts between its rows and the two-plane rows
    // of the surface's image (VkVaPixelLayout.h). The rectangle has whole chroma samples.
    if (!format.OnChromaSample(static_cast<uint32_t>(surfaceX | imageX), static_cast<uint32_t>(surfaceY | imageY))) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const VkExtent2D whole = format.WholeChroma(width, height);
    width = whole.width;
    height = whole.height;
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

    // An upload writes its padding too: below a 1080-row picture, the 8 rows that complete the last macroblocks, which an
    // encoder reads.
    const VkExtent2D staged = toImage ? whole : WithPadding(surface, *state, {surfaceX, surfaceY}, whole);

    // A staging buffer with each plane's rows packed.
    const VkVaPackedPlanes planes = VkVaPackPlanes(*format.layout, staged.width, staged.height);
    VkSharedBaseObj<VkBufferResource> staging;
    VkResult result = AcquireStaging(planes.size, toImage, staging);
    if (result != VK_SUCCESS) {
        return Lost(result);
    }
    VkDeviceSize available = 0;
    uint8_t* mapped = staging->GetDataPtr(0, available);
    if ((mapped == nullptr) || (available < planes.size)) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    const VkVaRect rect = {static_cast<uint32_t>(imageX), static_cast<uint32_t>(imageY), width, height};
    if (!VkVaImageHolds(*imageLayout, image.image, image.buffer->data.size(), rect)) {
        ReleaseStaging(*m_stagingPool, toImage, staging);
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const VkVaTwoPlaneRows rows = {mapped, planes.pitches[0], mapped + planes.offsets[1], planes.pitches[1]};
    if (!toImage) {
        VkVaCopyImageRows(*imageLayout, image.image, image.buffer->data.data(), rect, rows, false);
        // The padding: each staged row's last texel (an interleaved chroma row's last pair) repeated
        // to the right, then each plane's last staged row repeated below.
        for (uint32_t plane = 0; plane < 2; plane++) {
            uint8_t* base = mapped + planes.offsets[plane];
            const size_t pitch = planes.pitches[plane];
            const size_t texel = format.TexelBytes(plane);
            const VkExtent2D filled = format.PlaneExtent(plane, whole);
            const size_t rowBytes = filled.width * texel;
            for (uint32_t row = 0; (rowBytes < pitch) && (row < filled.height); row++) {
                uint8_t* line = base + row * pitch;
                for (size_t column = rowBytes; column < pitch; column += texel) {
                    memcpy(line + column, line + rowBytes - texel, texel);
                }
            }
            for (uint32_t row = filled.height; row < format.PlaneExtent(plane, staged).height; row++) {
                memcpy(base + row * pitch, base + (filled.height - 1) * pitch, pitch);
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
            regions[plane].bufferOffset = planes.offsets[plane];
            regions[plane].imageSubresource = {(plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer,
                                               1};
            const VkExtent2D corner = format.PlaneExtent(plane, {static_cast<uint32_t>(surfaceX), static_cast<uint32_t>(surfaceY)});
            const VkExtent2D extent = format.PlaneExtent(plane, staged);
            regions[plane].imageOffset = {static_cast<int32_t>(corner.width), static_cast<int32_t>(corner.height), 0};
            regions[plane].imageExtent = {extent.width, extent.height, 1};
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
        VkVaCopyImageRows(*imageLayout, image.image, image.buffer->data.data(), rect, rows, true);
    } else {
        state->contentVersion++;
    }
    if (hostWait) {
        ReleaseStaging(*m_stagingPool, toImage, staging);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::CopyProcImage(const SurfaceFormat& format, ProcImage& proc, VkOffset2D procAt, VkVaImage& image,
                                          const VkVaRect& rect, bool toImage) {
    const VkVaPixelLayout& layout = *VkVaFindPixelLayout(image.image.format.fourcc);
    const VkExtent2D whole = format.WholeChroma(rect.width, rect.height);
    const VkVaRect imageRect = {rect.x, rect.y, whole.width, whole.height};
    if (!VkVaImageHolds(layout, image.image, image.buffer->data.size(), imageRect)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // A staging buffer with the rows of the two planes, or of the RGB pixels, packed.
    const uint32_t planeCount = format.rgb ? 1 : 2;
    VkVaPackedPlanes planes;
    if (format.rgb) {
        planes.pitches[0] = static_cast<size_t>(whole.width) * format.bytesPerSample;
        planes.size = planes.pitches[0] * whole.height;
    } else {
        planes = VkVaPackPlanes(*format.layout, whole.width, whole.height);
    }
    VkSharedBaseObj<VkBufferResource> staging;
    VkResult result = AcquireStaging(planes.size, toImage, staging);
    if (result != VK_SUCCESS) {
        return Lost(result);
    }
    VkDeviceSize available = 0;
    uint8_t* mapped = staging->GetDataPtr(0, available);
    if ((mapped == nullptr) || (available < planes.size)) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    const auto copyRows = [&] {
        uint8_t* data = image.buffer->data.data();
        if (format.rgb) {
            VkVaCopyRgbRows(layout, image.image, data, imageRect, format.fourcc, mapped, planes.pitches[0], toImage);
        } else {
            const VkVaTwoPlaneRows rows = {mapped, planes.pitches[0], mapped + planes.offsets[1], planes.pitches[1]};
            VkVaCopyImageRows(layout, image.image, data, imageRect, rows, toImage);
        }
    };
    if (!toImage) {
        copyRows();
    }
    vk::video::dec::SurfaceAccess after;
    after.waits = proc.last;
    const VkImageLayout copyLayout = toImage ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImage vkImage = proc.image->GetImage();
    const VkImageLayout oldLayout = proc.general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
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
            VkBufferImageCopy regions[2] = {};
            for (uint32_t plane = 0; plane < planeCount; plane++) {
                const VkExtent2D corner =
                    format.PlaneExtent(plane, {static_cast<uint32_t>(procAt.x), static_cast<uint32_t>(procAt.y)});
                const VkExtent2D extent = format.PlaneExtent(plane, whole);
                regions[plane].bufferOffset = planes.offsets[plane];
                regions[plane].imageSubresource = {format.PlaneAspect(plane), 0, 0, 1};
                regions[plane].imageOffset = {static_cast<int32_t>(corner.width), static_cast<int32_t>(corner.height), 0};
                regions[plane].imageExtent = {extent.width, extent.height, 1};
            }
            if (toImage) {
                m_device->vkDevCtx.CmdCopyImageToBuffer(commandBuffer, vkImage, copyLayout, staging->GetBuffer(), planeCount,
                                                        regions);
            } else {
                m_device->vkDevCtx.CmdCopyBufferToImage(commandBuffer, staging->GetBuffer(), vkImage, copyLayout, planeCount,
                                                        regions);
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
        driver->Log(VkVaLogLevel::Error, "the copy between an image and video processing failed (%d)\n", result);
        return Lost(result);
    }
    proc.general = true;
    proc.last = {{m_device->copyTimeline, copyValue}};
    if (toImage) {
        copyRows();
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
    info.flags = rgb ? 0 : VkVaDevice::kProcPlaneViews;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {extent.width, extent.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VkVaDevice::kProcImageUsage;
    info.sharingMode = (m_procFamilyCount > 1) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    info.queueFamilyIndexCount = (m_procFamilyCount > 1) ? m_procFamilyCount : 0;
    info.pQueueFamilyIndices = (m_procFamilyCount > 1) ? m_procFamilies : nullptr;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    *image = ProcImage();
    VkResult result = VkImageResource::Create(&m_device->vkDevCtx, &info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, image->image);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    result = VkImageResourceView::Create(&m_device->vkDevCtx, image->image, range, VK_IMAGE_USAGE_STORAGE_BIT, image->view);
    if (result == VK_SUCCESS) {
        image->format = format;
        image->extent = extent;
    }
    return result;
}

VAStatus VkVaVulkanBackend::Intermediate(VkFormat format, VkExtent2D extent, ProcImage* image) {
    if ((image->format == format) && (image->extent.width == extent.width) && (image->extent.height == extent.height)) {
        return VA_STATUS_SUCCESS;
    }
    const VkResult result = CreateProcImage(format, extent, image);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "no %ux%u video processing image (%d)\n", extent.width, extent.height, result);
        return Lost(result);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::CreateProcState(std::unique_ptr<ProcState>* state) {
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
    *state = std::move(proc);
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
    VkVaDevice::DestroyUnusedAtExit();
    if (result != VK_SUCCESS) {
        return result;
    }
    proc.filters.emplace_back(key, made);
    *filter = made.get();
    return VK_SUCCESS;
}

VAStatus VkVaVulkanBackend::CopyProcSurface(VkVaSurface& surface, VkOffset2D surfaceAt, ProcImage& image, bool toImage,
                                            VkExtent2D extent) {
    VulkanSurface* state = StateOf(surface);
    // An imported linear surface: the filter reads the client's buffer through the surface's image; it
    // never writes it, which the client does not read.
    if (state->linear && !toImage) {
        driver->Log(VkVaLogLevel::Error, "a write into an imported linear surface: the client writes its buffer\n");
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
    access.waits.insert(access.waits.end(), image.last.begin(), image.last.end());
    const VkImageLayout layout = access.layout;
    // The copies of the padding read and write the surface's image.
    const VkExtent2D padded = toImage ? extent : WithPadding(surface, *state, surfaceAt, extent);
    const bool pads = (padded.width != extent.width) || (padded.height != extent.height);
    const VkImageLayout surfaceLayout =
        toImage ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : (pads ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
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
                const SurfaceFormat& format = *state->format;
                const VkImageSubresourceLayers surfaceLayers = {format.PlaneAspect(plane), 0, layer, 1};
                const VkImageSubresourceLayers imageLayers = {format.PlaneAspect(plane), 0, 0, 1};
                regions[plane].srcSubresource = toImage ? surfaceLayers : imageLayers;
                regions[plane].dstSubresource = toImage ? imageLayers : surfaceLayers;
                const VkExtent2D corner =
                    format.PlaneExtent(plane, {static_cast<uint32_t>(surfaceAt.x), static_cast<uint32_t>(surfaceAt.y)});
                VkOffset3D& surfaceOffset = toImage ? regions[plane].srcOffset : regions[plane].dstOffset;
                surfaceOffset = {static_cast<int32_t>(corner.width), static_cast<int32_t>(corner.height), 0};
                const VkExtent2D planeExtent = format.PlaneExtent(plane, extent);
                regions[plane].extent = {planeExtent.width, planeExtent.height, 1};
            }
            if (toImage) {
                m_device->vkDevCtx.CmdCopyImage(commandBuffer, surfaceImage, surfaceLayout, procImage, imageLayout, 2, regions);
            } else {
                m_device->vkDevCtx.CmdCopyImage(commandBuffer, procImage, imageLayout, surfaceImage, surfaceLayout, 2, regions);
                if (pads) {
                    RecordPadding(commandBuffer, *state->format, surfaceImage, layer, surfaceAt, extent, padded);
                }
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
    image.general = toImage;
    image.last = {{m_device->copyTimeline, copyValue}};
    return VA_STATUS_SUCCESS;
}

VkResult VkVaVulkanBackend::RunCompute(ProcState& proc, const std::function<void(VkCommandBuffer)>& record,
                                       const std::vector<vk::video::dec::SurfaceWait>& waits,
                                       std::vector<VkSharedBaseObj<VkImageResourceView>> images,
                                       vk::video::dec::SurfaceWait* done) {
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
    proc.inFlight = std::move(images);
    *done = {proc.timeline, signal.value};
    return proc.Wait();
}

VAStatus VkVaVulkanBackend::FilterInput(ProcState& proc, VkVaSurface& surface, ProcImage** image) {
    VulkanSurface* state = StateOf(surface);
    if (state->rgb) {
        *image = state->rgb.get();
        return VA_STATUS_SUCCESS;
    }
    // The intermediate has the surface's whole extent, so the filter's edge clamp reads the surface's own pixels around
    // the source rectangle.
    *image = &proc.input;
    const VAStatus status = Intermediate(state->format->format, state->extent, &proc.input);
    return (status == VA_STATUS_SUCCESS) ? CopyProcSurface(surface, {0, 0}, proc.input, true, state->extent) : status;
}

VAStatus VkVaVulkanBackend::RunFilter(ProcState& proc, const ProcFilterKey& key, ProcImage& input, VkOffset2D offset,
                                      VkExtent2D inputExtent, ProcImage& output, VkExtent2D outputExtent) {
    VulkanFilter* filter = nullptr;
    VkResult result = ProcFilter(proc, key, &filter);
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "no video processing filter from VkFormat %d to VkFormat %d (%d)\n", key.input, key.output,
                    result);
        return (result == VK_ERROR_DEVICE_LOST) ? Lost(result) : VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    VkVideoPictureResourceInfoKHR inputInfo = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    inputInfo.codedOffset = offset;
    inputInfo.codedExtent = inputExtent;
    VkVideoPictureResourceInfoKHR outputInfo = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    outputInfo.codedExtent = outputExtent;
    // An image that holds no picture starts in the undefined layout. The pixels of an RGB surface outside the output
    // rectangle stay.
    const VkImageLayout inputLayout = input.general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    const VkImageLayout outputLayout = output.general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    std::vector<vk::video::dec::SurfaceWait> waits = input.last;
    waits.insert(waits.end(), output.last.begin(), output.last.end());
    vk::video::dec::SurfaceWait filtered;
    result = RunCompute(
        proc,
        [&](VkCommandBuffer commandBuffer) {
            const VkImageMemoryBarrier2KHR barriers[2] = {
                LayerBarrier(input.image->GetImage(), 0, inputLayout, VK_IMAGE_LAYOUT_GENERAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR, VK_ACCESS_2_MEMORY_WRITE_BIT_KHR,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_STORAGE_READ_BIT_KHR),
                LayerBarrier(output.image->GetImage(), 0, outputLayout, VK_IMAGE_LAYOUT_GENERAL,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,
                             VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT_KHR),
            };
            VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
            dependency.imageMemoryBarrierCount = 2;
            dependency.pImageMemoryBarriers = barriers;
            m_device->vkDevCtx.CmdPipelineBarrier2KHR(commandBuffer, &dependency);
            filter->RecordCommandBuffer(commandBuffer, 0, input.view.get(), &inputInfo, output.view.get(), &outputInfo);
        },
        waits, {input.view, output.view}, &filtered);
    // A submitted run is the last access of both images, whether its completion was seen or not.
    if (filtered.timeline) {
        input.general = true;
        input.last = {filtered};
        output.general = true;
        output.last = {filtered};
    }
    if (result != VK_SUCCESS) {
        driver->Log(VkVaLogLevel::Error, "the video processing filter failed (%d)\n", result);
        return Lost(result);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::FilterToSurface(ProcState& proc, const ProcFilterKey& key, ProcImage& input, VkOffset2D offset,
                                            VkExtent2D inputExtent, VkVaSurface& surface, VkOffset2D surfaceAt,
                                            VkExtent2D outputExtent) {
    VulkanSurface* state = StateOf(surface);
    if (state->rgb) {
        return RunFilter(proc, key, input, offset, inputExtent, *state->rgb, outputExtent);
    }
    VAStatus status = Intermediate(state->format->format, state->extent, &proc.output);
    if ((status != VA_STATUS_SUCCESS) ||
        ((status = RunFilter(proc, key, input, offset, inputExtent, proc.output, outputExtent)) != VA_STATUS_SUCCESS)) {
        return status;
    }
    // The output rectangle's whole chroma samples, inside the surface's image.
    const VkExtent2D whole = state->format->WholeChroma(outputExtent.width, outputExtent.height);
    return CopyProcSurface(surface, surfaceAt, proc.output, false,
                           {std::min(whole.width, state->extent.width - static_cast<uint32_t>(surfaceAt.x)),
                            std::min(whole.height, state->extent.height - static_cast<uint32_t>(surfaceAt.y))});
}

VAStatus VkVaVulkanBackend::ProcessPicture(VulkanContext& state, const VkVaProfileCaps& caps, const VkVaPicture& picture) {
    VkVaProcJob job;
    std::string why;
    VAStatus status = VkVaTranslateProcPicture(
        picture, caps,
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
    const SurfaceFormat& in = *StateOf(*input)->format;
    const SurfaceFormat& out = *StateOf(*output)->format;
    std::lock_guard<std::mutex> lock(m_procMutex);
    // The images of a run that is still in flight are replaced only once it completed.
    const VkResult ready = state.proc->Wait();
    if (ready != VK_SUCCESS) {
        return Lost(ready);
    }
    ProcImage* image = nullptr;
    if ((status = FilterInput(*state.proc, *input, &image)) != VA_STATUS_SUCCESS) {
        return status;
    }
    const VARectangle& from = job.input.region;
    return FilterToSurface(*state.proc, FilterKeyOf(in, out, in.rgb ? job.output : job.input), *image, {from.x, from.y},
                           {from.width, from.height}, *output, {0, 0}, {job.output.region.width, job.output.region.height});
}

VAStatus VkVaVulkanBackend::ConvertImage(VkVaSurface& surface, VkOffset2D surfaceAt, VkVaImage& image,
                                         const VkVaPixelLayout& layout, const VkVaRect& rect, bool toImage) {
    const SurfaceFormat& format = *StateOf(surface)->format;
    const VkVaProfileCaps* caps = m_device->caps.Find(VAProfileNone, VAEntrypointVideoProc);
    const uint32_t both = layout.rtFormat | format.layout->rtFormat;
    // vaCreateImage lays out every format the driver knows; the filter has the ones the device lists.
    const std::vector<VAImageFormat>& listed = m_device->caps.imageFormats;
    if ((caps == nullptr) || ((caps->rtFormats & both) != both) ||
        std::none_of(listed.begin(), listed.end(), [&](const VAImageFormat& entry) { return entry.fourcc == layout.fourcc; })) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }
    // The processing image that holds the client's pixels: a layout that only images have copies to and from the one of
    // its RT format's surfaces.
    const SurfaceFormat& pixels = *FindSurfaceFormat(layout.surface ? layout.fourcc : VkVaSurfaceFourccs(layout.rtFormat).front());
    if (!format.OnChromaSample(static_cast<uint32_t>(surfaceAt.x), static_cast<uint32_t>(surfaceAt.y)) ||
        !pixels.OnChromaSample(rect.x, rect.y)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (!toImage && format.rgb && ((surfaceAt.x != 0) || (surfaceAt.y != 0))) {
        driver->Log(VkVaLogLevel::Error, "vaPutImage converts into an RGB surface at (0, 0) only\n");
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    const VkExtent2D extent = {rect.width, rect.height};
    const VkExtent2D whole = pixels.WholeChroma(rect.width, rect.height);
    std::lock_guard<std::mutex> lock(m_procMutex);
    VAStatus status = m_convert ? VA_STATUS_SUCCESS : CreateProcState(&m_convert);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    ProcState& proc = *m_convert;
    const VkResult ready = proc.Wait();
    if (ready != VK_SUCCESS) {
        return Lost(ready);
    }
    if (!toImage) {
        if (((status = Intermediate(pixels.format, whole, &proc.input)) != VA_STATUS_SUCCESS) ||
            ((status = CopyProcImage(pixels, proc.input, {0, 0}, image, rect, false)) != VA_STATUS_SUCCESS)) {
            return status;
        }
        return FilterToSurface(proc, FilterKeyOf(pixels, format, {}), proc.input, {0, 0}, extent, surface, surfaceAt, extent);
    }
    ProcImage* input = nullptr;
    if (((status = FilterInput(proc, surface, &input)) != VA_STATUS_SUCCESS) ||
        ((status = Intermediate(pixels.format, whole, &proc.output)) != VA_STATUS_SUCCESS) ||
        ((status = RunFilter(proc, FilterKeyOf(format, pixels, {}), *input, surfaceAt, extent, proc.output, extent)) !=
         VA_STATUS_SUCCESS)) {
        return status;
    }
    return CopyProcImage(pixels, proc.output, {0, 0}, image, rect, true);
}

VAStatus VkVaVulkanBackend::GetImage(VASurfaceID, VkVaSurface& surface, int x, int y, uint32_t width, uint32_t height,
                                     VkVaImage& image) {
    return CopyImage(surface, image, x, y, 0, 0, width, height, true);
}

VAStatus VkVaVulkanBackend::PutImage(VASurfaceID, VkVaSurface& surface, VkVaImage& image, int srcX, int srcY, uint32_t width,
                                     uint32_t height, int dstX, int dstY) {
    return CopyImage(surface, image, dstX, dstY, srcX, srcY, width, height, false);
}

void VkVaVulkanBackend::LayoutImage(const VkVaPixelLayout& layout, uint32_t width, uint32_t height, VAImage* image) const {
    VkVaLayoutImage(layout, width, height, image);
    if (layout.TwoPlane420()) {
        // The layout of a surface's derived host copy, which holds the surface's whole extent: luma, then the interleaved
        // chroma, in 256-byte aligned rows.
        const VkExtent2D extent = SurfaceExtent(*FindSurfaceFormat(layout.fourcc), width, height);
        image->pitches[0] = AlignUp(extent.width * layout.sampleBytes, 256u);
        image->pitches[1] = image->pitches[0];
        image->offsets[1] = image->pitches[0] * extent.height;
        image->data_size = image->offsets[1] + image->pitches[1] * (extent.height / 2);
    }
}

VAStatus VkVaVulkanBackend::DeriveImage(VASurfaceID, VkVaSurface& surface, VAImage* image, uint8_t** bytes,
                                        std::shared_ptr<void>* holder) {
    VulkanSurface* state = StateOf(surface);
    // An imported surface is the client's buffer, which its producer writes unseen: no derived image,
    // and the client falls back to vaGetImage and vaPutImage. The host copy is two-plane 4:2:0.
    if (state->imported || !state->format->layout->TwoPlane420()) {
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
    image->format = *format;
    LayoutImage(*state->format->layout, surface.width, surface.height, image);
    // One copy per surface, made under its lock: two threads deriving it share one.
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->derived) {
        auto copy = std::make_shared<DerivedCopy>();
        copy->needs = m_deviceUse;
        copy->pitch = image->pitches[0];
        copy->chromaOffset = image->offsets[1];
        copy->size = image->data_size;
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
    *bytes = state->derived->bytes;
    *holder = state->derived;
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaVulkanBackend::MapDerived(VASurfaceID, VkVaSurface& surface) {
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    if (StateOf(surface)->opaque && StateOf(surface)->opaque->Busy()) {
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
#endif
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
#if VKVA_EXPERIMENTAL_OPAQUE_FD
    if (StateOf(surface)->opaque && StateOf(surface)->opaque->Busy()) {
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
#endif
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
        // The host copy's buffer, the surface's image and the timelines the copy waits on stay with the
        // copy until it completes: not the host copy itself, whose use of the device would keep the device
        // that holds this copy.
        result = m_device->SubmitCommands(
            record, access, [buffer = copy.buffer, image = m_device->decodeDevice->FindSurface(id), waits = access.waits]() {},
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
    std::unique_ptr<ProcState> convert;
    std::lock_guard<std::mutex> lock(m_contextsMutex);
    m_contexts.erase(std::remove(m_contexts.begin(), m_contexts.end(), state), m_contexts.end());
    // A display with no context keeps no client buffer or image alive: the caches close until the next context, and
    // the next image conversion makes its images again.
    if (m_contexts.empty()) {
        imports = m_importCache->SetOpen(false);
        images = m_imagePool->SetOpen(false);
        {
            std::lock_guard<std::mutex> proc(m_procMutex);
            convert = std::move(m_convert);
        }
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
