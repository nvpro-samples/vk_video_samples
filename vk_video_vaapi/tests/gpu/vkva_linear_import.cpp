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
 * copies the client's buffer into the surface before every read. The defaults, 1920x1080, leave rows the
 * driver adds below the picture (a surface's image is a multiple of 16). "auto" takes the render node of the
 * GPU VULKAN_VA_DEVICE_UUID names (found through /proc/driver/nvidia/gpus, whose GPU UUID is the Vulkan device
 * UUID), else the first render node whose GBM backend is NVIDIA's: the buffer must come from the GPU the
 * driver imports it into.
 *
 * Environment: LIBVA_DRIVER_NAME and LIBVA_DRIVERS_PATH name the driver, VULKAN_VA_DEVICE_UUID the GPU.
 * Exit status: 0 when both reads equal the buffer, 1 when one differs or the import is refused, 77
 * (skipped) when the node or GBM gives no linear NV12 buffer.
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

namespace {

constexpr int kSkip = 77;

// The sample the program writes at (x, y) of a plane in a round: a pattern no plane repeats.
uint8_t Sample(uint32_t plane, uint32_t x, uint32_t y, uint32_t round) {
    return static_cast<uint8_t>((x * (plane + 3) + y * 7 + round * 101 + plane * 31) & 0xff);
}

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
        const uint32_t rows = (plane == 0) ? height : height / 2;
        for (uint32_t y = 0; y < rows; y++) {
            for (uint32_t x = 0; x < width; x++) {
                base[offset + y * pitch + x] = Sample(plane, x, y, round);
            }
        }
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    ioctl(dmabuf, DMA_BUF_IOCTL_SYNC, &sync);
    munmap(base, size);
    return true;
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
            const uint32_t rows = (plane == 0) ? height : height / 2;
            for (uint32_t y = 0; y < rows; y++) {
                for (uint32_t x = 0; x < width; x++) {
                    differ += bytes[image.offsets[plane] + y * image.pitches[plane] + x] != Sample(plane, x, y, round);
                }
            }
        }
        vaUnmapBuffer(display, image.buf);
    }
    vaDestroyImage(display, image.image_id);
    return differ;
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

    VADisplay display = vaGetDisplayDRM(fd);
    int major = 0;
    int minor = 0;
    if ((display == nullptr) || (vaInitialize(display, &major, &minor) != VA_STATUS_SUCCESS)) {
        printf("FAIL: vaInitialize on %s\n", node.c_str());
        return 1;
    }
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
    external.data_size = external.offsets[1] + external.pitches[1] * (height / 2);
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
    printf("%s, %ux%u, pitches %u %u, offsets %u %u: vaCreateSurfaces %s\n", vaQueryVendorString(display), width, height,
           external.pitches[0], external.pitches[1], external.offsets[0], external.offsets[1], vaErrorStr(created));
    if (created != VA_STATUS_SUCCESS) {
        printf("FAIL: the import was refused\n");
        return 1;
    }
    const long first = Compare(display, surface, width, height, 0);
    const bool refilled = Fill(bo, dmabuf, static_cast<size_t>(size), width, height, 1);
    const long second = refilled ? Compare(display, surface, width, height, 1) : -1;
    printf("first read: %ld samples differ; after the buffer was written again: %ld\n", first, second);
    vaDestroySurfaces(display, &surface, 1);
    vaTerminate(display);
    close(dmabuf);
    gbm_bo_destroy(bo);
    gbm_device_destroy(gbm);
    close(fd);
    const bool pass = (first == 0) && (second == 0);
    printf("%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

#endif  // VA_API_SUPPORT
