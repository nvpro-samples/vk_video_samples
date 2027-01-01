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

#if VA_API_SUPPORT

#include "VkVaPixelLayout.h"

#include <algorithm>
#include <cstring>

namespace vk {
namespace video {
namespace vaapi {

namespace {

// Within an RT format, the first surface layout is the default: NV12, P010 and P012 for 4:2:0, and the layouts
// Intel's driver gives for 4:2:2 and 4:4:4.
constexpr VkVaPixelLayout kLayouts[] = {
    {VA_FOURCC_NV12, VA_RT_FORMAT_YUV420, VkVaArrangement::TwoPlane, 2, 8, 1, 1, 1, 0, 12, true},
    {VA_FOURCC_I420, VA_RT_FORMAT_YUV420, VkVaArrangement::PlanarUV, 3, 8, 1, 1, 1, 0, 12, false},
    {VA_FOURCC_YV12, VA_RT_FORMAT_YUV420, VkVaArrangement::PlanarVU, 3, 8, 1, 1, 1, 0, 12, false},
    {VA_FOURCC_P010, VA_RT_FORMAT_YUV420_10, VkVaArrangement::TwoPlane, 2, 10, 2, 1, 1, 0, 24, true},
    {VA_FOURCC_P012, VA_RT_FORMAT_YUV420_12, VkVaArrangement::TwoPlane, 2, 12, 2, 1, 1, 0, 24, true},

    {VA_FOURCC_YUY2, VA_RT_FORMAT_YUV422, VkVaArrangement::Packed, 1, 8, 1, 1, 0, 2, 16, true},  // Y U Y V
    {VA_FOURCC_UYVY, VA_RT_FORMAT_YUV422, VkVaArrangement::Packed, 1, 8, 1, 1, 0, 2, 16, true},  // U Y V Y
    {VA_FOURCC_422H, VA_RT_FORMAT_YUV422, VkVaArrangement::PlanarUV, 3, 8, 1, 1, 0, 0, 16, true},
    {VA_FOURCC_YV16, VA_RT_FORMAT_YUV422, VkVaArrangement::PlanarVU, 3, 8, 1, 1, 0, 0, 16, true},
    {VA_FOURCC_P208, VA_RT_FORMAT_YUV422, VkVaArrangement::TwoPlane, 2, 8, 1, 1, 0, 0, 16, true},
    {VA_FOURCC_Y210, VA_RT_FORMAT_YUV422_10, VkVaArrangement::Packed, 1, 10, 2, 1, 0, 4, 32, true},  // Y U Y V
    {VA_FOURCC_P210, VA_RT_FORMAT_YUV422_10, VkVaArrangement::TwoPlane, 2, 10, 2, 1, 0, 0, 32, true},
    {VA_FOURCC_Y212, VA_RT_FORMAT_YUV422_12, VkVaArrangement::Packed, 1, 12, 2, 1, 0, 4, 32, true},  // Y U Y V

    {VA_FOURCC_444P, VA_RT_FORMAT_YUV444, VkVaArrangement::PlanarUV, 3, 8, 1, 0, 0, 0, 24, true},
    {VA_FOURCC_XYUV, VA_RT_FORMAT_YUV444, VkVaArrangement::Packed, 1, 8, 1, 0, 0, 4, 32, true},      // V U Y X
    {VA_FOURCC_AYUV, VA_RT_FORMAT_YUV444, VkVaArrangement::Packed, 1, 8, 1, 0, 0, 4, 32, true},      // V U Y A
    {VA_FOURCC_Y410, VA_RT_FORMAT_YUV444_10, VkVaArrangement::Packed, 1, 10, 2, 0, 0, 4, 32, true},  // U:10 Y:10 V:10 A:2
    {VA_FOURCC_Y412, VA_RT_FORMAT_YUV444_12, VkVaArrangement::Packed, 1, 12, 2, 0, 0, 8, 64, true},  // U Y V A

    // The packed RGB surfaces of video processing.
    {VA_FOURCC_RGBA, VA_RT_FORMAT_RGB32, VkVaArrangement::Packed, 1, 8, 1, 0, 0, 4, 32, true},
    {VA_FOURCC_RGBX, VA_RT_FORMAT_RGB32, VkVaArrangement::Packed, 1, 8, 1, 0, 0, 4, 32, true},
    {VA_FOURCC_BGRA, VA_RT_FORMAT_RGB32, VkVaArrangement::Packed, 1, 8, 1, 0, 0, 4, 32, true},
    {VA_FOURCC_BGRX, VA_RT_FORMAT_RGB32, VkVaArrangement::Packed, 1, 8, 1, 0, 0, 4, 32, true},
};

uint32_t AlignUp(uint32_t value, uint32_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

// The bytes of width pixels in a row of a plane. A 4:2:2 packed row holds whole pixel pairs.
size_t RowBytes(const VkVaPixelLayout& layout, uint32_t plane, uint32_t width) {
    const size_t pixels = AlignUp(width, 1u << layout.chromaShiftX);
    switch (layout.arrangement) {
        case VkVaArrangement::Packed:
            return pixels * layout.packedBytes;
        case VkVaArrangement::TwoPlane:
            return (plane == 0) ? pixels * layout.sampleBytes : (pixels >> layout.chromaShiftX) * 2 * layout.sampleBytes;
        default:
            return (plane == 0) ? pixels * layout.sampleBytes : (pixels >> layout.chromaShiftX) * layout.sampleBytes;
    }
}

// The byte of an image where column x of a plane's row y starts.
size_t PixelOffset(const VkVaPixelLayout& layout, const VAImage& image, uint32_t plane, uint32_t x, uint32_t y) {
    const uint32_t row = (plane == 0) ? y : y >> layout.chromaShiftY;
    return image.offsets[plane] + static_cast<size_t>(row) * image.pitches[plane] + RowBytes(layout, plane, x);
}

uint32_t PlaneRows(const VkVaPixelLayout& layout, uint32_t plane, uint32_t height) {
    return (plane == 0) ? height : AlignUp(height, 1u << layout.chromaShiftY) >> layout.chromaShiftY;
}

// One interleaved chroma row from or to the rows of two chroma planes.
void CopyPlanarChroma(uint8_t* u, uint8_t* v, uint8_t* chroma, uint32_t samples, bool intoImage) {
    if (intoImage) {
        for (uint32_t i = 0; i < samples; i++) {
            u[i] = chroma[2 * i];
            v[i] = chroma[2 * i + 1];
        }
    } else {
        for (uint32_t i = 0; i < samples; i++) {
            chroma[2 * i] = u[i];
            chroma[2 * i + 1] = v[i];
        }
    }
}

// A packed 4:2:2 row: pixel pairs of four samples, with the positions of the samples in the pair.
template <typename Sample>
void CopyPacked422(uint8_t* pixelBytes, uint8_t* lumaBytes, uint8_t* chromaBytes, uint32_t width, uint32_t firstLuma,
                   bool intoImage) {
    Sample* pixels = reinterpret_cast<Sample*>(pixelBytes);
    Sample* luma = reinterpret_cast<Sample*>(lumaBytes);
    Sample* chroma = reinterpret_cast<Sample*>(chromaBytes);
    const uint32_t firstChroma = 1 - firstLuma;
    if (intoImage) {
        for (uint32_t i = 0; i < width; i++) {
            pixels[2 * i + firstLuma] = luma[i];
            pixels[2 * i + firstChroma] = chroma[i];
        }
    } else {
        for (uint32_t i = 0; i < width; i++) {
            luma[i] = pixels[2 * i + firstLuma];
            chroma[i] = pixels[2 * i + firstChroma];
        }
    }
}

// A packed 4:4:4 row of four samples per pixel: u, y and v are their positions, the fourth is unused.
template <typename Sample>
void CopyPacked444(uint8_t* pixelBytes, uint8_t* lumaBytes, uint8_t* chromaBytes, uint32_t width, uint32_t u, uint32_t y,
                   uint32_t v, bool intoImage) {
    Sample* pixels = reinterpret_cast<Sample*>(pixelBytes);
    Sample* luma = reinterpret_cast<Sample*>(lumaBytes);
    Sample* chroma = reinterpret_cast<Sample*>(chromaBytes);
    if (intoImage) {
        for (uint32_t i = 0; i < width; i++) {
            pixels[4 * i + u] = chroma[2 * i];
            pixels[4 * i + y] = luma[i];
            pixels[4 * i + v] = chroma[2 * i + 1];
            pixels[4 * i + 3] = static_cast<Sample>(~Sample{0});
        }
    } else {
        for (uint32_t i = 0; i < width; i++) {
            chroma[2 * i] = pixels[4 * i + u];
            luma[i] = pixels[4 * i + y];
            chroma[2 * i + 1] = pixels[4 * i + v];
        }
    }
}

// A Y410 row: 32-bit pixels of U, Y and V in 10 bits each from the lowest, and 2 bits unused.
void CopyY410(uint8_t* pixelBytes, uint8_t* lumaBytes, uint8_t* chromaBytes, uint32_t width, bool intoImage) {
    uint32_t* pixels = reinterpret_cast<uint32_t*>(pixelBytes);
    uint16_t* luma = reinterpret_cast<uint16_t*>(lumaBytes);
    uint16_t* chroma = reinterpret_cast<uint16_t*>(chromaBytes);
    if (intoImage) {
        for (uint32_t i = 0; i < width; i++) {
            pixels[i] = (static_cast<uint32_t>(chroma[2 * i]) >> 6) | ((static_cast<uint32_t>(luma[i]) >> 6) << 10) |
                        ((static_cast<uint32_t>(chroma[2 * i + 1]) >> 6) << 20) | (3u << 30);
        }
    } else {
        for (uint32_t i = 0; i < width; i++) {
            chroma[2 * i] = static_cast<uint16_t>((pixels[i] & 0x3ff) << 6);
            luma[i] = static_cast<uint16_t>(((pixels[i] >> 10) & 0x3ff) << 6);
            chroma[2 * i + 1] = static_cast<uint16_t>(((pixels[i] >> 20) & 0x3ff) << 6);
        }
    }
}

void CopyPackedRow(uint32_t fourcc, uint8_t* pixels, uint8_t* luma, uint8_t* chroma, uint32_t width, bool intoImage) {
    switch (fourcc) {
        case VA_FOURCC_YUY2:
            CopyPacked422<uint8_t>(pixels, luma, chroma, width, 0, intoImage);
            break;
        case VA_FOURCC_UYVY:
            CopyPacked422<uint8_t>(pixels, luma, chroma, width, 1, intoImage);
            break;
        case VA_FOURCC_Y210:
        case VA_FOURCC_Y212:
            CopyPacked422<uint16_t>(pixels, luma, chroma, width, 0, intoImage);
            break;
        case VA_FOURCC_XYUV:
        case VA_FOURCC_AYUV:
            CopyPacked444<uint8_t>(pixels, luma, chroma, width, 1, 2, 0, intoImage);
            break;
        case VA_FOURCC_Y410:
            CopyY410(pixels, luma, chroma, width, intoImage);
            break;
        case VA_FOURCC_Y412:
            CopyPacked444<uint16_t>(pixels, luma, chroma, width, 0, 1, 2, intoImage);
            break;
        default:
            break;
    }
}

}  // namespace

const VkVaPixelLayout* VkVaFindPixelLayout(uint32_t fourcc) {
    for (const VkVaPixelLayout& layout : kLayouts) {
        if (layout.fourcc == fourcc) {
            return &layout;
        }
    }
    return nullptr;
}

std::vector<uint32_t> VkVaSurfaceFourccs(uint32_t rtFormat) {
    std::vector<uint32_t> fourccs;
    for (const VkVaPixelLayout& layout : kLayouts) {
        if ((layout.rtFormat == rtFormat) && layout.surface) {
            fourccs.push_back(layout.fourcc);
        }
    }
    return fourccs;
}

std::vector<VAImageFormat> VkVaImageFormats(uint32_t rtFormat) {
    std::vector<VAImageFormat> formats;
    for (const VkVaPixelLayout& layout : kLayouts) {
        if (layout.rtFormat == rtFormat) {
            VAImageFormat format = {};
            format.fourcc = layout.fourcc;
            format.byte_order = VA_LSB_FIRST;
            format.bits_per_pixel = layout.bitsPerPixel;
            formats.push_back(format);
        }
    }
    return formats;
}

void VkVaLayoutImage(const VkVaPixelLayout& layout, uint32_t width, uint32_t height, VAImage* image) {
    image->width = static_cast<uint16_t>(width);
    image->height = static_cast<uint16_t>(height);
    image->num_planes = layout.planes;
    uint32_t offset = 0;
    for (uint32_t plane = 0; plane < 3; plane++) {
        const bool used = plane < layout.planes;
        image->pitches[plane] = used ? AlignUp(static_cast<uint32_t>(RowBytes(layout, plane, width)), 64) : 0;
        image->offsets[plane] = used ? offset : 0;
        offset += image->pitches[plane] * (used ? PlaneRows(layout, plane, height) : 0);
    }
    image->data_size = offset;
}

VkVaPackedPlanes VkVaPackPlanes(const VkVaPixelLayout& layout, uint32_t width, uint32_t height) {
    VkVaPackedPlanes planes;
    planes.pitches[0] = static_cast<size_t>(width) * layout.sampleBytes;
    planes.pitches[1] = static_cast<size_t>(width >> layout.chromaShiftX) * 2 * layout.sampleBytes;
    planes.offsets[1] = (planes.pitches[0] * height + 3) & ~size_t{3};
    planes.size = planes.offsets[1] + planes.pitches[1] * (height >> layout.chromaShiftY);
    return planes;
}

bool VkVaImageHolds(const VkVaPixelLayout& layout, const VAImage& image, size_t dataSize, const VkVaRect& rect) {
    if ((rect.width == 0) || (rect.height == 0) ||
        (static_cast<uint64_t>(rect.x) + rect.width > AlignUp(image.width, 1u << layout.chromaShiftX)) ||
        (static_cast<uint64_t>(rect.y) + rect.height > AlignUp(image.height, 1u << layout.chromaShiftY))) {
        return false;
    }
    for (uint32_t plane = 0; plane < layout.planes; plane++) {
        // The start of the rectangle's last row of the plane, and that row's bytes.
        const size_t last = PixelOffset(layout, image, plane, rect.x, rect.y) +
                            static_cast<size_t>(PlaneRows(layout, plane, rect.height) - 1) * image.pitches[plane];
        if (last + RowBytes(layout, plane, rect.width) > dataSize) {
            return false;
        }
    }
    return true;
}

void VkVaCopyImageRows(const VkVaPixelLayout& layout, const VAImage& image, uint8_t* data, const VkVaRect& rect,
                       const VkVaTwoPlaneRows& rows, bool intoImage) {
    const auto copy = [intoImage](uint8_t* pixels, uint8_t* staged, size_t bytes) {
        memcpy(intoImage ? pixels : staged, intoImage ? staged : pixels, bytes);
    };
    const auto imageRow = [&](uint32_t plane, uint32_t row) {
        return data + PixelOffset(layout, image, plane, rect.x, rect.y) + static_cast<size_t>(row) * image.pitches[plane];
    };
    // The luma samples the image has. The bytes below the last luma row of a 4:2:0 image are its first chroma row.
    const uint32_t lumaWidth = std::min(rect.width, image.width - rect.x);
    const uint32_t lumaRows = std::min(rect.height, image.height - rect.y);
    if (layout.arrangement == VkVaArrangement::Packed) {
        // Packed layouts are 4:2:2 and 4:4:4: each row of pixels has its own chroma row.
        for (uint32_t row = 0; row < lumaRows; row++) {
            CopyPackedRow(layout.fourcc, imageRow(0, row), rows.luma + row * rows.lumaPitch, rows.chroma + row * rows.chromaPitch,
                          rect.width, intoImage);
        }
    } else {
        for (uint32_t row = 0; row < lumaRows; row++) {
            copy(imageRow(0, row), rows.luma + row * rows.lumaPitch, static_cast<size_t>(lumaWidth) * layout.sampleBytes);
        }
    }
    if (!intoImage) {
        for (uint32_t row = 0; (lumaWidth < rect.width) && (row < lumaRows); row++) {
            uint8_t* end = rows.luma + row * rows.lumaPitch + static_cast<size_t>(lumaWidth) * layout.sampleBytes;
            memcpy(end, end - layout.sampleBytes, layout.sampleBytes);
        }
        for (uint32_t row = lumaRows; row < rect.height; row++) {
            uint8_t* line = rows.luma + row * rows.lumaPitch;
            memcpy(line, line - rows.lumaPitch, static_cast<size_t>(rect.width) * layout.sampleBytes);
        }
    }
    if (layout.arrangement == VkVaArrangement::Packed) {
        return;
    }
    const uint32_t chromaRows = PlaneRows(layout, 1, rect.height);
    if (layout.arrangement == VkVaArrangement::TwoPlane) {
        const size_t chromaBytes = RowBytes(layout, 1, rect.width);
        for (uint32_t row = 0; row < chromaRows; row++) {
            copy(imageRow(1, row), rows.chroma + row * rows.chromaPitch, chromaBytes);
        }
        return;
    }
    // Three planes are 8-bit layouts.
    const uint32_t u = (layout.arrangement == VkVaArrangement::PlanarUV) ? 1 : 2;
    const uint32_t v = 3 - u;
    for (uint32_t row = 0; row < chromaRows; row++) {
        CopyPlanarChroma(imageRow(u, row), imageRow(v, row), rows.chroma + row * rows.chromaPitch,
                         rect.width >> layout.chromaShiftX, intoImage);
    }
}

bool VkVaIsBgr(uint32_t fourcc) { return (fourcc == VA_FOURCC_BGRA) || (fourcc == VA_FOURCC_BGRX); }

void VkVaCopyRgbRows(const VkVaPixelLayout& layout, const VAImage& image, uint8_t* data, const VkVaRect& rect, uint32_t rowsFourcc,
                     uint8_t* rows, size_t pitch, bool intoImage) {
    const auto hasAlpha = [](uint32_t fourcc) { return (fourcc == VA_FOURCC_RGBA) || (fourcc == VA_FOURCC_BGRA); };
    const uint32_t source = intoImage ? rowsFourcc : layout.fourcc;
    const uint32_t target = intoImage ? layout.fourcc : rowsFourcc;
    const uint32_t red = (VkVaIsBgr(source) != VkVaIsBgr(target)) ? 2 : 0;
    const uint8_t opaque = (hasAlpha(target) && !hasAlpha(source)) ? 0xff : 0;
    for (uint32_t row = 0; row < rect.height; row++) {
        uint8_t* pixels = data + PixelOffset(layout, image, 0, rect.x, rect.y + row);
        uint8_t* staged = rows + row * pitch;
        const uint8_t* from = intoImage ? staged : pixels;
        uint8_t* to = intoImage ? pixels : staged;
        if ((red == 0) && (opaque == 0)) {
            memcpy(to, from, RowBytes(layout, 0, rect.width));
            continue;
        }
        for (uint32_t i = 0; i < rect.width; i++) {
            to[4 * i] = from[4 * i + red];
            to[4 * i + 1] = from[4 * i + 1];
            to[4 * i + 2] = from[4 * i + 2 - red];
            to[4 * i + 3] = from[4 * i + 3] | opaque;
        }
    }
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
