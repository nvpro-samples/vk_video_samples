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
 * vkva-proc-regions <render node | auto>: the rectangles of video processing (VAEntrypointVideoProc), and of the image
 * copies that run it, with a surface of each RT format the processing configuration lists, checked sample by sample.
 *
 *   Output: a picture of one color fills the top left rectangle of a surface of another color. The rectangle's chroma
 *   samples, with every luma sample they cover, take the picture's color, and the surface keeps its own beyond them. With
 *   an odd width and height, a 4:2:0 rectangle reaches one column and one row further, a 4:2:2 one one column, and a
 *   4:4:4 or RGB one ends where it says.
 *   Input: a surface has one color from some point on to the right and down, and another around it. The rectangle that
 *   starts at the point gives a picture of the one color. Where the layout has chroma samples in odd columns or rows, the
 *   point is in one; a rectangle that starts between chroma samples is refused.
 *   Images: vaPutImage and vaGetImage between each surface and an image of every other format, whatever its subsampling,
 *   bit depth and color model. A rectangle of one color arrives at its place and changes nothing around it. A gradient
 *   keeps its values at the positions of the new chroma samples.
 *   Odd sizes: the same from and to surfaces and images of an odd width and height, up to the last column and row.
 *   Padding: the columns and rows of a 4:2:0 surface between its size and the end of its last macroblock, which an encoder
 *   reads too, repeat the last column and row of the picture, whether an image call or video processing wrote it.
 *
 * The colors have fractions of an 8-bit code, which a 10- or 12-bit format holds in its lower bits. Every converted sample
 * must be the code nearest to the exact conversion of the codes that were stored.
 *
 * Run with LIBVA_DRIVER_NAME=vulkan and LIBVA_DRIVERS_PATH set; "auto" takes the first render node where
 * vulkan_drv_video.so initializes, and VULKAN_VA_DEVICE_UUID names the GPU. Exit status: 0 when every rectangle is
 * right, 1 when one is not, 77 (skipped) without such a node or without video processing.
 */

#if VA_API_SUPPORT

#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_vpp.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kWidth = 96;
constexpr uint32_t kHeight = 80;

// A color: Y, U and V or R, G and B, as codes that need not be whole.
struct Color {
    double c[3];
};
// 8-bit Y'CbCr codes, in sixteenths: whole 12-bit codes.
constexpr Color kPicture = {{180 + 7 / 16., 160 + 11 / 16., 70 + 5 / 16.}};
constexpr Color kAround = {{60 + 9 / 16., 90 + 4 / 16., 200 + 13 / 16.}};

// An RT format, and the image layout its surfaces are written and read through.
struct Format {
    const char* name;
    uint32_t rt;
    uint32_t fourcc;
    uint32_t bits;
    uint32_t shiftX;  // one chroma sample spans 1 << shiftX columns and 1 << shiftY rows
    uint32_t shiftY;
};
constexpr Format kFormats[] = {
    {"4:2:0 8-bit", VA_RT_FORMAT_YUV420, VA_FOURCC_NV12, 8, 1, 1},
    {"4:2:0 10-bit", VA_RT_FORMAT_YUV420_10, VA_FOURCC_P010, 10, 1, 1},
    {"4:2:0 12-bit", VA_RT_FORMAT_YUV420_12, VA_FOURCC_P012, 12, 1, 1},
    {"4:2:2 8-bit", VA_RT_FORMAT_YUV422, VA_FOURCC_422H, 8, 1, 0},
    {"4:2:2 10-bit", VA_RT_FORMAT_YUV422_10, VA_FOURCC_Y210, 10, 1, 0},
    {"4:2:2 12-bit", VA_RT_FORMAT_YUV422_12, VA_FOURCC_Y212, 12, 1, 0},
    {"4:4:4 8-bit", VA_RT_FORMAT_YUV444, VA_FOURCC_444P, 8, 0, 0},
    {"4:4:4 10-bit", VA_RT_FORMAT_YUV444_10, VA_FOURCC_Y410, 10, 0, 0},
    {"4:4:4 12-bit", VA_RT_FORMAT_YUV444_12, VA_FOURCC_Y412, 12, 0, 0},
    {"RGB", VA_RT_FORMAT_RGB32, VA_FOURCC_RGBA, 8, 0, 0},
};
// Layouts of images: I420, which no surface has, RGB with red and blue in each other's place, and RGB without alpha.
constexpr Format kImageFormats[] = {
    {"I420", VA_RT_FORMAT_YUV420, VA_FOURCC_I420, 8, 1, 1},
    {"BGRA", VA_RT_FORMAT_RGB32, VA_FOURCC_BGRA, 8, 0, 0},
    {"RGBX", VA_RT_FORMAT_RGB32, VA_FOURCC_RGBX, 8, 0, 0},
};

int g_failures = 0;

bool Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
    return condition;
}

// An image of a format. While it is mapped, Get and Set read and write component c (Y, U, V or R, G, B) of the pixel at
// (x, y) as a code of the format's bit depth.
class Image {
   public:
    Image(VADisplay display, const Format& format, uint32_t width = kWidth, uint32_t height = kHeight)
        : width(width), height(height), m_display(display), m_format(format) {
        VAImageFormat layout = {};
        layout.fourcc = format.fourcc;
        layout.byte_order = VA_LSB_FIRST;
        ok = (vaCreateImage(display, &layout, static_cast<int>(width), static_cast<int>(height), &image) == VA_STATUS_SUCCESS);
    }
    ~Image() {
        if (ok) {
            vaDestroyImage(m_display, image.image_id);
        }
    }
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    bool Map() { return ok && (vaMapBuffer(m_display, image.buf, reinterpret_cast<void**>(&m_data)) == VA_STATUS_SUCCESS); }
    bool Unmap() { return vaUnmapBuffer(m_display, image.buf) == VA_STATUS_SUCCESS; }

    uint32_t Get(uint32_t c, uint32_t x, uint32_t y) const {
        if (m_format.fourcc == VA_FOURCC_Y410) {
            return (*reinterpret_cast<const uint32_t*>(Row(0, y) + 4 * x) >> Shift410(c)) & 0x3ff;
        }
        const uint8_t* sample = Sample(c, x, y);
        return (m_format.bits == 8) ? *sample
                                    : static_cast<uint32_t>(*reinterpret_cast<const uint16_t*>(sample) >> (16 - m_format.bits));
    }
    void Set(uint32_t c, uint32_t x, uint32_t y, uint32_t value) {
        if (m_format.fourcc == VA_FOURCC_Y410) {
            uint32_t* pixel = reinterpret_cast<uint32_t*>(Row(0, y) + 4 * x);
            *pixel = (*pixel & ~(0x3ffu << Shift410(c))) | (value << Shift410(c));
            return;
        }
        uint8_t* sample = Sample(c, x, y);
        if (m_format.bits == 8) {
            *sample = static_cast<uint8_t>(value);
        } else {
            *reinterpret_cast<uint16_t*>(sample) = static_cast<uint16_t>(value << (16 - m_format.bits));
        }
    }
    // The fourth byte of an RGB pixel: alpha, or a byte without a meaning.
    uint8_t& Fourth(uint32_t x, uint32_t y) { return Row(0, y)[4 * x + 3]; }

    const uint32_t width;
    const uint32_t height;
    VAImage image = {};
    bool ok = false;

   private:
    static uint32_t Shift410(uint32_t c) { return (c == 0) ? 10 : ((c == 1) ? 0 : 20); }
    uint8_t* Row(uint32_t plane, uint32_t row) const { return m_data + image.offsets[plane] + row * image.pitches[plane]; }
    uint8_t* Sample(uint32_t c, uint32_t x, uint32_t y) const {
        const uint32_t cx = x >> m_format.shiftX;
        const uint32_t cy = y >> m_format.shiftY;
        switch (m_format.fourcc) {
            case VA_FOURCC_NV12:
                return (c == 0) ? Row(0, y) + x : Row(1, cy) + 2 * cx + (c - 1);
            case VA_FOURCC_P010:
            case VA_FOURCC_P012:
                return (c == 0) ? Row(0, y) + 2 * x : Row(1, cy) + 4 * cx + 2 * (c - 1);
            case VA_FOURCC_Y210:  // Y U Y V
            case VA_FOURCC_Y212:
                return (c == 0) ? Row(0, y) + 4 * x : Row(0, y) + 8 * cx + ((c == 1) ? 2 : 6);
            case VA_FOURCC_Y412:  // U Y V A
                return Row(0, y) + 8 * x + 2 * ((c == 0) ? 1u : ((c == 1) ? 0u : 2u));
            case VA_FOURCC_RGBA:
            case VA_FOURCC_RGBX:
                return Row(0, y) + 4 * x + c;
            case VA_FOURCC_BGRA:
                return Row(0, y) + 4 * x + 2 - c;
            default:  // I420, 422H and 444P: three planes
                return (c == 0) ? Row(0, y) + x : Row(c, cy) + cx;
        }
    }

    VADisplay m_display;
    const Format& m_format;
    uint8_t* m_data = nullptr;
};

uint32_t Code(double value) { return static_cast<uint32_t>(std::lround(value)); }

// Codes of a format as codes of another: the bit depth, and BT.601 in limited range between Y'CbCr and RGB. Not rounded.
Color Converted(const Color& color, const Format& from, const Format& to) {
    constexpr double kR = 0.299;
    constexpr double kB = 0.114;
    constexpr double kG = 1 - kR - kB;
    const double* const c = color.c;
    const double depth = std::pow(2., static_cast<int>(to.bits) - static_cast<int>(from.bits));
    if ((from.rt == VA_RT_FORMAT_RGB32) == (to.rt == VA_RT_FORMAT_RGB32)) {
        return {{c[0] * depth, c[1] * depth, c[2] * depth}};
    }
    if (from.rt == VA_RT_FORMAT_RGB32) {
        const double y = (kR * c[0] + kG * c[1] + kB * c[2]) / 255;
        const double u = (c[2] / 255 - y) / (2 * (1 - kB));
        const double v = (c[0] / 255 - y) / (2 * (1 - kR));
        return {{(16 + 219 * y) * depth, (128 + 224 * u) * depth, (128 + 224 * v) * depth}};
    }
    const double y = (c[0] * depth - 16) / 219;
    const double u = (c[1] * depth - 128) / 224;
    const double v = (c[2] * depth - 128) / 224;
    Color rgb = {{y + 2 * (1 - kR) * v, y - 2 * ((1 - kB) * kB * u + (1 - kR) * kR * v) / kG, y + 2 * (1 - kB) * u}};
    for (double& component : rgb.c) {
        component = 255 * std::min(1., std::max(0., component));
    }
    return rgb;
}

// kPicture or kAround in a format: whole codes, as Fill stores them.
Color Stored(const Format& format, const Color& color) {
    Color codes = Converted(color, kFormats[0], format);
    for (double& c : codes.c) {
        c = Code(c);
    }
    return codes;
}

// How far a code may be from the exact result: rounding to the nearest, and the shader's single precision. The GPU rounds an
// 8-bit code when it writes the image, and can do that in half precision, whose steps are up to 1/8 of such a code.
constexpr double Rounding(const Format& format) { return 0.5 + 0.02 + ((format.bits == 8) ? 1. / 16 : 0.); }

struct Area {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;

    // The area's chroma samples in a format, with every luma sample they cover.
    Area Whole(const Format& format) const {
        return {x, y, ((width + (1u << format.shiftX) - 1) >> format.shiftX) << format.shiftX,
                ((height + (1u << format.shiftY) - 1) >> format.shiftY) << format.shiftY};
    }
    bool Holds(uint32_t column, uint32_t row) const {
        return (column >= x) && (column < x + width) && (row >= y) && (row < y + height);
    }
};

// Fills an image: one color in the area, kAround elsewhere. The fourth byte is opaque alpha, or zero where it is not alpha.
bool Fill(Image& image, const Format& format, const Color& color, const Area& area) {
    if (!image.Map()) {
        return false;
    }
    const Color inside = Stored(format, color);
    const Color outside = Stored(format, kAround);
    for (uint32_t y = 0; y < image.height; y++) {
        for (uint32_t x = 0; x < image.width; x++) {
            const Color& pixel = area.Holds(x, y) ? inside : outside;
            for (uint32_t c = 0; c < 3; c++) {
                image.Set(c, x, y, Code(pixel.c[c]));
            }
            if (format.rt == VA_RT_FORMAT_RGB32) {
                image.Fourth(x, y) = (format.fourcc == VA_FOURCC_RGBX) ? 0 : 0xff;
            }
        }
    }
    return image.Unmap();
}

// A whole image into or out of a surface of its size.
bool Put(VADisplay display, VASurfaceID surface, const Image& image) {
    return vaPutImage(display, surface, image.image.image_id, 0, 0, image.width, image.height, 0, 0, image.width, image.height) ==
           VA_STATUS_SUCCESS;
}

bool Get(VADisplay display, VASurfaceID surface, const Image& image) {
    return vaGetImage(display, surface, 0, 0, image.width, image.height, image.image.image_id) == VA_STATUS_SUCCESS;
}

// Writes a surface through an image of its own format: one color right of and below (x, y), kAround elsewhere.
bool Write(VADisplay display, const Format& format, VASurfaceID surface, const Color& color, uint32_t x0, uint32_t y0) {
    Image image(display, format);
    return Fill(image, format, color, {x0, y0, kWidth - x0, kHeight - y0}) && Put(display, surface, image);
}

VAStatus Process(VADisplay display, VAContextID context, VASurfaceID input, const VARectangle& from, VASurfaceID output,
                 const VARectangle& to) {
    VAProcPipelineParameterBuffer pipeline = {};
    pipeline.surface = input;
    pipeline.surface_region = &from;
    pipeline.output_region = &to;
    VABufferID buffer = VA_INVALID_ID;
    VAStatus status = vaCreateBuffer(display, context, VAProcPipelineParameterBufferType, sizeof(pipeline), 1, &pipeline, &buffer);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    if (((status = vaBeginPicture(display, context, output)) == VA_STATUS_SUCCESS) &&
        ((status = vaRenderPicture(display, context, &buffer, 1)) == VA_STATUS_SUCCESS)) {
        status = vaEndPicture(display, context);
    }
    vaDestroyBuffer(display, buffer);
    return (status == VA_STATUS_SUCCESS) ? vaSyncSurface(display, output) : status;
}

// Whether an image has kPicture, converted from another format, in the area's chroma samples and in the luma samples they
// cover and, with around, exactly kAround in all the others. Alpha is opaque everywhere.
bool Holds(Image& image, const Format& format, const Format& from, const Area& area, bool around, const std::string& what) {
    if (!Check(image.Map(), what + ": vaMapBuffer")) {
        return false;
    }
    const Color inside = Converted(Stored(from, kPicture), from, format);
    const Color outside = Stored(format, kAround);
    const Area whole = area.Whole(format);
    const bool alpha = (format.fourcc == VA_FOURCC_RGBA) || (format.fourcc == VA_FOURCC_BGRA);
    uint32_t wrong = 0;
    std::string first;
    const auto wrongAt = [&](const std::string& component, uint32_t x, uint32_t y, uint32_t code, double expected) {
        if (wrong++ == 0) {
            first = component + " at (" + std::to_string(x) + ", " + std::to_string(y) + ") is " + std::to_string(code) + ", not " +
                    std::to_string(expected);
        }
    };
    for (uint32_t y = 0; y < image.height; y++) {
        for (uint32_t x = 0; x < image.width; x++) {
            const bool within = whole.Holds(x, y);
            if (!within && !around) {
                continue;
            }
            for (uint32_t c = 0; c < 3; c++) {
                const uint32_t code = image.Get(c, x, y);
                const double expected = within ? inside.c[c] : outside.c[c];
                if (std::abs(code - expected) > (within ? Rounding(format) : 0.)) {
                    wrongAt("component " + std::to_string(c), x, y, code, expected);
                }
            }
            if (alpha && (image.Fourth(x, y) != 0xff)) {
                wrongAt("alpha", x, y, image.Fourth(x, y), 0xff);
            }
        }
    }
    image.Unmap();
    return Check(wrong == 0, what + ": " + std::to_string(wrong) + " wrong samples, " + first);
}

// The same of a surface, read through an image of its own format.
bool Holds(VADisplay display, const Format& format, VASurfaceID surface, const Format& from, const Area& area, bool around,
           const std::string& what, uint32_t width = kWidth, uint32_t height = kHeight) {
    Image image(display, format, width, height);
    return Check(image.ok && Get(display, surface, image), what + ": vaGetImage") && Holds(image, format, from, area, around, what);
}

// A gradient over the top left corner of a picture: 8-bit codes at a position in luma samples. Its steps are steep
// enough that a chroma sample taken half a luma sample off is two codes wrong.
constexpr Area kGradient = {0, 0, 48, 40};
double Gradient(uint32_t c, double x, double y) {
    return (c == 0) ? 20 + 2.0625 * x + 2.125 * y : ((c == 1) ? 30 + 4.0625 * x : 230 - 4.125 * y);
}

// The position of a sample of component c that covers the pixel at position: a chroma sample is in the middle of its pixels.
double SampleAt(uint32_t c, uint32_t position, uint32_t shift) {
    return (c == 0) ? position : ((position >> shift) + 0.5) * (1u << shift) - 0.5;
}

bool FillGradient(Image& image, const Format& format) {
    if (!image.Map()) {
        return false;
    }
    for (uint32_t y = 0; y < kGradient.height; y++) {
        for (uint32_t x = 0; x < kGradient.width; x++) {
            for (uint32_t c = 0; c < 3; c++) {
                const double value = Gradient(c, SampleAt(c, x, format.shiftX), SampleAt(c, y, format.shiftY));
                image.Set(c, x, y, Code(value * (1u << (format.bits - 8))));
            }
        }
    }
    return image.Unmap();
}

// Whether an image has the gradient, whose codes another format rounded. Its first and last two columns and rows are left
// out: a chroma sample there has neighbors on one side only.
bool HoldsGradient(Image& image, const Format& format, const Format& from, const std::string& what) {
    if (!Check(image.Map(), what + ": vaMapBuffer")) {
        return false;
    }
    const double tolerance = Rounding(format) + 0.5 * std::pow(2., static_cast<int>(format.bits) - static_cast<int>(from.bits));
    uint32_t wrong = 0;
    std::string first;
    for (uint32_t y = 2; y < kGradient.height - 2; y++) {
        for (uint32_t x = 2; x < kGradient.width - 2; x++) {
            for (uint32_t c = 0; c < 3; c++) {
                const double value =
                    Gradient(c, SampleAt(c, x, format.shiftX), SampleAt(c, y, format.shiftY)) * (1u << (format.bits - 8));
                const uint32_t code = image.Get(c, x, y);
                if ((std::abs(code - value) > tolerance) && (wrong++ == 0)) {
                    first = "component " + std::to_string(c) + " at (" + std::to_string(x) + ", " + std::to_string(y) + ") is " +
                            std::to_string(code) + ", not " + std::to_string(value);
                }
            }
        }
    }
    image.Unmap();
    return Check(wrong == 0, what + ": " + std::to_string(wrong) + " wrong samples of the gradient, " + first);
}

// vaPutImage and vaGetImage between a surface and an image of another format: a small rectangle, then the whole picture.
void CheckImage(VADisplay display, const Format& format, VASurfaceID surface, const Format& other) {
    const std::string put = std::string(other.name) + " image into a " + format.name + " surface";
    const std::string get = std::string(format.name) + " surface into a " + other.name + " image";
    Image image(display, other);
    Image own(display, format);
    if (!Check(image.ok && own.ok, put + ": vaCreateImage")) {
        return;
    }
    const bool gradient = (format.rt != VA_RT_FORMAT_RGB32) && (other.rt != VA_RT_FORMAT_RGB32);
    // An odd width and height. Both corners start a chroma sample of every format, and are in a different place.
    constexpr uint32_t kColumns = 33;
    constexpr uint32_t kRows = 21;
    const Area from = {10, 6, kColumns, kRows};
    const bool rgbOutput = (format.rt == VA_RT_FORMAT_RGB32) && (other.rt != VA_RT_FORMAT_RGB32);
    const Area to = {rgbOutput ? 0u : 30u, rgbOutput ? 0u : 44u, kColumns, kRows};
    const auto putAt = [&](uint32_t x, uint32_t y) {
        return vaPutImage(display, surface, image.image.image_id, static_cast<int>(from.x), static_cast<int>(from.y), kColumns,
                          kRows, static_cast<int>(x), static_cast<int>(y), kColumns, kRows);
    };
    if (Check(Write(display, format, surface, kAround, 0, 0) && Fill(image, other, kPicture, from.Whole(other)), put) &&
        Check(putAt(to.x, to.y) == VA_STATUS_SUCCESS, put + ": vaPutImage")) {
        Holds(display, format, surface, other, to, true, put);
    }
    if (rgbOutput) {
        Check(putAt(2, 0) == VA_STATUS_ERROR_UNIMPLEMENTED, put + " at (2, 0) is refused");
    }
    if (format.shiftX != 0) {
        Check(putAt(31, 44) == VA_STATUS_ERROR_INVALID_PARAMETER, put + " at column 31 is refused");
    }
    if (gradient &&
        Check(FillGradient(image, other) && Put(display, surface, image) && Get(display, surface, own), put + ": the gradient")) {
        HoldsGradient(own, format, other, put);
    }
    if (Check(Fill(own, format, kPicture, from.Whole(format)) && Put(display, surface, own) &&
                  Fill(image, other, kAround, {0, 0, kWidth, kHeight}),
              get) &&
        Check(vaGetImage(display, surface, static_cast<int>(from.x), static_cast<int>(from.y), kColumns, kRows,
                         image.image.image_id) == VA_STATUS_SUCCESS,
              get + ": vaGetImage")) {
        Holds(image, other, format, {0, 0, kColumns, kRows}, true, get);
    }
    if (gradient &&
        Check(FillGradient(own, format) && Put(display, surface, own) && Get(display, surface, image), get + ": the gradient")) {
        HoldsGradient(image, other, format, get);
    }
}

// CheckImage with every listed image format. Returns their names.
std::string CheckImages(VADisplay display, const Format& format, VASurfaceID surface) {
    std::string checked;
    std::vector<VAImageFormat> listed(static_cast<size_t>(vaMaxNumImageFormats(display)));
    int count = 0;
    if (!Check(vaQueryImageFormats(display, listed.data(), &count) == VA_STATUS_SUCCESS, "vaQueryImageFormats")) {
        return checked;
    }
    listed.resize(static_cast<size_t>(count));
    std::vector<Format> images(std::begin(kFormats), std::end(kFormats));
    images.insert(images.end(), std::begin(kImageFormats), std::end(kImageFormats));
    for (const Format& other : images) {
        if ((other.fourcc != format.fourcc) &&
            std::any_of(listed.begin(), listed.end(), [&other](const auto& image) { return image.fourcc == other.fourcc; })) {
            CheckImage(display, format, surface, other);
            checked += (checked.empty() ? "" : ", ") + std::string(other.name);
        }
    }
    return checked;
}

// Surfaces and images of an odd width and height: a whole picture through video processing, and through images of 4:2:0.
void CheckOddSize(VADisplay display, VAContextID context, const Format& format) {
    constexpr uint16_t kOddWidth = 91;
    constexpr uint16_t kOddHeight = 71;
    const Format& nv12 = kFormats[0];
    const VARectangle whole = {0, 0, kOddWidth, kOddHeight};
    const Area picture = {0, 0, kOddWidth, kOddHeight};
    const std::string what = std::string(format.name) + ", " + std::to_string(kOddWidth) + "x" + std::to_string(kOddHeight);
    VASurfaceID surface = VA_INVALID_SURFACE;
    VASurfaceID other = VA_INVALID_SURFACE;
    Image own(display, format, kOddWidth, kOddHeight);
    Image image(display, nv12, kOddWidth, kOddHeight);
    if (!Check((vaCreateSurfaces(display, format.rt, kOddWidth, kOddHeight, &surface, 1, nullptr, 0) == VA_STATUS_SUCCESS) &&
                   (vaCreateSurfaces(display, nv12.rt, kOddWidth, kOddHeight, &other, 1, nullptr, 0) == VA_STATUS_SUCCESS) &&
                   own.ok && image.ok,
               what + ": vaCreateSurfaces")) {
        return;
    }
    const auto clear = [&]() {
        return Fill(own, format, kAround, picture) && Put(display, surface, own) && Fill(image, nv12, kAround, picture) &&
               Put(display, other, image);
    };
    if (Check(clear() && Fill(image, nv12, kPicture, picture) && Put(display, other, image), what + ": vaPutImage") &&
        Check(Process(display, context, other, whole, surface, whole) == VA_STATUS_SUCCESS, what + ": processing into it")) {
        Holds(display, format, surface, nv12, picture, true, what + ", processed into it", kOddWidth, kOddHeight);
    }
    if (Check(clear() && Fill(own, format, kPicture, picture) && Put(display, surface, own), what + ": vaPutImage") &&
        Check(Process(display, context, surface, whole, other, whole) == VA_STATUS_SUCCESS, what + ": processing from it")) {
        Holds(display, nv12, other, format, picture, true, what + ", processed from it", kOddWidth, kOddHeight);
    }
    if (Check(clear() && Fill(image, nv12, kPicture, picture) && Put(display, surface, image), what + ": vaPutImage of NV12")) {
        Holds(display, format, surface, nv12, picture, true, what + ", an NV12 image into it", kOddWidth, kOddHeight);
    }
    if (Check(clear() && Fill(own, format, kPicture, picture) && Put(display, surface, own) && Get(display, surface, image),
              what + ": vaGetImage of NV12")) {
        Holds(image, nv12, format, picture, true, what + ", an NV12 image of it");
    }
    vaDestroySurfaces(display, &surface, 1);
    vaDestroySurfaces(display, &other, 1);
}

// Whether the columns and rows of a 4:2:0 8-bit surface after its size, up to whole macroblocks, repeat its last column and
// row. A derived image shows them: its rows go on to the next plane, and its columns to the pitch.
void CheckPadding(VADisplay display, VASurfaceID surface, uint32_t width, uint32_t height, const std::string& what) {
    VAImage image = {};
    uint8_t* data = nullptr;
    if (!Check(vaDeriveImage(display, surface, &image) == VA_STATUS_SUCCESS, what + ": vaDeriveImage")) {
        return;
    }
    const uint32_t fullWidth = (width + 15) & ~15u;
    const uint32_t fullHeight = (height + 15) & ~15u;
    if (Check((image.format.fourcc == VA_FOURCC_NV12) && (image.pitches[0] >= fullWidth) &&
                  (image.offsets[1] >= image.offsets[0] + fullHeight * image.pitches[0]) &&
                  (image.data_size >= image.offsets[1] + fullHeight / 2 * image.pitches[1]),
              what + ": the derived image holds whole macroblocks") &&
        Check(vaMapBuffer(display, image.buf, reinterpret_cast<void**>(&data)) == VA_STATUS_SUCCESS, what + ": vaMapBuffer")) {
        uint32_t wrong = 0;
        for (uint32_t plane = 0; plane < 2; plane++) {
            const uint32_t sample = plane + 1;  // the bytes of a pixel: luma, or a pair of chroma samples
            const uint32_t columns = width / sample;
            const uint32_t rows = height / sample;
            for (uint32_t y = 0; y < fullHeight / sample; y++) {
                const uint8_t* const row = data + image.offsets[plane] + y * image.pitches[plane];
                const uint8_t* const last = data + image.offsets[plane] + std::min(y, rows - 1) * image.pitches[plane];
                for (uint32_t x = (y < rows) ? columns : 0; x < fullWidth / sample; x++) {
                    wrong += (memcmp(row + x * sample, last + std::min(x, columns - 1) * sample, sample) != 0) ? 1 : 0;
                }
            }
        }
        vaUnmapBuffer(display, image.buf);
        Check(wrong == 0, what + ": " + std::to_string(wrong) + " samples beyond the picture do not repeat its edge");
    }
    vaDestroyImage(display, image.image_id);
}

// The padding of a surface whose size is no multiple of a macroblock, after an image of its own layout, an image the driver
// converts, and video processing that scales.
void CheckPadding(VADisplay display, VAContextID context) {
    constexpr uint16_t kPaddedWidth = 90;
    constexpr uint16_t kPaddedHeight = 70;
    const int failures = g_failures;
    const Format& nv12 = kFormats[0];
    VASurfaceID surface = VA_INVALID_SURFACE;
    VASurfaceID source = VA_INVALID_SURFACE;
    Image flat(display, nv12, kPaddedWidth, kPaddedHeight);
    Image rgb(display, kFormats[std::size(kFormats) - 1], kPaddedWidth, kPaddedHeight);
    Image larger(display, nv12);
    const auto fill = [](Image& image) {
        if (!image.Map()) {
            return false;
        }
        for (uint32_t y = 0; y < image.height; y++) {
            for (uint32_t x = 0; x < image.width; x++) {
                for (uint32_t c = 0; c < 3; c++) {
                    image.Set(c, x, y, 16 + (31 * x + 17 * y + 80 * c) % 220);
                }
            }
        }
        return image.Unmap();
    };
    if (!Check((vaCreateSurfaces(display, nv12.rt, kPaddedWidth, kPaddedHeight, &surface, 1, nullptr, 0) == VA_STATUS_SUCCESS) &&
                   (vaCreateSurfaces(display, nv12.rt, kWidth, kHeight, &source, 1, nullptr, 0) == VA_STATUS_SUCCESS) && flat.ok &&
                   rgb.ok && larger.ok,
               "padding: vaCreateSurfaces")) {
        return;
    }
    if (Check(fill(flat) && Put(display, surface, flat), "padding: vaPutImage")) {
        CheckPadding(display, surface, kPaddedWidth, kPaddedHeight, "padding after an NV12 image");
    }
    if (Check(Fill(flat, nv12, kAround, {0, 0, 0, 0}) && Put(display, surface, flat) && fill(rgb) && Put(display, surface, rgb),
              "padding: vaPutImage of RGB")) {
        CheckPadding(display, surface, kPaddedWidth, kPaddedHeight, "padding after an RGB image");
    }
    if (Check(Fill(flat, nv12, kPicture, {0, 0, kPaddedWidth, kPaddedHeight}) && Put(display, surface, flat) && fill(larger) &&
                  Put(display, source, larger) &&
                  (Process(display, context, source, {0, 0, kWidth, kHeight}, surface, {0, 0, kPaddedWidth, kPaddedHeight}) ==
                   VA_STATUS_SUCCESS),
              "padding: video processing")) {
        CheckPadding(display, surface, kPaddedWidth, kPaddedHeight, "padding after video processing");
    }
    vaDestroySurfaces(display, &surface, 1);
    vaDestroySurfaces(display, &source, 1);
    printf("%s padding of a %ux%u surface\n", (g_failures == failures) ? "PASS" : "FAIL", kPaddedWidth, kPaddedHeight);
}

void CheckFormat(VADisplay display, VAContextID context, const Format& format) {
    const int failures = g_failures;
    const Format& nv12 = kFormats[0];
    // Every format is processed from and to an NV12 surface.
    VASurfaceID surface = VA_INVALID_SURFACE;
    VASurfaceID other = VA_INVALID_SURFACE;
    const std::string name = format.name;
    if (!Check((vaCreateSurfaces(display, format.rt, kWidth, kHeight, &surface, 1, nullptr, 0) == VA_STATUS_SUCCESS) &&
                   (vaCreateSurfaces(display, nv12.rt, kWidth, kHeight, &other, 1, nullptr, 0) == VA_STATUS_SUCCESS),
               name + ": vaCreateSurfaces")) {
        return;
    }
    const VARectangle whole = {0, 0, kWidth, kHeight};
    const struct {
        uint16_t width;
        uint16_t height;
    } sizes[] = {{33, 21}, {34, 21}, {33, 22}, {50, 40}};
    for (const auto& size : sizes) {
        const std::string what = name + ", output rectangle " + std::to_string(size.width) + "x" + std::to_string(size.height);
        if (!Check(Write(display, nv12, other, kPicture, 0, 0) && Write(display, format, surface, kAround, 0, 0),
                   what + ": vaPutImage") ||
            !Check(Process(display, context, other, whole, surface, {0, 0, size.width, size.height}) == VA_STATUS_SUCCESS, what)) {
            continue;
        }
        Holds(display, format, surface, nv12, {0, 0, size.width, size.height}, true, what);
    }
    // The first column and row that start a chroma sample after 32 and 20.
    const int16_t x0 = static_cast<int16_t>(32 + (1 << format.shiftX));
    const int16_t y0 = static_cast<int16_t>(20 + (1 << format.shiftY));
    const std::string what = name + ", input rectangle at (" + std::to_string(x0) + ", " + std::to_string(y0) + ")";
    if (Check(Write(display, format, surface, kPicture, static_cast<uint32_t>(x0), static_cast<uint32_t>(y0)),
              what + ": vaPutImage") &&
        Check(Process(display, context, surface, {x0, y0, 40, 30}, other, {0, 0, 40, 30}) == VA_STATUS_SUCCESS, what)) {
        Holds(display, nv12, other, format, {0, 0, 40, 30}, false, what);
    }
    if (format.shiftX != 0) {
        Check(Process(display, context, surface, {33, y0, 40, 30}, other, {0, 0, 40, 30}) == VA_STATUS_ERROR_INVALID_PARAMETER,
              name + ": an input rectangle from column 33 is refused");
    }
    if (format.shiftY != 0) {
        Check(Process(display, context, surface, {x0, 21, 40, 30}, other, {0, 0, 40, 30}) == VA_STATUS_ERROR_INVALID_PARAMETER,
              name + ": an input rectangle from row 21 is refused");
    }
    const std::string images = CheckImages(display, format, surface);
    vaDestroySurfaces(display, &surface, 1);
    vaDestroySurfaces(display, &other, 1);
    CheckOddSize(display, context, format);
    printf("%s %s, with images of %s\n", (g_failures == failures) ? "PASS" : "FAIL", format.name, images.c_str());
}

// The image calls convert with no context too.
void CheckImagesAlone(VADisplay display) {
    const int failures = g_failures;
    VASurfaceID surface = VA_INVALID_SURFACE;
    if (!Check(vaCreateSurfaces(display, kFormats[0].rt, kWidth, kHeight, &surface, 1, nullptr, 0) == VA_STATUS_SUCCESS,
               "no context: vaCreateSurfaces")) {
        return;
    }
    const std::string images = CheckImages(display, kFormats[0], surface);
    Check(!images.empty(), "no context: an image format other than NV12 is listed");
    vaDestroySurfaces(display, &surface, 1);
    printf("%s no context, 4:2:0 8-bit, with images of %s\n", (g_failures == failures) ? "PASS" : "FAIL", images.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    const bool automatic = (argc < 2) || (strcmp(argv[1], "auto") == 0);
    int fd = -1;
    VADisplay display = nullptr;
    for (int minor = 128; (minor < (automatic ? 138 : 129)) && !display; minor++) {
        const std::string node = automatic ? "/dev/dri/renderD" + std::to_string(minor) : argv[1];
        fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        display = vaGetDisplayDRM(fd);
        int major = 0;
        int revision = 0;
        if (display && (vaInitialize(display, &major, &revision) == VA_STATUS_SUCCESS) &&
            (strstr(vaQueryVendorString(display), "Vulkan Video VA-API driver") != nullptr)) {
            printf("%s: %s\n", node.c_str(), vaQueryVendorString(display));
            break;
        }
        if (display) {
            vaTerminate(display);
        }
        display = nullptr;
        close(fd);
    }
    if (!display) {
        printf("SKIP: no render node where vulkan_drv_video.so initializes\n");
        return 77;
    }
    VAConfigAttrib listed = {VAConfigAttribRTFormat, 0};
    VAConfigID config = VA_INVALID_ID;
    VAContextID context = VA_INVALID_ID;
    if ((vaGetConfigAttributes(display, VAProfileNone, VAEntrypointVideoProc, &listed, 1) != VA_STATUS_SUCCESS) ||
        (listed.value == VA_ATTRIB_NOT_SUPPORTED) ||
        (vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &config) != VA_STATUS_SUCCESS)) {
        printf("SKIP: no video processing\n");
        vaTerminate(display);
        close(fd);
        return 77;
    }
    Check((listed.value & kFormats[0].rt) != 0, "the processing configuration lists 4:2:0 8-bit surfaces");
    CheckImagesAlone(display);
    if (Check(vaCreateContext(display, config, kWidth, kHeight, 0, nullptr, 0, &context) == VA_STATUS_SUCCESS, "vaCreateContext")) {
        for (const Format& format : kFormats) {
            if (listed.value & format.rt) {
                CheckFormat(display, context, format);
            } else {
                printf("SKIP %s: the processing configuration does not list it\n", format.name);
            }
        }
        CheckPadding(display, context);
        vaDestroyContext(display, context);
    }
    vaDestroyConfig(display, config);
    vaTerminate(display);
    close(fd);
    printf("vkva-proc-regions: %s, %d failures\n", (g_failures == 0) ? "passed" : "failed", g_failures);
    return (g_failures == 0) ? 0 : 1;
}

#endif  // VA_API_SUPPORT
