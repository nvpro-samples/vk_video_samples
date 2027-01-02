/*
 * Copyright 2027 NVIDIA Corporation.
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
 * vkva-dmabuf-test: what the driver remembers of the dma-bufs it exported, and what image it takes an import's
 * descriptor for (VkVaDmaBuf.h), device-free. Memory files stand in for dma-bufs: each has an inode of its own, which
 * every descriptor of it shares.
 *   1. an exported buffer is found through any descriptor of it; another buffer, -1, a closed descriptor, a buffer
 *      without a size and one of another size under the same inode are not;
 *   2. an export is remembered while the exported surface or an import holds it. Of those without a surface,
 *      VkVaExports::kUnheldCapacity are, and the one whose surface went first is forgotten first;
 *   3. exports and lookups on 8 threads;
 *   4. a DRM_PRIME_2 descriptor of another exporter's buffer: composed or separate layers, either name of the chroma
 *      plane, the buffer given once or once for each plane; every malformed one is refused;
 *   5. a DRM_PRIME descriptor is an image only of a buffer the device exported, and is then the exported image: its
 *      modifier, size and padding; one that is at odds with the export is refused;
 *   6. a DRM_PRIME_2 descriptor of an exported buffer is the exported image too, also without the modifier and with
 *      the odd size of its surface;
 *   7. the index of a surface in its vaCreateSurfaces call picks the descriptor or the buffer.
 */

#if VA_API_SUPPORT

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <va/va_drmcommon.h>

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "VkVaDmaBuf.h"

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

constexpr uint64_t kModifier = 0x0300000000606014ull;
constexpr uint64_t kUnknownModifier = 0x00ffffffffffffffull;                        // DRM_FORMAT_MOD_INVALID
constexpr VkVaDrmFormats kNv12 = {0x3231564e, 0x20203852, 0x38385247, 0x38384752};  // NV12, R8, GR88, RG88

// A file with an inode of its own, and a size as a dma-buf has one.
struct Buffer {
    int fd = memfd_create("vkva-dmabuf-test", 0);
    explicit Buffer(off_t size = 4096) { Resize(size); }
    void Resize(off_t size) const { Check(ftruncate(fd, size) == 0, "ftruncate"); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() { close(fd); }
};

// The image of a 1920x1080 surface: whole macroblocks, in a layout the client cannot guess.
VkVaDmaBufImage Exported(uint32_t width = 1920, uint32_t height = 1088) {
    VkVaDmaBufImage image;
    image.fourcc = VA_FOURCC_NV12;
    image.width = width;
    image.height = height;
    image.drmFormatModifier = kModifier;
    image.size = 3342336;
    image.planeCount = 2;
    image.offsets[1] = 2228224;
    image.pitches[0] = 1920;
    image.pitches[1] = 1920;
    return image;
}

bool Same(const VkVaDmaBufImage& a, const VkVaDmaBufImage& b) {
    bool same = (a.fourcc == b.fourcc) && (a.width == b.width) && (a.height == b.height) && (a.size == b.size) &&
                (a.drmFormatModifier == b.drmFormatModifier) && (a.planeCount == b.planeCount);
    for (uint32_t p = 0; p < VkVaDmaBufImage::kMaxPlanes; p++) {
        same = same && (a.offsets[p] == b.offsets[p]) && (a.pitches[p] == b.pitches[p]);
    }
    return same;
}

VkVaSurfaceRequest Request(uint32_t memoryType, const void* descriptor, uint32_t width = 1920, uint32_t height = 1080) {
    VkVaSurfaceRequest request;
    request.rtFormat = VA_RT_FORMAT_YUV420;
    request.fourcc = VA_FOURCC_NV12;
    request.width = width;
    request.height = height;
    request.memoryType = memoryType;
    request.externalDescriptor = descriptor;
    return request;
}

// What vaExportSurfaceHandle fills for the exported image, in composed layers.
VADRMPRIMESurfaceDescriptor Composed(int fd, const VkVaDmaBufImage& image, uint32_t width = 1920, uint32_t height = 1080) {
    VADRMPRIMESurfaceDescriptor prime = {};
    prime.fourcc = image.fourcc;
    prime.width = width;
    prime.height = height;
    prime.num_objects = 1;
    prime.objects[0].fd = fd;
    prime.objects[0].size = static_cast<uint32_t>(image.size);
    prime.objects[0].drm_format_modifier = image.drmFormatModifier;
    prime.num_layers = 1;
    prime.layers[0].drm_format = kNv12.composed;
    prime.layers[0].num_planes = image.planeCount;
    for (uint32_t p = 0; p < image.planeCount; p++) {
        prime.layers[0].offset[p] = static_cast<uint32_t>(image.offsets[p]);
        prime.layers[0].pitch[p] = static_cast<uint32_t>(image.pitches[p]);
    }
    return prime;
}

// The same with a layer for each plane.
VADRMPRIMESurfaceDescriptor Separate(int fd, const VkVaDmaBufImage& image, uint32_t chroma) {
    VADRMPRIMESurfaceDescriptor prime = Composed(fd, image);
    prime.num_layers = 2;
    for (uint32_t p = 0; p < 2; p++) {
        prime.layers[p] = {};
        prime.layers[p].drm_format = (p == 0) ? kNv12.luma : chroma;
        prime.layers[p].num_planes = 1;
        prime.layers[p].offset[0] = static_cast<uint32_t>(image.offsets[p]);
        prime.layers[p].pitch[0] = static_cast<uint32_t>(image.pitches[p]);
    }
    return prime;
}

// What Chromium sends for the same buffer with DRM_PRIME.
VASurfaceAttribExternalBuffers External(uintptr_t* buffers, uint32_t count, const VkVaDmaBufImage& image) {
    VASurfaceAttribExternalBuffers external = {};
    external.pixel_format = image.fourcc;
    external.width = 1920;
    external.height = 1080;
    external.data_size = static_cast<uint32_t>(image.size);
    external.num_planes = 2;
    for (uint32_t p = 0; p < 2; p++) {
        external.pitches[p] = static_cast<uint32_t>(image.pitches[p]);
        external.offsets[p] = static_cast<uint32_t>(image.offsets[p]);
    }
    external.buffers = buffers;
    external.num_buffers = count;
    return external;
}

void Identity() {
    VkVaExports exports;
    Buffer buffer;
    Buffer other;
    struct stat status = {};
    Check(fstat(buffer.fd, &status) == 0, "fstat");
    const VkVaDmaBufId id = {static_cast<uint64_t>(status.st_dev), static_cast<uint64_t>(status.st_ino),
                             static_cast<uint64_t>(status.st_size)};
    Check(VkVaIdentifyDmaBuf(buffer.fd) == id, "1: a buffer is its device, inode and size");
    Check(!exports.Find(buffer.fd), "1: nothing is exported at first");
    const VkVaExports::Hold hold = exports.Add(buffer.fd, Exported());
    Check(hold != nullptr, "1: the export is held");
    const int copy = dup(buffer.fd);
    for (const int fd : {buffer.fd, copy}) {
        const std::optional<VkVaExports::Export> found = exports.Find(fd);
        Check(found && Same(found->image, Exported()) && (found->hold == hold), "1: every descriptor of the exported buffer");
    }
    close(copy);
    Check(!exports.Find(other.fd), "1: another buffer");
    Check(!exports.Find(-1), "1: no descriptor");
    Check(!exports.Find(copy), "1: a closed descriptor");
    Check((exports.Add(-1, Exported()) == nullptr) && !exports.Find(-1), "1: no descriptor exported");
    // A kernel whose dma-bufs share one inode gives it no size.
    Buffer sizeless(0);
    Check((exports.Add(sizeless.fd, Exported()) == nullptr) && !exports.Find(sizeless.fd), "1: a buffer without a size");
    // A later buffer can get the inode's number.
    buffer.Resize(8192);
    Check(!exports.Find(buffer.fd), "1: a buffer of another size under the same inode");
    buffer.Resize(4096);
    Check(exports.Find(buffer.fd).has_value(), "1: the exported buffer again");

    exports.Add(buffer.fd, Exported(64, 64));
    Check(exports.Find(buffer.fd) && (exports.Find(buffer.fd)->image.width == 64), "1: a buffer exported again has the last image");
}

// Exports count buffers of their own, as surfaces that are exported and destroyed.
void ExportOthers(VkVaExports* exports, size_t count) {
    for (size_t i = 0; i < count; i++) {
        Buffer frame;
        exports->Add(frame.fd, Exported());
    }
}

void Holds() {
    constexpr size_t kCapacity = VkVaExports::kUnheldCapacity;
    {
        VkVaExports exports;
        Buffer exported, imported, first, second, third;
        const VkVaExports::Hold surface = exports.Add(exported.fd, Exported());
        exports.Add(imported.fd, Exported(64, 64));
        const std::optional<VkVaExports::Export> import = exports.Find(imported.fd);
        // The surfaces of three exports go in another order than they were exported in.
        VkVaExports::Hold holds[3] = {exports.Add(first.fd, Exported()), exports.Add(second.fd, Exported()),
                                      exports.Add(third.fd, Exported())};
        for (const size_t gone : {1, 2, 0}) {
            holds[gone] = nullptr;
            exports.Add(exported.fd, Exported());
        }
        ExportOthers(&exports, kCapacity - 3);
        // An export moves the one before it to those without a surface, and then forgets the surplus.
        exports.Add(exported.fd, Exported());
        const auto known = [&exports](const Buffer& buffer) { return exports.Find(buffer.fd).has_value(); };
        // What a lookup finds is held until the result goes: it counts as the latest without a surface afterwards.
        ExportOthers(&exports, 1);
        exports.Add(exported.fd, Exported());
        Check(!known(second), "2: the export whose surface went first is forgotten first");
        ExportOthers(&exports, 1);
        exports.Add(exported.fd, Exported());
        Check(!known(third), "2: the export whose surface went second is forgotten next");
        Check(known(first), "2: the export whose surface went last is known");
        ExportOthers(&exports, kCapacity - 1);
        exports.Add(exported.fd, Exported());
        Check(known(first), "2: an export is kept for longer after an import found it");
        // Chromium's order: the surface goes, and an import of its buffer comes later.
        exports.Add(exported.fd, Exported());
        std::optional<VkVaExports::Export> later = exports.Find(first.fd);
        ExportOthers(&exports, 3 * kCapacity);
        Check(later && known(first), "2: an export that had no surface is not forgotten while an import holds it");
        later.reset();
        ExportOthers(&exports, 3 * kCapacity);
        Check(!known(first), "2: and forgotten in the end");
        Check(known(exported), "2: the export of a surface that exists is not forgotten");
        Check(known(imported), "2: the export an imported surface is over is not forgotten");
        Check(import && Same(import->image, Exported(64, 64)), "2: the image of the import");
    }
    {
        // A surface exported for every frame holds its latest export only, and one that is the same dma-buf each time
        // pushes no other export out.
        VkVaExports exports;
        Buffer buffer, same;
        exports.Add(buffer.fd, Exported());
        for (size_t i = 0; i < 3 * kCapacity; i++) {
            exports.Add(same.fd, Exported());
        }
        Check(exports.Find(buffer.fd).has_value(), "2: a buffer exported again keeps the others");
        VkVaExports::Hold surface;
        for (size_t i = 0; i < 3 * kCapacity; i++) {
            Buffer frame;
            surface = exports.Add(frame.fd, Exported());
        }
        Check(!exports.Find(buffer.fd), "2: a new buffer for every frame pushes the others out");
    }
    {
        // As many surfaces as a client likes.
        VkVaExports exports;
        std::vector<std::unique_ptr<Buffer>> buffers;
        std::vector<VkVaExports::Hold> surfaces;
        for (size_t i = 0; i < 300; i++) {
            buffers.push_back(std::make_unique<Buffer>());
            surfaces.push_back(exports.Add(buffers.back()->fd, Exported(16 * (1 + static_cast<uint32_t>(i)), 64)));
        }
        ExportOthers(&exports, 2 * kCapacity);
        size_t found = 0;
        for (size_t i = 0; i < buffers.size(); i++) {
            const std::optional<VkVaExports::Export> known = exports.Find(buffers[i]->fd);
            found += known && (known->image.width == 16 * (1 + i)) && (known->hold == surfaces[i]);
        }
        Check(found == buffers.size(), "2: " + std::to_string(found) + " of 300 surfaces' exports are known");
    }
}

void Threads() {
    VkVaExports exports;
    std::vector<std::thread> threads;
    std::vector<int> wrong(8, 0);
    for (uint32_t t = 0; t < 8; t++) {
        threads.emplace_back([&exports, &wrong, t]() {
            Buffer own[4];
            for (uint32_t i = 0; i < 400; i++) {
                const uint32_t width = 16 * (1 + i + 1000 * t);
                const VkVaExports::Hold surface = exports.Add(own[i % 4].fd, Exported(width, 64));
                for (uint32_t lookup = 0; lookup < 8; lookup++) {
                    const std::optional<VkVaExports::Export> found = exports.Find(own[i % 4].fd);
                    wrong[t] += !found || !Same(found->image, Exported(width, 64)) || (found->hold != surface);
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    for (uint32_t t = 0; t < 8; t++) {
        Check(wrong[t] == 0, "3: thread " + std::to_string(t) + " finds another image than its own " + std::to_string(wrong[t]) +
                                 " of 3200 times");
    }
}

void Prime2() {
    Buffer buffer;
    Buffer other;
    const VkVaDmaBufImage image = Exported(1920, 1080);
    const auto describe = [&](const VADRMPRIMESurfaceDescriptor& prime, VkVaDmaBufImage* described) {
        return VkVaDescribeImport(Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &prime), kNv12, nullptr, described);
    };
    const auto taken = [&](const VADRMPRIMESurfaceDescriptor& prime, const std::string& what) {
        VkVaDmaBufImage described;
        Check(describe(prime, &described) && Same(described, image), "4: " + what);
    };
    taken(Composed(buffer.fd, image), "composed layers");
    taken(Separate(buffer.fd, image, kNv12.chroma), "separate layers, the chroma plane by its drm_fourcc.h name");
    taken(Separate(buffer.fd, image, kNv12.chromaEgl), "separate layers, the chroma plane by its EGL name");

    // Chromium: one layer, and an object for each plane.
    const int copy = dup(buffer.fd);
    VADRMPRIMESurfaceDescriptor planes = Composed(buffer.fd, image);
    planes.num_objects = 2;
    planes.objects[1] = planes.objects[0];
    planes.objects[1].fd = copy;
    planes.layers[0].object_index[1] = 1;
    taken(planes, "an object for each plane");
    VADRMPRIMESurfaceDescriptor twice = planes;
    twice.objects[1].fd = buffer.fd;
    taken(twice, "one descriptor in two objects");

    const auto refused = [&](const std::string& what, const VADRMPRIMESurfaceDescriptor& base,
                             const std::function<void(VADRMPRIMESurfaceDescriptor&)>& change) {
        VADRMPRIMESurfaceDescriptor prime = base;
        change(prime);
        VkVaDmaBufImage described;
        Check(!describe(prime, &described), "4: refused: " + what);
    };
    const VADRMPRIMESurfaceDescriptor composed = Composed(buffer.fd, image);
    const VADRMPRIMESurfaceDescriptor separate = Separate(buffer.fd, image, kNv12.chroma);
    using Prime = VADRMPRIMESurfaceDescriptor;
    refused("planes of two buffers", planes, [&](Prime& prime) { prime.objects[1].fd = other.fd; });
    refused("a closed second object", planes, [](Prime& prime) { prime.objects[1].fd = -1; });
    refused("planes with two modifiers", planes, [](Prime& prime) { prime.objects[1].drm_format_modifier = 0; });
    refused("no object", composed, [](Prime& prime) { prime.num_objects = 0; });
    refused("five objects", composed, [](Prime& prime) { prime.num_objects = 5; });
    refused("no descriptor", composed, [](Prime& prime) { prime.objects[0].fd = -1; });
    refused("a plane of an object there is not", composed, [](Prime& prime) { prime.layers[0].object_index[1] = 1; });
    refused("a plane beyond both objects", planes, [](Prime& prime) { prime.layers[0].object_index[1] = 2; });
    refused("another fourcc", composed, [](Prime& prime) { prime.fourcc = VA_FOURCC_P010; });
    refused("another composed format", composed, [](Prime& prime) { prime.layers[0].drm_format = 0x30313050; });
    refused("one plane", composed, [](Prime& prime) { prime.layers[0].num_planes = 1; });
    refused("more planes than an image has", composed, [](Prime& prime) {
        prime.layers[0].num_planes = 4;
        prime.layers[0].pitch[2] = prime.layers[0].pitch[3] = 1920;
    });
    refused("three layers", separate, [](Prime& prime) { prime.num_layers = 3; });
    refused("another luma format", separate, [](Prime& prime) { prime.layers[0].drm_format = kNv12.chroma; });
    refused("another chroma format", separate, [](Prime& prime) { prime.layers[1].drm_format = kNv12.luma; });
    refused("no pitch", separate, [](Prime& prime) { prime.layers[1].pitch[0] = 0; });
    refused("a plane beyond the buffer", separate, [](Prime& prime) { prime.layers[1].offset[0] = prime.objects[0].size; });
    refused("fewer columns than the surface", composed, [](Prime& prime) { prime.width = 1918; });
    refused("fewer rows than the surface", composed, [](Prime& prime) { prime.height = 1078; });
    refused("an odd width", composed, [](Prime& prime) { prime.width = 1921; });
    refused("an odd height", composed, [](Prime& prime) { prime.height = 1081; });
    VkVaDmaBufImage described;
    Check(!VkVaDescribeImport(Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, nullptr), kNv12, nullptr, &described),
          "4: refused: no descriptor at all");
    // Without a size the client says nothing of the buffer's end.
    VADRMPRIMESurfaceDescriptor sizeless = composed;
    sizeless.objects[0].size = 0;
    Check(describe(sizeless, &described) && (described.size == 0) && (described.offsets[1] == image.offsets[1]),
          "4: a buffer of unknown size");
    close(copy);
}

void ExternalBuffers() {
    Buffer buffer;
    const VkVaDmaBufImage exported = Exported();
    uintptr_t handles[1] = {static_cast<uintptr_t>(buffer.fd)};
    const VASurfaceAttribExternalBuffers external = External(handles, 1, exported);
    const auto describe = [&](const VASurfaceAttribExternalBuffers& described, const VkVaDmaBufImage* from, VkVaDmaBufImage* image,
                              uint32_t width = 1920, uint32_t height = 1080) {
        return VkVaDescribeImport(Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME, &described, width, height), kNv12, from, image);
    };
    VkVaDmaBufImage image;
    Check(describe(external, &exported, &image) && Same(image, exported), "5: the image of an exported buffer");
    Check(!describe(external, nullptr, &image), "5: refused: an image of another exporter's buffer");
    // A modifier's further plane, which no client sees in the export.
    VkVaDmaBufImage compressed = exported;
    compressed.planeCount = 3;
    compressed.offsets[2] = 3342336;
    compressed.pitches[2] = 256;
    Check(describe(external, &compressed, &image) && Same(image, compressed), "5: every plane of the exported modifier");
    Check(describe(external, &exported, &image, 1919, 1079) && Same(image, exported), "5: a surface of an odd size");
    Check(describe(external, &exported, &image, 1920, 1088) && Same(image, exported), "5: a surface of the whole image");
    Check(!describe(external, &exported, &image, 1936, 1080), "5: refused: more columns than the image");
    Check(!describe(external, &exported, &image, 1920, 1104), "5: refused: more rows than the image");
    const auto refused = [&](const std::string& what, const std::function<void(VASurfaceAttribExternalBuffers&)>& change) {
        VASurfaceAttribExternalBuffers changed = external;
        change(changed);
        Check(!describe(changed, &exported, &image), "5: refused: " + what);
    };
    using Buffers = VASurfaceAttribExternalBuffers;
    refused("another fourcc", [](Buffers& changed) { changed.pixel_format = VA_FOURCC_P010; });
    refused("one plane", [](Buffers& changed) { changed.num_planes = 1; });
    refused("three planes", [](Buffers& changed) { changed.num_planes = 3; });
    refused("another luma pitch", [](Buffers& changed) { changed.pitches[0] = 2048; });
    refused("another chroma pitch", [](Buffers& changed) { changed.pitches[1] = 2048; });
    refused("another luma offset", [](Buffers& changed) { changed.offsets[0] = 256; });
    refused("another chroma offset", [](Buffers& changed) { changed.offsets[1] = 1920 * 1080; });
    VkVaDmaBufImage deep = exported;
    deep.fourcc = VA_FOURCC_P010;
    Check(!describe(external, &deep, &image), "5: refused: an NV12 descriptor of a P010 export");
    VASurfaceAttribExternalBuffers deepExternal = external;
    deepExternal.pixel_format = VA_FOURCC_P010;
    Check(!describe(deepExternal, &deep, &image), "5: refused: an NV12 surface of a P010 export");
    Check(!VkVaDescribeImport(Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME, nullptr), kNv12, &exported, &image),
          "5: refused: no descriptor at all");
    Check(!VkVaDescribeImport(Request(VA_SURFACE_ATTRIB_MEM_TYPE_VA, &external), kNv12, &exported, &image),
          "5: refused: memory of another type");
}

void ExportedPrime2() {
    Buffer buffer;
    const VkVaDmaBufImage exported = Exported(1280, 720);
    const auto describe = [&](const VADRMPRIMESurfaceDescriptor& prime, VkVaDmaBufImage* image) {
        return VkVaDescribeImport(Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &prime, prime.width, prime.height), kNv12,
                                  &exported, image);
    };
    VkVaDmaBufImage image;
    const VADRMPRIMESurfaceDescriptor odd = Composed(buffer.fd, exported, 1279, 719);
    Check(describe(odd, &image) && Same(image, exported), "6: the export of a 1279x719 surface");
    VADRMPRIMESurfaceDescriptor unknown = odd;
    unknown.objects[0].drm_format_modifier = kUnknownModifier;
    Check(describe(unknown, &image) && Same(image, exported), "6: an unknown modifier is the export's");
    VADRMPRIMESurfaceDescriptor wrong = odd;
    wrong.objects[0].drm_format_modifier = 0;
    Check(!describe(wrong, &image), "6: refused: another modifier");
    wrong = odd;
    wrong.layers[0].pitch[1] = 2048;
    Check(!describe(wrong, &image), "6: refused: another pitch");
    wrong = odd;
    wrong.width = 1296;
    Check(!describe(wrong, &image), "6: refused: more columns than the image");
    wrong = odd;
    wrong.height = 736;
    Check(!describe(wrong, &image), "6: refused: more rows than the image");
}

void Index() {
    Buffer buffers[2];
    const VkVaDmaBufImage image = Exported(1920, 1080);
    const VADRMPRIMESurfaceDescriptor primes[2] = {Composed(buffers[0].fd, image), Composed(buffers[1].fd, image)};
    uintptr_t handles[2] = {static_cast<uintptr_t>(buffers[0].fd), static_cast<uintptr_t>(buffers[1].fd)};
    VASurfaceAttribExternalBuffers external = External(handles, 2, image);
    for (uint32_t i = 0; i < 2; i++) {
        VkVaSurfaceRequest request = Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, primes);
        request.externalIndex = i;
        Check(VkVaRequestedDmaBuf(request) == buffers[i].fd, "7: descriptor " + std::to_string(i));
        request = Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME, &external);
        request.externalIndex = i;
        Check(VkVaRequestedDmaBuf(request) == buffers[i].fd, "7: buffer " + std::to_string(i));
    }
    VkVaSurfaceRequest request = Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME, &external);
    request.externalIndex = 2;
    Check(VkVaRequestedDmaBuf(request) == -1, "7: a buffer there is not");
    external.buffers = nullptr;
    request.externalIndex = 0;
    Check(VkVaRequestedDmaBuf(request) == -1, "7: no buffers");
    Check(VkVaRequestedDmaBuf(Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, nullptr)) == -1, "7: no descriptor");
    Check(VkVaRequestedDmaBuf(Request(VA_SURFACE_ATTRIB_MEM_TYPE_VA, primes)) == -1, "7: no import");
    VADRMPRIMESurfaceDescriptor empty = primes[0];
    empty.num_objects = 0;
    Check(VkVaRequestedDmaBuf(Request(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, &empty)) == -1, "7: no object");
}

}  // namespace

int main() {
    Identity();
    Holds();
    Threads();
    Prime2();
    ExternalBuffers();
    ExportedPrime2();
    Index();
    if (g_failures == 0) {
        printf("vkva-dmabuf-test: all checks pass\n");
    }
    return (g_failures == 0) ? 0 : 1;
}

#endif  // VA_API_SUPPORT
