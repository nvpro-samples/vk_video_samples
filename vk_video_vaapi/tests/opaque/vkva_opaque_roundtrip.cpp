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
 * vkva-opaque-roundtrip /dev/dri/renderD128 [--expect-disabled]
 * Select the Vulkan VA driver with LIBVA_DRIVER_NAME and LIBVA_DRIVERS_PATH.
 * On a private-only device, lend the same surface twice to a second Vulkan
 * device. With --expect-disabled, require refusal and check normal VA access.
 */

#if VA_API_SUPPORT

#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <vector>

#include "va_vulkan_opaque_fd.h"
#include "vkva_opaque_reader.h"

namespace {

// Even for 4:2:0, but neither dimension is a multiple of a macroblock.
constexpr uint32_t kWidth = 354, kHeight = 290;

struct Format {
    const char* name;
    uint32_t fourcc;
    uint32_t rt;
    VkFormat vk;
    uint32_t bytes;
};

constexpr Format kFormats[] = {
    {"NV12", VA_FOURCC_NV12, VA_RT_FORMAT_YUV420, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, 1},
    {"P010", VA_FOURCC_P010, VA_RT_FORMAT_YUV420_10, VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, 2},
};

bool Check(VAStatus status, const char* operation, VAStatus expected = VA_STATUS_SUCCESS) {
    if (status == expected) {
        return true;
    }
    fprintf(stderr, "FAIL: %s returned %d (%s), expected %d (%s)\n", operation, status, vaErrorStr(status), expected,
            vaErrorStr(expected));
    return false;
}

// The reader borrows both descriptors. Keep them alive through the handoff and close
// them on every exit, including a failed import or an unexpectedly successful export.
struct Export {
    VkvaOpaqueFrame frame = {};
    Export() {
        frame.size = sizeof(frame);
        frame.memory_fd = frame.timeline_fd = -1;
    }
    Export(const Export&) = delete;
    Export& operator=(const Export&) = delete;
    ~Export() {
        if (frame.memory_fd >= 0) {
            close(frame.memory_fd);
        }
        if (frame.timeline_fd >= 0 && frame.timeline_fd != frame.memory_fd) {
            close(frame.timeline_fd);
        }
    }

    VAStatus Open(VADisplay display, VASurfaceID id, uint32_t flags, bool& leased) {
        const VAStatus status = vaExportSurfaceHandle(display, id, VKVA_MEM_TYPE_OPAQUE_FD_V1, flags, &frame);
        if (status == VA_STATUS_SUCCESS) {
            leased = true;
        }
        return status;
    }
};

using Pixels = std::vector<uint8_t>;

// Packed visible Y followed by interleaved UV. Distinguish the two chroma
// components, the two pictures, and the low bits of 10-bit samples.
Pixels Pattern(const Format& format, uint32_t picture) {
    Pixels pixels(kWidth * (kHeight + kHeight / 2) * format.bytes);
    for (uint32_t row = 0; row < kHeight + kHeight / 2; row++) {
        for (uint32_t x = 0; x < kWidth; x++) {
            const uint32_t channel = row < kHeight ? 0 : 1 + (x & 1);
            const uint32_t sample = 17 * x + 31 * row + 73 * channel + 109 * picture;
            const size_t offset = (row * kWidth + x) * format.bytes;
            if (format.bytes == 1) {
                pixels[offset] = static_cast<uint8_t>(sample);
            } else {
                const uint16_t value = static_cast<uint16_t>((sample & 1023) << 6);
                memcpy(&pixels[offset], &value, sizeof(value));
            }
        }
    }
    return pixels;
}

bool Match(const char* reader, const Format& format, const Pixels& actual, const Pixels& expected) {
    const auto mismatch = std::mismatch(actual.begin(), actual.end(), expected.begin());
    if (mismatch.first == actual.end()) {
        return true;
    }
    const size_t offset = mismatch.first - actual.begin();
    const size_t row = offset / (kWidth * format.bytes);
    fprintf(stderr, "FAIL: %s %s %s row %zu byte %zu: got 0x%02x, expected 0x%02x\n", reader, format.name,
            row < kHeight ? "Y" : "UV", row < kHeight ? row : row - kHeight, offset % (kWidth * format.bytes), actual[offset],
            expected[offset]);
    return false;
}

// Copy only visible rows. VA pitches and the start of the chroma plane may be aligned.
bool CopyPixels(VADisplay display, const Format& format, const VAImage& image, Pixels& pixels, bool upload) {
    if (image.format.fourcc != format.fourcc || image.num_planes != 2 || image.width != kWidth || image.height != kHeight) {
        fprintf(stderr, "FAIL: unexpected %s VA image layout\n", format.name);
        return false;
    }
    void* data = nullptr;
    if (!Check(vaMapBuffer(display, image.buf, &data), "vaMapBuffer")) {
        return false;
    }
    const size_t rowBytes = kWidth * format.bytes;
    uint8_t* packed = pixels.data();
    bool ok = true;
    for (unsigned plane = 0; plane < 2; plane++) {
        const size_t rows = plane ? kHeight / 2 : kHeight;
        const size_t pitch = image.pitches[plane];
        if (pitch < rowBytes || image.offsets[plane] + (rows - 1) * pitch + rowBytes > image.data_size) {
            fprintf(stderr, "FAIL: invalid %s plane %u pitch or offset\n", format.name, plane);
            ok = false;
            break;
        }
        for (size_t y = 0; y < rows; y++) {
            auto* va = static_cast<uint8_t*>(data) + image.offsets[plane] + y * pitch;
            if (upload) {
                memcpy(va, packed, rowBytes);
            } else {
                memcpy(packed, va, rowBytes);
            }
            packed += rowBytes;
        }
    }
    return Check(vaUnmapBuffer(display, image.buf), "vaUnmapBuffer") && ok;
}

bool CheckPrivate(VADisplay display, VASurfaceID id) {
    VADRMPRIMESurfaceDescriptor prime = {};
    const VAStatus status = vaExportSurfaceHandle(display, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &prime);
    if (status == VA_STATUS_SUCCESS) {
        for (uint32_t i = 0; i < prime.num_objects && i < std::size(prime.objects); i++) {
            close(prime.objects[i].fd);
        }
    }
    return Check(status, "DRM_PRIME_2 export on private surface", VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
}

bool Handoff(VADisplay display, VASurfaceID id, const Format& format, const VAImage& image, const Pixels& expected,
             bool expectDisabled, bool& leased) {
    Export loan;
    if (expectDisabled) {
        return Check(loan.Open(display, id, VA_EXPORT_SURFACE_READ_ONLY, leased), "disabled opaque export",
                     VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
    }
    Export rejected;
    if (!CheckPrivate(display, id) ||
        !Check(rejected.Open(display, id, VA_EXPORT_SURFACE_WRITE_ONLY, leased), "write-only export",
               VA_STATUS_ERROR_INVALID_PARAMETER) ||
        !Check(loan.Open(display, id, VA_EXPORT_SURFACE_READ_ONLY, leased), "read-only export")) {
        return false;
    }

    const VkvaOpaqueFrame& frame = loan.frame;
    if (frame.size != sizeof(frame) || frame.memory_fd < 0 || frame.timeline_fd < 0 || frame.memory_fd == frame.timeline_fd ||
        frame.format != format.vk || frame.visible_width != kWidth || frame.visible_height != kHeight || frame.width < kWidth ||
        frame.height < kHeight || !frame.allocation_size || frame.family_count > std::size(frame.families) ||
        frame.family_count == 1) {
        fprintf(stderr, "FAIL: malformed %s opaque frame descriptor\n", format.name);
        return false;
    }

    // The reader has not even imported the timeline yet. A poll cannot observe its return.
    Export second;
    if (!Check(second.Open(display, id, VA_EXPORT_SURFACE_READ_ONLY, leased), "second export", VA_STATUS_ERROR_SURFACE_BUSY) ||
        !Check(vaSyncSurface2(display, id, 0), "poll before return", VA_STATUS_ERROR_TIMEDOUT) ||
        !Check(vaGetImage(display, id, 0, 0, kWidth, kHeight, image.image_id), "vaGetImage during handoff",
               VA_STATUS_ERROR_SURFACE_BUSY)) {
        return false;
    }

    Pixels readback(expected.size(), 0x5a);
    const int result = vkvaReadOpaqueFd(&frame, readback.data(), readback.size());
    if (result != 0) {
        fprintf(stderr, "FAIL: %s second-device reader returned %d\n", format.name, result);
        return false;
    }
    // Even a pixel mismatch must return ownership before any VA reuse.
    if (!Check(vaSyncSurface(display, id), "vaSyncSurface(return)")) {
        return false;
    }
    leased = false;
    return Match("Vulkan", format, readback, expected);
}

bool Picture(VADisplay display, VASurfaceID id, const Format& format, const VAImage& image, uint32_t picture, bool expectDisabled,
             bool& leased) {
    Pixels expected = Pattern(format, picture);
    if (!CopyPixels(display, format, image, expected, true) ||
        !Check(vaPutImage(display, id, image.image_id, 0, 0, kWidth, kHeight, 0, 0, kWidth, kHeight), "vaPutImage") ||
        !Check(vaSyncSurface(display, id), "vaSyncSurface(upload)")) {
        return false;
    }
    // Overwrite the upload image so a missed vaGetImage cannot pass on stale bytes.
    Pixels actual(expected.size(), 0xa5);
    return CopyPixels(display, format, image, actual, true) &&
           Handoff(display, id, format, image, expected, expectDisabled, leased) &&
           Check(vaGetImage(display, id, 0, 0, kWidth, kHeight, image.image_id), "vaGetImage after handoff") &&
           CopyPixels(display, format, image, actual, false) && Match("VA", format, actual, expected);
}

bool Run(VADisplay display, const Format& format, bool expectDisabled) {
    VASurfaceAttrib pixel = {};
    pixel.type = VASurfaceAttribPixelFormat;
    pixel.flags = VA_SURFACE_ATTRIB_SETTABLE;
    pixel.value.type = VAGenericValueTypeInteger;
    pixel.value.value.i = static_cast<int32_t>(format.fourcc);
    VASurfaceID id = VA_INVALID_SURFACE;
    if (!Check(vaCreateSurfaces(display, format.rt, kWidth, kHeight, &id, 1, &pixel, 1), "vaCreateSurfaces")) {
        return false;
    }
    VAImageFormat layout = {};
    layout.fourcc = format.fourcc;
    VAImage image = {};
    bool leased = false;
    bool ok = Check(vaCreateImage(display, &layout, kWidth, kHeight, &image), "vaCreateImage");
    if (ok) {
        for (uint32_t picture = 0; picture < 2 && ok; picture++) {
            ok = Picture(display, id, format, image, picture, expectDisabled, leased);
            if (ok) {
                printf("%s %ux%u surface %#x picture %u: %s, VA readback matched\n", format.name, kWidth, kHeight, id, picture + 1,
                       expectDisabled ? "opaque export refused" : "second device matched and returned ownership");
            }
        }
        ok = Check(vaDestroyImage(display, image.image_id), "vaDestroyImage") && ok;
    }
    if (leased) {
        // A failed import may never signal value 2. Do not wait on it or recycle the surface.
        fprintf(stderr, "FAIL: aborting with %s surface %#x still on loan\n", format.name, id);
        return false;
    }
    return Check(vaDestroySurfaces(display, &id, 1), "vaDestroySurfaces") && ok;
}

}  // namespace

int main(int argc, char** argv) {
    const bool disabled = argc == 3 && strcmp(argv[2], "--expect-disabled") == 0;
    if (argc != 2 && !disabled) {
        fprintf(stderr, "usage: %s /dev/dri/renderD128 [--expect-disabled]\n", argv[0]);
        return 2;
    }
    const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    VADisplay display = vaGetDisplayDRM(fd);
    int major = 0, minor = 0;
    bool ok = display && Check(vaInitialize(display, &major, &minor), "vaInitialize");
    if (ok) {
        const char* vendor = vaQueryVendorString(display);
        if (!vendor || !strstr(vendor, "Vulkan Video VA-API driver")) {
            fprintf(stderr, "FAIL: select the Vulkan Video VA-API driver (got %s)\n", vendor ? vendor : "unknown");
            ok = false;
        } else {
            printf("%s: %s\n", argv[1], vendor);
            for (const Format& format : kFormats) {
                if (!Run(display, format, disabled)) {
                    ok = false;
                    break;
                }
            }
        }
    } else if (!display) {
        fprintf(stderr, "FAIL: vaGetDisplayDRM on %s\n", argv[1]);
    }
    if (display) {
        ok = Check(vaTerminate(display), "vaTerminate") && ok;
    }
    close(fd);
    if (ok) {
        printf("vkva-opaque-roundtrip: passed (%s)\n", disabled ? "disabled" : "enabled");
    }
    return ok ? 0 : 1;
}

#endif  // VA_API_SUPPORT
