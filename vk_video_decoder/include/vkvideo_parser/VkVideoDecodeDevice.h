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
 * VkVideoDecodeDevice.h: the decode device, its surfaces, and the format a decode context is
 * configured with.
 *
 * A decode device owns the surfaces: the pictures a decode writes and references, named by 32-bit
 * ids that are unique on the device. A producer creates or imports them before any profile is
 * known, as a VA-API client does, or lets a decode context created with implicitSurfaces create
 * them from its own picture ids. Decode contexts (VkVideoDecodePacket.h) are created on the device
 * and resolve the surfaces of each packet through it.
 */

#ifndef VK_VIDEO_DECODE_DEVICE_H_
#define VK_VIDEO_DECODE_DEVICE_H_

#include <cstdint>
#include <vector>

#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "VkVideoDecodePacket.h"

class VkImageResource;
class VulkanDeviceContext;

namespace vk {
namespace video {
namespace dec {

constexpr uint32_t MaxSurfacePlanes = 3;

// A surface the device allocates.
struct SurfaceCreateInfo {
    // The picture format: a multi-planar YCbCr format the device decodes into, for example
    // VK_FORMAT_G8_B8R8_2PLANE_420_UNORM.
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    // The profiles the surface is decoded with. Without one the surface is profile-independent
    // (VK_KHR_video_maintenance1), as a surface made before the stream's profile is known is.
    const VkVideoProfileListInfoKHR* pProfiles = nullptr;
    // The usage the surface's consumers need beyond decode: sampling, transfer, storage.
    VkImageUsageFlags consumerUsage = 0;
    // The handle types the surface can be exported as; zero for none. A dma-buf export takes a DRM
    // format modifier; an OPAQUE_FD export alone keeps optimal tiling, for devices whose video formats
    // list no modifier tiling.
    VkExternalMemoryHandleTypeFlags exportHandleTypes = 0;
    // For a dma-buf export: the DRM format modifier to allocate with, zero for the device's choice.
    uint64_t drmFormatModifier = 0;
    // The queue families that use the surface, besides the decode family the device adds. With two or
    // more distinct families the image is VK_SHARING_MODE_CONCURRENT over them, and a queue of any of
    // them reads or writes it with no queue family ownership transfer. With none the image is
    // VK_SHARING_MODE_EXCLUSIVE to the decode family, and a user on another family transfers its
    // ownership first. A family the device does not have is an error (VK_ERROR_INITIALIZATION_FAILED).
    // The sharing mode can change the image's layout, compression and memory requirements.
    const uint32_t* pQueueFamilyIndices = nullptr;
    uint32_t queueFamilyIndexCount = 0;
};

// A surface backed by memory from elsewhere.
struct SurfaceImportInfo {
    enum class Source : uint8_t {
        DmaBuf,    // a dma-buf with a DRM format modifier and explicit plane layouts
        Image,     // an image the caller created; the surface keeps a reference
        OpaqueFd,  // an OPAQUE_FD export of an image in optimal tiling with the same parameters
    };
    Source source = Source::DmaBuf;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    const VkVideoProfileListInfoKHR* pProfiles = nullptr;
    VkImageUsageFlags consumerUsage = 0;

    // Source::DmaBuf and Source::OpaqueFd. The device duplicates fd; the caller keeps its own. An
    // OPAQUE_FD import takes no modifier or plane layouts: the exporter's image had the same format,
    // extent, profiles, usage and sharing, on the same device.
    int fd = -1;
    uint64_t drmFormatModifier = 0;
    // The size of the exporter's allocation; zero for the image's memory requirement.
    VkDeviceSize allocationSize = 0;
    uint32_t planeCount = 0;
    VkSubresourceLayout planeLayouts[MaxSurfacePlanes] = {};
    // The queue families that use the surface, as SurfaceCreateInfo has them. The exporter's image
    // was made with the same sharing mode and families.
    const uint32_t* pQueueFamilyIndices = nullptr;
    uint32_t queueFamilyIndexCount = 0;

    // Source::Image: the image and the layer of it the surface is. Its sharing mode and queue families
    // are the image's own.
    VkSharedBaseObj<VkImageResource> image;
    uint32_t arrayLayer = 0;
};

// A surface exported as a dma-buf, or as an OPAQUE_FD when it was created exportable only as that
// (SurfaceCreateInfo::exportHandleTypes); handleType says which.
struct SurfaceExportInfo {
    VkExternalMemoryHandleTypeFlagBits handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd = -1;  // the caller closes it
    uint64_t drmFormatModifier = 0;
    VkDeviceSize allocationSize = 0;
    uint32_t planeCount = 0;
    VkSubresourceLayout planeLayouts[MaxSurfacePlanes] = {};
};

// The result of a decode whose result-status query reported status: VK_SUCCESS for
// VK_QUERY_RESULT_STATUS_COMPLETE_KHR, and VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR for any other
// status: VK_QUERY_RESULT_STATUS_ERROR_KHR, VK_QUERY_RESULT_STATUS_INSUFFICIENT_BITSTREAM_BUFFER_RANGE_KHR,
// VK_QUERY_RESULT_STATUS_NOT_READY_KHR after the decode completed, and the positive statuses an
// implementation defines, a concealed picture among them. A VA-API driver reports each as
// VA_STATUS_ERROR_DECODING_ERROR with one whole-picture entry.
inline VkResult DecodeStatusResult(VkQueryResultStatusKHR status) {
    return (status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR) ? VK_SUCCESS : VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
}

// The state of a surface's last decode. Each decode that writes a surface, as its target or as its
// film-grain output, replaces the state of the one before; the second field of a frame keeps the
// first field's error. The status is taken from the decode's result-status query once the decode is complete,
// and kept. A device without result-status queries records none: its complete decodes report VK_SUCCESS and
// VK_QUERY_RESULT_STATUS_COMPLETE_KHR.
struct SurfaceStatus {
    // A decode that writes the surface is still pending.
    bool busy = false;
    // While busy: VK_NOT_READY. Once complete: DecodeStatusResult(queryStatus), or the error the
    // submit or the query read gave (VK_ERROR_DEVICE_LOST, for one). VK_SUCCESS before any decode.
    VkResult decodeResult = VK_SUCCESS;
    // The status the decode's result-status query reported: VK_QUERY_RESULT_STATUS_NOT_READY_KHR while
    // busy, VK_QUERY_RESULT_STATUS_ERROR_KHR when the submit or the read failed, and
    // VK_QUERY_RESULT_STATUS_COMPLETE_KHR before any decode or without a query.
    VkQueryResultStatusKHR queryStatus = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
    // The value the surface's last write signals on its timeline; zero before any.
    uint64_t completeTimelineValue = 0;
};

// A timeline semaphore that signals accesses of surfaces: a decode context's, or another user's
// (IDecodeDevice::CreateTimeline). It is reference counted: a surface whose last access it signals
// holds it, so a waiter that took the access never waits on a destroyed semaphore, whether or not
// the context or user that made it still exists.
class SurfaceTimeline : public VkVideoRefCountBase {
   public:
    virtual VkSemaphore Semaphore() const = 0;
    virtual ~SurfaceTimeline() {}
};

// How a user accesses a surface. A read leaves the surface's contents and layout as they are; a
// write changes either, a layout transition included. Reads on different timelines run at the same
// time; a write runs alone.
enum class SurfaceAccessKind : uint32_t { Read, Write };

// A timeline value an access waits for on the GPU. The entry holds the timeline, so the semaphore
// outlives the waiter's taking of it.
struct SurfaceWait {
    VkSharedBaseObj<SurfaceTimeline> timeline;
    uint64_t value = 0;
};

// The access state of a surface (IDecodeDevice::GetSurfaceAccess): the image, the layer of it the
// surface is, a view of that layer, its layout, and what an access of the kind asked for waits for:
// for a read, the surface's last write (the last decode into it, or the last write a user recorded
// with SetSurfaceAccess); for a write, that and every read recorded since, one entry per timeline at
// its highest value. Empty before any access.
struct SurfaceAccess {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t arrayLayer = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    // The coded extent of the surface's last decode.
    VkExtent2D codedExtent = {};
    VkSharingMode sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::vector<SurfaceWait> waits;
};

// What the device decodes for one profile.
struct DecodeCapabilities {
    VkExtent2D minCodedExtent = {};
    VkExtent2D maxCodedExtent = {};
    VkExtent2D pictureAccessGranularity = {};
    uint32_t maxDpbSlots = 0;
    uint32_t maxActiveReferencePictures = 0;
    VkVideoCapabilityFlagsKHR flags = 0;              // separate reference images
    VkVideoDecodeCapabilityFlagsKHR decodeFlags = 0;  // DPB and output coincide or distinct
    VkFormat dpbFormat = VK_FORMAT_UNDEFINED;
    VkFormat outputFormat = VK_FORMAT_UNDEFINED;
};

// The sequence a decode context decodes: what a change of it recreates the session for.
struct DecodeFormat {
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    uint32_t codecProfile = 0;  // StdVideoH264ProfileIdc, StdVideoH265ProfileIdc, AV1 or VP9 profile
    VkVideoChromaSubsamplingFlagBitsKHR chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    VkVideoComponentBitDepthFlagsKHR lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    VkVideoComponentBitDepthFlagsKHR chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    // The bit depths minus 8. They describe a depth the flags have no bit for (9 or 11 bits, whose
    // flag is VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR), which the decoder reports as it refuses
    // the sequence; with a valid flag the decoder takes the depth from the flag.
    uint8_t lumaBitDepthMinus8 = 0;
    uint8_t chromaBitDepthMinus8 = 0;
    // H.264: the stream may have field pictures, so the session takes the interlaced layout.
    bool interlaced = false;
    // AV1: the sequence applies film grain, so the session's profile does.
    bool filmGrain = false;
    // The coded size of the sequence's pictures, and the part of them that is shown.
    VkExtent2D codedExtent = {};
    VkRect2D displayArea = {};
    // The largest picture the sequence states (AV1 max_frame_width_minus_1 and
    // max_frame_height_minus_1); zero where it states none.
    VkExtent2D maxCodedExtent = {};
    // The pictures the producer keeps at once: its references, the picture being decoded and the
    // pictures waiting for output.
    uint32_t minPictureCount = 0;
    // The DPB slots the stream needs. H.264: the SPS's max_num_ref_frames + 1, which the parser and a
    // VA-API client give, and which sizes the session; a change of it comes with a new SPS at an IDR
    // and is a new sequence. Zero, as a VA-API client gives for H.265, VP9 and AV1: the session's
    // DPB slots for the profile.
    uint32_t dpbSlotCount = 0;
    bool progressive = true;
    uint32_t frameRateNumerator = 0;
    uint32_t frameRateDenominator = 0;
    // The video signal description, for consumers of the output: the H.264 and H.265 VUI
    // video_format (5, unspecified, for the other codecs) and the H.273 colour description.
    uint8_t videoFormat = 5;
    bool videoFullRange = false;
    uint8_t colorPrimaries = 2;  // unspecified
    uint8_t transferCharacteristics = 2;
    uint8_t matrixCoefficients = 2;
    // The format updates the context's current sequence (the producer's sequence update), rather
    // than starting a stream.
    bool sequenceUpdate = false;
};

// What a decode context reports after Configure.
struct ConfigureResult {
    // The pictures the context holds at once for the format; a producer with its own picture pool
    // sizes it to at least this many.
    uint32_t pictureCount = 0;
    // The session was created or recreated: the slot mapper is empty, and no picture decoded before
    // can be a reference.
    bool sessionRecreated = false;
    // The largest picture the session decodes, and its DPB slots. A VP9 or AV1 session takes at least
    // 4096x2304, so a frame-size change within it keeps the session; a VA-API backend keeps this
    // extent per context and configures the context again when a picture does not fit in it.
    VkExtent2D sessionMaxCodedExtent = {};
    uint32_t sessionMaxDpbSlots = 0;
};

struct DecodeContextCreateInfo {
    // The decode queue of the device context the decode context submits to.
    int32_t queueIndex = 0;
    // Spreads the context's pictures over every decode queue of the device context, round robin from
    // queue 0, instead of queueIndex: each picture waits on the GPU for the previous one through a
    // timeline semaphore of the context, so they complete in submission order. On a GPU with one
    // decode engine per queue, concurrent contexts then share all of them.
    bool hwLoadBalancing = false;
    // The context creates the surfaces a packet names by the producer's own picture ids, and
    // returns their device ids in SubmitResult::target (see the decode context API rules).
    bool implicitSurfaces = false;
    // The usage implicit surfaces take beyond decode, for the consumers of the decoded pictures:
    // sampling, transfer, storage.
    VkImageUsageFlags implicitSurfaceUsage = 0;
};

class IDecodeDevice : public VkVideoRefCountBase {
   public:
    // Needs vkDevCtx's physical device: GetCapabilities and GetSurfaceUsage query only that. Surfaces,
    // timelines, contexts and the access calls need its VkDevice, which the caller creates before them.
    static VkResult Create(const VulkanDeviceContext* vkDevCtx, VkSharedBaseObj<IDecodeDevice>& device);

    virtual const VulkanDeviceContext* GetDeviceContext() const = 0;

    virtual VkResult GetCapabilities(const VkVideoProfileInfoKHR& profile, DecodeCapabilities* pCapabilities) = 0;

    // The usage the device gives its surfaces of format, decoded with the profiles of pProfiles, or with
    // any profile the device decodes into format when pProfiles is null (profile-independent
    // surfaces): VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR and transfer both ways always, and
    // VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR when one of those profiles keeps its references in
    // separate images (VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR) and decodes its output
    // into its DPB picture (VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR). Without DPB
    // usage no surface is a DPB slot: the contexts keep their DPB in their own image. Surfaces made
    // or imported through the device take this usage and the caller's consumer usage; a producer that
    // allocates or queries memory for surfaces (a DRM format modifier) asks with the same usage.
    virtual VkImageUsageFlags GetSurfaceUsage(VkFormat format, const VkVideoProfileListInfoKHR* pProfiles) = 0;

    virtual VkResult CreateSurfaces(const SurfaceCreateInfo& info, uint32_t count, SurfaceId* pIds) = 0;
    virtual VkResult ImportSurface(const SurfaceImportInfo& info, SurfaceId* pId) = 0;
    // The id is free at once; the image lives until the surface's last job and slot are done.
    virtual VkResult DestroySurface(SurfaceId id) = 0;
    virtual VkResult ExportSurface(SurfaceId id, SurfaceExportInfo* pExport) = 0;
    // Waits for every access of the surface, its last write and the reads recorded since, and returns
    // the decodeResult (SurfaceStatus) of its last decode: VK_SUCCESS,
    // VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR for a decode its query did not report complete, or the
    // submit's or the read's error. VK_TIMEOUT when the accesses are not complete within timeoutNs, and
    // VK_ERROR_UNKNOWN for an id that names no surface.
    virtual VkResult WaitSurface(SurfaceId id, uint64_t timeoutNs) = 0;
    // The state of the surface's last decode, without waiting for the surface's accesses: busy while any
    // of them runs. Returns VK_SUCCESS when pStatus is filled, whatever the decode's result, and
    // VK_ERROR_UNKNOWN for an id that names no surface.
    virtual VkResult QuerySurface(SurfaceId id, SurfaceStatus* pStatus) = 0;

    // A timeline for a user of surfaces other than a decode context, an encode context or an upload,
    // to signal its accesses with (SetSurfaceAccess).
    virtual VkResult CreateTimeline(VkSharedBaseObj<SurfaceTimeline>& timeline) = 0;

    // Another user's access of a surface, on any queue and thread, without a copy. The user takes the
    // surface's access state for the kind of access it makes, makes its work wait on every entry of
    // waits (GPU waits), records its barrier from the layout there, signals its own timeline, and
    // records that value with the same kind. A write records the layout it leaves the surface in,
    // replaces the last write and clears the recorded reads; a read is refused (VK_ERROR_UNKNOWN)
    // unless it names the surface's current layout, and adds its value to its timeline's read entry.
    // A decode into the surface, an upload, WaitSurface and QuerySurface wait for the accesses they
    // conflict with; a decode transitions the surface from the recorded layout. The state is read
    // and written under the surface's lock, the decode contexts' records included; the user keeps its
    // own accesses of a surface in order with the decodes that write or read it, as a VA-API driver
    // does between vaEndPicture and the encode of the picture. A surface with
    // VK_SHARING_MODE_EXCLUSIVE is owned by the decode family: a user on another family transfers its
    // ownership to that family and back in its own work; a surface shared with the user's family
    // (SurfaceCreateInfo::pQueueFamilyIndices) needs no transfer. The decode status of the surface
    // stays the status of its last decode.
    virtual VkResult GetSurfaceAccess(SurfaceId id, SurfaceAccessKind kind, SurfaceAccess* pAccess) = 0;
    virtual VkResult SetSurfaceAccess(SurfaceId id, SurfaceAccessKind kind, VkImageLayout layout,
                                      const VkSharedBaseObj<SurfaceTimeline>& timeline, uint64_t value) = 0;

    // A decode context on the device. It owns its session, its slot mapper and its decode jobs, and
    // decodes into the device's surfaces with no copy: a decoded picture is read from its surface
    // once WaitSurface or the surface's writer reports it complete.
    virtual VkResult CreateContext(const DecodeContextCreateInfo& info, VkSharedBaseObj<IDecodeContext>& context) = 0;

    virtual ~IDecodeDevice() {}
};

}  // namespace dec
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_DECODE_DEVICE_H_
