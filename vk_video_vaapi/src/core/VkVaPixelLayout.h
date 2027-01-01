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
 * VkVaPixelLayout.h: the pixel layouts of VA surfaces and images, one entry per fourcc, and the copies
 * between them.
 *
 * Vulkan Video decodes into and encodes from two-plane images: a luma plane and a plane of interleaved
 * chroma, in 4:2:0, 4:2:2 and 4:4:4. libva has two-plane fourccs for 4:2:0 and 4:2:2, and none for 4:4:4,
 * and its clients exchange 4:2:2 and 4:4:4 pictures as packed pixels or as three planes. A surface of such
 * a fourcc holds the two-plane image of its chroma subsampling and bit depth, and the copies of
 * vaGetImage and vaPutImage convert the rows on the host. An image with another subsampling or bit depth
 * than the surface's goes through the video processing filter (VkVaVulkanBackend.cpp).
 */

#ifndef VK_VA_PIXEL_LAYOUT_H_
#define VK_VA_PIXEL_LAYOUT_H_

#if VA_API_SUPPORT

#include <va/va.h>

#include <cstddef>
#include <cstdint>
#include <vector>

// Two-plane 10-bit 4:2:2, which libva names after version 2.20.
#ifndef VA_FOURCC_P210
#define VA_FOURCC_P210 0x30313250
#endif

namespace vk {
namespace video {
namespace vaapi {

enum class VkVaArrangement : uint8_t {
    TwoPlane,  // luma, interleaved chroma: the layout of the surface's image
    PlanarUV,  // luma, U, V
    PlanarVU,  // luma, V, U
    Packed,    // one plane of whole pixels, or of pixel pairs for 4:2:2
};

struct VkVaPixelLayout {
    uint32_t fourcc;
    // The VA_RT_FORMAT_* bit of its chroma subsampling and bit depth. Layouts of one RT format hold the same
    // samples, so an image of one copies to and from a surface of another.
    uint32_t rtFormat;
    VkVaArrangement arrangement;
    uint8_t planes;
    uint8_t bitDepth;
    uint8_t sampleBytes;   // one sample of a plane: samples of more than 8 bits are 16-bit, the value in the top bits
    uint8_t chromaShiftX;  // a chroma plane is width >> chromaShiftX by height >> chromaShiftY samples
    uint8_t chromaShiftY;
    uint8_t packedBytes;   // one pixel of a packed layout, else 0
    uint8_t bitsPerPixel;  // VAImageFormat::bits_per_pixel
    bool surface;          // a surface can have it; the others are layouts of images only

    // The two planes of a 4:2:0 image, which copy to and from it as they are.
    bool TwoPlane420() const { return (arrangement == VkVaArrangement::TwoPlane) && (chromaShiftY == 1); }
};

const VkVaPixelLayout* VkVaFindPixelLayout(uint32_t fourcc);

// The fourccs a surface of an RT format can have, its default one first.
std::vector<uint32_t> VkVaSurfaceFourccs(uint32_t rtFormat);

// The image formats that hold the pixels of an RT format's surfaces.
std::vector<VAImageFormat> VkVaImageFormats(uint32_t rtFormat);

// The layout of a width x height image: its size, plane count, pitches, offsets and bytes. Each row is 64-byte aligned.
void VkVaLayoutImage(const VkVaPixelLayout& layout, uint32_t width, uint32_t height, VAImage* image);

// A rectangle in whole chroma samples: the offsets a multiple of the subsampling, the size rounded up to one.
struct VkVaRect {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

// Whether the rectangle lies in the image, and its rows inside the image's dataSize bytes.
bool VkVaImageHolds(const VkVaPixelLayout& layout, const VAImage& image, size_t dataSize, const VkVaRect& rect);

// The two planes of a picture in one buffer, rows packed, for a copy between the buffer and the picture's image.
struct VkVaPackedPlanes {
    size_t offsets[2] = {};
    size_t pitches[2] = {};
    size_t size = 0;
};

// The planes of a picture of the layout's RT format, width x height in whole chroma samples. Each starts at a
// multiple of 4 bytes, which Vulkan asks of a copy on a transfer queue. The luma rows of an odd 4:2:2 or 4:4:4 size
// end elsewhere.
VkVaPackedPlanes VkVaPackPlanes(const VkVaPixelLayout& layout, uint32_t width, uint32_t height);

// Rows of two-plane pixels in host memory.
struct VkVaTwoPlaneRows {
    uint8_t* luma = nullptr;
    size_t lumaPitch = 0;
    uint8_t* chroma = nullptr;
    size_t chromaPitch = 0;
};

// Copies a rectangle the image holds between the image (its bytes at data) and two-plane rows of the same RT format,
// whose first row and column are the rectangle's. intoImage writes the image. The unused component of a packed pixel
// is written with all bits set, and ignored when read.
// The rectangle can reach one luma column or row past an image of odd size. A copy into the image leaves that column
// or row out, and a copy from it repeats the image's last one.
void VkVaCopyImageRows(const VkVaPixelLayout& layout, const VAImage& image, uint8_t* data, const VkVaRect& rect,
                       const VkVaTwoPlaneRows& rows, bool intoImage);

// An RGB fourcc whose pixels start with blue.
bool VkVaIsBgr(uint32_t fourcc);

// Copies a rectangle an RGB image holds between the image (its bytes at data) and rows of 32-bit pixels of rowsFourcc.
// Red and blue change places when only one of the two starts with blue. A pixel read from a side without alpha is
// written as an opaque one to a side with alpha; else its fourth byte is copied.
void VkVaCopyRgbRows(const VkVaPixelLayout& layout, const VAImage& image, uint8_t* data, const VkVaRect& rect, uint32_t rowsFourcc,
                     uint8_t* rows, size_t pitch, bool intoImage);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_PIXEL_LAYOUT_H_
