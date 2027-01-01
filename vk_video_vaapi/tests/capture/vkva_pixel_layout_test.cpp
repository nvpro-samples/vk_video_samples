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
 * vkva_pixel_layout_test.cpp: the pixel layouts of surfaces and images (VkVaPixelLayout.h).
 *
 * Every layout's samples are placed where va.h says, rows of every layout survive a copy into an image and back,
 * copies stay inside the image and, at the edges of one of odd size, off its other planes, and a rectangle outside it
 * is refused. RGB rows keep their colors in every order of red and blue, and become opaque where only the side written has
 * alpha.
 */

#if VA_API_SUPPORT

#include <va/va.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "VkVaPixelLayout.h"

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

std::string Name(uint32_t fourcc) {
    std::string name(4, ' ');
    for (int i = 0; i < 4; i++) {
        name[static_cast<size_t>(i)] = static_cast<char>((fourcc >> (8 * i)) & 0xff);
    }
    return name;
}

const uint32_t kRtFormats[] = {
    VA_RT_FORMAT_YUV420,    VA_RT_FORMAT_YUV420_10, VA_RT_FORMAT_YUV420_12, VA_RT_FORMAT_YUV422,    VA_RT_FORMAT_YUV422_10,
    VA_RT_FORMAT_YUV422_12, VA_RT_FORMAT_YUV444,    VA_RT_FORMAT_YUV444_10, VA_RT_FORMAT_YUV444_12,
};

// Two-plane rows of a picture, each plane's rows packed.
struct Picture {
    std::vector<uint8_t> luma;
    std::vector<uint8_t> chroma;
    VkVaTwoPlaneRows rows;

    Picture(const VkVaPixelLayout& layout, uint32_t width, uint32_t height) {
        rows.lumaPitch = static_cast<size_t>(width) * layout.sampleBytes;
        rows.chromaPitch = static_cast<size_t>(width >> layout.chromaShiftX) * 2 * layout.sampleBytes;
        luma.resize(rows.lumaPitch * height);
        chroma.resize(rows.chromaPitch * (height >> layout.chromaShiftY));
        rows.luma = luma.data();
        rows.chroma = chroma.data();
    }
    // Sample values that differ everywhere, with the value in the top bits of a 16-bit sample.
    void Fill(const VkVaPixelLayout& layout, uint32_t seed) {
        for (std::vector<uint8_t>* plane : {&luma, &chroma}) {
            if (layout.sampleBytes == 1) {
                for (uint8_t& sample : *plane) {
                    seed = seed * 1103515245u + 12345u;
                    sample = static_cast<uint8_t>(seed >> 16);
                }
            } else {
                uint16_t* samples = reinterpret_cast<uint16_t*>(plane->data());
                for (size_t i = 0; i < plane->size() / 2; i++) {
                    seed = seed * 1103515245u + 12345u;
                    samples[i] = static_cast<uint16_t>((seed >> 16) << (16 - layout.bitDepth));
                }
            }
        }
    }
};

// Each layout with a picture of its RT format: into a larger image at an offset, and back.
void RoundTrips() {
    const uint32_t width = 38;
    const uint32_t height = 22;
    for (const uint32_t rtFormat : kRtFormats) {
        const std::vector<uint32_t> surfaces = VkVaSurfaceFourccs(rtFormat);
        const std::vector<VAImageFormat> images = VkVaImageFormats(rtFormat);
        Check(!surfaces.empty() && (surfaces.size() <= images.size()), "an RT format has surface and image layouts");
        for (const VAImageFormat& format : images) {
            const VkVaPixelLayout& layout = *VkVaFindPixelLayout(format.fourcc);
            const std::string name = Name(format.fourcc);
            VAImage image = {};
            image.format = format;
            VkVaLayoutImage(layout, width + 10, height + 6, &image);
            Check((image.num_planes == layout.planes) && ((image.pitches[0] % 64) == 0) && (image.offsets[0] == 0),
                  name + ": planes and pitch");
            Check(image.data_size >= static_cast<size_t>(width + 10) * (height + 6) * format.bits_per_pixel / 8,
                  name + ": the image holds its pixels");

            std::vector<uint8_t> data(image.data_size + 64, 0xcd);
            Picture in(layout, width, height);
            in.Fill(layout, format.fourcc);
            const VkVaRect rect = {6, 4, width, height};
            Check(VkVaImageHolds(layout, image, image.data_size, rect), name + ": the rectangle lies inside");
            VkVaCopyImageRows(layout, image, data.data(), rect, in.rows, true);
            Picture out(layout, width, height);
            VkVaCopyImageRows(layout, image, data.data(), rect, out.rows, false);
            Check((in.luma == out.luma) && (in.chroma == out.chroma), name + ": rows into an image and back");

            // The bytes a copy writes are the ones two images of different backgrounds then share.
            std::vector<uint8_t> other(data.size(), 0x32);
            VkVaCopyImageRows(layout, image, other.data(), rect, in.rows, true);
            size_t written = 0;
            size_t end = 0;
            for (size_t i = 0; i < data.size(); i++) {
                if (data[i] == other[i]) {
                    written++;
                    end = i + 1;
                }
            }
            Check(written == static_cast<size_t>(width) * height * format.bits_per_pixel / 8,
                  name + ": a copy writes its rectangle and nothing else");
            Check(VkVaImageHolds(layout, image, end, rect) && !VkVaImageHolds(layout, image, end - 1, rect),
                  name + ": an image holds the rectangle when it has its last byte");

            Check(!VkVaImageHolds(layout, image, image.data_size, {rect.x, rect.y, width, height + 4}),
                  name + ": a rectangle below the image is refused");
            Check(!VkVaImageHolds(layout, image, 0, rect) && !VkVaImageHolds(layout, image, image.data_size, {0, 0, 0, 2}),
                  name + ": an empty image and an empty rectangle are refused");
        }
    }
}

// The bottom right corner of an image of odd size, in whole chroma samples: into the image, only bytes of the image's
// own rows and pixel pairs change; out of it, its last column and row fill the rest.
void OddSizes() {
    const uint32_t width = 31;
    const uint32_t height = 15;
    for (const uint32_t rtFormat : kRtFormats) {
        for (const VAImageFormat& format : VkVaImageFormats(rtFormat)) {
            const VkVaPixelLayout& layout = *VkVaFindPixelLayout(format.fourcc);
            const std::string name = Name(format.fourcc) + " of odd size";
            VAImage image = {};
            VkVaLayoutImage(layout, width, height, &image);
            // Five columns and three rows of the image: with subsampling, six and four of the rectangle.
            const uint32_t stepX = 1u << layout.chromaShiftX;
            const uint32_t stepY = 1u << layout.chromaShiftY;
            const VkVaRect rect = {26, 12, (5 + stepX - 1) & ~(stepX - 1), (3 + stepY - 1) & ~(stepY - 1)};
            Check(VkVaImageHolds(layout, image, image.data_size, rect), name + ": its corner lies inside");
            Check(!VkVaImageHolds(layout, image, image.data_size, {rect.x + stepX, rect.y, rect.width, rect.height}) &&
                      !VkVaImageHolds(layout, image, image.data_size, {rect.x, rect.y + stepY, rect.width, rect.height}),
                  name + ": a rectangle past its right or bottom edge is refused");

            Picture in(layout, rect.width, rect.height);
            in.Fill(layout, format.fourcc);
            std::vector<uint8_t> data(image.data_size, 0xcd);
            std::vector<uint8_t> other(image.data_size, 0x32);
            VkVaCopyImageRows(layout, image, data.data(), rect, in.rows, true);
            VkVaCopyImageRows(layout, image, other.data(), rect, in.rows, true);
            size_t written = 0;
            for (size_t i = 0; i < data.size(); i++) {
                if (data[i] == other[i]) {
                    written++;
                }
            }
            const size_t chroma = 2 * (rect.width >> layout.chromaShiftX) * (rect.height >> layout.chromaShiftY);
            const size_t expected = (layout.arrangement == VkVaArrangement::Packed)
                                        ? static_cast<size_t>(rect.width) * 3 * layout.packedBytes
                                        : (5 * 3 + chroma) * layout.sampleBytes;
            Check(written == expected, name + ": a copy into its corner writes the corner's samples and no others");

            // The picture as the image holds it: the samples outside the image are its last column and row.
            const size_t sample = layout.sampleBytes;
            for (uint32_t row = 0; (row < 3) && (rect.width > 5); row++) {
                uint8_t* line = in.rows.luma + row * in.rows.lumaPitch;
                memcpy(line + 5 * sample, line + 4 * sample, sample);
            }
            if (rect.height > 3) {
                memcpy(in.rows.luma + 3 * in.rows.lumaPitch, in.rows.luma + 2 * in.rows.lumaPitch, in.rows.lumaPitch);
            }
            Picture out(layout, rect.width, rect.height);
            VkVaCopyImageRows(layout, image, data.data(), rect, out.rows, false);
            Check((in.luma == out.luma) && (in.chroma == out.chroma),
                  name + ": a copy from its corner repeats the last column and row");
        }
    }
}

// The bytes of two pixels, from the samples Y0 Y1 and the pairs U V as va.h orders them.
void KnownBytes() {
    struct Case {
        uint32_t fourcc;
        std::vector<uint16_t> luma;
        std::vector<uint16_t> chroma;
        std::vector<uint8_t> bytes;
    };
    const Case cases[] = {
        {VA_FOURCC_YUY2, {0x10, 0x11}, {0x80, 0x90}, {0x10, 0x80, 0x11, 0x90}},
        {VA_FOURCC_UYVY, {0x10, 0x11}, {0x80, 0x90}, {0x80, 0x10, 0x90, 0x11}},
        {VA_FOURCC_Y210, {0x1040, 0x1180}, {0x8040, 0x90c0}, {0x40, 0x10, 0x40, 0x80, 0x80, 0x11, 0xc0, 0x90}},
        {VA_FOURCC_Y212, {0x1010, 0x1120}, {0x8030, 0x9040}, {0x10, 0x10, 0x30, 0x80, 0x20, 0x11, 0x40, 0x90}},
        {VA_FOURCC_XYUV, {0x10, 0x11}, {0x80, 0x90, 0x81, 0x91}, {0x90, 0x80, 0x10, 0xff, 0x91, 0x81, 0x11, 0xff}},
        {VA_FOURCC_AYUV, {0x10, 0x11}, {0x80, 0x90, 0x81, 0x91}, {0x90, 0x80, 0x10, 0xff, 0x91, 0x81, 0x11, 0xff}},
        // U 0x201, Y 0x042 and V 0x301 in bits 0, 10 and 20, and the two unused bits set.
        {VA_FOURCC_Y410,
         {0x042 << 6, 0x3ff << 6},
         {0x201 << 6, 0x301 << 6, 0, 0},
         {0x01, 0x0a, 0x11, 0xf0, 0x00, 0xfc, 0x0f, 0xc0}},
        {VA_FOURCC_Y412,
         {0x1010, 0x1120},
         {0x8030, 0x9040, 0x8050, 0x9060},
         {0x30, 0x80, 0x10, 0x10, 0x40, 0x90, 0xff, 0xff, 0x50, 0x80, 0x20, 0x11, 0x60, 0x90, 0xff, 0xff}},
    };
    for (const Case& c : cases) {
        const VkVaPixelLayout& layout = *VkVaFindPixelLayout(c.fourcc);
        Picture picture(layout, 2, 1);
        const auto store = [&](std::vector<uint8_t>& plane, const std::vector<uint16_t>& samples) {
            for (size_t i = 0; i < samples.size(); i++) {
                if (layout.sampleBytes == 1) {
                    plane[i] = static_cast<uint8_t>(samples[i]);
                } else {
                    memcpy(&plane[2 * i], &samples[i], 2);
                }
            }
        };
        store(picture.luma, c.luma);
        store(picture.chroma, c.chroma);
        VAImage image = {};
        VkVaLayoutImage(layout, 2, 1, &image);
        std::vector<uint8_t> data(image.data_size);
        VkVaCopyImageRows(layout, image, data.data(), {0, 0, 2, 1}, picture.rows, true);
        data.resize(c.bytes.size());
        Check(data == c.bytes, Name(c.fourcc) + ": the bytes of two pixels");
    }
}

// The chroma planes of a three-plane image in memory order.
void PlaneOrder() {
    const struct {
        uint32_t fourcc;
        const char* planes;
    } orders[] = {
        {VA_FOURCC_I420, "YUV"}, {VA_FOURCC_YV12, "YVU"}, {VA_FOURCC_422H, "YUV"}, {VA_FOURCC_YV16, "YVU"}, {VA_FOURCC_444P, "YUV"},
    };
    for (const auto& order : orders) {
        const VkVaPixelLayout& layout = *VkVaFindPixelLayout(order.fourcc);
        Picture picture(layout, 4, 2);
        for (uint8_t& sample : picture.luma) {
            sample = 'Y';
        }
        for (size_t i = 0; i < picture.chroma.size(); i++) {
            picture.chroma[i] = (i % 2 == 0) ? 'U' : 'V';
        }
        VAImage image = {};
        VkVaLayoutImage(layout, 4, 2, &image);
        std::vector<uint8_t> data(image.data_size);
        VkVaCopyImageRows(layout, image, data.data(), {0, 0, 4, 2}, picture.rows, true);
        std::string planes;
        for (const uint32_t offset : image.offsets) {
            planes += static_cast<char>(data[offset]);
        }
        Check(planes == order.planes, Name(order.fourcc) + ": its planes are " + planes);
    }
}

// The defaults vaCreateSurfaces gives, and the sizes of odd-sized images.
void Defaults() {
    const struct {
        uint32_t rtFormat;
        uint32_t fourcc;
    } defaults[] = {
        {VA_RT_FORMAT_YUV420, VA_FOURCC_NV12}, {VA_RT_FORMAT_YUV420_10, VA_FOURCC_P010}, {VA_RT_FORMAT_YUV420_12, VA_FOURCC_P012},
        {VA_RT_FORMAT_YUV422, VA_FOURCC_YUY2}, {VA_RT_FORMAT_YUV422_10, VA_FOURCC_Y210}, {VA_RT_FORMAT_YUV422_12, VA_FOURCC_Y212},
        {VA_RT_FORMAT_YUV444, VA_FOURCC_444P}, {VA_RT_FORMAT_YUV444_10, VA_FOURCC_Y410}, {VA_RT_FORMAT_YUV444_12, VA_FOURCC_Y412},
    };
    for (const auto& entry : defaults) {
        const std::vector<uint32_t> fourccs = VkVaSurfaceFourccs(entry.rtFormat);
        Check(!fourccs.empty() && (fourccs.front() == entry.fourcc), Name(entry.fourcc) + " is its RT format's default");
    }
    Check(VkVaFindPixelLayout(VA_FOURCC_411P) == nullptr, "a layout the driver does not have");
    VAImage image = {};
    VkVaLayoutImage(*VkVaFindPixelLayout(VA_FOURCC_NV12), 355, 289, &image);
    Check((image.pitches[0] == 384) && (image.pitches[1] == 384) && (image.offsets[1] == 384 * 289) &&
              (image.data_size == 384 * (289 + 145)),
          "an odd-sized NV12 image");
    VkVaLayoutImage(*VkVaFindPixelLayout(VA_FOURCC_I420), 355, 289, &image);
    Check((image.pitches[1] == 192) && (image.pitches[2] == 192) && (image.offsets[2] == 384 * 289 + 192 * 145) &&
              (image.data_size == 384 * 289 + 2 * 192 * 145),
          "an odd-sized I420 image");
    VkVaLayoutImage(*VkVaFindPixelLayout(VA_FOURCC_YUY2), 31, 3, &image);
    Check((image.pitches[0] == 64) && (image.data_size == 64 * 3), "an odd-width YUY2 image holds whole pixel pairs");
}

// The planes of a staging buffer: none overlaps the other, and each starts at a multiple of 4, at every size.
void PackedPlanes() {
    for (const uint32_t rtFormat : kRtFormats) {
        const VkVaPixelLayout& layout = *VkVaFindPixelLayout(VkVaSurfaceFourccs(rtFormat).front());
        for (uint32_t height = 1u << layout.chromaShiftY; height <= 10; height += 1u << layout.chromaShiftY) {
            for (uint32_t width = 1u << layout.chromaShiftX; width <= 10; width += 1u << layout.chromaShiftX) {
                const VkVaPackedPlanes planes = VkVaPackPlanes(layout, width, height);
                const Picture picture(layout, width, height);
                const std::string what = Name(layout.fourcc) + " " + std::to_string(width) + "x" + std::to_string(height);
                Check((planes.pitches[0] == picture.rows.lumaPitch) && (planes.pitches[1] == picture.rows.chromaPitch),
                      what + ": packed rows");
                Check((planes.offsets[0] == 0) && (planes.offsets[1] >= picture.luma.size()) &&
                          (planes.offsets[1] < picture.luma.size() + 4) && ((planes.offsets[1] % 4) == 0),
                      what + ": the chroma plane starts at the next multiple of 4");
                Check(planes.size == planes.offsets[1] + picture.chroma.size(), what + ": the buffer's size");
            }
        }
    }
}

// Rows of every RGB fourcc into a rectangle of an image of every one, and out of it.
void RgbRows() {
    const uint32_t width = 7;
    const uint32_t height = 3;
    const VkVaRect rect = {2, 1, width, height};
    const size_t pitch = 4 * width + 12;
    std::vector<uint8_t> rows(pitch * height);
    for (size_t i = 0; i < rows.size(); i++) {
        rows[i] = static_cast<uint8_t>(i + 1);
    }
    // The byte c of a pixel of the fourcc to, whose bytes as a pixel of the fourcc from are pixel.
    const auto byteOf = [](const uint8_t* pixel, uint32_t from, uint32_t to, uint32_t c) {
        const std::string source = Name(from);
        const char component = Name(to)[c];
        const size_t at = (c == 3) ? 3 : source.find(component);
        return ((component == 'A') && (source[3] == 'X')) ? uint8_t{0xff} : pixel[at];
    };
    for (const VAImageFormat& format : VkVaImageFormats(VA_RT_FORMAT_RGB32)) {
        const VkVaPixelLayout& layout = *VkVaFindPixelLayout(format.fourcc);
        VAImage image = {};
        image.format = format;
        VkVaLayoutImage(layout, width + 5, height + 2, &image);
        for (const VAImageFormat& other : VkVaImageFormats(VA_RT_FORMAT_RGB32)) {
            const std::string names = Name(other.fourcc) + " rows and " + Name(format.fourcc) + " image";
            std::vector<uint8_t> data(image.data_size, 0xcd);
            VkVaCopyRgbRows(layout, image, data.data(), rect, other.fourcc, rows.data(), pitch, true);
            uint32_t wrong = 0;
            for (uint32_t y = 0; y < image.height; y++) {
                for (uint32_t x = 0; x < image.width; x++) {
                    const bool inside = (x >= rect.x) && (x < rect.x + rect.width) && (y >= rect.y) && (y < rect.y + rect.height);
                    for (uint32_t c = 0; c < 4; c++) {
                        const uint8_t expected =
                            inside ? byteOf(&rows[(y - rect.y) * pitch + 4 * (x - rect.x)], other.fourcc, format.fourcc, c)
                                   : uint8_t{0xcd};
                        wrong += (data[image.offsets[0] + y * image.pitches[0] + 4 * x + c] != expected) ? 1u : 0u;
                    }
                }
            }
            Check(wrong == 0, names + ": into the image, " + std::to_string(wrong) + " wrong bytes");

            // The image's pixels: the rectangle's again, out of it.
            for (uint32_t y = 0; y < height; y++) {
                memcpy(&data[image.offsets[0] + (rect.y + y) * image.pitches[0] + 4 * rect.x], &rows[y * pitch], 4 * width);
            }
            std::vector<uint8_t> out(rows.size(), 0x32);
            VkVaCopyRgbRows(layout, image, data.data(), rect, other.fourcc, out.data(), pitch, false);
            wrong = 0;
            for (size_t i = 0; i < out.size(); i++) {
                const size_t column = i % pitch;
                const uint8_t expected =
                    (column < 4 * width) ? byteOf(&rows[i - (column % 4)], format.fourcc, other.fourcc, column % 4) : uint8_t{0x32};
                wrong += (out[i] != expected) ? 1u : 0u;
            }
            Check(wrong == 0, names + ": out of the image, " + std::to_string(wrong) + " wrong bytes");
        }
    }
}

}  // namespace

int main() {
    Defaults();
    KnownBytes();
    PlaneOrder();
    RoundTrips();
    OddSizes();
    PackedPlanes();
    RgbRows();
    if (g_failures == 0) {
        printf("PASS\n");
    }
    return (g_failures == 0) ? 0 : 1;
}

#else

int main() { return 0; }

#endif  // VA_API_SUPPORT
