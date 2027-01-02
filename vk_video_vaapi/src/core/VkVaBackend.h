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
 * VkVaBackend.h: what the VA driver core asks of a device.
 *
 * The core implements the VA objects, their ids and the picture records. A backend supplies the
 * capabilities and does the work: the Vulkan Video backend in vulkan_drv_video.so, or the
 * device-free backend of the capture driver, which decodes nothing.
 */

#ifndef VK_VA_BACKEND_H_
#define VK_VA_BACKEND_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_drmcommon.h>

#include <cstdint>
#include <string>
#include <vector>

#include "VkVaObjects.h"
#include "VkVaPixelLayout.h"

namespace vk {
namespace video {
namespace vaapi {

// One (profile, entry point) the driver offers, with what the device supports for it.
struct VkVaProfileCaps {
    VAProfile profile = VAProfileNone;
    VAEntrypoint entrypoint = VAEntrypointVLD;
    uint32_t rtFormats = 0;  // VA_RT_FORMAT_* bits
    uint32_t minWidth = 1;
    uint32_t minHeight = 1;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    // The surface layout of each RT format, as (VA_RT_FORMAT_* bit, VA_FOURCC_*) pairs.
    std::vector<std::pair<uint32_t, uint32_t>> fourccs;
    // The values vaGetConfigAttributes reports beyond those the core derives from the members above
    // (RT formats, picture sizes, the decode slice mode and processing): the encode attributes and the
    // driver's private attributes (va_vulkan.h), as (type, value) pairs. The types are the 32 bits of a
    // VAConfigAttribType (VkVaEnumBits.h). A type the table does not list is not supported.
    std::vector<std::pair<uint32_t, uint32_t>> attributes;

    uint32_t FourccOf(uint32_t rtFormat) const {
        for (const auto& [format, fourcc] : fourccs) {
            if (format == rtFormat) {
                return fourcc;
            }
        }
        return 0;
    }

    // The value of the attribute of type, a VAConfigAttribType's 32 bits (an application's may be no
    // enumerator); VA_ATTRIB_NOT_SUPPORTED for an attribute the entry does not report.
    uint32_t AttributeOf(uint32_t type) const {
        for (const auto& [attribute, value] : attributes) {
            if (attribute == type) {
                return value;
            }
        }
        return VA_ATTRIB_NOT_SUPPORTED;
    }
};

struct VkVaCapabilities {
    std::string vendor;  // ctx->str_vendor
    uint32_t pciId = 0;  // VADisplayPCIID's value, the GPU's PCI vendor id << 16 | device id; 0: it has none
    std::vector<VkVaProfileCaps> configs;
    std::vector<VAImageFormat> imageFormats;
    uint32_t maxSurfaceWidth = 0;  // any RT format, any use
    uint32_t maxSurfaceHeight = 0;

    const VkVaProfileCaps* Find(VAProfile profile, VAEntrypoint entrypoint) const {
        for (const VkVaProfileCaps& caps : configs) {
            if (caps.profile == profile && caps.entrypoint == entrypoint) {
                return &caps;
            }
        }
        return nullptr;
    }
};

// What vaCreateSurfaces asks for, after the core has read the attribute list.
struct VkVaSurfaceRequest {
    uint32_t rtFormat = 0;
    uint32_t fourcc = 0;  // the layout the application named, or the format's default
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t memoryType = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    uint32_t usageHint = 0;
    const VADRMFormatModifierList* modifiers = nullptr;  // one list per requested surface
    const void* externalDescriptor = nullptr;            // the import descriptor for memoryType, when given
    // The surface's index in its vaCreateSurfaces call. DRM_PRIME indexes the buffers in one
    // VASurfaceAttribExternalBuffers, DRM_PRIME_2 the array of VADRMPRIMESurfaceDescriptor.
    uint32_t externalIndex = 0;
};

class VkVaDriver;

class VkVaBackend {
   public:
    virtual ~VkVaBackend() = default;

    // The driver core of the display, set when the core takes the backend. Its object tables resolve
    // the ids a picture names: references, input surfaces, coded buffers.
    VkVaDriver* driver = nullptr;

    virtual const VkVaCapabilities& Capabilities() const = 0;

    // Each Create call sees the object before its id is issued; an error refuses the object.
    virtual VAStatus CreateSurface(VkVaSurface& surface, const VkVaSurfaceRequest& request) = 0;
    virtual VAStatus CreateContext(VkVaContext& context) = 0;

    // vaEndPicture: the picture is complete. The core clears the record afterwards.
    virtual VAStatus EndPicture(VkVaContext& context, const VkVaPicture& picture) = 0;

    virtual VAStatus SyncSurface(VASurfaceID id, VkVaSurface& surface, uint64_t timeoutNs) = 0;
    virtual VAStatus QuerySurfaceStatus(VASurfaceID id, VkVaSurface& surface, VASurfaceStatus* status) = 0;

    // vaQuerySurfaceError for errorStatus (VA_STATUS_ERROR_DECODING_ERROR): *errorInfo points at an
    // array the backend owns, ended by an entry whose status is -1, valid until the next call.
    virtual VAStatus QuerySurfaceError(VASurfaceID, VkVaSurface&, VAStatus, void**) { return VA_STATUS_ERROR_UNIMPLEMENTED; }

    // The VA_SURFACE_ATTRIB_MEM_TYPE_* bits vaCreateSurfaces2 takes: VA, and the import types.
    virtual uint32_t SurfaceMemoryTypes(const VkVaProfileCaps&, uint32_t) const { return VA_SURFACE_ATTRIB_MEM_TYPE_VA; }

    // vaExportSurfaceHandle: fills descriptor, a VADRMPRIMESurfaceDescriptor for
    // VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2. flags are the VA_EXPORT_SURFACE_* bits.
    virtual VAStatus ExportSurface(VASurfaceID, VkVaSurface&, uint32_t /*memoryType*/, uint32_t /*flags*/, void* /*descriptor*/) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    // vaCreateImage: the size, planes, pitches, offsets and bytes of a width x height image. It has the layout of an
    // image derived from a surface of that format and size: GStreamer 1.22.2 maps derived images and reads them with the
    // pitches and offsets of a created one.
    virtual void LayoutImage(const VkVaPixelLayout& layout, uint32_t width, uint32_t height, VAImage* image) const {
        VkVaLayoutImage(layout, width, height, image);
    }
    // vaGetImage: the rectangle (x, y, width, height) of the surface into the image's buffer, in the
    // image's format. The core has checked that the rectangle lies in both. Clients expect every listed
    // image format to work with every surface: FFmpeg and mpv choose one without asking for the pair.
    virtual VAStatus GetImage(VASurfaceID, VkVaSurface&, int /*x*/, int /*y*/, uint32_t /*width*/, uint32_t /*height*/,
                              VkVaImage&) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    // vaPutImage: the source rectangle of the image into the destination rectangle of the surface.
    // The core passes only rectangles of the same size; it refuses scaling.
    virtual VAStatus PutImage(VASurfaceID, VkVaSurface&, VkVaImage&, int /*srcX*/, int /*srcY*/, uint32_t /*width*/,
                              uint32_t /*height*/, int /*dstX*/, int /*dstY*/) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    // vaDeriveImage: a host copy of the surface that a derived image maps, described in *image (the format
    // and LayoutImage's members; the core sets the ids), with its address and what keeps it.
    // VA_STATUS_ERROR_OPERATION_FAILED for a surface the backend derives no image of, as the
    // specification asks: the client falls back to vaCreateImage with vaGetImage and vaPutImage.
    virtual VAStatus DeriveImage(VASurfaceID, VkVaSurface&, VAImage* /*image*/, uint8_t** /*bytes*/,
                                 std::shared_ptr<void>* /*holder*/) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    // vaMapBuffer of a derived image's buffer: the host copy holds the surface's picture.
    virtual VAStatus MapDerived(VASurfaceID, VkVaSurface&) { return VA_STATUS_SUCCESS; }
    // vaUnmapBuffer of a derived image's buffer, or vaDestroyImage of a mapped one: what the client wrote
    // into the host copy reaches the surface.
    virtual VAStatus UnmapDerived(VASurfaceID, VkVaSurface&) { return VA_STATUS_SUCCESS; }

    // The application destroys the object; the backend may keep what a pending job still uses.
    virtual void DestroySurface(VASurfaceID id, VkVaSurface& surface) = 0;
    virtual void DestroyContext(VAContextID id, VkVaContext& context) = 0;

    // Coded buffers (VAEncCodedBufferType): an encode writes them, so their storage is the backend's;
    // the core keeps no bytes for them. A backend without encode refuses them.
    // vaCreateBuffer: the context's coded buffer of buffer.Size() bytes.
    virtual VAStatus CreateCodedBuffer(VkVaContext&, VkVaBuffer&) { return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE; }
    // vaMapBuffer: waits for the encode that writes the buffer and returns its VACodedBufferSegment
    // list, which stays valid until the buffer is unmapped, written again or destroyed. A buffer no
    // encode wrote maps to one empty segment.
    virtual VAStatus MapCodedBuffer(VkVaBuffer&, void** segments) {
        *segments = nullptr;
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    virtual VAStatus UnmapCodedBuffer(VkVaBuffer&) { return VA_STATUS_SUCCESS; }
    // vaSyncBuffer: waits up to timeoutNs for the encode that writes the buffer; VA_STATUS_ERROR_TIMEDOUT
    // when it has not completed by then.
    virtual VAStatus SyncCodedBuffer(VkVaBuffer&, uint64_t /* timeoutNs */) { return VA_STATUS_SUCCESS; }
    // vaDestroyBuffer: the backend may keep the storage an encode still writes.
    virtual void DestroyCodedBuffer(VABufferID, VkVaBuffer&) {}
};

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_BACKEND_H_
