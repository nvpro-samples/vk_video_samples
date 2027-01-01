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
 * vkva-linear-import <render node | auto> [width height]: a linear NV12 dma-buf from GBM on the node, imported
 * into a VA surface of the driver with VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME (VASurfaceAttribExternalBuffers,
 * the descriptor Chromium sends a driver it does not know), read back with vaGetImage and compared with
 * what the program wrote into the buffer. The buffer is then written again and read again: the driver
 * copies the client's buffer into the surface before every read. Then, with a video processing context
 * open, as Chromium's encoder does with its own context, the buffer is imported, written, read and
 * destroyed four times. The driver keeps a destroyed import's buffer and memory, and takes them back at the
 * next import of the same buffer in the same layout (the import cache, VULKAN_VA_IMPORT_CACHE); and keeps
 * its image, which the next import of the same shape takes whatever its buffer (the image pool,
 * VULKAN_VA_IMAGE_POOL). The last three of the four are hits of both, and each read equals the round's
 * pattern. A fifth import at a smaller VA size misses both. A sixth, of a second buffer of the first size,
 * misses the import cache and takes the first buffer's image from the pool: its read shows the second
 * buffer. The hits and misses are the driver's own counts, which it logs at vaDestroyContext: the import
 * cache 3 hits and 4 misses, the image pool 4 hits and 3 misses (the first import, which no context kept,
 * misses both). When NV12 export is available, the last test imports two DRM_PRIME_2 descriptors in
 * one call, first with an invalid second descriptor, then with distinct images written and read back.
 * Then a surface is written, exported and imported as a new surface, and the import is read before
 * anything writes it: the import shows the exporter's picture, and the exporter still holds it.
 * Created images are also compared with derived ones: one format and size has one layout. An import one column
 * and one row smaller than the buffer, an odd size, shows the buffer's last chroma samples.
 * The defaults, 1920x1080, leave rows the
 * driver adds below the picture (a surface's image is a multiple of 16). "auto" takes the render node of the
 * GPU VULKAN_VA_DEVICE_UUID names (found through /proc/driver/nvidia/gpus, whose GPU UUID is the Vulkan device
 * UUID), else the first render node whose GBM backend is NVIDIA's: the buffer must come from the GPU the
 * driver imports it into.
 *
 * Environment: LIBVA_DRIVER_NAME and LIBVA_DRIVERS_PATH name the driver, VULKAN_VA_DEVICE_UUID the GPU.
 * Exit status: 0 when every read equals the buffer and the caches count what they should, 1 when a read
 * differs, an import is refused or a count differs (a cache turned off with 0 counts nothing), 77
 * (skipped) when the node or GBM gives no linear NV12 buffer or VA does not offer linear imports.
 */

#if VA_API_SUPPORT

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kSkip = 77;

// The sample the program writes at (x, y) of a plane in a round: a pattern no plane repeats.
uint8_t Sample(uint32_t plane, uint32_t x, uint32_t y, uint32_t round) {
    return static_cast<uint8_t>((x * (plane + 3) + y * 7 + round * 101 + plane * 31) & 0xff);
}

// The bytes of a row and the rows of an NV12 plane. The last chroma sample of an odd size covers one luma column or row.
uint32_t RowBytes(uint32_t plane, uint32_t width) { return (plane == 0) ? width : (width + 1) & ~1u; }
uint32_t Rows(uint32_t plane, uint32_t height) { return (plane == 0) ? height : (height + 1) / 2; }

// Writes a round's pattern into the buffer: luma rows, then interleaved chroma rows. It maps the dma-buf
// itself, as Chromium does, inside a DMA_BUF_IOCTL_SYNC write bracket.
bool Fill(gbm_bo* bo, int dmabuf, size_t size, uint32_t width, uint32_t height, uint32_t round) {
    uint8_t* base = static_cast<uint8_t*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, dmabuf, 0));
    if (base == MAP_FAILED) {
        return false;
    }
    dma_buf_sync sync = {};
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE;
    ioctl(dmabuf, DMA_BUF_IOCTL_SYNC, &sync);
    for (uint32_t plane = 0; plane < 2; plane++) {
        const uint32_t offset = gbm_bo_get_offset(bo, static_cast<int>(plane));
        const uint32_t pitch = gbm_bo_get_stride_for_plane(bo, static_cast<int>(plane));
        for (uint32_t y = 0; y < Rows(plane, height); y++) {
            for (uint32_t x = 0; x < RowBytes(plane, width); x++) {
                base[offset + y * pitch + x] = Sample(plane, x, y, round);
            }
        }
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    ioctl(dmabuf, DMA_BUF_IOCTL_SYNC, &sync);
    munmap(base, size);
    return true;
}

// A created and a derived image of one format and size have one layout: GStreamer 1.22.2 maps a derived image and reads it
// with the pitches and offsets of a created one.
bool CheckDerivedLayout(VADisplay display) {
    const struct {
        unsigned int width;
        unsigned int height;
    } sizes[] = {{176, 144}, {854, 479}, {1920, 1080}};
    for (const unsigned int rtFormat : {VA_RT_FORMAT_YUV420, VA_RT_FORMAT_YUV420_10}) {
        for (const auto& size : sizes) {
            VASurfaceID surface = VA_INVALID_SURFACE;
            if (vaCreateSurfaces(display, rtFormat, size.width, size.height, &surface, 1, nullptr, 0) != VA_STATUS_SUCCESS) {
                continue;  // the device has no surface of this format
            }
            VAImage derived = {};
            VAImage created = {};
            const VAStatus status = vaDeriveImage(display, surface, &derived);
            bool same = status == VA_STATUS_ERROR_OPERATION_FAILED;  // VULKAN_VA_DERIVE=0
            if (status == VA_STATUS_SUCCESS) {
                if (vaCreateImage(display, &derived.format, static_cast<int>(size.width), static_cast<int>(size.height),
                                  &created) == VA_STATUS_SUCCESS) {
                    same = (created.num_planes == derived.num_planes) && (created.data_size == derived.data_size) &&
                           (memcmp(created.pitches, derived.pitches, sizeof(created.pitches)) == 0) &&
                           (memcmp(created.offsets, derived.offsets, sizeof(created.offsets)) == 0);
                    vaDestroyImage(display, created.image_id);
                }
                vaDestroyImage(display, derived.image_id);
            }
            vaDestroySurfaces(display, &surface, 1);
            if (!same) {
                printf(
                    "FAIL: the created image of %ux%u, RT format 0x%x, has pitches %u %u, chroma at %u and %u bytes, the derived "
                    "one %u %u, %u and %u\n",
                    size.width, size.height, rtFormat, created.pitches[0], created.pitches[1], created.offsets[1],
                    created.data_size, derived.pitches[0], derived.pitches[1], derived.offsets[1], derived.data_size);
                return false;
            }
        }
    }
    return true;
}

// Process two successive imports into the same NV12 destination. Compare its derived host
// copy to a fresh readback, honoring each image's row pitch and plane offsets.
bool CheckProcessedImage(VADisplay display, VAContextID context, VASurfaceID input, VASurfaceID output, uint32_t width,
                         uint32_t height) {
    VAProcPipelineParameterBuffer params = {};
    params.surface = input;
    VABufferID buffer = VA_INVALID_ID;
    if (vaCreateBuffer(display, context, VAProcPipelineParameterBufferType, sizeof(params), 1, &params, &buffer) !=
        VA_STATUS_SUCCESS) {
        return false;
    }
    const bool processed = (vaBeginPicture(display, context, output) == VA_STATUS_SUCCESS) &&
                           (vaRenderPicture(display, context, &buffer, 1) == VA_STATUS_SUCCESS) &&
                           (vaEndPicture(display, context) == VA_STATUS_SUCCESS);
    vaDestroyBuffer(display, buffer);
    VAImage derived = {};
    if (!processed || (vaSyncSurface(display, output) != VA_STATUS_SUCCESS) ||
        (vaDeriveImage(display, output, &derived) != VA_STATUS_SUCCESS)) {
        return false;
    }
    VAImage fresh = {};
    if (vaCreateImage(display, &derived.format, static_cast<int>(width), static_cast<int>(height), &fresh) != VA_STATUS_SUCCESS) {
        vaDestroyImage(display, derived.image_id);
        return false;
    }
    void* reference = nullptr;
    void* mapped = nullptr;
    bool equal = false;
    if ((vaGetImage(display, output, 0, 0, width, height, fresh.image_id) == VA_STATUS_SUCCESS) &&
        (vaMapBuffer(display, fresh.buf, &reference) == VA_STATUS_SUCCESS)) {
        if (vaMapBuffer(display, derived.buf, &mapped) == VA_STATUS_SUCCESS) {
            equal = true;
            for (uint32_t plane = 0; plane < 2; plane++) {
                for (uint32_t y = 0; y < Rows(plane, height); y++) {
                    const auto* actual = static_cast<const uint8_t*>(mapped) + derived.offsets[plane] + y * derived.pitches[plane];
                    const auto* expected = static_cast<const uint8_t*>(reference) + fresh.offsets[plane] + y * fresh.pitches[plane];
                    if (memcmp(actual, expected, RowBytes(plane, width)) != 0) {
                        printf("Processed NV12 mismatch in plane %u, row %u\n", plane, y);
                        equal = false;
                        break;
                    }
                }
            }
            if (vaUnmapBuffer(display, derived.buf) != VA_STATUS_SUCCESS) {
                equal = false;
            }
        }
        vaUnmapBuffer(display, fresh.buf);
    }
    vaDestroyImage(display, fresh.image_id);
    vaDestroyImage(display, derived.image_id);
    return equal;
}

// A linear NV12 buffer object: the first of the usages NVIDIA's and Mesa's GBM take for it.
gbm_bo* CreateLinearNv12(gbm_device* gbm, uint32_t width, uint32_t height) {
    const uint32_t usages[] = {GBM_BO_USE_LINEAR, GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING, GBM_BO_USE_LINEAR | GBM_BO_USE_SCANOUT};
    for (const uint32_t usage : usages) {
        if (gbm_bo* bo = gbm_bo_create(gbm, width, height, GBM_FORMAT_NV12, usage)) {
            return bo;
        }
    }
    const uint64_t linear = 0;  // DRM_FORMAT_MOD_LINEAR
    return gbm_bo_create_with_modifiers(gbm, width, height, GBM_FORMAT_NV12, &linear, 1);
}

// Reads the surface back as an NV12 image and counts the samples that differ from the round's pattern.
long Compare(VADisplay display, VASurfaceID surface, uint32_t width, uint32_t height, uint32_t round) {
    VAImageFormat format = {};
    format.fourcc = VA_FOURCC_NV12;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = 12;
    VAImage image = {};
    if (vaCreateImage(display, &format, static_cast<int>(width), static_cast<int>(height), &image) != VA_STATUS_SUCCESS) {
        return -1;
    }
    long differ = -1;
    void* data = nullptr;
    if ((vaGetImage(display, surface, 0, 0, width, height, image.image_id) == VA_STATUS_SUCCESS) &&
        (vaMapBuffer(display, image.buf, &data) == VA_STATUS_SUCCESS)) {
        differ = 0;
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        for (uint32_t plane = 0; plane < 2; plane++) {
            for (uint32_t y = 0; y < Rows(plane, height); y++) {
                for (uint32_t x = 0; x < RowBytes(plane, width); x++) {
                    differ += bytes[image.offsets[plane] + y * image.pitches[plane] + x] != Sample(plane, x, y, round);
                }
            }
        }
        vaUnmapBuffer(display, image.buf);
    }
    vaDestroyImage(display, image.image_id);
    return differ;
}

// Export two independent images, one composed and one with separate layers. Import both in a
// single call, then finish both writes before reading either image so aliasing cannot go unnoticed.
bool Prime2Batch(VADisplay display) {
    constexpr uint32_t width = 512, height = 256;
    constexpr uint32_t memory = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    VASurfaceID originals[2] = {};
    if (vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, originals, 2, nullptr, 0) != VA_STATUS_SUCCESS) {
        return false;
    }
    VADRMPRIMESurfaceDescriptor descriptors[2] = {};
    for (uint32_t i = 0; i < 2; i++) {
        const uint32_t layers = (i == 0) ? VA_EXPORT_SURFACE_COMPOSED_LAYERS : VA_EXPORT_SURFACE_SEPARATE_LAYERS;
        const VAStatus status =
            vaExportSurfaceHandle(display, originals[i], memory, VA_EXPORT_SURFACE_READ_WRITE | layers, &descriptors[i]);
        if (status != VA_STATUS_SUCCESS) {
            vaDestroySurfaces(display, originals, 2);
            if (i != 0) {
                close(descriptors[0].objects[0].fd);
            }
            if ((i == 0) && (status == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE)) {
                printf("Skipping DRM_PRIME_2 batch: NV12 export unavailable\n");
                return true;
            }
            return false;
        }
    }
    vaDestroySurfaces(display, originals, 2);

    VASurfaceAttrib attrs[2] = {};
    attrs[0].type = VASurfaceAttribMemoryType;
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].value.type = VAGenericValueTypeInteger;
    attrs[0].value.value.i = memory;
    attrs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].value.type = VAGenericValueTypePointer;
    attrs[1].value.value.p = descriptors;
    VASurfaceID ids[2] = {};
    const auto create = [&]() { return vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, ids, 2, attrs, 2); };

    // The second descriptor references a nonexistent object. The driver must undo the first import.
    descriptors[1].layers[1].object_index[0] = 1;
    const VAStatus invalid = create();
    const bool rejected =
        (invalid == VA_STATUS_ERROR_INVALID_PARAMETER) && (ids[0] == VA_INVALID_SURFACE) && (ids[1] == VA_INVALID_SURFACE);
    if (invalid == VA_STATUS_SUCCESS) {
        vaDestroySurfaces(display, ids, 2);
    }
    descriptors[1].layers[1].object_index[0] = 0;
    const VAStatus status = create();
    for (const auto& descriptor : descriptors) {
        close(descriptor.objects[0].fd);
    }
    if (status != VA_STATUS_SUCCESS) {
        printf("FAIL: DRM_PRIME_2 batch import: %s\n", vaErrorStr(status));
        return false;
    }

    VAImageFormat format = {};
    format.fourcc = VA_FOURCC_NV12;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = 12;
    VAImage image = {};
    if (vaCreateImage(display, &format, width, height, &image) != VA_STATUS_SUCCESS) {
        vaDestroySurfaces(display, ids, 2);
        return false;
    }
    bool written = true;
    for (uint32_t i = 0; i < 2; i++) {
        void* data = nullptr;
        if (vaMapBuffer(display, image.buf, &data) != VA_STATUS_SUCCESS) {
            written = false;
            break;
        }
        for (uint32_t plane = 0; plane < 2; plane++) {
            const uint32_t rows = (plane == 0) ? height : height / 2;
            for (uint32_t y = 0; y < rows; y++) {
                for (uint32_t x = 0; x < width; x++) {
                    static_cast<uint8_t*>(data)[image.offsets[plane] + y * image.pitches[plane] + x] = Sample(plane, x, y, i);
                }
            }
        }
        if ((vaUnmapBuffer(display, image.buf) != VA_STATUS_SUCCESS) ||
            (vaPutImage(display, ids[i], image.image_id, 0, 0, width, height, 0, 0, width, height) != VA_STATUS_SUCCESS) ||
            (vaSyncSurface(display, ids[i]) != VA_STATUS_SUCCESS)) {
            written = false;
            break;
        }
    }
    vaDestroyImage(display, image.image_id);
    const long first = written ? Compare(display, ids[0], width, height, 0) : -1;
    const long second = written ? Compare(display, ids[1], width, height, 1) : -1;
    vaDestroySurfaces(display, ids, 2);
    printf("DRM_PRIME_2 batch: malformed second descriptor: %s, valid batch: %ld and %ld samples differ\n", vaErrorStr(invalid),
           first, second);
    return rejected && (first == 0) && (second == 0);
}

// The driver's log lines (VULKAN_VA_LOG=info), as libva hands them to its info callback.
std::string g_log;
// Write a surface, export it and import the export as a new surface. The first read of the import
// must show the exporter's picture, and the exporter must still hold it afterwards: a driver that
// starts the imported image in an undefined layout may discard the picture on that first read.
bool Prime2FirstRead(VADisplay display) {
    constexpr uint32_t width = 512, height = 256, round = 2;
    constexpr uint32_t memory = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    VASurfaceID original = VA_INVALID_SURFACE;
    if (vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, &original, 1, nullptr, 0) != VA_STATUS_SUCCESS) {
        return false;
    }
    VAImageFormat format = {};
    format.fourcc = VA_FOURCC_NV12;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = 12;
    VAImage image = {};
    void* data = nullptr;
    bool written = (vaCreateImage(display, &format, width, height, &image) == VA_STATUS_SUCCESS);
    if (written && (vaMapBuffer(display, image.buf, &data) == VA_STATUS_SUCCESS)) {
        for (uint32_t plane = 0; plane < 2; plane++) {
            const uint32_t rows = (plane == 0) ? height : height / 2;
            for (uint32_t y = 0; y < rows; y++) {
                for (uint32_t x = 0; x < width; x++) {
                    static_cast<uint8_t*>(data)[image.offsets[plane] + y * image.pitches[plane] + x] = Sample(plane, x, y, round);
                }
            }
        }
        written = (vaUnmapBuffer(display, image.buf) == VA_STATUS_SUCCESS) &&
                  (vaPutImage(display, original, image.image_id, 0, 0, width, height, 0, 0, width, height) == VA_STATUS_SUCCESS) &&
                  (vaSyncSurface(display, original) == VA_STATUS_SUCCESS);
    } else {
        written = false;
    }
    if (image.image_id != VA_INVALID_ID) {
        vaDestroyImage(display, image.image_id);
    }
    VADRMPRIMESurfaceDescriptor descriptor = {};
    const VAStatus exported =
        written ? vaExportSurfaceHandle(display, original, memory, VA_EXPORT_SURFACE_READ_WRITE | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                        &descriptor)
                : VA_STATUS_ERROR_OPERATION_FAILED;
    if (exported != VA_STATUS_SUCCESS) {
        vaDestroySurfaces(display, &original, 1);
        if (written && (exported == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE)) {
            printf("Skipping DRM_PRIME_2 first read: NV12 export unavailable\n");
            return true;
        }
        return false;
    }
    VASurfaceAttrib attrs[2] = {};
    attrs[0].type = VASurfaceAttribMemoryType;
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].value.type = VAGenericValueTypeInteger;
    attrs[0].value.value.i = memory;
    attrs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].value.type = VAGenericValueTypePointer;
    attrs[1].value.value.p = &descriptor;
    VASurfaceID imported = VA_INVALID_SURFACE;
    const VAStatus status = vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, &imported, 1, attrs, 2);
    close(descriptor.objects[0].fd);
    if (status != VA_STATUS_SUCCESS) {
        printf("FAIL: DRM_PRIME_2 import of an exported surface: %s\n", vaErrorStr(status));
        vaDestroySurfaces(display, &original, 1);
        return false;
    }
    const long import = Compare(display, imported, width, height, round);
    const long exporter = Compare(display, original, width, height, round);
    vaDestroySurfaces(display, &imported, 1);
    vaDestroySurfaces(display, &original, 1);
    printf("DRM_PRIME_2 first read: %ld samples of the import and %ld of the exporter differ\n", import, exporter);
    return (import == 0) && (exporter == 0);
}

void CollectInfo(void*, const char* message) { g_log += message; }

// GBM may supply a dma-buf even when the VA device supports only its own images.
// Query the configuration this test uses. Never skip a refusal of an advertised import.
bool LinearImportUnavailable(VADisplay display) {
    VAConfigAttrib format = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID config = VA_INVALID_ID;
    if (vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, &format, 1, &config) != VA_STATUS_SUCCESS) {
        return false;
    }
    unsigned int count = 0;
    uint32_t memory = 0;
    if (vaQuerySurfaceAttributes(display, config, nullptr, &count) == VA_STATUS_SUCCESS) {
        std::vector<VASurfaceAttrib> attributes(count);
        if (vaQuerySurfaceAttributes(display, config, attributes.data(), &count) == VA_STATUS_SUCCESS) {
            for (const auto& attribute : attributes) {
                if (attribute.type == VASurfaceAttribMemoryType && attribute.value.type == VAGenericValueTypeInteger) {
                    memory |= static_cast<uint32_t>(attribute.value.value.i);
                }
            }
        }
    }
    vaDestroyConfig(display, config);
    return (memory & VA_SURFACE_ATTRIB_MEM_TYPE_VA) && !(memory & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME);
}

// Imports the dma-buf as a VA surface of width x height; VA_INVALID_SURFACE when the driver refuses it.
VASurfaceID Import(VADisplay display, gbm_bo* bo, int dmabuf, uint32_t width, uint32_t height, VAStatus* status = nullptr) {
    uintptr_t buffers[1] = {static_cast<uintptr_t>(dmabuf)};
    VASurfaceAttribExternalBuffers external = {};
    external.pixel_format = VA_FOURCC_NV12;
    external.width = width;
    external.height = height;
    external.num_planes = 2;
    for (uint32_t plane = 0; plane < 2; plane++) {
        external.pitches[plane] = gbm_bo_get_stride_for_plane(bo, static_cast<int>(plane));
        external.offsets[plane] = gbm_bo_get_offset(bo, static_cast<int>(plane));
    }
    external.data_size = external.offsets[1] + external.pitches[1] * Rows(1, height);
    external.buffers = buffers;
    external.num_buffers = 1;
    VASurfaceAttrib attributes[3] = {};
    attributes[0].type = VASurfaceAttribPixelFormat;
    attributes[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attributes[0].value.type = VAGenericValueTypeInteger;
    attributes[0].value.value.i = VA_FOURCC_NV12;
    attributes[1].type = VASurfaceAttribMemoryType;
    attributes[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attributes[1].value.type = VAGenericValueTypeInteger;
    attributes[1].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    attributes[2].type = VASurfaceAttribExternalBufferDescriptor;
    attributes[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attributes[2].value.type = VAGenericValueTypePointer;
    attributes[2].value.value.p = &external;
    VASurfaceID surface = VA_INVALID_SURFACE;
    const VAStatus created = vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, &surface, 1, attributes, 3);
    if (status) {
        *status = created;
    }
    return (created == VA_STATUS_SUCCESS) ? surface : VA_INVALID_SURFACE;
}

// Imports the buffer one column and one row smaller, an odd size when the buffer's is even. Its last chroma samples lie
// half outside the picture and are the buffer's, not repetitions of their neighbours.
bool CheckOddSize(VADisplay display, gbm_bo* bo, int dmabuf, size_t size, uint32_t width, uint32_t height) {
    constexpr uint32_t round = 8;
    const uint32_t oddWidth = (width - 1) | 1u;
    const uint32_t oddHeight = (height - 1) | 1u;
    VASurfaceID surface = VA_INVALID_SURFACE;
    if (Fill(bo, dmabuf, size, width, height, round)) {
        surface = Import(display, bo, dmabuf, oddWidth, oddHeight);
    }
    long differ = -1;
    if (surface != VA_INVALID_SURFACE) {
        differ = Compare(display, surface, oddWidth, oddHeight, round);
        vaDestroySurfaces(display, &surface, 1);
    }
    printf("an odd size (%ux%u): %ld samples differ\n", oddWidth, oddHeight, differ);
    return differ == 0;
}

// The render node of the NVIDIA GPU with the given UUID (dashed, as VULKAN_VA_DEVICE_UUID gives it): its PCI
// address from /proc/driver/nvidia/gpus/<address>/information ("GPU UUID: GPU-<uuid>"), then the render node
// whose device is that address. Empty when no GPU has the UUID.
std::string NodeOfUuid(const char* uuid) {
    std::string wanted;
    for (const char* c = uuid; *c != '\0'; c++) {
        wanted += static_cast<char>(tolower(static_cast<unsigned char>(*c)));
    }
    DIR* gpus = opendir("/proc/driver/nvidia/gpus");
    if (gpus == nullptr) {
        return std::string();
    }
    std::string address;
    for (dirent* entry = readdir(gpus); (entry != nullptr) && address.empty(); entry = readdir(gpus)) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        FILE* info = fopen((std::string("/proc/driver/nvidia/gpus/") + entry->d_name + "/information").c_str(), "r");
        if (info == nullptr) {
            continue;
        }
        char line[256];
        while (fgets(line, sizeof(line), info) != nullptr) {
            const char* field = strstr(line, "GPU UUID:");
            const char* value = (field != nullptr) ? strstr(field, "GPU-") : nullptr;
            if (value == nullptr) {
                continue;
            }
            std::string found;
            for (const char* c = value + 4; (*c != '\0') && !isspace(static_cast<unsigned char>(*c)); c++) {
                found += static_cast<char>(tolower(static_cast<unsigned char>(*c)));
            }
            if (found == wanted) {
                address = entry->d_name;
            }
            break;
        }
        fclose(info);
    }
    closedir(gpus);
    for (int minor = 128; !address.empty() && (minor < 192); minor++) {
        char target[PATH_MAX] = {};
        const std::string link = "/sys/class/drm/renderD" + std::to_string(minor) + "/device";
        const ssize_t length = readlink(link.c_str(), target, sizeof(target) - 1);
        if ((length > 0) && (strcmp(basename(target), address.c_str()) == 0)) {
            return "/dev/dri/renderD" + std::to_string(minor);
        }
    }
    return std::string();
}

// The first render node whose GBM backend is NVIDIA's; empty when there is none.
std::string NvidiaNode() {
    for (int minor = 128; minor < 192; minor++) {
        const std::string node = "/dev/dri/renderD" + std::to_string(minor);
        const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        gbm_device* gbm = gbm_create_device(fd);
        const bool nvidia = (gbm != nullptr) && (strstr(gbm_device_get_backend_name(gbm), "nvidia") != nullptr);
        if (gbm != nullptr) {
            gbm_device_destroy(gbm);
        }
        close(fd);
        if (nvidia) {
            return node;
        }
    }
    return std::string();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <render node | auto> [width height]\n", argv[0]);
        return 2;
    }
    const char* uuid = getenv("VULKAN_VA_DEVICE_UUID");
    const bool automatic = (strcmp(argv[1], "auto") == 0);
    const std::string node = !automatic ? std::string(argv[1]) : ((uuid != nullptr) ? NodeOfUuid(uuid) : NvidiaNode());
    if (node.empty()) {
        if (uuid != nullptr) {
            printf("SKIP: no render node of an NVIDIA GPU with UUID %s\n", uuid);
        } else {
            printf("SKIP: no render node with NVIDIA's GBM backend\n");
        }
        return kSkip;
    }
    printf("buffer from %s\n", node.c_str());
    const uint32_t width = (argc > 3) ? static_cast<uint32_t>(strtoul(argv[2], nullptr, 0)) : 1920;
    const uint32_t height = (argc > 3) ? static_cast<uint32_t>(strtoul(argv[3], nullptr, 0)) : 1080;
    const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        printf("SKIP: cannot open %s\n", node.c_str());
        return kSkip;
    }
    gbm_device* gbm = gbm_create_device(fd);
    gbm_bo* bo = (gbm != nullptr) ? CreateLinearNv12(gbm, width, height) : nullptr;
    if ((bo == nullptr) || (gbm_bo_get_plane_count(bo) != 2) || (gbm_bo_get_modifier(bo) != 0)) {
        printf("SKIP: GBM gives no linear NV12 buffer on %s (%s)\n", node.c_str(),
               (bo == nullptr) ? "allocation refused" : "not two linear planes");
        return kSkip;
    }
    const int dmabuf = gbm_bo_get_fd(bo);
    const off_t size = lseek(dmabuf, 0, SEEK_END);
    if ((dmabuf < 0) || (size <= 0) || !Fill(bo, dmabuf, static_cast<size_t>(size), width, height, 0)) {
        printf("SKIP: the linear NV12 buffer on %s cannot be mapped\n", node.c_str());
        return kSkip;
    }

    // The driver logs its import cache's counts at Info.
    setenv("VULKAN_VA_LOG", "info", 1);
    VADisplay display = vaGetDisplayDRM(fd);
    vaSetInfoCallback(display, CollectInfo, nullptr);
    int major = 0;
    int minor = 0;
    if ((display == nullptr) || (vaInitialize(display, &major, &minor) != VA_STATUS_SUCCESS)) {
        printf("FAIL: vaInitialize on %s\n", node.c_str());
        return 1;
    }
    VAStatus created = VA_STATUS_SUCCESS;
    VASurfaceID surface = Import(display, bo, dmabuf, width, height, &created);
    if ((created == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE) && LinearImportUnavailable(display)) {
        printf("SKIP: VA does not support DRM_PRIME import of linear NV12\n");
        vaTerminate(display);
        close(dmabuf);
        gbm_bo_destroy(bo);
        gbm_device_destroy(gbm);
        close(fd);
        return kSkip;
    }
    printf("%s, %ux%u, pitches %u %u, offsets %u %u: vaCreateSurfaces %s\n", vaQueryVendorString(display), width, height,
           gbm_bo_get_stride_for_plane(bo, 0), gbm_bo_get_stride_for_plane(bo, 1), gbm_bo_get_offset(bo, 0),
           gbm_bo_get_offset(bo, 1), (surface != VA_INVALID_SURFACE) ? "success" : "refused");
    if (surface == VA_INVALID_SURFACE) {
        printf("FAIL: the import was refused\n");
        return 1;
    }
    const long first = Compare(display, surface, width, height, 0);
    const bool refilled = Fill(bo, dmabuf, static_cast<size_t>(size), width, height, 1);
    const long second = refilled ? Compare(display, surface, width, height, 1) : -1;
    printf("first read: %ld samples differ; after the buffer was written again: %ld\n", first, second);
    vaDestroySurfaces(display, &surface, 1);
    bool pass = (first == 0) && (second == 0);
    pass = CheckDerivedLayout(display) && pass;

    // The reuse rounds, with a context open. Odd rounds write the buffer before the import, even ones after.
    VAConfigID config = VA_INVALID_ID;
    VAContextID context = VA_INVALID_ID;
    if ((vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &config) != VA_STATUS_SUCCESS) ||
        (vaCreateContext(display, config, static_cast<int>(width), static_cast<int>(height), 0, nullptr, 0, &context) !=
         VA_STATUS_SUCCESS)) {
        printf("FAIL: no video processing context\n");
        return 1;
    }
    const char* derive = getenv("VULKAN_VA_DERIVE");
    VASurfaceID processed = VA_INVALID_SURFACE;
    if (((derive == nullptr) || (strcmp(derive, "0") != 0)) &&
        (vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, &processed, 1, nullptr, 0) != VA_STATUS_SUCCESS)) {
        printf("FAIL: no processing output\n");
        return 1;
    }
    for (uint32_t round = 2; round <= 6; round++) {
        // Round 6 imports at a VA size 16 rows smaller: another key.
        const uint32_t rows = (round == 6) ? height - 16 : height;
        bool written = ((round % 2) == 1) && Fill(bo, dmabuf, static_cast<size_t>(size), width, height, round);
        surface = Import(display, bo, dmabuf, width, rows);
        if (surface == VA_INVALID_SURFACE) {
            printf("FAIL: round %u: the import was refused\n", round);
            return 1;
        }
        written = written || Fill(bo, dmabuf, static_cast<size_t>(size), width, height, round);
        const long differ = written ? Compare(display, surface, width, rows, round) : -1;
        printf("round %u (%ux%u): %ld samples differ\n", round, width, rows, differ);
        pass = pass && (differ == 0);
        if ((processed != VA_INVALID_SURFACE) && (round <= 3) &&
            !CheckProcessedImage(display, context, surface, processed, width, rows)) {
            printf("FAIL: round %u, derived processing output\n", round);
            pass = false;
        }
        vaDestroySurfaces(display, &surface, 1);
    }
    if (processed != VA_INVALID_SURFACE) {
        vaDestroySurfaces(display, &processed, 1);
    }
    // Round 7: a second buffer of the first size.
    gbm_bo* secondBo = CreateLinearNv12(gbm, width, height);
    const int secondDmabuf = (secondBo != nullptr) ? gbm_bo_get_fd(secondBo) : -1;
    const off_t secondSize = (secondDmabuf >= 0) ? lseek(secondDmabuf, 0, SEEK_END) : -1;
    if ((secondSize <= 0) || !Fill(secondBo, secondDmabuf, static_cast<size_t>(secondSize), width, height, 7)) {
        printf("FAIL: no second linear NV12 buffer\n");
        return 1;
    }
    surface = Import(display, secondBo, secondDmabuf, width, height);
    const long secondDiffer = (surface != VA_INVALID_SURFACE) ? Compare(display, surface, width, height, 7) : -1;
    printf("round 7 (a second buffer, %ux%u): %ld samples differ\n", width, height, secondDiffer);
    pass = pass && (secondDiffer == 0);
    if (surface != VA_INVALID_SURFACE) {
        vaDestroySurfaces(display, &surface, 1);
    }

    g_log.clear();
    vaDestroyContext(display, context);
    vaDestroyConfig(display, config);
    unsigned long long counts[2][2] = {};  // [import cache, image pool][hits, misses]
    const size_t at = g_log.find("linear import cache: ");
    const bool counted = (at != std::string::npos) &&
                         (sscanf(g_log.c_str() + at,
                                 "linear import cache: %llu hits, %llu misses, %*u evictions; image pool: %llu hits, %llu misses",
                                 &counts[0][0], &counts[0][1], &counts[1][0], &counts[1][1]) == 4);
    const char* names[2] = {"VULKAN_VA_IMPORT_CACHE", "VULKAN_VA_IMAGE_POOL"};
    const unsigned long long expected[2][2] = {{3, 4}, {4, 3}};
    for (uint32_t cache = 0; cache < 2; cache++) {
        const char* capacity = getenv(names[cache]);
        const bool off = (capacity != nullptr) && (strcmp(capacity, "0") == 0);
        printf("%s: %s%llu hits, %llu misses\n", (cache == 0) ? "import cache" : "image pool", counted ? "" : "(no count logged) ",
               counts[cache][0], counts[cache][1]);
        pass = pass && counted &&
               (off ? (counts[cache][0] + counts[cache][1] == 0)
                    : ((counts[cache][0] == expected[cache][0]) && (counts[cache][1] == expected[cache][1])));
    }
    if (!CheckOddSize(display, bo, dmabuf, static_cast<size_t>(size), width, height)) {
        printf("FAIL: an import of an odd size\n");
        pass = false;
    }
    if (!Prime2Batch(display)) {
        printf("FAIL: DRM_PRIME_2 batch\n");
        pass = false;
    }
    if (!Prime2FirstRead(display)) {
        printf("FAIL: DRM_PRIME_2 first read\n");
        pass = false;
    }
    vaTerminate(display);
    close(secondDmabuf);
    gbm_bo_destroy(secondBo);
    close(dmabuf);
    gbm_bo_destroy(bo);
    gbm_device_destroy(gbm);
    close(fd);
    printf("%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

#endif  // VA_API_SUPPORT
