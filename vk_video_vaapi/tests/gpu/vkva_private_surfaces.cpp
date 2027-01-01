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
 * vkva-private-surfaces <render node | auto>: test the VA driver without dma-buf sharing.
 * Auto looks for a private-only device. Exit 77 skips a sharing-capable device or no device.
 * Run with LIBVA_DRIVER_NAME=vulkan and LIBVA_DRIVERS_PATH set.
 */

#if VA_API_SUPPORT

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#include <iterator>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "va_vulkan.h"

namespace {

constexpr uint32_t kWidth = 352, kHeight = 288;
constexpr uint32_t kPrivate = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
constexpr uint32_t kPrime = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
constexpr uint32_t kPrime2 = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;

struct Format {
    const char* name;
    uint32_t fourcc;
    uint32_t rt;
    uint32_t bytes;
};

constexpr Format kFormats[] = {{"NV12", VA_FOURCC_NV12, VA_RT_FORMAT_YUV420, 1},
                               {"P010", VA_FOURCC_P010, VA_RT_FORMAT_YUV420_10, 2}};

bool Check(VAStatus status, const char* operation, VAStatus expected = VA_STATUS_SUCCESS) {
    if (status == expected) {
        return true;
    }
    fprintf(stderr, "FAIL: %s returned %d (%s), expected %d\n", operation, status, vaErrorStr(status), expected);
    return false;
}

VASurfaceAttrib Integer(VASurfaceAttribType type, uint32_t value) {
    VASurfaceAttrib attribute = {};
    attribute.type = type;
    attribute.flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribute.value.type = VAGenericValueTypeInteger;
    attribute.value.value.i = static_cast<int32_t>(value);
    return attribute;
}

VASurfaceAttrib Pointer(VASurfaceAttribType type, void* value) {
    VASurfaceAttrib attribute = {};
    attribute.type = type;
    attribute.flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribute.value.type = VAGenericValueTypePointer;
    attribute.value.value.p = value;
    return attribute;
}

// Keep the private attribute's numeric ID out of libva's enum, as in vkva-shared-sync.
bool CheckSync(VADisplay display, VAProfile profile) {
    VAConfigAttrib sync = {};
    const uint32_t type = VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC;
    memcpy(&sync.type, &type, sizeof(type));
    if (!Check(vaGetConfigAttributes(display, profile, VAEntrypointVLD, &sync, 1), "vaGetConfigAttributes")) {
        return false;
    }
    if (sync.value != VA_ATTRIB_NOT_SUPPORTED) {
        fprintf(stderr, "FAIL: decode profile %d offers shared sync 0x%x on private surfaces\n", profile, sync.value);
        return false;
    }
    sync.value = VKVA_SHARED_SURFACE_SYNC_CLIENT;
    VAConfigID refused = VA_INVALID_ID;
    const VAStatus status = vaCreateConfig(display, profile, VAEntrypointVLD, &sync, 1, &refused);
    if (status == VA_STATUS_SUCCESS) {
        vaDestroyConfig(display, refused);
    }
    return Check(status, "vaCreateConfig(CLIENT)", VA_STATUS_ERROR_INVALID_VALUE);
}

// The caller owns the fd even after a failed import. A sized memfd stands in for a dma-buf:
// the driver must reject the memory type before trying to import anything.
bool CheckRequests(VADisplay display, const Format& format) {
    const uint32_t pitch = kWidth * format.bytes, offset = pitch * kHeight, size = offset + offset / 2;
    const int fd = memfd_create("vkva-private", MFD_CLOEXEC);
    struct stat original = {};
    if (fd < 0 || ftruncate(fd, size) || fstat(fd, &original)) {
        perror("creating test fd");
        if (fd >= 0) {
            close(fd);
        }
        return false;
    }
    uintptr_t handle = static_cast<uintptr_t>(fd);
    VASurfaceAttribExternalBuffers legacy = {};
    legacy.pixel_format = format.fourcc;
    legacy.width = kWidth;
    legacy.height = kHeight;
    legacy.data_size = size;
    legacy.num_planes = 2;
    legacy.pitches[0] = legacy.pitches[1] = pitch;
    legacy.offsets[1] = offset;
    legacy.num_buffers = 1;
    legacy.buffers = &handle;

    VADRMPRIMESurfaceDescriptor prime = {};
    prime.fourcc = format.fourcc;
    prime.width = kWidth;
    prime.height = kHeight;
    prime.num_objects = prime.num_layers = 1;
    prime.objects[0].fd = fd;
    prime.objects[0].size = size;
    prime.layers[0].drm_format = format.fourcc;
    prime.layers[0].num_planes = 2;
    prime.layers[0].pitch[0] = prime.layers[0].pitch[1] = pitch;
    prime.layers[0].offset[1] = offset;

    const auto refused = [&](const char* name, uint32_t memory, VASurfaceAttrib request) {
        VASurfaceAttrib attributes[] = {Integer(VASurfaceAttribPixelFormat, format.fourcc),
                                        Integer(VASurfaceAttribMemoryType, memory), request};
        VASurfaceID id = VA_INVALID_SURFACE;
        const VAStatus status = vaCreateSurfaces(display, format.rt, kWidth, kHeight, &id, 1, attributes, 3);
        if (status == VA_STATUS_SUCCESS) {
            vaDestroySurfaces(display, &id, 1);
        }
        struct stat current = {};
        if (fstat(fd, &current) || current.st_dev != original.st_dev || current.st_ino != original.st_ino) {
            fprintf(stderr, "FAIL: %s took the caller's descriptor\n", name);
            return false;
        }
        return Check(status, name, VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
    };
    uint64_t linear = 0;  // DRM_FORMAT_MOD_LINEAR
    VADRMFormatModifierList modifiers = {1, &linear};
    const bool ok = refused("DRM_PRIME", kPrime, Pointer(VASurfaceAttribExternalBufferDescriptor, &legacy)) &&
                    refused("DRM_PRIME_2", kPrime2, Pointer(VASurfaceAttribExternalBufferDescriptor, &prime)) &&
                    refused("modifier list", kPrivate, Pointer(VASurfaceAttribDRMFormatModifiers, &modifiers));
    close(fd);
    return ok;
}

// Test active samples, including the two interleaved chroma channels. The derived image's
// pitches and chroma offset can differ from those of the upload and download images.
bool Pixels(VADisplay display, const Format& format, const VAImage& image, bool write) {
    const uint32_t widthBytes = kWidth * format.bytes;
    if (image.format.fourcc != format.fourcc || image.num_planes != 2 || image.width != kWidth || image.height != kHeight) {
        fprintf(stderr, "FAIL: unexpected %s image layout\n", format.name);
        return false;
    }
    void* data = nullptr;
    if (!Check(vaMapBuffer(display, image.buf, &data), "vaMapBuffer")) {
        return false;
    }
    bool ok = true;
    for (uint32_t plane = 0; plane < 2 && ok; plane++) {
        const uint32_t rows = plane ? kHeight / 2 : kHeight;
        const size_t pitch = image.pitches[plane];
        if (pitch < widthBytes || image.offsets[plane] + (rows - 1) * pitch + widthBytes > image.data_size) {
            fprintf(stderr, "FAIL: invalid %s plane %u layout\n", format.name, plane);
            ok = false;
            break;
        }
        for (uint32_t y = 0; y < rows && ok; y++) {
            auto* row = static_cast<uint8_t*>(data) + image.offsets[plane] + y * pitch;
            for (uint32_t x = 0; x < kWidth; x++) {
                const uint32_t sample = 17 * x + 31 * y + 73 * plane;
                const uint16_t value = static_cast<uint16_t>(format.bytes == 1 ? sample & 255 : (sample & 1023) << 6);
                if (write) {
                    memcpy(row + x * format.bytes, &value, format.bytes);
                } else if (memcmp(row + x * format.bytes, &value, format.bytes)) {
                    fprintf(stderr, "FAIL: %s plane %u sample (%u,%u) differs\n", format.name, plane, x, y);
                    ok = false;
                    break;
                }
            }
        }
    }
    return Check(vaUnmapBuffer(display, image.buf), "vaUnmapBuffer") && ok;
}

bool CheckSurface(VADisplay display, const Format& format, VASurfaceID id) {
    VAImageFormat layout = {};
    layout.fourcc = format.fourcc;
    VAImage image = {};
    if (!Check(vaCreateImage(display, &layout, kWidth, kHeight, &image), "vaCreateImage(upload)")) {
        return false;
    }
    bool ok = Pixels(display, format, image, true) &&
              Check(vaPutImage(display, id, image.image_id, 0, 0, kWidth, kHeight, 0, 0, kWidth, kHeight), "vaPutImage");
    if (!Check(vaDestroyImage(display, image.image_id), "vaDestroyImage(upload)") || !ok ||
        !Check(vaSyncSurface(display, id), "vaSyncSurface")) {
        return false;
    }
    for (uint32_t layers : {VA_EXPORT_SURFACE_COMPOSED_LAYERS, VA_EXPORT_SURFACE_SEPARATE_LAYERS}) {
        VADRMPRIMESurfaceDescriptor descriptor = {};
        const VAStatus status = vaExportSurfaceHandle(display, id, kPrime2, VA_EXPORT_SURFACE_READ_ONLY | layers, &descriptor);
        if (status == VA_STATUS_SUCCESS) {
            for (uint32_t i = 0; i < descriptor.num_objects && i < std::size(descriptor.objects); i++) {
                close(descriptor.objects[i].fd);
            }
        }
        if (!Check(status, "vaExportSurfaceHandle", VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE) || descriptor.num_objects != 0) {
            return false;
        }
    }
    if (!Check(vaCreateImage(display, &layout, kWidth, kHeight, &image), "vaCreateImage(download)")) {
        return false;
    }
    const VAImage created = image;
    ok = Check(vaGetImage(display, id, 0, 0, kWidth, kHeight, image.image_id), "vaGetImage") &&
         Pixels(display, format, image, false);
    if (!Check(vaDestroyImage(display, image.image_id), "vaDestroyImage(download)") || !ok) {
        return false;
    }
    const char* derive = getenv("VULKAN_VA_DERIVE");
    if (derive && strcmp(derive, "0") == 0) {
        return Check(vaDeriveImage(display, id, &image), "vaDeriveImage(disabled)", VA_STATUS_ERROR_OPERATION_FAILED);
    }
    if (!Check(vaDeriveImage(display, id, &image), "vaDeriveImage")) {
        return false;
    }
    ok = Pixels(display, format, image, false);
    // A client may read a derived image with the layout of a created one.
    if ((memcmp(image.pitches, created.pitches, sizeof(created.pitches)) != 0) ||
        (memcmp(image.offsets, created.offsets, sizeof(created.offsets)) != 0) || (image.data_size != created.data_size)) {
        fprintf(stderr, "FAIL: %s: derived and created images differ in pitches, offsets or size\n", format.name);
        ok = false;
    }
    return Check(vaDestroyImage(display, image.image_id), "vaDestroyImage(derived)") && ok;
}

// Memory-type queries describe imports. A device may support only export.
int CheckMemory(VADisplay display, VAProfile profile, VAEntrypoint entrypoint, uint32_t rtFormat) {
    VAConfigAttrib rt = {VAConfigAttribRTFormat, rtFormat};
    VAConfigID config = VA_INVALID_ID;
    if (!Check(vaCreateConfig(display, profile, entrypoint, &rt, 1, &config), "vaCreateConfig")) {
        return 1;
    }
    unsigned int size = 0;
    bool ok = Check(vaQuerySurfaceAttributes(display, config, nullptr, &size), "vaQuerySurfaceAttributes(count)");
    std::vector<VASurfaceAttrib> attributes(size);
    ok = ok && Check(vaQuerySurfaceAttributes(display, config, attributes.data(), &size), "vaQuerySurfaceAttributes");
    if (!Check(vaDestroyConfig(display, config), "vaDestroyConfig") || !ok) {
        return 1;
    }
    uint32_t memory = 0;
    bool external = false;
    for (const auto& a : attributes) {
        if (a.type == VASurfaceAttribMemoryType && a.value.type == VAGenericValueTypeInteger) {
            memory |= static_cast<uint32_t>(a.value.value.i);
        } else if (a.type == VASurfaceAttribExternalBufferDescriptor || a.type == VASurfaceAttribDRMFormatModifiers) {
            external = true;
        }
    }
    if (memory & (kPrime | kPrime2)) {
        printf("SKIP: device advertises dma-buf sharing (memory types 0x%x)\n", memory);
        return 77;
    }
    if (memory != kPrivate || external) {
        fprintf(stderr, "FAIL: profile %d memory types 0x%x, external attributes %d\n", profile, memory, external);
        return 1;
    }
    if (entrypoint == VAEntrypointVLD) {
        VASurfaceAttrib attr = Integer(VASurfaceAttribUsageHint, VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT);
        VASurfaceID id = VA_INVALID_SURFACE;
        const VAStatus status = vaCreateSurfaces(display, rtFormat, kWidth, kHeight, &id, 1, &attr, 1);
        if (status == VA_STATUS_SUCCESS) {
            VADRMPRIMESurfaceDescriptor desc = {};
            const auto flags = VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS;
            const VAStatus exported = vaExportSurfaceHandle(display, id, kPrime2, flags, &desc);
            for (uint32_t i = 0; i < desc.num_objects && i < std::size(desc.objects); i++) {
                close(desc.objects[i].fd);
            }
            if (!Check(vaDestroySurfaces(display, &id, 1), "vaDestroySurfaces") || !Check(exported, "export accepted surface") ||
                !desc.num_objects) {
                return 1;
            }
            printf("SKIP: device supports dma-buf export for RT format 0x%x\n", rtFormat);
            return 77;
        }
        if (!Check(status, "export hint", VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE)) {
            return 1;
        }
    }
    return 0;
}

int Run(VADisplay display) {
    std::vector<VAProfile> profiles(static_cast<size_t>(vaMaxNumProfiles(display)));
    int count = 0;
    if (!Check(vaQueryConfigProfiles(display, profiles.data(), &count), "vaQueryConfigProfiles")) {
        return 1;
    }
    profiles.resize(static_cast<size_t>(count));
    std::vector<VAEntrypoint> entries(static_cast<size_t>(vaMaxNumEntrypoints(display)));
    uint32_t formats = 0;
    int decoded = 0;
    for (VAProfile profile : profiles) {
        int n = 0;
        if (!Check(vaQueryConfigEntrypoints(display, profile, entries.data(), &n), "vaQueryConfigEntrypoints")) {
            return 1;
        }
        // Linear inputs can be available on VPP or encode even with private decode targets.
        for (int i = 0; i < n; i++) {
            VAConfigAttrib available = {VAConfigAttribRTFormat, 0};
            if (!Check(vaGetConfigAttributes(display, profile, entries[i], &available, 1), "vaGetConfigAttributes(RT)") ||
                !available.value || available.value == VA_ATTRIB_NOT_SUPPORTED) {
                return 1;
            }
            // A single profile can support private NV12 and shared P010, or vice versa.
            for (uint32_t bits = available.value; bits; bits &= bits - 1) {
                const uint32_t rt = bits & -bits;
                const int status = CheckMemory(display, profile, entries[i], rt);
                if (status) {
                    return status;
                }
                if (entries[i] == VAEntrypointVLD) {
                    formats |= rt;
                }
            }
            if (entries[i] == VAEntrypointVLD) {
                if (!CheckSync(display, profile)) {
                    return 1;
                }
                decoded++;
            }
        }
    }
    int checked = 0;
    for (const Format& format : kFormats) {
        if (!(formats & format.rt)) {
            continue;
        }
        VASurfaceAttrib attributes[] = {Integer(VASurfaceAttribPixelFormat, format.fourcc),
                                        Integer(VASurfaceAttribMemoryType, kPrivate)};
        VASurfaceID id = VA_INVALID_SURFACE;
        if (!Check(vaCreateSurfaces(display, format.rt, kWidth, kHeight, &id, 1, attributes, 2), "vaCreateSurfaces")) {
            return 1;
        }
        const bool ok = CheckRequests(display, format) && CheckSurface(display, format, id);
        if (!Check(vaDestroySurfaces(display, &id, 1), "vaDestroySurfaces") || !ok) {
            return 1;
        }
        checked++;
        printf("%s: private transfer and derive checks passed, external requests refused\n", format.name);
    }
    if (!checked) {
        printf("SKIP: no NV12 or P010 decode profile\n");
        return 77;
    }
    printf("vkva-private-surfaces: passed, %d private decode profiles\n", decoded);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const bool automatic = argc < 2 || strcmp(argv[1], "auto") == 0;
    for (int i = 128; i < (automatic ? 138 : 129); i++) {
        const std::string node = automatic ? "/dev/dri/renderD" + std::to_string(i) : argv[1];
        const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        VADisplay display = vaGetDisplayDRM(fd);
        int major = 0, minor = 0, result = 77;
        if (display && vaInitialize(display, &major, &minor) == VA_STATUS_SUCCESS) {
            const char* vendor = vaQueryVendorString(display);
            if (vendor && strstr(vendor, "Vulkan Video VA-API driver")) {
                printf("%s: %s\n", node.c_str(), vendor);
                result = Run(display);
            }
        }
        if (display) {
            vaTerminate(display);
        }
        close(fd);
        if (result != 77 || !automatic) {
            return result;
        }
    }
    printf("SKIP: no render node where vulkan_drv_video.so offers private surfaces only\n");
    return 77;
}

#endif  // VA_API_SUPPORT
